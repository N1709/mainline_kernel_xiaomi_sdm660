/*
 * init-capture: run Android's init, but keep a copy of the kernel log on
 * the cache partition first.
 *
 * Android's first stage can reboot before anything can be saved and the
 * phone is always cold booted to enter fastboot, so pstore is empty after
 * every attempt.  This wrapper starts a small logger that streams /dev/kmsg
 * straight into the raw cache partition (no filesystem needed), then execs
 * the real init.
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

static int find_partition(const char *want, char *out, size_t n)
{
	DIR *d = opendir("/sys/class/block");
	struct dirent *de;

	if (!d)
		return -1;
	while ((de = readdir(d))) {
		char p[256], u[768], *k, *e;

		if (strncmp(de->d_name, "mmcblk", 6))
			continue;
		snprintf(p, sizeof(p), "/sys/class/block/%s/uevent",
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
			snprintf(out, n, "/dev/%s", de->d_name);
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

static void logger(void)
{
	char dev[64], buf[8192];
	int fd, kfd;
	size_t total = 0;
	ssize_t r;

	if (wait_partition("cache", dev, sizeof(dev), 20000))
		_exit(0);
	fd = open(dev, O_WRONLY | O_SYNC);
	if (fd < 0)
		_exit(0);

	char hdr[512];

	memset(hdr, 0, sizeof(hdr));
	memcpy(hdr, RAW_MAGIC, 8);
	if (write(fd, hdr, sizeof(hdr)) != sizeof(hdr))
		_exit(0);

	kfd = open("/dev/kmsg", O_RDONLY | O_NONBLOCK);
	if (kfd < 0)
		_exit(0);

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

int main(int argc, char **argv)
{
	pid_t p;

	mkdir("/proc", 0755);
	mkdir("/sys", 0755);
	mkdir("/dev", 0755);
	mount("proc", "/proc", "proc", 0, NULL);
	mount("sysfs", "/sys", "sysfs", 0, NULL);
	mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);

	p = fork();
	if (p == 0)
		logger();

	execv("/init.real", argv);
	return 127;
}
