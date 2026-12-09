/*
 * Copyright (c) 2015-2016 Sergi Granell (xerpi)
 */

#include "ftpvita.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdint.h>
#include <strings.h>
#include <ctype.h>
#include <sys/syslimits.h>

#include <psp2/kernel/threadmgr.h>

#include <psp2/io/fcntl.h>
#include <psp2/io/dirent.h>
#include <psp2/io/stat.h>

#include <psp2/net/net.h>
#include <psp2/net/netctl.h>

#include <psp2/rtc.h>


#define NET_CTL_ERROR_NOT_TERMINATED ((int)0x80412102)

#define FTP_PORT 1337
#define NET_INIT_SIZE (64 * 1024)
#define DEFAULT_FILE_BUF_SIZE (128 * 1024)
#define MAX_FILE_BUF_SIZE (512 * 1024)
#define MAX_CLIENTS 8
#define DATA_SETUP_SECONDS 20
#define DATA_PROGRESS_SECONDS 60
#define CONTROL_IDLE_SECONDS 600
#define DRAIN_TIMEOUT_US 5000000
#define IO_NOT_FOUND ((int)0x80010002)

#define FTP_DEFAULT_PATH   "/"

#define MAX_DEVICES 16
#define MAX_CUSTOM_COMMANDS 16

/* PSVita paths are in the form:
 *     <device name>:<filename in device>
 * for example: cache0:/foo/bar
 * We will send Unix-like paths to the FTP client, like:
 *     /cache0:/foo/bar
 */

typedef struct {
	const char *cmd;
	cmd_dispatch_func func;
} cmd_dispatch_entry;

static struct {
	char name[PATH_MAX];
	atomic_int valid;
} device_list[MAX_DEVICES];

static struct {
	const char *cmd;
	cmd_dispatch_func func;
	atomic_int valid;
} custom_command_dispatchers[MAX_CUSTOM_COMMANDS];

static void *net_memory = NULL;
static int ftp_initialized = 0;
static atomic_uint file_buf_size = DEFAULT_FILE_BUF_SIZE;
static SceNetInAddr vita_addr;
static SceUID server_thid = -1;
static int server_sockfd = -1;
static atomic_int stopping;
static atomic_int aborting;
static atomic_int mutations; /* -1 during install, otherwise number of active writers */
static int number_clients = 0;
static ftpvita_client_info_t *client_list = NULL;
static SceUID client_list_mtx;

static int netctl_init = -1;
static int net_init = -1;

static void (*info_log_cb)(const char *) = NULL;
static void (*debug_log_cb)(const char *) = NULL;

static void log_func(ftpvita_log_cb_t log_cb, const char *s, ...)
{
	if (log_cb) {
		char buf[256];
		va_list argptr;
		va_start(argptr, s);
		vsnprintf(buf, sizeof(buf), s, argptr);
		va_end(argptr);
		log_cb(buf);
	}
}

#define INFO(...) log_func(info_log_cb, __VA_ARGS__)
#define DEBUG(...) log_func(debug_log_cb, __VA_ARGS__)

int ftpvita_try_begin_install(void)
{
	int idle = 0;
	return atomic_compare_exchange_strong(&mutations, &idle, -1);
}

void ftpvita_end_install(void)
{
	atomic_store(&mutations, 0);
}

static int begin_mutation(void)
{
	int writers = atomic_load(&mutations);
	while (writers >= 0) {
		if (atomic_compare_exchange_weak(&mutations, &writers, writers + 1))
			return 1;
	}
	return 0;
}

static int socket_timeout(int fd, int recv_seconds, int send_seconds)
{
	int rcv = recv_seconds * 1000000, snd = send_seconds * 1000000;
	return sceNetSetsockopt(fd, SCE_NET_SOL_SOCKET, SCE_NET_SO_RCVTIMEO, &rcv, sizeof(rcv)) >= 0 &&
		sceNetSetsockopt(fd, SCE_NET_SOL_SOCKET, SCE_NET_SO_SNDTIMEO, &snd, sizeof(snd)) >= 0;
}

static int send_all_flags(int fd, const void *buf, unsigned int len, int flags)
{
	const unsigned char *p = buf;
	while (len) {
		if (stopping)
			return -1;
		int n = sceNetSend(fd, p, len, flags);
		if (n <= 0 || (unsigned int)n > len)
			return -1;
		p += n;
		len -= n;
	}
	return 0;
}

static int send_all(int fd, const void *buf, unsigned int len)
{
	return send_all_flags(fd, buf, len, 0);
}

static int client_send_ctrl_msg(ftpvita_client_info_t *client, const char *str)
{
	if (client->control_failed || send_all(client->ctrl_sockfd, str, strlen(str)) < 0) {
		client->control_failed = 1;
		return -1;
	}
	return 0;
}

static int data_fd(const ftpvita_client_info_t *client)
{
	return client->data_con_type == FTP_DATA_CONNECTION_ACTIVE ?
		client->data_sockfd : client->pasv_sockfd;
}

/* Socket publication and retirement share the lock with shutdown's snapshot.
 * No blocking network call or thread wait holds the client list lock. */
static int publish_socket(int *slot, int fd)
{
	if (fd < 0)
		return -1;
	sceKernelLockMutex(client_list_mtx, 1, NULL);
	int reject = stopping;
	if (!reject)
		*slot = fd;
	sceKernelUnlockMutex(client_list_mtx, 1);
	if (reject)
		sceNetSocketClose(fd);
	return reject ? -1 : 0;
}

static int retire_socket(int *slot)
{
	sceKernelLockMutex(client_list_mtx, 1, NULL);
	int fd = *slot;
	*slot = -1;
	sceKernelUnlockMutex(client_list_mtx, 1);
	if (fd < 0)
		return 0;
	/* Don't let the kernel reuse a descriptor from an in-flight abort batch. */
	while (aborting)
		sceKernelDelayThread(1000);
	return sceNetSocketClose(fd);
}

static int client_close_data_connection(ftpvita_client_info_t *client)
{
	int accepted = retire_socket(&client->pasv_sockfd);
	int data = retire_socket(&client->data_sockfd);
	client->data_con_type = FTP_DATA_CONNECTION_NONE;
	return accepted < 0 || data < 0 ? -1 : 0;
}

static const char complete[] = "226 Transfer completed." FTPVITA_EOL;
static const char data_error[] = "426 Data connection failed." FTPVITA_EOL;
static const char file_error[] = "451 Local file operation failed." FTPVITA_EOL;
static const char setup_error[] = "425 Cannot open data connection." FTPVITA_EOL;
static const char restart_error[] = "554 Invalid restart position." FTPVITA_EOL;
static const char busy_error[] = "450 File busy." FTPVITA_EOL;
static int write_pending(const char *path);

static int finish_transfer(ftpvita_client_info_t *client, const char *reply)
{
	if (client_close_data_connection(client) < 0 && reply == complete)
		reply = data_error;
	return client_send_ctrl_msg(client, reply);
}

static inline const char *get_vita_path(const char *path)
{
	if (strlen(path) > 1)
		/* /cache0:/foo/bar -> cache0:/foo/bar */
		return &path[1];
	else
		return NULL;
}

static int file_exists(const char *path)
{
	SceIoStat stat;
	return (sceIoGetstat(path, &stat) >= 0);
}

static void cmd_NOOP_func(ftpvita_client_info_t *client)
{
	client_send_ctrl_msg(client, "200 No operation ;)" FTPVITA_EOL);
}

static void cmd_USER_func(ftpvita_client_info_t *client)
{
	client_send_ctrl_msg(client, "331 Username OK, need password b0ss." FTPVITA_EOL);
}

static void cmd_PASS_func(ftpvita_client_info_t *client)
{
	client_send_ctrl_msg(client, "230 User logged in!" FTPVITA_EOL);
}

static void cmd_QUIT_func(ftpvita_client_info_t *client)
{
	client_send_ctrl_msg(client, "221 Goodbye senpai :'(" FTPVITA_EOL);
}

static void cmd_SYST_func(ftpvita_client_info_t *client)
{
	client_send_ctrl_msg(client, "215 UNIX Type: L8" FTPVITA_EOL);
}

static int prepare_data_socket(ftpvita_client_info_t *client)
{
	int fd = sceNetSocket("FTPVita_data", SCE_NET_AF_INET, SCE_NET_SOCK_STREAM, 0);
	if (publish_socket(&client->data_sockfd, fd) < 0)
		return -1;
	if (!socket_timeout(fd, DATA_SETUP_SECONDS, DATA_SETUP_SECONDS))
		return -1;
	memset(&client->data_sockaddr, 0, sizeof(client->data_sockaddr));
	client->data_sockaddr.sin_len = sizeof(client->data_sockaddr);
	client->data_sockaddr.sin_family = SCE_NET_AF_INET;
	return fd;
}

static void cmd_PASV_func(ftpvita_client_info_t *client)
{
	char cmd[128];
	SceNetSockaddrIn picked;
	unsigned int namelen = sizeof(picked);
	client_close_data_connection(client);
	int fd = prepare_data_socket(client);
	if (fd < 0 ||
		sceNetBind(fd, (SceNetSockaddr *)&client->data_sockaddr, sizeof(client->data_sockaddr)) < 0 ||
		sceNetListen(fd, 1) < 0 ||
		sceNetGetsockname(fd, (SceNetSockaddr *)&picked, &namelen) < 0) {
		finish_transfer(client, setup_error);
		return;
	}

	const unsigned char *ip = (const unsigned char *)&vita_addr.s_addr;
	unsigned int port = sceNetNtohs(picked.sin_port);
	snprintf(cmd, sizeof(cmd), "227 Entering Passive Mode (%u,%u,%u,%u,%u,%u)" FTPVITA_EOL,
		ip[0], ip[1], ip[2], ip[3], port >> 8, port & 255);
	client->data_con_type = FTP_DATA_CONNECTION_PASSIVE;
	client_send_ctrl_msg(client, cmd);
}

static void cmd_PORT_func(ftpvita_client_info_t *client)
{
	unsigned int values[6];
	char trailing;
	client_close_data_connection(client);
	if (sscanf(client->recv_cmd_args, "%3u,%3u,%3u,%3u,%3u,%3u%c", &values[0],
			&values[1], &values[2], &values[3], &values[4], &values[5], &trailing) != 6 ||
		(values[0] | values[1] | values[2] | values[3] | values[4] | values[5]) > 255) {
		client_send_ctrl_msg(client, "501 Invalid PORT." FTPVITA_EOL);
		return;
	}
	if (prepare_data_socket(client) < 0) {
		finish_transfer(client, setup_error);
		return;
	}
	unsigned char *ip = (unsigned char *)&client->data_sockaddr.sin_addr.s_addr;
	for (int i = 0; i < 4; ++i)
		ip[i] = values[i];
	client->data_sockaddr.sin_port = sceNetHtons(values[4] * 256 + values[5]);
	client->data_con_type = FTP_DATA_CONNECTION_ACTIVE;
	client_send_ctrl_msg(client, "200 PORT command successful!" FTPVITA_EOL);
}

static int client_open_data_connection(ftpvita_client_info_t *client)
{
	if (client->data_sockfd < 0 || stopping ||
		client_send_ctrl_msg(client, "150 Opening data connection." FTPVITA_EOL) < 0)
		return -1;
	if (client->data_con_type == FTP_DATA_CONNECTION_ACTIVE) {
		if (sceNetConnect(client->data_sockfd, (SceNetSockaddr *)&client->data_sockaddr,
				sizeof(client->data_sockaddr)) < 0)
			return -1;
	} else if (client->data_con_type == FTP_DATA_CONNECTION_PASSIVE) {
		unsigned int len = sizeof(client->pasv_sockaddr);
		int fd = sceNetAccept(client->data_sockfd, (SceNetSockaddr *)&client->pasv_sockaddr, &len);
		if (publish_socket(&client->pasv_sockfd, fd) < 0 || retire_socket(&client->data_sockfd) < 0)
			return -1;
	} else {
		return -1;
	}
	return socket_timeout(data_fd(client), DATA_PROGRESS_SECONDS, DATA_PROGRESS_SECONDS) ? 0 : -1;
}

static int gen_list_format(char *out, int n, int dir, const SceIoStat *stat, const char *filename)
{
	static const char num_to_month[][4] = {
		"Jan", "Feb", "Mar", "Apr", "May", "Jun",
		"Jul", "Aug", "Sep", "Oct", "Nov", "Dec"
	};

	char yt[6];
	SceDateTime cdt;
	sceRtcGetCurrentClockLocalTime(&cdt);

	if  (cdt.year == stat->st_mtime.year) {
		snprintf(yt, sizeof(yt), "%02d:%02d", stat->st_mtime.hour, stat->st_mtime.minute);
	}
	else {
		snprintf(yt, sizeof(yt), "%04d", stat->st_mtime.year);
	}

	return snprintf(out, n,
		"%c%s 1 vita vita %llu %s %-2d %s %s" FTPVITA_EOL,
		dir ? 'd' : '-',
		dir ? "rwxr-xr-x" : "rw-r--r--",
		(unsigned long long) stat->st_size,
		num_to_month[stat->st_mtime.month<=0?0:(stat->st_mtime.month-1)%12],
		stat->st_mtime.day,
		yt,
		filename);
}

static const char *send_listing(int sock, SceUID dir)
{
	char batch[8192], line[PATH_MAX + 96];
	unsigned int used = 0;
	int device = 0;
	for (;;) {
		SceIoDirent entry = {0};
		SceIoStat device_stat;
		int n;
		if (stopping)
			return data_error;
		if (dir < 0) {
			while (device < MAX_DEVICES && !device_list[device].valid)
				device++;
			if (device == MAX_DEVICES)
				break;
			const char *name = device_list[device++].name;
			/* VitaShell registers all potential devices, including absent cards. */
			if (sceIoGetstat(name, &device_stat) < 0)
				continue;
			n = gen_list_format(line, sizeof(line), 1, &device_stat, name);
		} else {
			int r = sceIoDread(dir, &entry);
			if (r < 0)
				return file_error;
			if (r == 0)
				break;
			n = gen_list_format(line, sizeof(line), SCE_S_ISDIR(entry.d_stat.st_mode),
				&entry.d_stat, entry.d_name);
		}
		if (n < 0 || (unsigned int)n >= sizeof(line))
			return file_error;
		if (used + n > sizeof(batch)) {
			if (send_all(sock, batch, used) < 0)
				return data_error;
			used = 0;
		}
		memcpy(batch + used, line, n);
		used += n;
	}
	return send_all(sock, batch, used) < 0 ? data_error : complete;
}

static int gen_ftp_fullpath(ftpvita_client_info_t *client, char *path, size_t path_size);

static void cmd_LIST_func(ftpvita_client_info_t *client)
{
	char path[PATH_MAX];
	SceUID dir = -1;
	const char *reply = "550 Invalid directory." FTPVITA_EOL;
	/* Clients often prefix the directory argument with Unix listing flags. */
	const char *arg = client->recv_cmd_args;
	while (*arg == '-') {
		arg += strcspn(arg, " ");
		while (*arg == ' ')
			arg++;
	}
	client->recv_cmd_args = arg;
	if (!*arg || !strcmp(arg, "."))
		strcpy(path, client->cur_path);
	else if (!gen_ftp_fullpath(client, path, sizeof(path)))
		goto done;
	if (strcmp(path, "/") && (dir = sceIoDopen(get_vita_path(path))) < 0)
		goto done;
	reply = client_open_data_connection(client) < 0 ? setup_error :
		send_listing(data_fd(client), dir);
	if (dir >= 0 && sceIoDclose(dir) < 0)
		reply = file_error;
done:
	finish_transfer(client, reply);
}

static void cmd_PWD_func(ftpvita_client_info_t *client)
{
	char msg[PATH_MAX + 64];
	snprintf(msg, sizeof(msg), "257 \"%s\" is the current directory." FTPVITA_EOL, client->cur_path);
	client_send_ctrl_msg(client, msg);
}

static int path_is_at_root(const char *path)
{
	return strrchr(path, '/') == (path + strlen(path) - 1);
}

static void dir_up(char *path)
{
	char *pch;
	size_t len_in = strlen(path);
	if (len_in == 1) {
		strcpy(path, "/");
		return;
	}
	if (path_is_at_root(path)) { /* Case root of the device (/foo0:/) */
		strcpy(path, "/");
	} else {
		pch = strrchr(path, '/');
		size_t s = len_in - (pch - path);
		memset(pch, '\0', s);
		/* If the path is like: /foo: add slash */
		if (strrchr(path, '/') == path)
			strcat(path, "/");
	}
}

static void cmd_CWD_func(ftpvita_client_info_t *client)
{
	char path[PATH_MAX];
	if (!strcmp(client->recv_cmd_args, "..")) {
		dir_up(client->cur_path);
	} else {
		if (!gen_ftp_fullpath(client, path, sizeof(path)))
			goto invalid;
		if (strcmp(path, "/")) {
			/* Root paths for devices must end in '/'. */
			if (strrchr(path, '/') == path) {
				if (strlen(path) + 2 > sizeof(path))
					goto invalid;
				strcat(path, "/");
			}
			SceUID dir = sceIoDopen(get_vita_path(path));
			if (dir < 0 || sceIoDclose(dir) < 0)
				goto invalid;
		}
		strcpy(client->cur_path, path);
	}
	client_send_ctrl_msg(client, "250 Requested file action okay, completed." FTPVITA_EOL);
	return;
invalid:
	client_send_ctrl_msg(client, "550 Invalid directory." FTPVITA_EOL);
}

static void cmd_TYPE_func(ftpvita_client_info_t *client)
{
	char data_type;
	char format_control[8];
	int n_args = sscanf(client->recv_cmd_args, "%c %7s", &data_type, format_control);

	if (n_args > 0) {
		switch(data_type) {
		case 'A':
		case 'I':
			client_send_ctrl_msg(client, "200 Okay" FTPVITA_EOL);
			break;
		case 'E':
		case 'L':
		default:
			client_send_ctrl_msg(client, "504 Error: bad parameters?" FTPVITA_EOL);
			break;
		}
	} else {
		client_send_ctrl_msg(client, "504 Error: bad parameters?" FTPVITA_EOL);
	}
}

static void cmd_CDUP_func(ftpvita_client_info_t *client)
{
	dir_up(client->cur_path);
	client_send_ctrl_msg(client, "200 Command okay." FTPVITA_EOL);
}

static int ensure_file_buffer(ftpvita_client_info_t *client)
{
	if (!client->file_buffer) {
		client->buffer_size = atomic_load(&file_buf_size);
		client->file_buffer = malloc(client->buffer_size);
	}
	return client->file_buffer != NULL;
}

/* Resolve Unix-style device paths, bare Vita paths and names relative to CWD.
 * Refuse an overlong result instead of writing to a truncated name. */
static int gen_ftp_fullpath(ftpvita_client_info_t *client, char *path, size_t path_size)
{
	const char *arg = client->recv_cmd_args;
	const char *colon = strchr(arg, ':');
	int n;
	if (!*arg)
		return 0;
	if (*arg == '/')
		n = snprintf(path, path_size, "%s", arg);
	else if (colon && colon[1] == '/')
		n = snprintf(path, path_size, "/%s", arg);
	else
		n = snprintf(path, path_size, "%s%s%s", client->cur_path,
			path_is_at_root(client->cur_path) ? "" : "/", arg);
	if (n <= 0 || (size_t)n >= path_size)
		return 0;
	/* Keep equivalent slash spellings under the same write reservation. */
	char *out = path;
	for (const char *p = path; *p; p++) {
		if (*p == '/' && p[1] == '/')
			continue;
		if (*p == '/' && p[1] == '.' && p[2] == '/') {
			p++;
			continue;
		}
		*out++ = *p;
	}
	*out = 0;
	return 1;
}

static const char *transfer_path(ftpvita_client_info_t *client, char path[PATH_MAX])
{
	const char *name = gen_ftp_fullpath(client, path, PATH_MAX) ? get_vita_path(path) : NULL;
	if (!name)
		finish_transfer(client, "550 Invalid path." FTPVITA_EOL);
	return name;
}

static const char *send_file(ftpvita_client_info_t *client, SceUID fd, SceOff offset)
{
	SceIoStat stat;
	if (sceIoGetstatByFd(fd, &stat) < 0 || stat.st_size < 0)
		return file_error;
	if (offset > stat.st_size || (offset && sceIoLseek(fd, offset, SCE_SEEK_SET) != offset))
		return restart_error;
	if (!ensure_file_buffer(client))
		return file_error;
	if (client_open_data_connection(client) < 0)
		return setup_error;

	SceOff remaining = stat.st_size - offset;
	while (remaining > 0) {
		unsigned int want = remaining < client->buffer_size ? (unsigned int)remaining : client->buffer_size;
		int n = sceIoRead(fd, client->file_buffer, want);
		if (n <= 0 || (unsigned int)n > want)
			return file_error;
		if (send_all(data_fd(client), client->file_buffer, n) < 0)
			return data_error;
		remaining -= n;
	}
	return complete;
}

static void cmd_RETR_func(ftpvita_client_info_t *client)
{
	char path[PATH_MAX];
	SceOff offset = client->restore_point;
	client->restore_point = 0;
	const char *name = transfer_path(client, path);
	if (!name)
		return;
	SceUID fd = sceIoOpen(name, SCE_O_RDONLY, 0);
	const char *reply = "550 File not found." FTPVITA_EOL;
	if (fd >= 0) {
		reply = send_file(client, fd, offset);
		if (sceIoClose(fd) < 0)
			reply = file_error;
	} else if (write_pending(path))
		reply = busy_error; /* The old name can be absent between the two renames. */
	finish_transfer(client, reply);
}

static int write_all(SceUID fd, const unsigned char *p, unsigned int len)
{
	while (len) {
		if (stopping)
			return -1;
		int n = sceIoWrite(fd, p, len);
		if (n <= 0 || (unsigned int)n > len)
			return -1;
		p += n;
		len -= n;
	}
	return 0;
}

/* Resume and APPE never write to the old file in place. */
static int copy_prefix(ftpvita_client_info_t *client, const char *path, SceUID out, SceOff size)
{
	SceUID in = sceIoOpen(path, SCE_O_RDONLY, 0);
	if (in < 0)
		return -1;
	while (size > 0) {
		unsigned int want = size < client->buffer_size ? (unsigned int)size : client->buffer_size;
		int n = sceIoRead(in, client->file_buffer, want);
		if (n <= 0 || (unsigned int)n > want || write_all(out, client->file_buffer, n) < 0)
			break;
		size -= n;
	}
	return sceIoClose(in) < 0 || size != 0 ? -1 : 0;
}

static const char *receive_blocks(ftpvita_client_info_t *client, SceUID fd, SceOff *size)
{
	unsigned int used = 0;
	for (;;) {
		if (stopping)
			return data_error;
		unsigned int want = client->buffer_size - used;
		int n = sceNetRecv(data_fd(client), client->file_buffer + used, want, 0);
		if (n < 0 || (unsigned int)n > want || stopping)
			return data_error;
		used += n;
		if (!n || used == client->buffer_size) {
			if (*size > INT64_MAX - used || write_all(fd, client->file_buffer, used) < 0)
				return file_error;
			*size += used;
			used = 0;
		}
		if (!n)
			return complete;
	}
}

static void receive_file(ftpvita_client_info_t *client, int append)
{
	char path[PATH_MAX], stage[PATH_MAX], backup[PATH_MAX];
	SceOff prefix = client->restore_point;
	client->restore_point = 0;
	const char *name = transfer_path(client, path);
	if (!name)
		return;

	SceIoStat stat;
	int existing = sceIoGetstat(name, &stat);
	const char *reply = file_error;
	int staged = 0, backed_up = 0;
	if ((existing < 0 && existing != IO_NOT_FOUND) ||
		(existing >= 0 && (SCE_S_ISDIR(stat.st_mode) || stat.st_size < 0)))
		goto done;
	if (append)
		prefix = existing >= 0 ? stat.st_size : 0;
	else if (prefix && (existing < 0 || stat.st_size != prefix)) {
		reply = restart_error;
		goto done;
	}

	/* Sibling names guarantee same-volume renames. Exclusive creation protects
	 * a concurrent upload. Never delete an earlier recovery copy or partial. */
	if (strlen(name) + sizeof(".ftp-backup") > sizeof(backup))
		goto done;
	snprintf(stage, sizeof(stage), "%s.ftp-part", name);
	snprintf(backup, sizeof(backup), "%s.ftp-backup", name);
	if (sceIoGetstat(backup, &stat) != IO_NOT_FOUND || !ensure_file_buffer(client))
		goto done;
	if (client_open_data_connection(client) < 0) {
		reply = setup_error;
		goto done;
	}
	SceUID fd = sceIoOpen(stage, SCE_O_CREAT | SCE_O_EXCL | SCE_O_WRONLY, 0777);
	if (fd < 0)
		goto done;
	staged = 1;
	SceOff size = prefix;
	if (!prefix || copy_prefix(client, name, fd, prefix) == 0)
		reply = receive_blocks(client, fd, &size);
	if (sceIoClose(fd) < 0)
		reply = file_error;
	if (client_close_data_connection(client) < 0 && reply == complete)
		reply = data_error;
	if (reply != complete)
		goto done;

	reply = file_error;
	if (stopping || sceIoGetstat(stage, &stat) < 0 || stat.st_size != size)
		goto done;
	if (existing >= 0) {
		if (sceIoGetstat(backup, &stat) != IO_NOT_FOUND || sceIoRename(name, backup) < 0)
			goto done;
		backed_up = 1;
	} else if (sceIoGetstat(name, &stat) != IO_NOT_FOUND) {
		goto done;
	}
	if (sceIoRename(stage, name) < 0) {
		if (backed_up && sceIoRename(backup, name) < 0)
			INFO("Recover original file from %s\n", backup);
		goto done;
	}
	staged = 0;
	reply = complete;
done:
	if (staged && sceIoRemove(stage) < 0)
		INFO("Could not remove partial file %s\n", stage);
	/* A failed acknowledgement leaves the previous version recoverable. */
	if (finish_transfer(client, reply) == 0 && reply == complete && backed_up &&
			sceIoRemove(backup) < 0)
		INFO("Previous file remains at %s\n", backup);
}

static void cmd_STOR_func(ftpvita_client_info_t *client)
{
	receive_file(client, 0);
}

static void cmd_DELE_func(ftpvita_client_info_t *client)
{
	char path[PATH_MAX];
	const char *name = transfer_path(client, path);
	if (name)
		client_send_ctrl_msg(client, sceIoRemove(name) >= 0 ?
			"226 File deleted." FTPVITA_EOL : "550 Could not delete file." FTPVITA_EOL);
}

static void cmd_RMD_func(ftpvita_client_info_t *client)
{
	char path[PATH_MAX];
	const char *name = transfer_path(client, path);
	if (name)
		client_send_ctrl_msg(client, sceIoRmdir(name) >= 0 ?
			"226 Directory deleted." FTPVITA_EOL : "550 Could not delete directory." FTPVITA_EOL);
}

static void cmd_MKD_func(ftpvita_client_info_t *client)
{
	char path[PATH_MAX];
	const char *name = transfer_path(client, path);
	if (name)
		client_send_ctrl_msg(client, sceIoMkdir(name, 0777) >= 0 ?
			"226 Directory created." FTPVITA_EOL : "550 Could not create directory." FTPVITA_EOL);
}

static void cmd_RNFR_func(ftpvita_client_info_t *client)
{
	char path[PATH_MAX];
	client->rename_path[0] = '\0';
	const char *name = transfer_path(client, path);
	if (!name)
		return;
	if (!file_exists(name)) {
		client_send_ctrl_msg(client, "550 File does not exist." FTPVITA_EOL);
		return;
	}
	strcpy(client->rename_path, name);
	client_send_ctrl_msg(client, "350 Send destination name." FTPVITA_EOL);
}

static void cmd_RNTO_func(ftpvita_client_info_t *client)
{
	char path[PATH_MAX];
	const char *name = transfer_path(client, path);
	if (name)
		client_send_ctrl_msg(client, client->rename_path[0] && sceIoRename(client->rename_path, name) >= 0 ?
			"226 Rename completed." FTPVITA_EOL : "550 Error renaming file." FTPVITA_EOL);
	client->rename_path[0] = '\0';
}

static void cmd_SIZE_func(ftpvita_client_info_t *client)
{
	SceIoStat stat;
	char path[PATH_MAX], cmd[64];
	const char *name = transfer_path(client, path);
	if (!name)
		return;
	if (sceIoGetstat(name, &stat) < 0 || stat.st_size < 0) {
		client_send_ctrl_msg(client, write_pending(path) ? busy_error :
			"550 File does not exist." FTPVITA_EOL);
		return;
	}
	snprintf(cmd, sizeof(cmd), "213 %lld" FTPVITA_EOL, (long long)stat.st_size);
	client_send_ctrl_msg(client, cmd);
}

static void cmd_REST_func(ftpvita_client_info_t *client)
{
	char cmd[64];
	const char *p = client->recv_cmd_args;
	SceOff result = 0;
	client->restore_point = 0;
	if (!*p)
		goto invalid;
	while (*p) {
		int digit = *p++ - '0';
		if (digit < 0 || digit > 9 || result > (INT64_MAX - digit) / 10)
			goto invalid;
		result = result * 10 + digit;
	}
	client->restore_point = result;
	snprintf(cmd, sizeof(cmd), "350 Resuming at %lld" FTPVITA_EOL, (long long)result);
	client_send_ctrl_msg(client, cmd);
	return;
invalid:
	client_send_ctrl_msg(client, "501 Invalid restart offset." FTPVITA_EOL);
}

static void cmd_FEAT_func(ftpvita_client_info_t *client)
{
	/*So client would know that we support resume */
	client_send_ctrl_msg(client, "211-extensions" FTPVITA_EOL);
	client_send_ctrl_msg(client, " REST STREAM" FTPVITA_EOL);
	client_send_ctrl_msg(client, " UTF8" FTPVITA_EOL);
	client_send_ctrl_msg(client, "211 end" FTPVITA_EOL);
}

static void cmd_OPTS_func(ftpvita_client_info_t *client)
{
	client_send_ctrl_msg(client, "501 bad OPTS" FTPVITA_EOL);
}

static void cmd_APPE_func(ftpvita_client_info_t *client)
{
	receive_file(client, 1);
}

#define add_entry(name) {#name, cmd_##name##_func}
static const cmd_dispatch_entry cmd_dispatch_table[] = {
	add_entry(NOOP),
	add_entry(USER),
	add_entry(PASS),
	add_entry(QUIT),
	add_entry(SYST),
	add_entry(PASV),
	add_entry(PORT),
	add_entry(LIST),
	add_entry(PWD),
	add_entry(CWD),
	add_entry(TYPE),
	add_entry(CDUP),
	add_entry(RETR),
	add_entry(STOR),
	add_entry(DELE),
	add_entry(RMD),
	add_entry(MKD),
	add_entry(RNFR),
	add_entry(RNTO),
	add_entry(SIZE),
	add_entry(REST),
	add_entry(FEAT),
	add_entry(OPTS),
	add_entry(APPE),
	{NULL, NULL}
};

static cmd_dispatch_func get_dispatch_func(const char *cmd)
{
	int i;
	for(i = 0; cmd_dispatch_table[i].cmd && cmd_dispatch_table[i].func; i++) {
		if (strcmp(cmd, cmd_dispatch_table[i].cmd) == 0) {
			return cmd_dispatch_table[i].func;
		}
	}
	// Check for custom commands
	for(i = 0; i < MAX_CUSTOM_COMMANDS; i++) {
		if (custom_command_dispatchers[i].valid) {
			if (strcmp(cmd, custom_command_dispatchers[i].cmd) == 0) {
				return custom_command_dispatchers[i].func;
			}
		}
	}
	return NULL;
}

static void client_list_add(ftpvita_client_info_t *client)
{
	/* Add the client at the front of the client list */
	sceKernelLockMutex(client_list_mtx, 1, NULL);

	if (client_list == NULL) { /* List is empty */
		client_list = client;
		client->prev = NULL;
		client->next = NULL;
	} else {
		client->next = client_list;
		client_list->prev = client;
		client->prev = NULL;
		client_list = client;
	}
	client->restore_point = 0;
	number_clients++;

	sceKernelUnlockMutex(client_list_mtx, 1);
}

static void client_list_delete(ftpvita_client_info_t *client)
{
	/* Remove the client from the client list */
	sceKernelLockMutex(client_list_mtx, 1, NULL);

	if (client->prev) {
		client->prev->next = client->next;
	}
	if (client->next) {
		client->next->prev = client->prev;
	}
	if (client == client_list) {
		client_list = client->next;
	}

	number_clients--;

	sceKernelUnlockMutex(client_list_mtx, 1);
}

static int client_count(void)
{
	sceKernelLockMutex(client_list_mtx, 1, NULL);
	int n = number_clients;
	sceKernelUnlockMutex(client_list_mtx, 1);
	return n;
}

static int client_list_thread_end(void)
{
	int fds[3 * MAX_CLIENTS], count = 0;
	sceKernelLockMutex(client_list_mtx, 1, NULL);
	aborting = 1;
	for (ftpvita_client_info_t *it = client_list; it; it = it->next) {
		if (it->ctrl_sockfd >= 0)
			fds[count++] = it->ctrl_sockfd;
		if (it->data_sockfd >= 0)
			fds[count++] = it->data_sockfd;
		if (it->pasv_sockfd >= 0)
			fds[count++] = it->pasv_sockfd;
	}
	sceKernelUnlockMutex(client_list_mtx, 1);

	for (int i = 0; i < count; i++)
		sceNetSocketAbort(fds[i], 0);
	aborting = 0;

	/* Workers unregister only after all shared resources have been released.
	 * Never follow a worker-owned pointer or join a self-deleting thread here. */
	for (int elapsed = 0; elapsed < DRAIN_TIMEOUT_US; elapsed += 10000) {
		if (!client_count())
			return 0;
		sceKernelDelayThread(10000);
	}
	return client_count() ? -1 : 0;
}

/* Keep each upload's final, staging and rollback names private until its final
 * reply. Rename operations reserve both names. The records live on the worker
 * stacks and are only inspected under the list mutex. */
typedef struct write_claim {
	char target[PATH_MAX];
	char other[PATH_MAX];
	char backup[PATH_MAX];
	struct write_claim *next;
} write_claim;

static write_claim *pending;

/* A directory rename must not move a writer's open partial to another path.
 * The optional slash in a Vita device prefix does not identify a new file. */
static int paths_overlap(const char *a, const char *b)
{
	if (!*a || !*b)
		return 0;
	while (*a && *b) {
		if (tolower((unsigned char)*a) != tolower((unsigned char)*b))
			return 0;
		int device = *a == ':';
		a++;
		b++;
		if (device) {
			if (!*a || !*b)
				return 1;
			a += *a == '/';
			b += *b == '/';
			if (!*a || !*b)
				return 1;
		}
	}
	return (!*a && (!*b || *b == '/' || a[-1] == '/')) ||
		(!*b && (*a == '/' || b[-1] == '/'));
}

static int paths_busy(const write_claim *claim, const char *path)
{
	return paths_overlap(claim->target, path) || paths_overlap(claim->other, path) ||
		paths_overlap(claim->backup, path);
}

static int write_pending(const char *path)
{
	sceKernelLockMutex(client_list_mtx, 1, NULL);
	write_claim *it = pending;
	while (it && !paths_busy(it, path))
		it = it->next;
	int busy = it != NULL;
	sceKernelUnlockMutex(client_list_mtx, 1);
	return busy;
}

static int claim_write(write_claim *claim)
{
	sceKernelLockMutex(client_list_mtx, 1, NULL);
	for (write_claim *it = pending; it; it = it->next) {
		if (paths_busy(it, claim->target) || paths_busy(it, claim->other) ||
			paths_busy(it, claim->backup)) {
			sceKernelUnlockMutex(client_list_mtx, 1);
			return 0;
		}
	}
	claim->next = pending;
	pending = claim;
	sceKernelUnlockMutex(client_list_mtx, 1);
	return 1;
}

static void release_write(write_claim *claim)
{
	sceKernelLockMutex(client_list_mtx, 1, NULL);
	write_claim **p = &pending;
	while (*p != claim)
		p = &(*p)->next;
	*p = claim->next;
	sceKernelUnlockMutex(client_list_mtx, 1);
}

static void dispatch_write(ftpvita_client_info_t *client, cmd_dispatch_func func)
{
	write_claim claim = {0};
	if (!gen_ftp_fullpath(client, claim.target, sizeof(claim.target)) || !get_vita_path(claim.target)) {
		client->restore_point = 0;
		finish_transfer(client, "550 Invalid path." FTPVITA_EOL);
		return;
	}
	if (func == cmd_STOR_func || func == cmd_APPE_func) {
		if (strlen(claim.target) + sizeof(".ftp-backup") > sizeof(claim.backup)) {
			client->restore_point = 0;
			finish_transfer(client, "550 File name too long." FTPVITA_EOL);
			return;
		}
		snprintf(claim.other, sizeof(claim.other), "%s.ftp-part", claim.target);
		snprintf(claim.backup, sizeof(claim.backup), "%s.ftp-backup", claim.target);
	} else if (func == cmd_RNTO_func && client->rename_path[0]) {
		snprintf(claim.other, sizeof(claim.other), "/%s", client->rename_path);
	}
	if (!begin_mutation()) {
		client->restore_point = 0;
		finish_transfer(client, "450 Package install in progress." FTPVITA_EOL);
		return;
	}
	if (claim_write(&claim)) {
		func(client);
		release_write(&claim);
	} else {
		client->restore_point = 0;
		finish_transfer(client, busy_error);
	}
	atomic_fetch_sub(&mutations, 1);
}

static void dispatch_command(ftpvita_client_info_t *client)
{
	char cmd[16];
	const char *line = client->recv_buffer;
	size_t len = strcspn(line, " ");
	if (!len || len >= sizeof(cmd)) {
		client_send_ctrl_msg(client, "500 Invalid command." FTPVITA_EOL);
		return;
	}
	memcpy(cmd, line, len);
	cmd[len] = 0;
	client->recv_cmd_args = line + len + (line[len] == ' ');
	cmd_dispatch_func func = get_dispatch_func(cmd);
	if (!func) {
		client_send_ctrl_msg(client, "502 Command not implemented." FTPVITA_EOL);
		return;
	}

	int writes = func == cmd_STOR_func || func == cmd_APPE_func || func == cmd_RNTO_func ||
		func == cmd_DELE_func || func == cmd_MKD_func || func == cmd_RMD_func;
	if (writes)
		dispatch_write(client, func);
	else
		func(client);
	if (func == cmd_QUIT_func)
		client->control_failed = 1;
}

static int client_thread(SceSize args, void *argp)
{
	ftpvita_client_info_t *client = *(ftpvita_client_info_t **)argp;
	char incoming[512];
	size_t used = 0;
	client_send_ctrl_msg(client, "220 FTPVita Server ready." FTPVITA_EOL);
	/* TCP can split a command or return several commands in one receive. */
	while (!stopping && !client->control_failed) {
		int n = sceNetRecv(client->ctrl_sockfd, incoming, sizeof(incoming), 0);
		if (n <= 0)
			break;
		for (int i = 0; i < n && !stopping && !client->control_failed; i++) {
			if (incoming[i] == '\n') {
				if (used && client->recv_buffer[used - 1] == '\r')
					used--;
				client->recv_buffer[used] = 0;
				client->n_recv = used;
				dispatch_command(client);
				used = 0;
			} else if (!incoming[i] || used >= sizeof(client->recv_buffer) - 1) {
				client_send_ctrl_msg(client, "500 Invalid command line." FTPVITA_EOL);
				client->control_failed = 1;
			} else {
				client->recv_buffer[used++] = incoming[i];
			}
		}
	}

	client_close_data_connection(client);
	retire_socket(&client->ctrl_sockfd);
	free(client->file_buffer);
	client_list_delete(client);
	free(client);
	sceKernelExitDeleteThread(0);
	return 0;
}

static void start_client(int fd, const SceNetSockaddrIn *addr, unsigned int id)
{
	ftpvita_client_info_t *client = NULL;
	if (!socket_timeout(fd, CONTROL_IDLE_SECONDS, DATA_PROGRESS_SECONDS) || stopping)
		goto fail;
	if (client_count() >= MAX_CLIENTS) {
		const char msg[] = "421 Too many connections." FTPVITA_EOL;
		/* Don't block the listener waiting for an excess client. */
		send_all_flags(fd, msg, sizeof(msg) - 1, SCE_NET_MSG_DONTWAIT);
		goto fail;
	}
	client = calloc(1, sizeof(*client));
	if (!client)
		goto fail;
	client->num = id;
	client->ctrl_sockfd = fd;
	client->data_sockfd = client->pasv_sockfd = -1;
	client->addr = *addr;
	strcpy(client->cur_path, FTP_DEFAULT_PATH);

	client->thid = sceKernelCreateThread("FTPVita_client", client_thread,
		0x10000100, 0x10000, 0, 0, NULL);
	if (client->thid < 0)
		goto fail;
	client_list_add(client);
	if (sceKernelStartThread(client->thid, sizeof(client), &client) >= 0)
		return;
	client_list_delete(client);
	sceKernelDeleteThread(client->thid);
fail:
	free(client);
	sceNetSocketClose(fd);
}

static int server_thread(SceSize args, void *argp)
{
	unsigned int id = 0;
	while (!stopping) {
		SceNetSockaddrIn addr;
		unsigned int len = sizeof(addr);
		int fd = sceNetAccept(server_sockfd, (SceNetSockaddr *)&addr, &len);
		if (fd >= 0)
			start_client(fd, &addr, id++);
		else if (!stopping)
			sceKernelDelayThread(10000);
	}
	return 0;
}

static int start_listener(void)
{
	SceNetSockaddrIn addr = {0};
	addr.sin_len = sizeof(addr);
	addr.sin_family = SCE_NET_AF_INET;
	addr.sin_port = sceNetHtons(FTP_PORT);
	server_sockfd = sceNetSocket("FTPVita_server_sock", SCE_NET_AF_INET, SCE_NET_SOCK_STREAM, 0);
	if (server_sockfd < 0)
		return server_sockfd;
	int reuse = 1;
	sceNetSetsockopt(server_sockfd, SCE_NET_SOL_SOCKET, SCE_NET_SO_REUSEADDR, &reuse, sizeof(reuse));
	/* A short accept timeout also covers a stop racing the next accept call. */
	if (!socket_timeout(server_sockfd, 2, DATA_SETUP_SECONDS))
		return -1;
	int rc = sceNetBind(server_sockfd, (SceNetSockaddr *)&addr, sizeof(addr));
	if (rc < 0)
		return rc;
	return sceNetListen(server_sockfd, MAX_CLIENTS);
}

int ftpvita_init(char *vita_ip, unsigned short int *vita_port)
{
	int ret;
	SceNetInitParam initparam;
	SceNetCtlInfo info;

	if (ftp_initialized && stopping)
		ftpvita_fini(); /* Retry cleanup after a slow worker drained. */
	if (ftp_initialized)
		return -1;
	stopping = 0;

	/* Init Net */
	ret = sceNetShowNetstat();
	if (ret == 0) {
		DEBUG("Net is already initialized.\n");
		net_init = -1;
	} else if (ret == (int)SCE_NET_ERROR_ENOTINIT) {
		net_memory = malloc(NET_INIT_SIZE);
		if (!net_memory)
			return -1;

		initparam.memory = net_memory;
		initparam.size = NET_INIT_SIZE;
		initparam.flags = 0;

		ret = net_init = sceNetInit(&initparam);
		DEBUG("sceNetInit(): 0x%08X\n", net_init);
		if (net_init < 0)
			goto error_netinit;
	} else {
		INFO("Net error: 0x%08X\n", net_init);
		goto error_netstat;
	}

	/* Init NetCtl */
	ret = netctl_init = sceNetCtlInit();
	DEBUG("sceNetCtlInit(): 0x%08X\n", netctl_init);
	if (netctl_init < 0 && netctl_init != NET_CTL_ERROR_NOT_TERMINATED)
		goto error_netctlinit;

	/* Get IP address */
	ret = sceNetCtlInetGetInfo(SCE_NETCTL_INFO_GET_IP_ADDRESS, &info);
	DEBUG("sceNetCtlInetGetInfo(): 0x%08X\n", ret);
	if (ret < 0)
		goto error_netctlgetinfo;

	/* Return data */
	strcpy(vita_ip, info.ip_address);
	*vita_port = FTP_PORT;

	/* Save the IP of PSVita to a global variable */
	sceNetInetPton(SCE_NET_AF_INET, info.ip_address, &vita_addr);

	client_list_mtx = sceKernelCreateMutex("FTPVita_client_list", 0, 0, NULL);
	if ((ret = client_list_mtx) < 0)
		goto error_netctlgetinfo;
	ret = start_listener();
	if (ret < 0)
		goto error_listener;
	memset(device_list, 0, sizeof(device_list));
	memset(custom_command_dispatchers, 0, sizeof(custom_command_dispatchers));

	server_thid = sceKernelCreateThread("FTPVita_server_thread",
		server_thread, 0x10000100, 0x10000, 0, 0, NULL);
	if ((ret = server_thid) < 0)
		goto error_listener;
	ret = sceKernelStartThread(server_thid, 0, NULL);
	if (ret < 0) {
		sceKernelDeleteThread(server_thid);
		server_thid = -1;
		goto error_listener;
	}
	ftp_initialized = 1;
	return 0;

error_listener:
	if (server_sockfd >= 0)
		sceNetSocketClose(server_sockfd);
	server_sockfd = -1;
	sceKernelDeleteMutex(client_list_mtx);
error_netctlgetinfo:
	if (netctl_init == 0) {
		sceNetCtlTerm();
		netctl_init = -1;
	}
error_netctlinit:
	if (net_init == 0) {
		sceNetTerm();
		net_init = -1;
	}
error_netinit:
	if (net_memory) {
		free(net_memory);
		net_memory = NULL;
	}
error_netstat:
	return ret;
}

void ftpvita_fini(void)
{
	if (!ftp_initialized)
		return;
	stopping = 1;
	if (server_thid >= 0) {
		unsigned int timeout = DRAIN_TIMEOUT_US;
		sceNetSocketAbort(server_sockfd, 0);
		if (sceKernelWaitThreadEnd(server_thid, NULL, &timeout) < 0) {
			INFO("FTP listener still draining\n");
			return;
		}
		sceKernelDeleteThread(server_thid);
		server_thid = -1;
		sceNetSocketClose(server_sockfd);
		server_sockfd = -1;
	}
	if (client_list_thread_end() < 0) {
		/* A worker may still be finishing an install or filesystem call.
		 * Keep the mutex and network alive until the next fini/init retry. */
		INFO("FTP workers still draining\n");
		return;
	}
	sceKernelDeleteMutex(client_list_mtx);
	if (netctl_init == 0)
		sceNetCtlTerm();
	if (net_init == 0)
		sceNetTerm();
	free(net_memory);
	netctl_init = net_init = -1;
	net_memory = NULL;
	ftp_initialized = 0;
}

int ftpvita_is_initialized(void)
{
	return ftp_initialized && !stopping;
}

int ftpvita_add_device(const char *devname)
{
	int i;
	if (!devname || strlen(devname) >= sizeof(device_list[0].name))
		return 0;
	for (i = 0; i < MAX_DEVICES; i++) {
		if (!device_list[i].valid) {
			strcpy(device_list[i].name, devname);
			device_list[i].valid = 1;
			return 1;
		}
	}
	return 0;
}

int ftpvita_del_device(const char *devname)
{
	int i;
	for (i = 0; i < MAX_DEVICES; i++) {
		if (strcmp(devname, device_list[i].name) == 0) {
			device_list[i].valid = 0;
			return 1;
		}
	}
	return 0;
}

void ftpvita_set_info_log_cb(ftpvita_log_cb_t cb)
{
	info_log_cb = cb;
}

void ftpvita_set_debug_log_cb(ftpvita_log_cb_t cb)
{
	debug_log_cb = cb;
}

void ftpvita_set_file_buf_size(unsigned int size)
{
	file_buf_size = size && size <= MAX_FILE_BUF_SIZE ? size : DEFAULT_FILE_BUF_SIZE;
}

int ftpvita_ext_add_custom_command(const char *cmd, cmd_dispatch_func func)
{
	int i;
	for (i = 0; i < MAX_CUSTOM_COMMANDS; i++) {
		if (!custom_command_dispatchers[i].valid) {
			custom_command_dispatchers[i].cmd = cmd;
			custom_command_dispatchers[i].func = func;
			custom_command_dispatchers[i].valid = 1;
			return 1;
		}
	}
	return 0;
}

int ftpvita_ext_del_custom_command(const char *cmd)
{
	int i;
	for (i = 0; i < MAX_CUSTOM_COMMANDS; i++) {
		if (custom_command_dispatchers[i].valid && strcmp(cmd, custom_command_dispatchers[i].cmd) == 0) {
			custom_command_dispatchers[i].valid = 0;
			return 1;
		}
	}
	return 0;
}

void ftpvita_ext_client_send_ctrl_msg(ftpvita_client_info_t *client, const char *msg)
{
	client_send_ctrl_msg(client, msg);
}

void ftpvita_ext_client_send_data_msg(ftpvita_client_info_t *client, const char *str)
{
	if (send_all(data_fd(client), str, strlen(str)) < 0)
		client->control_failed = 1;
}
