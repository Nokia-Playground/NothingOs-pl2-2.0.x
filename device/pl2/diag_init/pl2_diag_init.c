// SPDX-License-Identifier: Apache-2.0
/*
 * pl2_diag_init.c - Pre-exec diagnostic /init wrapper for Nokia 6.1 (PL2)
 *
 * Runs as PID 1 from the -android initramfs, captures /dev/kmsg from t=0.000s,
 * forks a diagnostic worker into a private mount namespace (CLONE_NEWNS), and
 * immediately hands PID 1 off to /system/bin/init via execv().
 *
 * Logging targets:
 *   1. Normal path: waits for first_stage_init to mount /metadata (logdump ext4)
 *      cleanly, rotates pl2_kmsg.log -> pl2_kmsg.prev.log, writes bounded
 *      /metadata/pl2_kmsg.log with fsync(), and spawns bounded logcat once
 *      /dev/socket/logd appears.
 *   2. Optional ADB key injection: if /pl2_adbkey.pub was packed into ramdisk,
 *      appends it to /data/misc/adb/adb_keys once /data mounts.
 */

#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/sysmacros.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef EXT4_SUPER_MAGIC
#define EXT4_SUPER_MAGIC 0xef53
#endif

#ifndef F2FS_SUPER_MAGIC
#define F2FS_SUPER_MAGIC 0xf2f52010
#endif

#define KMSG_LOG_MAX_BYTES     (4U * 1024U * 1024U)
#define LOOP_TICK_MS           50

static int g_kmsg_wr_fd = -1;
static char g_adbkey[4096];
static size_t g_adbkey_len;
static int g_adbkey_preload_err;

static uint64_t monotonic_ms(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
		return 0;
	return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

static int write_all(int fd, const char *buf, size_t len)
{
	size_t off = 0;

	while (off < len) {
		ssize_t n = write(fd, buf + off, len - off);

		if (n < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		off += (size_t)n;
	}
	return 0;
}

static void kmsg_diag_print(const char *fmt, ...)
{
	char msg[512];
	char out[576];
	va_list ap;
	int fd;
	int n;

	va_start(ap, fmt);
	vsnprintf(msg, sizeof(msg), fmt, ap);
	va_end(ap);

	n = snprintf(out, sizeof(out), "<6>pl2_diag_init: %s\n", msg);
	if (n <= 0)
		return;

	fd = g_kmsg_wr_fd;
	if (fd >= 0) {
		ssize_t wr;

		do {
			wr = write(fd, out, (size_t)n);
		} while (wr < 0 && errno == EINTR);
		return;
	}

	fd = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
	if (fd >= 0) {
		if (write(fd, out, (size_t)n) < 0) {
			/* best-effort diagnostic print */
		}
		close(fd);
	}
}

static int write_pid1_rel_str(int pid1_root_fd, const char *rel_path,
			      const char *val)
{
	int fd;
	size_t len;
	int rc;

	if (pid1_root_fd < 0)
		return -1;
	fd = openat(pid1_root_fd, rel_path, O_WRONLY | O_CLOEXEC);
	if (fd < 0)
		return -1;
	len = strlen(val);
	rc = write_all(fd, val, len);
	close(fd);
	return rc;
}

static int read_pid1_rel_str(int pid1_root_fd, const char *rel_path,
			     char *buf, size_t len)
{
	int fd;
	ssize_t n;

	if (pid1_root_fd < 0 || !buf || len == 0)
		return -1;
	fd = openat(pid1_root_fd, rel_path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return -1;
	n = read(fd, buf, len - 1);
	close(fd);
	if (n < 0)
		return -1;
	buf[n] = '\0';
	while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r'))
		buf[--n] = '\0';
	return 0;
}

static int is_powerhal_init_done(int pid1_root_fd, int cached_mnt_ns_fd)
{
	struct stat st;
	int pipefd[2];
	pid_t pid;
	char buf[16];
	ssize_t n;
	int status = 0;

	if (pid1_root_fd < 0)
		return 0;
	if (fstatat(pid1_root_fd, "system/bin/getprop", &st, 0) != 0)
		return 0;
	if (pipe2(pipefd, O_CLOEXEC) != 0)
		return 0;

	pid = fork();
	if (pid < 0) {
		close(pipefd[0]);
		close(pipefd[1]);
		return 0;
	}
	if (pid == 0) {
		int ns_fd;
		int null_fd;
		char *const argv[] = {
			"/system/bin/getprop",
			"vendor.powerhal.init",
			NULL
		};
		char *const envp[] = {
			"PATH=/system/bin:/vendor/bin",
			NULL
		};

		close(pipefd[0]);
		ns_fd = open("/proc/1/ns/mnt", O_RDONLY | O_CLOEXEC);
		if (ns_fd < 0 && cached_mnt_ns_fd >= 0)
			ns_fd = cached_mnt_ns_fd;
		if (ns_fd < 0 || setns(ns_fd, CLONE_NEWNS) != 0)
			_exit(126);
		close(ns_fd);
		if (fchdir(pid1_root_fd) != 0 || chroot(".") != 0 || chdir("/") != 0)
			_exit(126);
		null_fd = open("/dev/null", O_RDWR | O_CLOEXEC);
		if (null_fd >= 0) {
			(void)dup2(null_fd, STDIN_FILENO);
			(void)dup2(null_fd, STDERR_FILENO);
			if (null_fd > STDERR_FILENO)
				close(null_fd);
		}
		(void)dup2(pipefd[1], STDOUT_FILENO);
		close(pipefd[1]);
		execve("/system/bin/getprop", argv, envp);
		_exit(127);
	}

	close(pipefd[1]);
	n = read(pipefd[0], buf, sizeof(buf) - 1);
	close(pipefd[0]);
	while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
		;
	if (n <= 0)
		return 0;
	buf[n] = '\0';
	return buf[0] == '1';
}

static int is_supported_blk_fs(const char *fstype)
{
	return strcmp(fstype, "ext4") == 0 || strcmp(fstype, "f2fs") == 0;
}

static int verify_blk_mount_fd(int dir_fd)
{
	struct statfs sfs;

	if (dir_fd < 0)
		return 0;
	if (fstatfs(dir_fd, &sfs) != 0)
		return 0;
	return (uint64_t)sfs.f_type == EXT4_SUPER_MAGIC ||
	       (uint64_t)sfs.f_type == F2FS_SUPER_MAGIC;
}

/*
 * Parses /proc/1/mountinfo to check that PID 1 has switched root off initramfs
 * (rootfs/tmpfs) and that target_mp1 (or target_mp2) is mounted with ext4/f2fs.
 * Waiting for switch-root avoids holding /metadata busy during first_stage_init
 * check_fs() temporary mounts.
 */
static int find_pid1_mount(const char *target_mp1, const char *target_mp2,
			   char *out_mp, size_t out_mp_sz)
{
	FILE *fp = fopen("/proc/1/mountinfo", "re");
	char line[2048];
	int root_switched = 0;
	int found_meta = 0;

	if (!fp)
		return 0;

	while (fgets(line, sizeof(line), fp) != NULL) {
		char *save = NULL;
		char *tok;
		char *mp = NULL;
		char *fstype = NULL;
		int idx = 0;
		int seen_sep = 0;

		for (tok = strtok_r(line, " \t\r\n", &save); tok != NULL;
		     tok = strtok_r(NULL, " \t\r\n", &save)) {
			if (!seen_sep) {
				if (idx == 4)
					mp = tok;
				else if (strcmp(tok, "-") == 0)
					seen_sep = 1;
			} else {
				fstype = tok;
				break;
			}
			idx++;
		}

		if (!mp || !fstype)
			continue;

		if (strcmp(mp, "/") == 0) {
			root_switched = (strcmp(fstype, "rootfs") != 0 &&
					 strcmp(fstype, "tmpfs") != 0);
			continue;
		}

		if (!found_meta && is_supported_blk_fs(fstype) &&
		    (strcmp(mp, target_mp1) == 0 ||
		     (target_mp2 && strcmp(mp, target_mp2) == 0))) {
			size_t mplen = strlen(mp);

			if (mplen < out_mp_sz) {
				memcpy(out_mp, mp, mplen + 1);
				found_meta = 1;
			}
		}
	}

	fclose(fp);
	return root_switched && found_meta;
}

static int format_kmsg_record(const char *raw, size_t raw_len,
			      char *out, size_t out_sz)
{
	char tmp[8192];
	char *semi;
	unsigned long long seq = 0, ts_us = 0;
	int level = 6;
	size_t copy_len = raw_len < sizeof(tmp) - 1 ? raw_len : sizeof(tmp) - 1;
	size_t i;
	int prefix_len;
	char *msg;
	size_t msg_len;
	size_t out_pos;

	for (i = 0; i < copy_len; i++)
		tmp[i] = (raw[i] == '\0') ? ' ' : raw[i];
	tmp[copy_len] = '\0';

	semi = strchr(tmp, ';');
	if (semi && sscanf(tmp, "%d,%llu,%llu", &level, &seq, &ts_us) >= 3) {
		msg = semi + 1;
		while (*msg == '\n' || *msg == '\r')
			msg++;
		msg_len = strlen(msg);
		while (msg_len > 0 && (msg[msg_len - 1] == '\n' ||
				       msg[msg_len - 1] == '\r'))
			msg[--msg_len] = '\0';

		prefix_len = snprintf(out, out_sz, "[%5llu.%06llu] <%d> ",
				      ts_us / 1000000ULL,
				      ts_us % 1000000ULL,
				      level);
	} else {
		msg = tmp;
		msg_len = strlen(msg);
		while (msg_len > 0 && (msg[msg_len - 1] == '\n' ||
				       msg[msg_len - 1] == '\r'))
			msg[--msg_len] = '\0';
		prefix_len = 0;
	}

	if (prefix_len < 0 || (size_t)prefix_len >= out_sz - 2)
		return 0;

	out_pos = (size_t)prefix_len;
	for (i = 0; i < msg_len && out_pos < out_sz - 2; i++) {
		char ch = msg[i];

		if (ch == '\r')
			continue;
		if (ch == '\n') {
			out[out_pos++] = ' ';
			continue;
		}
		out[out_pos++] = ch;
	}
	out[out_pos++] = '\n';
	out[out_pos] = '\0';
	return (int)out_pos;
}

/*
 * Drains available records from kmsg_fd into file_fd up to KMSG_LOG_MAX_BYTES.
 * Returns 1 if any bytes were written, 0 on EAGAIN/cap, -1 on write error.
 */
static int drain_kmsg_to_file(int kmsg_fd, int file_fd, size_t *bytes_written,
			      int *capped)
{
	char raw[8192];
	char fmt[8400];
	int wrote_any = 0;

	if (kmsg_fd < 0 || file_fd < 0 || *capped)
		return 0;

	for (;;) {
		ssize_t n = read(kmsg_fd, raw, sizeof(raw) - 1);
		int flen;

		if (n < 0) {
			if (errno == EINTR)
				continue;
			if (errno == EPIPE)
				continue;
			if (errno == EAGAIN)
				break;
			break;
		}
		if (n == 0)
			break;

		flen = format_kmsg_record(raw, (size_t)n, fmt, sizeof(fmt));
		if (flen <= 0)
			continue;

		if (*bytes_written + (size_t)flen > KMSG_LOG_MAX_BYTES) {
			static const char trunc_msg[] =
				"[pl2_diag_init] log capped at 4 MiB\n";
			(void)write_all(file_fd, trunc_msg,
					sizeof(trunc_msg) - 1);
			*capped = 1;
			wrote_any = 1;
			break;
		}

		if (write_all(file_fd, fmt, (size_t)flen) != 0)
			return -1;
		*bytes_written += (size_t)flen;
		wrote_any = 1;
	}

	return wrote_any;
}

static int open_metadata_kmsg_file(int dir_fd)
{
	(void)renameat(dir_fd, "pl2_kmsg.log", dir_fd, "pl2_kmsg.prev.log");
	return openat(dir_fd, "pl2_kmsg.log",
		      O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
}

static void rotate_metadata_logcat_file(int dir_fd)
{
	(void)renameat(dir_fd, "pl2_logcat.log",
		       dir_fd, "pl2_logcat.prev.log");
	(void)renameat(dir_fd, "pl2_logcat.log.1",
		       dir_fd, "pl2_logcat.prev.log.1");
	(void)renameat(dir_fd, "pl2_logcat.log.2",
		       dir_fd, "pl2_logcat.prev.log.2");
	(void)renameat(dir_fd, "pl2_logcat_err.log",
		       dir_fd, "pl2_logcat_err.prev.log");
	(void)renameat(dir_fd, "pl2_logcat_err.log.1",
		       dir_fd, "pl2_logcat_err.prev.log.1");
}

static void fsync_metadata_file(int dir_fd, const char *name)
{
	int fd = openat(dir_fd, name, O_RDONLY | O_CLOEXEC);
	if (fd >= 0) {
	(void)fsync(fd);
		close(fd);
	}
}

static pid_t spawn_logcat_args(uint64_t elapsed_ms, int *warned_once,
			       int cached_root_fd, int cached_mnt_ns_fd,
			       char *const argv[])
{
	pid_t pid;
	int ns_fd;
	int root_fd;
	int close_root = 1;
	struct stat st;
	char *const envp[] = {
		"PATH=/product/bin:/apex/com.android.runtime/bin:/apex/com.android.art/bin:/system_ext/bin:/system/bin:/system/xbin:/odm/bin:/vendor/bin",
		"ANDROID_ROOT=/system",
		"ANDROID_DATA=/data",
		"ANDROID_STORAGE=/storage",
		"HOME=/",
		NULL
	};

	root_fd = open("/proc/1/root", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (root_fd < 0 && cached_root_fd >= 0) {
		root_fd = cached_root_fd;
		close_root = 0;
	}
	if (root_fd < 0) {
		if (!*warned_once && elapsed_ms >= 15000ULL) {
			*warned_once = 1;
			kmsg_diag_print("logcat: open(/proc/1/root) failed: %d",
					errno);
		}
		return -1;
	}

	if (fstatat(root_fd, "dev/socket/logd", &st, 0) != 0) {
		if (!*warned_once && elapsed_ms >= 15000ULL) {
			*warned_once = 1;
			kmsg_diag_print("logcat: dev/socket/logd check failed: %d",
					errno);
		}
		if (close_root)
			close(root_fd);
		return -1;
	}
	if (fstatat(root_fd, "system/bin/logcat", &st, 0) != 0) {
		if (!*warned_once) {
			*warned_once = 1;
			kmsg_diag_print("logd ready, system/bin/logcat missing: %d",
					errno);
		}
		if (close_root)
			close(root_fd);
		return -1;
	}

	pid = fork();
	if (pid != 0) {
		if (close_root)
			close(root_fd);
		return pid;
	}

	ns_fd = open("/proc/1/ns/mnt", O_RDONLY | O_CLOEXEC);
	if (ns_fd < 0 && cached_mnt_ns_fd >= 0)
		ns_fd = cached_mnt_ns_fd;
	if (ns_fd < 0)
		_exit(126);
	if (setns(ns_fd, CLONE_NEWNS) != 0)
		_exit(126);
	close(ns_fd);

	if (fchdir(root_fd) != 0)
		_exit(126);
	close(root_fd);

	if (chroot(".") != 0 || chdir("/") != 0)
		_exit(126);

	if (access("/system/bin/logcat", X_OK) != 0) {
		kmsg_diag_print("logcat access(/system/bin/logcat) failed: %d",
				errno);
		_exit(126);
	}

	{
		int null_fd = open("/dev/null", O_RDWR | O_CLOEXEC);

		if (null_fd >= 0) {
			(void)dup2(null_fd, STDIN_FILENO);
			if (g_kmsg_wr_fd < 0) {
				(void)dup2(null_fd, STDOUT_FILENO);
				(void)dup2(null_fd, STDERR_FILENO);
			}
			if (null_fd > STDERR_FILENO)
				close(null_fd);
		}
		if (g_kmsg_wr_fd >= 0) {
			(void)dup2(g_kmsg_wr_fd, STDOUT_FILENO);
			(void)dup2(g_kmsg_wr_fd, STDERR_FILENO);
		}
	}

	execve("/system/bin/logcat", argv, envp);
	kmsg_diag_print("logcat execve failed: %d", errno);
	_exit(127);
}

static pid_t spawn_logcat(uint64_t elapsed_ms, int *warned_once,
			  int cached_root_fd, int cached_mnt_ns_fd)
{
	char *const argv[] = {
		"/system/bin/logcat",
		"-b", "main,system,crash",
		"-v", "threadtime",
		"-f", "/metadata/pl2_logcat.log",
		"-r", "4096",
		"-n", "2",
		NULL
	};

	return spawn_logcat_args(elapsed_ms, warned_once, cached_root_fd,
				 cached_mnt_ns_fd, argv);
}

static pid_t spawn_logcat_err(uint64_t elapsed_ms, int *warned_once,
			      int cached_root_fd, int cached_mnt_ns_fd)
{
	char *const argv[] = {
		"/system/bin/logcat",
		"-b", "main,system,crash",
		"-v", "threadtime",
		"-f", "/metadata/pl2_logcat_err.log",
		"-r", "2048",
		"-n", "1",
		"*:E",
		NULL
	};

	return spawn_logcat_args(elapsed_ms, warned_once, cached_root_fd,
				 cached_mnt_ns_fd, argv);
}

static int try_install_adbkey(uint64_t elapsed_ms, int pid1_root_fd)
{
	static int warned_open;
	static int logged_wait;
	struct stat adb_st;
	struct stat marker_st;
	int data_fd = -1;
	int keys_fd;
	char existing[16384];
	ssize_t n;
	int already = 0;
	int need_leading_nl = 0;
	int data_open_err = 0;
	int blk_ok = 0;
	int dir_err = 0;

	if (g_adbkey_len == 0)
		return 1;

	if (pid1_root_fd >= 0)
		data_fd = openat(pid1_root_fd, "data",
				 O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (data_fd < 0)
		data_fd = open("/proc/1/root/data",
			       O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (data_fd < 0) {
		data_open_err = errno;
		goto wait_check;
	}
	blk_ok = verify_blk_mount_fd(data_fd);
	if (!blk_ok)
		goto wait_check;

	/*
	 * Wait for init post-fs-data + fscrypt to initialize /data/misc and
	 * /data/adb before touching /data/misc/adb, and create /data/misc/adb
	 * ourselves if init.rc did not create it beforehand.
	 */
	if (fstatat(data_fd, "misc/adb", &adb_st, 0) != 0 ||
	    !S_ISDIR(adb_st.st_mode)) {
		dir_err = errno;
		if (fstatat(data_fd, "misc", &marker_st, 0) == 0 &&
		    S_ISDIR(marker_st.st_mode) &&
		    fstatat(data_fd, "adb", &marker_st, 0) == 0 &&
		    S_ISDIR(marker_st.st_mode)) {
			if (mkdirat(data_fd, "misc/adb", 02750) == 0 ||
			    errno == EEXIST) {
				if (fchownat(data_fd, "misc/adb",
					     1000, 2000, 0) != 0) {
					/* best-effort ownership */
				}
				if (fchmodat(data_fd, "misc/adb",
					     02750, 0) != 0) {
					/* best-effort mode */
				}
				dir_err = 0;
			} else {
				dir_err = errno;
			}
		}
		if (dir_err != 0 ||
		    fstatat(data_fd, "misc/adb", &adb_st, 0) != 0 ||
		    !S_ISDIR(adb_st.st_mode)) {
			if (!dir_err)
				dir_err = errno;
			goto wait_check;
		}
	}

	keys_fd = openat(data_fd, "misc/adb/adb_keys",
			 O_RDONLY | O_CLOEXEC);
	if (keys_fd >= 0) {
		n = read(keys_fd, existing, sizeof(existing) - 1);
		if (n > 0) {
			existing[n] = '\0';
			if (strstr(existing, g_adbkey) != NULL)
				already = 1;
			else if (existing[n - 1] != '\n')
				need_leading_nl = 1;
		}
		close(keys_fd);
	}

	if (!already) {
		keys_fd = openat(data_fd, "misc/adb/adb_keys",
				 O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC,
				 0640);
		if (keys_fd < 0) {
			if (!warned_open) {
				warned_open = 1;
				kmsg_diag_print("adbkey open failed: %d", errno);
			}
			close(data_fd);
			return 0;
		}
		if (need_leading_nl)
			(void)write_all(keys_fd, "\n", 1);
		(void)write_all(keys_fd, g_adbkey, g_adbkey_len);
		(void)write_all(keys_fd, "\n", 1);
		if (fchown(keys_fd, 1000, 2000) != 0) {
			/* best-effort ownership fixup */
		}
		(void)fchmod(keys_fd, 0640);
		(void)fsync(keys_fd);
		close(keys_fd);
		kmsg_diag_print("installed /pl2_adbkey.pub into /data/misc/adb/adb_keys");
	} else {
		kmsg_diag_print("adbkey already present in /data/misc/adb/adb_keys");
	}

	close(data_fd);
	return 1;

wait_check:
	if (data_fd >= 0)
		close(data_fd);
	if (!logged_wait && elapsed_ms >= 25000ULL) {
		logged_wait = 1;
		kmsg_diag_print("adbkey waiting: open_err=%d blk=%d dir_err=%d",
				data_open_err, blk_ok, dir_err);
	}
	return 0;
}

static void run_diag_worker(int kmsg_meta_fd, int sync_write_fd)
{
	uint64_t start_ms;
	uint64_t last_sync_ms;
	uint64_t last_logcat_sync_ms = 0;
	uint64_t last_logcat_try_ms = 0;
	int meta_dir_fd = -1;
	int pid1_root_fd = -1;
	int pid1_mnt_ns_fd = -1;
	int kmsg_out_fd = -1;
	size_t meta_bytes = 0;
	int meta_capped = 0;
	int logcat_rotated = 0;
	int logcat_warned = 0;
	int logcat_exits_logged = 0;
	int dirty_since_sync = 0;
	pid_t logcat_pid = -1;
	pid_t logcat_err_pid = -1;
	int adbkey_done = (g_adbkey_len == 0);
	int adbkey_logged = 0;

	(void)setsid();
	(void)signal(SIGPIPE, SIG_IGN);

	if (unshare(CLONE_NEWNS) == 0)
		(void)mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL);

	(void)mount("proc", "/proc", "proc",
		    MS_NOSUID | MS_NODEV | MS_NOEXEC, NULL);

	if (sync_write_fd >= 0)
		close(sync_write_fd);

	start_ms = monotonic_ms();
	last_sync_ms = start_ms;

	for (;;) {
		uint64_t now_ms = monotonic_ms();
		uint64_t elapsed_ms = now_ms - start_ms;
		char meta_mp[128];
		int wstatus;

		if (kmsg_out_fd < 0 &&
		    find_pid1_mount("/metadata", "/system/metadata",
				    meta_mp, sizeof(meta_mp))) {
			char proc_meta_path[256];

			if (meta_dir_fd >= 0) {
				close(meta_dir_fd);
				meta_dir_fd = -1;
			}
			snprintf(proc_meta_path, sizeof(proc_meta_path),
				 "/proc/1/root%s", meta_mp);
			meta_dir_fd = open(proc_meta_path,
					   O_RDONLY | O_DIRECTORY | O_CLOEXEC);
			if (meta_dir_fd >= 0 &&
			    verify_blk_mount_fd(meta_dir_fd)) {
				if (pid1_root_fd < 0)
					pid1_root_fd = open("/proc/1/root",
							    O_RDONLY | O_DIRECTORY | O_CLOEXEC);
				if (pid1_mnt_ns_fd < 0)
					pid1_mnt_ns_fd = open("/proc/1/ns/mnt",
							      O_RDONLY | O_CLOEXEC);
				if (!logcat_rotated) {
					rotate_metadata_logcat_file(meta_dir_fd);
					logcat_rotated = 1;
				}
				kmsg_out_fd = open_metadata_kmsg_file(meta_dir_fd);
				if (kmsg_out_fd >= 0) {
					kmsg_diag_print(
						"logging kmsg to %s/pl2_kmsg.log",
						meta_mp);
				} else {
					close(meta_dir_fd);
					meta_dir_fd = -1;
				}
			} else if (meta_dir_fd >= 0) {
				close(meta_dir_fd);
				meta_dir_fd = -1;
			}
		}

		if (kmsg_out_fd >= 0) {
			int rc = drain_kmsg_to_file(kmsg_meta_fd, kmsg_out_fd,
						    &meta_bytes, &meta_capped);
			if (rc > 0)
				dirty_since_sync = 1;
			else if (rc < 0) {
				close(kmsg_out_fd);
				kmsg_out_fd = -1;
				if (meta_dir_fd >= 0) {
					close(meta_dir_fd);
					meta_dir_fd = -1;
				}
			}
			if (kmsg_out_fd >= 0 && dirty_since_sync &&
			    (now_ms - last_sync_ms >= 2000 || meta_capped)) {
				(void)fsync(kmsg_out_fd);
				last_sync_ms = now_ms;
				dirty_since_sync = 0;
			}
		}

		if (logcat_pid > 0) {
			pid_t r = waitpid(logcat_pid, &wstatus, WNOHANG);

			if (r == logcat_pid) {
				if (logcat_exits_logged < 5) {
					logcat_exits_logged++;
					if (WIFEXITED(wstatus))
						kmsg_diag_print("logcat exited status=%d",
								WEXITSTATUS(wstatus));
					else if (WIFSIGNALED(wstatus))
						kmsg_diag_print("logcat killed sig=%d",
								WTERMSIG(wstatus));
				}
				logcat_pid = -1;
			}
		}
		if (logcat_err_pid > 0) {
			pid_t r = waitpid(logcat_err_pid, &wstatus, WNOHANG);

			if (r == logcat_err_pid)
				logcat_err_pid = -1;
		}
		if (meta_dir_fd >= 0 &&
		    (logcat_pid < 0 || logcat_err_pid < 0) &&
		    (now_ms - last_logcat_try_ms >= 2000)) {
			last_logcat_try_ms = now_ms;
			if (logcat_pid < 0) {
				logcat_pid = spawn_logcat(elapsed_ms,
							  &logcat_warned,
							  pid1_root_fd,
							  pid1_mnt_ns_fd);
				if (logcat_pid > 0) {
					kmsg_diag_print("started logcat pid=%d",
							(int)logcat_pid);
				}
			}
			if (logcat_err_pid < 0) {
				logcat_err_pid = spawn_logcat_err(
					elapsed_ms, &logcat_warned,
					pid1_root_fd, pid1_mnt_ns_fd);
				if (logcat_err_pid > 0) {
					kmsg_diag_print("started logcat_err pid=%d",
							(int)logcat_err_pid);
				}
			}
		}
		if (meta_dir_fd >= 0 &&
		    (logcat_pid > 0 || logcat_err_pid > 0) &&
		    (now_ms - last_logcat_sync_ms >= 2000)) {
			last_logcat_sync_ms = now_ms;
			fsync_metadata_file(meta_dir_fd, "pl2_logcat.log");
			fsync_metadata_file(meta_dir_fd, "pl2_logcat_err.log");
			(void)fsync(meta_dir_fd);
		}

		if (pid1_root_fd >= 0) {
			static int l2_avs_set;
			static int powerhal_init_seen;
			static uint64_t last_cpuset_check_ms;

			if (!l2_avs_set &&
			    write_pid1_rel_str(
				    pid1_root_fd,
				    "sys/module/clk_cpu_osm_630/parameters/l2_saw_avs",
				    "1\n") == 0) {
				l2_avs_set = 1;
				kmsg_diag_print("enabled OSM l2_saw_avs=1");
			}
			if (elapsed_ms >= 15000 &&
			    (now_ms - last_cpuset_check_ms >= 2000)) {
				last_cpuset_check_ms = now_ms;
				if (!powerhal_init_seen &&
				    is_powerhal_init_done(pid1_root_fd,
							  pid1_mnt_ns_fd)) {
					powerhal_init_seen = 1;
					kmsg_diag_print("observed vendor.powerhal.init=1");
				}
				if (powerhal_init_seen) {
					char cpus_buf[32];

					if (read_pid1_rel_str(
						    pid1_root_fd,
						    "dev/cpuset/system-background/cpus",
						    cpus_buf,
						    sizeof(cpus_buf)) == 0 &&
					    strcmp(cpus_buf, "4-7") != 0 &&
					    write_pid1_rel_str(
						    pid1_root_fd,
						    "dev/cpuset/system-background/cpus",
						    "4-7\n") == 0) {
						kmsg_diag_print(
							"set system-background cpus=4-7 (was %s)",
							cpus_buf);
					}
				}
			}
		}

		if (!adbkey_logged && kmsg_out_fd >= 0) {
			adbkey_logged = 1;
			if (g_adbkey_len > 0)
				kmsg_diag_print("preloaded /pl2_adbkey.pub (%zu bytes)",
						g_adbkey_len);
			else if (g_adbkey_preload_err != 0 &&
				 g_adbkey_preload_err != ENOENT)
				kmsg_diag_print("preload /pl2_adbkey.pub failed: %d",
						g_adbkey_preload_err);
		}

		if (!adbkey_done && elapsed_ms >= 3000)
			adbkey_done = try_install_adbkey(elapsed_ms, pid1_root_fd);

		if (kmsg_out_fd >= 0 && !meta_capped && kmsg_meta_fd >= 0) {
			struct pollfd pfd = {
				.fd = kmsg_meta_fd,
				.events = POLLIN,
				.revents = 0,
			};
			(void)poll(&pfd, 1, LOOP_TICK_MS);
		} else {
			(void)poll(NULL, 0, LOOP_TICK_MS);
		}
	}
}

static void preload_adbkey(void)
{
	int fd = open("/pl2_adbkey.pub", O_RDONLY | O_CLOEXEC);
	ssize_t n;

	if (fd < 0) {
		g_adbkey_preload_err = errno;
		return;
	}
	n = read(fd, g_adbkey, sizeof(g_adbkey) - 1);
	if (n < 0)
		g_adbkey_preload_err = errno;
	close(fd);
	if (n > 0) {
		while (n > 0 && (g_adbkey[n - 1] == '\n' ||
				 g_adbkey[n - 1] == '\r' ||
				 g_adbkey[n - 1] == ' ' ||
				 g_adbkey[n - 1] == '\t'))
			n--;
		g_adbkey[n] = '\0';
		g_adbkey_len = (size_t)n;
	} else if (n == 0) {
		g_adbkey_preload_err = ENODATA;
	}
}

int main(int argc, char *argv[])
{
	int kmsg_meta_fd;
	int sync_pipe[2] = { -1, -1 };
	pid_t pid;

	(void)argc;

	if (getpid() != 1) {
		fprintf(stderr, "pl2_diag_init: must run as PID 1 (/init)\n");
		return 1;
	}

	preload_adbkey();

	g_kmsg_wr_fd = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
	if (g_kmsg_wr_fd < 0 && errno == ENOENT) {
		(void)mknod("/dev/kmsg", S_IFCHR | 0600, makedev(1, 11));
		g_kmsg_wr_fd = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
	}
	kmsg_meta_fd = open("/dev/kmsg", O_RDONLY | O_NONBLOCK | O_CLOEXEC);

	if (pipe2(sync_pipe, O_CLOEXEC) != 0) {
		sync_pipe[0] = -1;
		sync_pipe[1] = -1;
	}

	pid = fork();
	if (pid == 0) {
		if (sync_pipe[0] >= 0)
			close(sync_pipe[0]);
		run_diag_worker(kmsg_meta_fd, sync_pipe[1]);
		_exit(0);
	}

	if (sync_pipe[1] >= 0)
		close(sync_pipe[1]);
	if (sync_pipe[0] >= 0) {
		if (pid > 0) {
			char ch;

			for (;;) {
				ssize_t r = read(sync_pipe[0], &ch, 1);

				if (r == 0 || (r < 0 && errno != EINTR))
					break;
			}
		}
		close(sync_pipe[0]);
	}

	if (kmsg_meta_fd >= 0)
		close(kmsg_meta_fd);

	execv("/system/bin/init", argv);

	kmsg_diag_print("execv(/system/bin/init) failed: %d", errno);
	for (;;)
		pause();
	return 1;
}
