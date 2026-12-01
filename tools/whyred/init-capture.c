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
#include <sched.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define RAW_MAGIC "WYRCAP01"
#define RAW_MAX (8 << 20)

#define CAP_SYS "/capture-sys"
#define CAP_DEV "/capture-dev"
#define CAP_PROC "/capture-proc"
#define CAP_PSTORE "/capture-pstore"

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
 * ueventd is denied the cold_boot_done_prop set; init then waits for
 * ro.cold_boot_done forever.  This helper was forked before the policy was
 * loaded and stays in the permissive kernel domain, so its property set goes
 * through.  The socket lives on the tmpfs that first-stage init mounts over
 * /dev, hence the plain path; /proc/1/root covers init switching namespaces.
 */
#define PROP_NAME_MAX 32
#define PROP_VALUE_MAX 92
#define PROP_MSG_SETPROP2 0x00020001u

static int prop_errno;
static int prop_path_idx = -1;

static int write_all(int fd, const void *buf, size_t n)
{
	const char *p = buf;
	ssize_t r;

	while (n) {
		r = write(fd, p, n);
		if (r <= 0)
			return -1;
		p += r;
		n -= r;
	}
	return 0;
}

static int read_all(int fd, void *buf, size_t n)
{
	char *p = buf;
	ssize_t r;

	while (n) {
		r = read(fd, p, n);
		if (r <= 0)
			return -1;
		p += r;
		n -= r;
	}
	return 0;
}

static int prop_connect(const char *path)
{
	struct sockaddr_un sa;
	int fd;

	fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0) {
		prop_errno = errno;
		return -1;
	}
	memset(&sa, 0, sizeof(sa));
	sa.sun_family = AF_UNIX;
	snprintf(sa.sun_path, sizeof(sa.sun_path), "%s", path);
	if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
		prop_errno = errno;
		close(fd);
		return -1;
	}
	return fd;
}

static int prop_set(const char *name, const char *value)
{
	static const char *const paths[] = {
		"/dev/socket/property_service",
		CAP_PROC "/1/root/dev/socket/property_service",
	};
	uint32_t u, res;
	char buf[256];
	size_t n = 0, nl = strlen(name), vl = strlen(value);
	size_t i;
	int fd = -1;

	prop_errno = 0;
	prop_path_idx = -1;
	if (nl > PROP_NAME_MAX - 1 || vl > PROP_VALUE_MAX - 1)
		return -1;

	for (i = 0; i < sizeof(paths) / sizeof(paths[0]); i++) {
		fd = prop_connect(paths[i]);
		if (fd >= 0) {
			prop_path_idx = (int)i;
			break;
		}
	}
	if (fd < 0)
		return -3;

	u = PROP_MSG_SETPROP2;
	memcpy(buf + n, &u, 4); n += 4;
	u = nl;
	memcpy(buf + n, &u, 4); n += 4;
	memcpy(buf + n, name, nl); n += nl;
	u = vl;
	memcpy(buf + n, &u, 4); n += 4;
	memcpy(buf + n, value, vl); n += vl;
	if (write_all(fd, buf, n)) {
		close(fd);
		return -4;
	}
	if (read_all(fd, &res, 4)) {
		close(fd);
		return -5;
	}
	close(fd);
	return (int)res;
}

static void setprop_cold_boot(int t)
{
	int r = prop_set("ro.cold_boot_done", "true");

	kmsg("<6>init-capture: prop_set ro.cold_boot_done -> %d errno=%d path=%d at t=%d\n",
	     r, prop_errno, prop_path_idx, t);
}

/*
 * Android's second stage mounts tmpfs on /dev and relies on ueventd to
 * create the device nodes.  On this GSI ueventd never creates the loop
 * nodes, so apexd cannot activate the runtime APEX and zygote dies with
 * status 127.  Create them from the kernel domain, which is permissive.
 * init runs in its own mount namespace, so go through /proc/1/root.
 */
static int make_node(const char *dir, const char *name, mode_t mode,
		     unsigned int maj, unsigned int min)
{
	char p[256];
	struct stat st;

	snprintf(p, sizeof(p), "%s/%s", dir, name);
	if (!stat(p, &st))
		return 0;
	if (mknod(p, mode, makedev(maj, min)) < 0)
		return -errno;
	return 1;
}

static int make_loop_nodes(int t)
{
	const char *dir = CAP_PROC "/1/root/dev";
	char name[16];
	int i, r;

	r = make_node(dir, "loop-control", S_IFCHR | 0600, 10, 237);
	if (r < 0 && r != -EEXIST) {
		kmsg("<6>init-capture: mknod loop-control -> %d at t=%d\n", r, t);
		return r;
	}
	for (i = 0; i < 8; i++) {
		snprintf(name, sizeof(name), "loop%d", i);
		make_node(dir, name, S_IFBLK | 0600, 7, i);
	}
	return 1;
}

/* Same nodes, but after joining init's mount namespace: /dev is init's. */
static int make_loop_nodes_direct(int t)
{
	char name[16];
	int i, r;

	r = make_node("/dev", "loop-control", S_IFCHR | 0600, 10, 237);
	if (r < 0 && r != -EEXIST)
		return r;
	for (i = 0; i < 8; i++) {
		snprintf(name, sizeof(name), "loop%d", i);
		make_node("/dev", name, S_IFBLK | 0600, 7, i);
	}
	(void)t;
	return 1;
}

/* Enter pid 1's mount namespace so /dev and /sys are the live ones. */
static int join_init_mnt(void)
{
	int fd, r, e;

	fd = open("/proc/1/ns/mnt", O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return -errno;
	r = setns(fd, CLONE_NEWNS);
	e = errno;
	close(fd);
	return r ? -e : 0;
}

static int set_permissive_direct(int t)
{
	int fd, r = 0;

	if (t > 300)
		return 0;
	fd = open("/sys/fs/selinux/enforce", O_WRONLY);
	if (fd >= 0) {
		if (write(fd, "0", 1) == 1)
			r = 1;
		close(fd);
	}
	return r;
}

/*
 * The GSI is a user build, so init ignores androidboot.selinux=permissive
 * and forces enforcing.  ueventd is then denied setting ro.cold_boot_done
 * when its coldboot finishes and init waits for that property forever.
 * The kernel domain is permissive, so flip the global switch from the
 * logger until the boot is far enough along.
 */
static int set_permissive(int t)
{
	static int logged;
	const char *p = CAP_PROC "/1/root/sys/fs/selinux/enforce";
	int fd;

	if (t > 120)
		return 0;
	fd = open(p, O_WRONLY);
	if (fd < 0)
		return 0;
	if (write(fd, "0", 1) == 1) {
		if (!logged) {
			logged = 1;
			kmsg("<6>init-capture: selinux permissive at t=%d\n", t);
		}
		close(fd);
		return 1;
	}
	close(fd);
	return 0;
}

/*
 * If the previous boot ended in a panic the phone simply reset and the
 * only copy of the console is the one ramoops keeps in reserved memory.
 * Copy it into the cache log before init.real starts, so the crash is
 * readable from recovery instead of being a silent reboot.
 */
static void dump_pstore(int cfd)
{
	DIR *d;
	struct dirent *de;
	char p[256], buf[4096];
	ssize_t n;
	int fd, wrote = 0;

	if (mount("pstore", CAP_PSTORE, "pstore", 0, NULL))
		return;
	d = opendir(CAP_PSTORE);
	if (!d)
		return;
	while ((de = readdir(d))) {
		if (de->d_name[0] == '.')
			continue;
		snprintf(p, sizeof(p), "%s/%s", CAP_PSTORE, de->d_name);
		fd = open(p, O_RDONLY);
		if (fd < 0)
			continue;
		n = snprintf(buf, sizeof(buf), "\n=== pstore %s ===\n", de->d_name);
		write(cfd, buf, n);
		while ((n = read(fd, buf, sizeof(buf))) > 0)
			write(cfd, buf, n);
		close(fd);
		wrote = 1;
	}
	closedir(d);
	if (wrote)
		write(cfd, "\n=== pstore end ===\n", 20);
}

/*
 * The logger is the only child that survives long enough to matter: it
 * keeps reading /dev/kmsg, joins init's mount namespace and keeps the loop
 * nodes and the global SELinux mode in sync.  Heartbeats go straight to the
 * cache log so a silent death is visible on the next recovery boot.
 */
static void logger(int fd, int kfd)
{
	char buf[8192];
	size_t total = 0;
	ssize_t r;
	time_t start = time(NULL), last = start, last_fix = 0;
	int ns_ok = 0, loops = 0, perm = 0;

	for (;;) {
		time_t now = time(NULL);
		int t = (int)(now - start);

		if (now - last_fix >= 1) {
			int nr;

			last_fix = now;
			nr = join_init_mnt();
			ns_ok = (nr == 0);
			perm = set_permissive_direct(t);
			if (make_loop_nodes_direct(t) > 0)
				loops = 1;
		}

		r = read(kfd, buf, sizeof(buf));
		if (r > 0) {
			if (total + r > RAW_MAX)
				_exit(0);
			if (write_all(fd, buf, r)) {
				/* Never let one bad record block the
				 * heartbeat/fixup path forever. */
				set_permissive_direct(t);
				usleep(50000);
			} else {
				fsync(fd);
				total += r;
			}
		} else if (r < 0 && (errno == EPERM || errno == EACCES)) {
			set_permissive_direct(t);
			usleep(100000);
		} else if (r < 0 && errno != EAGAIN && errno != EINTR) {
			_exit(0);
		} else {
			usleep(100000);
		}

		now = time(NULL);
		if (now - last >= 5) {
			char m[160];
			int n;

			last = now;
			kmsg("<6>init-capture: alive t=%lds loop=%d perm=%d ns=%d\n",
			     (long)(now - start), loops, perm, ns_ok);
			watch((int)(now - start));
			if (now - start >= 20 && now - start <= 40)
				setprop_cold_boot((int)(now - start));
			n = snprintf(m, sizeof(m),
				     "\nINITCAP t=%d loop=%d perm=%d ns=%d\n",
				     (int)(now - start), loops, perm, ns_ok);
			write_all(fd, m, n);
			fsync(fd);
		}
	}
}

static void cleanup(void)
{
	umount2(CAP_SYS, MNT_DETACH);
	umount2(CAP_DEV, MNT_DETACH);
	/* CAP_PROC stays mounted: prop_set may reach init's property socket
	 * through /capture-proc/1/root, and procfs accepts several mounts. */
}

int main(int argc, char **argv)
{
	char dev[64], hdr[512];
	int cfd = -1, kfd = -1, mounted = 0;
	pid_t p;

	mkdir(CAP_SYS, 0755);
	mkdir(CAP_DEV, 0755);
	mkdir(CAP_PROC, 0755);
	mkdir(CAP_PSTORE, 0755);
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

	dump_pstore(cfd);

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
		/* Do not cleanup(): the parent unmounts the private mounts
		 * before exec.  The logger works from the inherited cache,
		 * kmsg and /capture-proc descriptors alone. */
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
