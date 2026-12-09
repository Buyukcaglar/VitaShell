/* Test-only socket scripts and POSIX-backed files. No network or device access. */
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdint.h>
#include <stddef.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#undef st_mtime
#undef PATH_MAX
#define PATH_MAX 1024
typedef int SceUID;
typedef unsigned int SceSize;
typedef int64_t SceOff;
typedef struct { unsigned short year, month, day, hour, minute; } SceDateTime;
typedef struct { SceOff st_size; int st_mode; SceDateTime st_mtime; } SceIoStat;
typedef struct { SceIoStat d_stat; char d_name[256]; } SceIoDirent;
typedef struct { unsigned int s_addr; } SceNetInAddr;
typedef struct { int sin_len, sin_family; unsigned short sin_port; SceNetInAddr sin_addr; } SceNetSockaddrIn;
typedef SceNetSockaddrIn SceNetSockaddr;
typedef struct { void *memory; int size, flags; } SceNetInitParam;
typedef struct { char ip_address[16]; } SceNetCtlInfo;
enum { SCE_O_RDONLY = O_RDONLY, SCE_O_CREAT = O_CREAT, SCE_O_WRONLY = O_WRONLY, SCE_O_EXCL = O_EXCL,
	SCE_SEEK_SET = SEEK_SET, SCE_NET_SOL_SOCKET, SCE_NET_SO_RCVTIMEO, SCE_NET_SO_SNDTIMEO,
	SCE_NET_AF_INET, SCE_NET_SOCK_STREAM, SCE_NET_MSG_DONTWAIT, SCE_NET_SO_REUSEADDR,
	SCE_NET_ERROR_ENOTINIT, SCE_NETCTL_INFO_GET_IP_ADDRESS, CTRL = 100, DATA, PASSIVE, LISTENER };
#define SCE_S_ISDIR S_ISDIR

struct script {
	int send_limit, write_limit, recv_limit, fail_write, fail_send, fail_close, fail_read;
	int fail_connect, fail_seek, fail_rename, fail_rollback, fail_ack, fail_recv;
	int fail_dir_at, fail_dir_close, fail_data_close, fail_alloc, fail_accept, fail_timeout;
	int writes, sends, reads, dir_index, opens, closes, socket_closes, aborts;
	size_t source_len, received, sent, msg_len;
	const char *commands;
	int block_control, block_accept, block_data, block_send, fail_join;
	int pause_upload, pause_swap, pause_read, large_dir, generated_stream;
	char replies[16384];
};
static struct script main_script;
static _Thread_local struct script *current = &main_script;
#define io (*current)
#define messages io.replies
static unsigned char source[8 * 1024 * 1024], output[sizeof(source) + 4096];
static pthread_mutex_t list_mutex = PTHREAD_MUTEX_INITIALIZER;
static _Thread_local int lock_held;
static atomic_int waiting, interrupted, resume_worker;

/* Vary each 64 KiB block, including above 4 GiB. Never allocate the full stream. */
static unsigned char stream_byte(uint64_t at)
{
	uint64_t block = at >> 16;
	return (unsigned char)(at * 29 + block * 13 + (block >> 8) * 7 + (block >> 16) * 3);
}

/* Stop the worker at a reproducible point while another client runs. */
static void pause_worker(int *enabled)
{
	if (!*enabled)
		return;
	assert(!lock_held);
	*enabled = 0;
	waiting = 1;
	for (int i = 0; i < 10000 && !resume_worker; i++)
		usleep(1000);
	assert(resume_worker);
}

static int block_until_abort(void)
{
	assert(!lock_held);
	waiting = 1;
	while (!interrupted)
		usleep(100);
	return -1;
}

static int sceKernelLockMutex(int id, int count, void *timeout)
{
	assert(!lock_held && pthread_mutex_lock(&list_mutex) == 0);
	lock_held = 1;
	return 0;
}

static int sceKernelUnlockMutex(int id, int count)
{
	lock_held = 0;
	return pthread_mutex_unlock(&list_mutex);
}

static int sceNetSocketAbort(int fd, int flags)
{
	assert(!lock_held);
	io.aborts++;
	if (fd != LISTENER)
		interrupted = 1;
	return 0;
}

static int sceNetSocketClose(int fd)
{
	assert(fd >= 0 && !lock_held);
	io.socket_closes++;
	return fd == DATA && io.fail_data_close ? -1 : 0;
}

static int sceNetSend(int fd, const void *buf, unsigned int len, int flags)
{
	assert(!lock_held);
	if (fd == CTRL) {
		if (io.fail_ack && len >= 3 && !memcmp(buf, "226", 3))
			return -1;
		if (len > 7)
			len = 7;
		assert(io.msg_len + len < sizeof(messages));
		memcpy(messages + io.msg_len, buf, len);
		io.msg_len += len;
		messages[io.msg_len] = 0;
	} else {
		assert(fd == DATA || fd == PASSIVE);
		if (io.block_send)
			return block_until_abort();
		io.sends++;
		if (io.fail_send == io.sends)
			return 0;
		if (io.send_limit && len > (unsigned int)io.send_limit)
			len = io.send_limit;
		if (io.generated_stream) {
			assert(io.sent + len <= io.source_len);
			for (unsigned int i = 0; i < len; i++)
				assert(((const unsigned char *)buf)[i] == stream_byte(io.sent + i));
		} else {
			assert(io.sent + len <= sizeof(output));
			memcpy(output + io.sent, buf, len);
		}
		io.sent += len;
	}
	return len;
}

static int sceNetRecv(int fd, void *buf, unsigned int len, int flags)
{
	assert(!lock_held);
	if (fd == CTRL) {
		if (io.block_control)
			return block_until_abort();
		size_t n = strlen(io.commands);
		if (n > 10)
			n = 10;
		memcpy(buf, io.commands, n);
		io.commands += n;
		return n;
	}
	if (io.received >= 131072) {
		if (io.block_data)
			return block_until_abort();
		pause_worker(&io.pause_upload);
	}
	if (io.received == io.source_len)
		return io.fail_recv ? -1 : 0;
	if (len > io.source_len - io.received)
		len = io.source_len - io.received;
	if (io.recv_limit && len > (unsigned int)io.recv_limit)
		len = io.recv_limit;
	if (io.generated_stream) {
		for (unsigned int i = 0; i < len; i++)
			((unsigned char *)buf)[i] = stream_byte(io.received + i);
	} else {
		assert(io.received + len <= sizeof(source));
		memcpy(buf, source + io.received, len);
	}
	io.received += len;
	return len;
}

static int sceIoGetstat(const char *name, SceIoStat *out)
{
	struct stat st;
	if (stat(name, &st) < 0)
		return errno == ENOENT ? (int)0x80010002 : -1;
	*out = (SceIoStat){ .st_size = st.st_size, .st_mode = st.st_mode };
	return 0;
}

static int sceIoGetstatByFd(int fd, SceIoStat *out)
{
	struct stat st;
	if (fstat(fd, &st) < 0)
		return -1;
	*out = (SceIoStat){ .st_size = st.st_size, .st_mode = st.st_mode };
	return 0;
}

static int sceIoOpen(const char *name, int mode, int perm)
{
	int fd = open(name, mode, perm);
	io.opens += fd >= 0;
	return fd;
}

static int sceIoClose(int fd)
{
	assert(close(fd) == 0);
	io.closes++;
	return io.fail_close ? -1 : 0;
}

static int sceIoWrite(int fd, const void *buf, unsigned int len)
{
	io.writes++;
	if (io.fail_write == io.writes)
		return -1;
	if (io.fail_write == -io.writes)
		return 0;
	if (io.write_limit && len > (unsigned int)io.write_limit)
		len = io.write_limit;
	return write(fd, buf, len);
}

static int sceIoRead(int fd, void *buf, unsigned int len)
{
	pause_worker(&io.pause_read);
	if (++io.reads == io.fail_read)
		return -1;
	return read(fd, buf, len);
}

static int sceIoRename(const char *from, const char *to)
{
	if ((io.fail_rename && strstr(from, ".ftp-part")) ||
			(io.fail_rollback && strstr(from, ".ftp-backup")))
		return -1;
	int r = rename(from, to);
	if (!r && strstr(to, ".ftp-backup"))
		pause_worker(&io.pause_swap);
	return r;
}

static int sceIoDread(int fd, SceIoDirent *entry)
{
	if (io.fail_dir_at && io.dir_index == io.fail_dir_at)
		return -1;
	if (io.dir_index == (io.large_dir ? 4096 : 100))
		return 0;
	if (io.large_dir)
		snprintf(entry->d_name, sizeof(entry->d_name), "dosya %04d • ölçüm 日本語.bin", io.dir_index++);
	else
		snprintf(entry->d_name, sizeof(entry->d_name), "entry-%03d", io.dir_index++);
	entry->d_stat.st_size = 4294967297LL;
	return 1;
}

static void *test_malloc(size_t len) { return io.fail_alloc ? NULL : malloc(len); }
#define malloc test_malloc
#define sceIoRemove unlink
#define sceIoRmdir rmdir
#define sceIoMkdir mkdir
#define sceIoDopen(path) 7
static int sceIoDclose(int dir) { return io.fail_dir_close ? -1 : 0; }
#define sceIoLseek(fd, offset, whence) (io.fail_seek ? -1 : lseek(fd, offset, whence))
#define sceRtcGetCurrentClockLocalTime(t) (*(t) = (SceDateTime){0})
#define sceNetConnect(...) (io.fail_connect ? -1 : 0)
static int sceNetAccept(int fd, SceNetSockaddr *addr, unsigned int *len)
{
	if (io.block_accept)
		return block_until_abort();
	memset(addr, 0, *len);
	return io.fail_accept ? -1 : PASSIVE;
}
static int sceNetSetsockopt(int fd, int level, int key, const void *v, unsigned int n)
{
	return io.fail_timeout ? -1 : 0;
}
#define sceNetSocket(name, ...) (!strcmp(name, "FTPVita_server_sock") ? LISTENER : DATA)
#define sceNetBind(...) 0
#define sceNetListen(...) 0
#define sceNetHtons(x) (x)
#define sceNetNtohs(x) (x)
#define sceNetGetsockname(fd, sa, len) (memset(sa, 0, *(len)), 0)
#define sceNetShowNetstat() 0
#define sceNetInit(param) ((void)(param), 0)
#define sceNetCtlInit() 0
#define sceNetCtlInetGetInfo(k, info) (strcpy((info)->ip_address, "127.0.0.1"), 0)
#define sceNetInetPton(...) ((void)0)
#define sceNetCtlTerm() ((void)0)
#define sceNetTerm() ((void)0)
#define sceKernelCreateThread(name, fn, ...) ((void)(fn), 11)
#define sceKernelStartThread(...) 0
#define sceKernelExitDeleteThread(...) ((void)0)
#define sceKernelDeleteThread(...) ((void)0)
#define sceKernelWaitThreadEnd(id, status, timeout) (assert(!lock_held && *(timeout) > 0), io.fail_join ? -1 : 0)
#define sceKernelCreateMutex(...) 9
#define sceKernelDeleteMutex(...) ((void)0)
#define sceKernelDelayThread(t) (assert(!lock_held), usleep(t))
