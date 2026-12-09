#include "vita_mock.h"
#include "../ftpvita.c"

static ftpvita_client_info_t client;
static const char *target = "file", *part = "file.ftp-part", *backup = "file.ftp-backup";

static void seed(const char *name, const char *bytes)
{
	FILE *f = fopen(name, "wb");
	assert(f && fwrite(bytes, 1, strlen(bytes), f) == strlen(bytes));
	assert(!fclose(f));
}

static void check_file(const char *name, const void *bytes, size_t n)
{
	struct stat st;
	assert(!stat(name, &st) && st.st_size == (off_t)n);
	FILE *f = fopen(name, "rb");
	assert(f && fread(output, 1, n, f) == n && !memcmp(output, bytes, n));
	assert(!fclose(f));
}

static void reset(void)
{
	assert(io.opens == io.closes && !mutations && !client_list && !number_clients);
	free(client.file_buffer);
	memset(&client, 0, sizeof(client));
	memset(&io, 0, sizeof(io));
	messages[0] = 0;
	stopping = 0;
	unlink(target);
	unlink(part);
	unlink(backup);
	seed(target, "old");
	strcpy(client.cur_path, "/");
	client.ctrl_sockfd = CTRL;
	client.data_sockfd = DATA;
	client.pasv_sockfd = -1;
	client.data_con_type = FTP_DATA_CONNECTION_ACTIVE;
	io.source_len = 270009;
	io.recv_limit = 8192;
}

static void command(const char *cmd)
{
	strcpy(client.recv_buffer, cmd);
	dispatch_command(&client);
	assert(io.opens == io.closes);
}

static void failed(const char *code)
{
	assert(strstr(messages, code) && !strstr(messages, "226 "));
	assert(client.data_sockfd == -1 && client.pasv_sockfd == -1);
}

static void replacements(void)
{
	for (int i = 0; i < 14; i++) {
		reset();
		switch (i) {
		case 0: io.fail_connect = 1; break;
		case 1: io.fail_recv = 1; break;
		case 2: io.fail_write = 1; break;
		case 3: io.fail_write = -2; break;
		case 4: io.fail_write = 3; break;
		case 5: io.fail_close = 1; break;
		case 6: io.fail_rename = 1; break;
		case 7: io.fail_data_close = 1; break;
		case 8: io.fail_alloc = 1; break;
		case 9: io.fail_accept = 1; client.data_con_type = FTP_DATA_CONNECTION_PASSIVE; break;
		case 10: io.fail_timeout = 1; break;
		case 11: seed(part, "existing"); break;
		case 12: seed(backup, "existing"); break;
		case 13: io.fail_recv = 1; command("REST 3"); break;
		}
		command("STOR file");
		failed(i == 0 || i == 9 || i == 10 ? "425 " :
			i == 1 || i == 7 || i == 13 ? "426 " : "451 ");
		check_file(target, "old", 3);
		if (i == 11)
			check_file(part, "existing", 8);
		else
			assert(access(part, F_OK));
		if (i == 12)
			check_file(backup, "existing", 8);
		else
			assert(access(backup, F_OK));
	}
	reset();
	io.fail_rename = io.fail_rollback = 1;
	command("STOR file");
	failed("451 ");
	check_file(backup, "old", 3);
	reset();
	io.fail_ack = 1;
	command("STOR file");
	assert(client.control_failed);
	check_file(backup, "old", 3);
	check_file(target, source, io.source_len);
	reset();
	io.source_len = 0;
	command("STOR file");
	assert(strstr(messages, "226 ") && !io.writes);
	check_file(target, source, 0);
	reset();
	io.write_limit = 1051;
	command("STOR file");
	assert(strstr(messages, "226 ") && io.writes > 3);
	check_file(target, source, io.source_len);
	puts("PASS staged replacement, rollback, lost replies, empty files and short writes");
}

static void throughput(void)
{
	for (unsigned int size = 64 * 1024; size <= MAX_FILE_BUF_SIZE; size *= 2) {
		reset();
		ftpvita_set_file_buf_size(size);
		io.source_len = sizeof(source);
		command("STOR file");
		assert(strstr(messages, "226 ") && io.writes == (int)(sizeof(source) / size));
		check_file(target, source, sizeof(source));
		unsigned char *buffer = client.file_buffer;
		client.data_sockfd = DATA;
		client.data_con_type = FTP_DATA_CONNECTION_ACTIVE;
		io.send_limit = 1357;
		command("RETR file");
		assert(io.sent == sizeof(source) && !memcmp(source, output, sizeof(source)));
		assert(buffer == client.file_buffer);
		printf("PASS 8 MiB with 8 KiB receives, %u KiB buffer, %d writes, short-send readback\n",
			size / 1024, io.writes);
	}
	ftpvita_set_file_buf_size(DEFAULT_FILE_BUF_SIZE);
}

static void large_stream(void)
{
	reset();
	assert(sizeof(size_t) >= 8);
	io.generated_stream = 1;
	io.source_len = (size_t)((1ULL << 32) + 65537);
	io.recv_limit = 65533;
	command("STOR file");
	assert(strstr(messages, "226 ") && io.received == io.source_len);
	struct stat st;
	assert(!stat(target, &st) && st.st_size == (off_t)io.source_len);
	messages[0] = 0;
	io.msg_len = 0;
	client.data_sockfd = DATA;
	client.data_con_type = FTP_DATA_CONNECTION_ACTIVE;
	io.send_limit = 65521;
	command("RETR file");
	assert(strstr(messages, "226 ") && io.sent == io.source_len);
	printf("PASS sequential STOR and RETR, %zu bytes checked, %d writes, %d sends\n",
		io.sent, io.writes, io.sends);
}

static void rest(void)
{
	const char *bad[] = { "REST -1", "REST 10a", "REST +1", "REST 9223372036854775808", "REST" };
	for (unsigned int i = 0; i < sizeof(bad) / sizeof(*bad); i++) {
		reset();
		client.restore_point = 4;
		command(bad[i]);
		assert(!client.restore_point && strstr(messages, "501 "));
	}
	for (SceOff boundary = 1LL << 31; boundary <= (1LL << 32); boundary *= 2) {
		for (int delta = -1; delta <= 1; delta++) {
			reset();
			SceOff offset = boundary + delta;
			int fd = open(target, O_RDWR);
			assert(fd >= 0 && pwrite(fd, "tail", 4, offset) == 4 && !close(fd));
			char cmd[64];
			snprintf(cmd, sizeof(cmd), "REST %lld", (long long)offset);
			command(cmd);
			assert(client.restore_point == offset);
			command("RETR file");
			assert(!client.restore_point && strstr(messages, "226 "));
			assert(io.sent == 4 && !memcmp(output, "tail", 4));
		}
	}
	reset();
	command("REST 2");
	command("STOR file");
	failed("554 ");
	check_file(target, "old", 3);
	reset();
	command("REST 4");
	command("RETR file");
	failed("554 ");
	reset();
	io.fail_seek = 1;
	command("REST 2");
	command("RETR file");
	failed("554 ");
	for (int i = 0; i < 2; i++) {
		reset();
		io.source_len = 1;
		command(i ? "REST 1" : "REST 3");
		command(i ? "APPE file" : "STOR file");
		check_file(target, "oldx", 4);
		assert(strstr(messages, "226 ") && !client.restore_point);
	}
	reset();
	io.fail_read = 1;
	command("RETR file");
	failed("451 ");
	reset();
	io.fail_send = 1;
	command("RETR file");
	failed("426 ");
	puts("PASS checked REST, explicit APPE, 2/4 GiB boundaries and RETR errors");
}

static void listings(void)
{
	for (int i = 0; i < 4; i++) {
		reset();
		if (i == 0)
			io.fail_dir_at = 20;
		if (i == 1)
			io.fail_dir_close = 1;
		if (i == 2) {
			io.send_limit = 37;
			io.fail_send = 3;
		}
		command("LIST /folder");
		if (i != 3)
			failed(i == 2 ? "426 " : "451 ");
		else {
			output[io.sent] = 0;
			assert(io.sends == 1 && strstr(messages, "226 "));
			assert(strstr((char *)output, "4294967297 "));
			for (int j = 0; j < 100; j++) {
				char name[32];
				snprintf(name, sizeof(name), " entry-%03d\r\n", j);
				assert(strstr((char *)output, name));
			}
		}
	}
	/* Exercise an error after several complete batches, then retry from entry zero. */
	for (int retry = 0; retry < 2; retry++) {
		reset();
		io.large_dir = 1;
		io.fail_dir_at = retry ? 0 : 2025;
		io.send_limit = 137;
		command("LIST /folder");
		assert(io.sent > 8192);
		if (!retry) {
			failed("451 ");
			continue;
		}
		assert(strstr(messages, "226 ") && io.sent < sizeof(output));
		output[io.sent] = 0;
		char *start = (char *)output;
		for (int j = 0; j < 4096; j++) {
			char name[96];
			snprintf(name, sizeof(name), " dosya %04d • ölçüm 日本語.bin", j);
			char *end = strstr(start, "\r\n");
			assert(end && end - start >= (ptrdiff_t)strlen(name));
			assert(!memcmp(end - strlen(name), name, strlen(name)));
			start = end + 2;
		}
		assert(start == (char *)output + io.sent);
	}
	puts("PASS directory read/close failures, short sends, 64-bit sizes and 4096 UTF-8 entries");
}

static void *run_worker(void *p)
{
	client_thread(sizeof(p), &p);
	return NULL;
}

static ftpvita_client_info_t *new_worker(void)
{
	ftpvita_client_info_t *p = calloc(1, sizeof(*p));
	assert(p);
	*p = client;
	client_list_add(p);
	return p;
}

static pthread_t start_blocked_worker(void)
{
	waiting = interrupted = resume_worker = 0;
	pthread_t thread;
	assert(!pthread_create(&thread, NULL, run_worker, new_worker()));
	for (int poll = 0; poll < 5000 && !waiting; ++poll)
		usleep(1000);
	assert(waiting);
	return thread;
}

static void next_transfer(struct script *script)
{
	current = script;
	memset(script, 0, sizeof(*script));
	io.source_len = 257;
	client.data_sockfd = DATA;
	client.data_con_type = FTP_DATA_CONNECTION_ACTIVE;
}

static void concurrent_transfers(void)
{
	assert(!mkdir("folder", 0777));
	assert(paths_overlap("/ux0:/Some", "/UX0:some/file"));
	assert(paths_overlap("/folder/child", "/folder/"));
	assert(!paths_overlap("/folder2", "/folder"));
	for (int phase = 0; phase < 3; phase++) {
		reset();
		seed("folder/live", "old");
		io.commands = phase == 2 ? "RETR folder/live\r\n" : "STOR folder/live\r\n";
		io.pause_upload = phase == 0;
		io.pause_swap = phase == 1;
		io.pause_read = phase == 2;
		pthread_t thread = start_blocked_worker();
		struct script second;
		next_transfer(&second);
		if (phase == 2) {
			/* A RETR which already opened the old inode must finish on that version. */
			command("STOR folder/live");
			assert(strstr(messages, "226 "));
		} else {
			command("STOR folder/live");
			failed("450 ");
			next_transfer(&second);
			command("RNFR folder");
			command("RNTO relocated");
			assert(strstr(messages, "350 ") && strstr(messages, "450 "));
			next_transfer(&second);
			command("RETR folder/live");
			command("SIZE folder/live");
			if (phase == 0) {
				assert(io.sent == 3 && !memcmp(output, "old", 3));
				assert(strstr(messages, "226 ") && strstr(messages, "213 3"));
			} else {
				failed("450 ");
				assert(!io.sent && !strstr(messages, "550 "));
			}
			next_transfer(&second);
			command("STOR folder/lively");
			assert(strstr(messages, "226 "));
			check_file("folder/lively", source, io.source_len);
			assert(!unlink("folder/lively"));
		}
		current = &main_script;
		resume_worker = 1;
		assert(!pthread_join(thread, NULL));
		assert(strstr(messages, "226 ") && io.opens == io.closes && !pending && !mutations);
		if (phase == 2)
			assert(io.sent == 3 && !memcmp(output, "old", 3));
		check_file("folder/live", source, phase == 2 ? second.source_len : io.source_len);
		assert(!unlink("folder/live"));
	}
	assert(!rmdir("folder"));
	puts("PASS concurrent old/new reads, transient swap status, competing writers and parent renames");
}

static void lifecycle(void)
{
	reset();
	assert(ftpvita_try_begin_install() && !ftpvita_try_begin_install());
	char ip[16];
	unsigned short port;
	assert(!ftpvita_init(ip, &port) && ftpvita_is_initialized());
	ftpvita_fini();
	assert(!ftpvita_is_initialized() && !ftpvita_try_begin_install());
	assert(!ftpvita_init(ip, &port));
	command("STOR file");
	command("DELE file");
	assert(strstr(messages, "450 "));
	check_file(target, "old", 3);
	ftpvita_end_install();
	assert(begin_mutation() && begin_mutation() && !ftpvita_try_begin_install());
	atomic_fetch_sub(&mutations, 2);
	write_claim held = { .target = "/file", .other = "/file.ftp-part", .backup = "/file.ftp-backup" };
	assert(claim_write(&held));
	command("DELE //./FILE");
	command("STOR file.ftp-part");
	assert(strstr(messages, "450 File busy."));
	strcpy(client.rename_path, "file.ftp-backup");
	command("RNTO other");
	command("MKD unrelated");
	assert(strstr(messages, "226 Directory created.") && !rmdir("unrelated"));
	release_write(&held);
	reset();
	strcpy(client.rename_path, "missing");
	command("RNTO file");
	assert(strstr(messages, "550 ") && !strstr(messages, "226 "));
	reset();
	io.commands = "NOOP\r\nREST 4294967296\r\nQUIT\r\n";
	run_worker(new_worker());
	assert(strstr(messages, "200 ") && strstr(messages, "350 Resuming at 4294967296") && strstr(messages, "221 "));
	ftpvita_fini();
	for (int cycle = 0; cycle < 16; ++cycle) {
		int i = cycle % 4;
		reset();
		assert(!ftpvita_init(ip, &port) && ftpvita_is_initialized());
		io.block_control = i == 0;
		io.block_accept = i == 1;
		io.block_data = i == 2;
		io.block_send = i == 3;
		io.commands = io.block_send ? "RETR file\r\n" : "STOR file\r\n";
		if (io.block_accept)
			client.data_con_type = FTP_DATA_CONNECTION_PASSIVE;
		pthread_t thread = start_blocked_worker();
		if (i == 1 || i == 2)
			assert(!ftpvita_try_begin_install());
		ftpvita_fini();
		assert(!pthread_join(thread, NULL));
		assert(!ftp_initialized && server_sockfd == -1 && server_thid == -1);
		assert(io.aborts == 3 && io.socket_closes == 3);
		check_file(target, "old", 3);
		assert(access(part, F_OK) && !pending && !mutations);
	}
	reset();
	assert(!ftpvita_init(ip, &port));
	io.fail_join = 1;
	ftpvita_fini();
	assert(ftp_initialized && !ftpvita_is_initialized() && io.socket_closes == 0);
	assert(ftpvita_init(ip, &port) < 0 && io.socket_closes == 0);
	io.fail_join = 0;
	assert(!ftpvita_init(ip, &port) && io.socket_closes == 1);
	ftpvita_fini();
	assert(!ftp_initialized && io.socket_closes == 2);
	puts("PASS install exclusion, fragmented commands, 16 idle/accept/upload/download restarts and join retry");
}

int main(void)
{
	for (size_t i = 0; i < sizeof(source); ++i)
		source[i] = (unsigned char)('x' + i * 17);
	replacements();
	throughput();
	if (getenv("VITA_FTP_LARGE_TEST"))
		large_stream();
	rest();
	listings();
	concurrent_transfers();
	lifecycle();
	return 0;
}
