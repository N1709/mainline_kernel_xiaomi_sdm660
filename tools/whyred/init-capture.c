/*
 * init-capture: run Android's init, but keep a copy of the kernel log on
 * the cache partition first.
 *
 * Android's first stage can reboot before anything can be saved and the
 * phone is always cold booted to enter fastboot, so pstore is empty after
 * every attempt.  This wrapper starts a small logger that streams /dev/kmsg
 * straight into the raw cache partition (no filesystem needed), then execs
 * the real init.
 *
 * sysfs and devtmpfs are mounted on private directories and unmounted again
 * before exec.  Android's first stage mounts /proc, /sys and /dev itself and
 * aborts when they are already mounted:
 *
 *   init: mount("sysfs", "/sys", "sysfs", 0, NULL) failed Invalid argument
 *   init: Init encountered errors starting first stage, aborting
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define RAW_MAGIC "WYRCAP01"
#define RAW_MAX (8 << 20)

#define CAP_SYS "/capture-sys"
#define CAP_DEV "/capture-dev"
#define CAP_PROC "/capture-proc"

static int kwfd = -1;
static int procfd = -1;

static int find_partition(const char *want, char *out, size_t n)
{
	DIR *d = opendir(CAP_SYS "/class/block");
	struct dirent *de;

	if (!d)
		return -1;
	while ((de = readdir(d))) {
		char p[256], u[768], *k, *e;

		if (strncmp(de->d_name, "mmcblk", 6))
			continue;
		snprintf(p, sizeof(p), CAP_SYS "/class/block/%s/uevent",
			 de->d_name);
		int fd = open(p, O_RDONLY);
		ssize_t r;

		if (fd < 0)
			continue;
		r = read(fd, u, sizeof(u) - 1);
		close(fd);
		if (r <= 0)
			continue;
		u[r] = 0;
		k = strstr(u, "PARTNAME=");
		if (!k)
			continue;
		k += strlen("PARTNAME=");
		e = strchr(k, '\n');
		if (e)
			*e = 0;
		if (!strcmp(k, want)) {
			snprintf(out, n, CAP_DEV "/%s", de->d_name);
			closedir(d);
			return 0;
		}
	}
	closedir(d);
	return -1;
}

/*
 * The wrapper runs before the eMMC partitions are enumerated: on whyred
 * /init starts at 1.83 s while mmcblk1p1..p64 only show up around 2.00 s.
 * Wait for the cache partition instead of giving up on the first scan.
 */
static int wait_partition(const char *want, char *out, size_t n, int ms)
{
	while (ms > 0) {
		if (!find_partition(want, out, n))
			return 0;
		usleep(100000);
		ms -= 100;
	}
	return -1;
}

static void kmsg(const char *fmt, ...)
{
	char b[1024];
	va_list ap;
	int n;

	if (kwfd < 0)
		return;
	va_start(ap, fmt);
	n = vsnprintf(b, sizeof(b), fmt, ap);
	va_end(ap);
	if (n > 0)
		write(kwfd, b, n < (int)sizeof(b) ? n : (int)sizeof(b) - 1);
}

static int read_at(int dfd, const char *path, char *b, size_t n)
{
	int fd = openat(dfd, path, O_RDONLY);
	ssize_t r;

	if (fd < 0)
		return -1;
	r = read(fd, b, n - 1);
	close(fd);
	if (r < 0)
		return -1;
	b[r] = 0;
	return (int)r;
}

static void chomp(char *s)
{
	size_t n = strlen(s);

	while (n && (s[n - 1] == '\n' || s[n - 1] == ' '))
		s[--n] = 0;
}

static void dump_proc(const char *pid, int t)
{
	char comm[64] = "?", stat[512] = "", wchan[128] = "?";
	char path[320], state = '?';
	int ppid = -1;
	char *p;

	snprintf(path, sizeof(path), "%s/comm", pid);
	if (read_at(procfd, path, comm, sizeof(comm)) < 0)
		return;
	chomp(comm);
	snprintf(path, sizeof(path), "%s/stat", pid);
	if (read_at(procfd, path, stat, sizeof(stat)) > 0) {
		p = strrchr(stat, ')');
		if (p)
			sscanf(p + 1, " %c %d", &state, &ppid);
	}
	snprintf(path, sizeof(path), "%s/wchan", pid);
	if (read_at(procfd, path, wchan, sizeof(wchan)) < 0)
		strcpy(wchan, "?");
	chomp(wchan);
	kmsg("<6>WATCH t=%d pid=%s comm=%s state=%c ppid=%d wchan=%s\n",
	     t, pid, comm, state, ppid, wchan);
}

static void watch(int t)
{
	DIR *d;
	struct dirent *de;
	char path[320], buf[512], *p;
	char state;
	int fd, ppid;

	if (procfd < 0)
		return;
	dump_proc("1", t);
	/* dup() would share the directory offset and leave later scans empty. */
	fd = openat(procfd, ".", O_RDONLY | O_DIRECTORY);
	if (fd < 0)
		return;
	d = fdopendir(fd);
	if (!d) {
		close(fd);
		return;
	}
	while ((de = readdir(d))) {
		if (!isdigit((unsigned char)de->d_name[0]))
			continue;
		if (!strcmp(de->d_name, "1"))
			continue;
		snprintf(path, sizeof(path), "%s/stat", de->d_name);
		if (read_at(procfd, path, buf, sizeof(buf)) <= 0)
			continue;
		p = strrchr(buf, ')');
		if (!p || sscanf(p + 1, " %c %d", &state, &ppid) != 2)
			continue;
		if (state == 'D' || ppid == 1)
			dump_proc(de->d_name, t);
	}
	closedir(d);
}

/*
 * The GSI is a user build, so androidboot.selinux=permissive is ignored and
 * vendor policy denies ueventd the cold_boot_done_prop set.  init then waits
 * for ro.cold_boot_done forever.  This helper was forked before the policy
 * was loaded and stays in the permissive kernel domain, so its setprop goes
 * through.
 */
static void setprop_cold_boot(int t)
{
	pid_t p;
	int st = 0;

	p = fork();
	if (p == 0) {
		execl("/system/bin/setprop", "setprop",
		      "ro.cold_boot_done", "true", (char *)NULL);
		_exit(127);
	}
	if (p > 0 && waitpid(p, &st, 0) == p)
		kmsg("<6>init-capture: setprop ro.cold_boot_done -> %d at t=%d\n",
		     WIFEXITED(st) ? WEXITSTATUS(st) : -1, t);
}

static void logger(int fd, int kfd)
{
	char buf[8192];
	size_t total = 0;
	ssize_t r;
	time_t start = time(NULL), last = start;

	for (;;) {
		time_t now;

		r = read(kfd, buf, sizeof(buf));
		if (r > 0) {
			if (total + r > RAW_MAX)
				_exit(0);
			if (write(fd, buf, r) != r)
				_exit(0);
			fsync(fd);
			total += r;
		} else if (r < 0 && errno != EAGAIN && errno != EINTR) {
			_exit(0);
		} else {
			usleep(100000);
		}

		now = time(NULL);
		if (now - last >= 5) {
			last = now;
			kmsg("<6>init-capture: alive t=%lds\n",
			     (long)(now - start));
			watch((int)(now - start));
			if (now - start >= 20 && now - start <= 40)
				setprop_cold_boot((int)(now - start));
		}
	}
}

static void cleanup(void)
{
	umount2(CAP_PROC, MNT_DETACH);
	umount2(CAP_DEV, MNT_DETACH);
	umount2(CAP_SYS, MNT_DETACH);
}

int main(int argc, char **argv)
{
	char dev[64], hdr[512];
	int cfd = -1, kfd = -1, mounted = 0;
	pid_t p;

	mkdir(CAP_SYS, 0755);
	mkdir(CAP_DEV, 0755);
	mkdir(CAP_PROC, 0755);
	if (mount("sysfs", CAP_SYS, "sysfs", 0, NULL))
		goto exec;
	mounted = 1;
	if (mount("devtmpfs", CAP_DEV, "devtmpfs", 0, NULL))
		goto exec;
	if (!mount("proc", CAP_PROC, "proc", 0, NULL))
		procfd = open(CAP_PROC, O_RDONLY | O_DIRECTORY);

	if (wait_partition("cache", dev, sizeof(dev), 20000))
		goto exec;

	cfd = open(dev, O_WRONLY | O_SYNC);
	if (cfd < 0)
		goto exec;
	memset(hdr, 0, sizeof(hdr));
	memcpy(hdr, RAW_MAGIC, 8);
	if (write(cfd, hdr, sizeof(hdr)) != sizeof(hdr))
		goto exec;

	kfd = open(CAP_DEV "/kmsg", O_RDONLY | O_NONBLOCK);
	if (kfd < 0)
		goto exec;

	kwfd = open(CAP_DEV "/kmsg", O_WRONLY);
	if (kwfd >= 0) {
		char note[512], lnk[256], *base;
		int n;

		base = strrchr(dev, '/');
		base = base ? base + 1 : dev;
		snprintf(lnk, sizeof(lnk), CAP_SYS "/class/block/%s", base);
		n = snprintf(note, sizeof(note),
			     "<6>init-capture: logging to %s\n", dev);
		write(kwfd, note, n);
		n = readlink(lnk, note, sizeof(note) - 1);
		if (n > 0) {
			note[n] = 0;
			n = snprintf(note + n, sizeof(note) - n,
				     " <- " CAP_SYS "/class/block/%s\n", base);
			write(kwfd, note, n);
		}
	}

	p = fork();
	if (p == 0) {
		cleanup();
		logger(cfd, kfd);
		_exit(0);
	}
	if (p < 0)
		goto exec;

	close(cfd);
	close(kfd);
	if (kwfd >= 0) {
		close(kwfd);
		kwfd = -1;
	}
	if (procfd >= 0) {
		close(procfd);
		procfd = -1;
	}

exec:
	if (cfd >= 0)
		close(cfd);
	if (kfd >= 0)
		close(kfd);
	if (kwfd >= 0)
		close(kwfd);
	if (procfd >= 0)
		close(procfd);
	if (mounted)
		cleanup();
	execv("/init.real", argv);
	return 127;
}
