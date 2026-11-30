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
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#define RAW_MAGIC "WYRCAP01"
#define RAW_MAX (8 << 20)

#define CAP_SYS "/capture-sys"
#define CAP_DEV "/capture-dev"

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

static void logger(int fd, int kfd)
{
	char buf[8192];
	size_t total = 0;
	ssize_t r;

	for (;;) {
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
	}
}

static void cleanup(void)
{
	umount2(CAP_DEV, MNT_DETACH);
	umount2(CAP_SYS, MNT_DETACH);
}

int main(int argc, char **argv)
{
	char dev[64], hdr[512];
	int cfd = -1, kfd = -1, kwfd, mounted = 0;
	pid_t p;

	mkdir(CAP_SYS, 0755);
	mkdir(CAP_DEV, 0755);
	if (mount("sysfs", CAP_SYS, "sysfs", 0, NULL))
		goto exec;
	mounted = 1;
	if (mount("devtmpfs", CAP_DEV, "devtmpfs", 0, NULL))
		goto exec;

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
		close(kwfd);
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

exec:
	if (cfd >= 0)
		close(cfd);
	if (kfd >= 0)
		close(kfd);
	if (mounted)
		cleanup();
	execv("/init.real", argv);
	return 127;
}
