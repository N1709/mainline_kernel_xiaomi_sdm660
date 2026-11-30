// whyred mainline diagnostic init: probe, log persistence, two alternating pages.
#define _GNU_SOURCE
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <dirent.h>
#include <errno.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <linux/fb.h>

#define KLOG_MAX (1024 * 1024)
#define PAGE1_MAX (64 * 1024)
#define PAGE2_MAX (64 * 1024)

static char klog[KLOG_MAX];
static char usb_copy[KLOG_MAX];
static int fails;
static int con_fd;
static int gs_fd = -1;
static char saved_where[256];

static int cap_pipe[2];
static int cap_on;

static void cap_begin(void)
{
	if (pipe(cap_pipe))
		return;
	fflush(stdout);
	if (dup2(cap_pipe[1], 1) < 0) {
		close(cap_pipe[0]);
		close(cap_pipe[1]);
		return;
	}
	close(cap_pipe[1]);
	cap_on = 1;
}

static char *cap_end(size_t *len)
{
	size_t cap = 8192, n = 0;
	char *buf = malloc(cap);

	if (len)
		*len = 0;
	if (!buf)
		return NULL;
	if (!cap_on) {
		buf[0] = 0;
		return buf;
	}
	fflush(stdout);
	dup2(con_fd, 1);
	cap_on = 0;
	for (;;) {
		ssize_t r;

		if (n == cap) {
			cap *= 2;
			buf = realloc(buf, cap);
			if (!buf)
				return NULL;
		}
		r = read(cap_pipe[0], buf + n, cap - n);
		if (r <= 0)
			break;
		n += r;
	}
	close(cap_pipe[0]);
	if (n == cap)
		buf = realloc(buf, cap + 1);
	buf[n] = 0;
	if (len)
		*len = n;
	return buf;
}

static void line(const char *tag, const char *fmt, ...)
{
	va_list ap;

	printf("[%s] ", tag);
	va_start(ap, fmt);
	vprintf(fmt, ap);
	va_end(ap);
	putchar('\n');
}

static void ok(const char *name, int good, const char *detail)
{
	line(good ? " OK " : "FAIL", "%s%s%s", name, detail ? " : " : "",
	     detail ? detail : "");
	if (!good)
		fails++;
}

static void note(const char *name, const char *detail)
{
	line("INFO", "%s : %s", name, detail ? detail : "");
}

static int readfile(const char *path, char *buf, size_t n)
{
	int fd = open(path, O_RDONLY);
	ssize_t r;

	if (fd < 0)
		return -1;
	r = read(fd, buf, n - 1);
	close(fd);
	if (r < 0)
		return -1;
	buf[r] = 0;
	while (r > 0 && (buf[r - 1] == '\n' || buf[r - 1] == 0))
		buf[--r] = 0;
	return (int)r;
}

static int writefile(const char *path, const char *val)
{
	int fd = open(path, O_WRONLY);
	size_t len = strlen(val);
	ssize_t r;

	if (fd < 0)
		return -1;
	r = write(fd, val, len);
	close(fd);
	return r == (ssize_t)len ? 0 : -1;
}

static int write_all(int fd, const char *buf, size_t len)
{
	size_t off = 0;

	while (off < len) {
		ssize_t r = write(fd, buf + off, len - off);

		if (r < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		off += r;
	}
	return 0;
}

/* Read the whole kernel ring buffer (SYSLOG_ACTION_READ_ALL). */
static int grab_klog(void)
{
	long n = syscall(SYS_syslog, 3, klog, KLOG_MAX - 1);

	if (n < 0)
		return -1;
	klog[n] = 0;
	return (int)n;
}

static int save_to_mount(const char *text, size_t len)
{
	int fd = open("/mnt/whyred-klog.txt", O_WRONLY | O_CREAT | O_TRUNC, 0644);

	if (fd < 0)
		return -1;
	if (write_all(fd, text, len)) {
		close(fd);
		return -1;
	}
	fsync(fd);
	close(fd);
	sync();
	return 0;
}

static int try_mount_write(const char *dev, const char *text, size_t len)
{
	static const char *const types[] = { "vfat", "exfat", "ext4", "f2fs" };
	size_t i;

	for (i = 0; i < sizeof(types) / sizeof(types[0]); i++) {
		if (mount(dev, "/mnt", types[i], 0, NULL) == 0) {
			int r = save_to_mount(text, len);

			sync();
			umount2("/mnt", MNT_DETACH);
			if (r == 0)
				return 0;
		}
	}
	return -1;
}

static int find_partition(const char *want, char *out, size_t n)
{
	DIR *d = opendir("/sys/class/block");
	struct dirent *de;

	if (!d)
		return -1;
	while ((de = readdir(d))) {
		char p[256], u[768], name[64], *k, *e;

		if (strncmp(de->d_name, "mmcblk", 6))
			continue;
		snprintf(p, sizeof(p), "/sys/class/block/%s/uevent",
			 de->d_name);
		if (readfile(p, u, sizeof(u)) <= 0)
			continue;
		k = strstr(u, "PARTNAME=");
		if (!k)
			continue;
		k += strlen("PARTNAME=");
		e = strchr(k, '\n');
		if (e)
			*e = 0;
		snprintf(name, sizeof(name), "%s", k);
		if (!strcmp(name, want)) {
			snprintf(out, n, "/dev/%s", de->d_name);
			closedir(d);
			return 0;
		}
	}
	closedir(d);
	return -1;
}

static int find_removable(char *out, size_t n)
{
	DIR *d = opendir("/sys/block");
	struct dirent *de;

	if (!d)
		return -1;
	while ((de = readdir(d))) {
		char p[256], v[16];

		if (strncmp(de->d_name, "mmcblk", 6))
			continue;
		snprintf(p, sizeof(p), "/sys/block/%s/removable", de->d_name);
		if (readfile(p, v, sizeof(v)) > 0 && v[0] == '1') {
			snprintf(out, n, "/dev/%s", de->d_name);
			closedir(d);
			return 0;
		}
	}
	closedir(d);
	return -1;
}

/* SD card first: only a removable device is ever written. */
static int save_sd(const char *text, size_t len)
{
	char disk[64];
	int i;

	if (find_removable(disk, sizeof(disk)))
		return 0;
	mkdir("/mnt", 0755);
	for (i = 1; i <= 4; i++) {
		char dev[96];

		snprintf(dev, sizeof(dev), "%sp%d", disk, i);
		if (access(dev, F_OK))
			continue;
		if (try_mount_write(dev, text, len) == 0) {
			snprintf(saved_where, sizeof(saved_where),
				 "SD %s:/whyred-klog.txt", dev);
			return 1;
		}
	}
	if (try_mount_write(disk, text, len) == 0) {
		snprintf(saved_where, sizeof(saved_where),
			 "SD %s:/whyred-klog.txt", disk);
		return 1;
	}
	return 0;
}

static int copy_raw(const char *src, const char *dst, size_t max)
{
	char buf[65536];
	size_t total = 0;
	ssize_t r;
	int in, out;

	in = open(src, O_RDONLY);
	if (in < 0)
		return -1;
	out = open(dst, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (out < 0) {
		close(in);
		return -1;
	}
	while (total < max && (r = read(in, buf, sizeof(buf))) > 0) {
		if (write_all(out, buf, r)) {
			close(in);
			close(out);
			return -1;
		}
		total += r;
	}
	fsync(out);
	close(out);
	close(in);
	return 0;
}

static int write_text(const char *path, const char *text, size_t len)
{
	int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);

	if (fd < 0)
		return -1;
	if (write_all(fd, text, len)) {
		close(fd);
		return -1;
	}
	close(fd);
	return 0;
}

/*
 * The kernel keeps the console of the previous boot in ramoops.  Copy it
 * before anything else can overwrite it: this is how the Android boot
 * failure is captured without a working USB gadget.
 */
static void dump_pstore(const char *mnt)
{
	DIR *d = opendir("/sys/fs/pstore");
	struct dirent *de;

	if (!d)
		return;
	while ((de = readdir(d))) {
		char src[256], dst[256];

		if (de->d_name[0] == '.')
			continue;
		snprintf(src, sizeof(src), "/sys/fs/pstore/%s", de->d_name);
		snprintf(dst, sizeof(dst), "%s/pstore-%s", mnt, de->d_name);
		copy_raw(src, dst, 4 << 20);
	}
	closedir(d);
}

static void dump_dir(const char *dir, const char *dst)
{
	DIR *d = opendir(dir);
	struct dirent *de;
	char buf[8192];
	size_t n = 0;

	if (!d) {
		write_text(dst, "missing\n", 8);
		return;
	}
	while ((de = readdir(d)) && n + 300 < sizeof(buf))
		n += snprintf(buf + n, sizeof(buf) - n, "%s\n", de->d_name);
	closedir(d);
	write_text(dst, buf, n);
}

/* The installed Android version decides which ramdisk can boot it. */
static void dump_android(const char *mnt)
{
	static const char *const parts[] = { "system", "vendor" };
	size_t i;

	mkdir("/rom", 0755);
	for (i = 0; i < sizeof(parts) / sizeof(parts[0]); i++) {
		char dev[64], p[128], dst[256], buf[16384];
		const char *prop = "/rom/build.prop";
		int n;

		if (find_partition(parts[i], dev, sizeof(dev)))
			continue;
		if (mount(dev, "/rom", "ext4", MS_RDONLY, NULL))
			continue;
		if (access(prop, F_OK))
			prop = "/rom/system/build.prop";
		n = readfile(prop, buf, sizeof(buf));
		if (n > 0) {
			snprintf(dst, sizeof(dst), "%s/%s-build.prop", mnt,
				 parts[i]);
			write_text(dst, buf, n);
		}
		snprintf(p, sizeof(p), "/rom/etc/init/hw");
		snprintf(dst, sizeof(dst), "%s/%s-init-hw.txt", mnt, parts[i]);
		dump_dir(p, dst);
		snprintf(p, sizeof(p), "/rom/etc/init");
		snprintf(dst, sizeof(dst), "%s/%s-init.txt", mnt, parts[i]);
		dump_dir(p, dst);
		umount2("/rom", MNT_DETACH);
	}
}

/* Cache partition is expendable; only the partition named "cache" is used. */
static int save_cache(const char *text, size_t len)
{
	char dev[64] = "", boot[64] = "";
	int ret = 0;

	if (find_partition("cache", dev, sizeof(dev)))
		return 0;
	mkdir("/mnt", 0755);
	if (mount(dev, "/mnt", "ext4", 0, NULL)) {
		int e = errno;

		line("WARN", "cache mount %s failed: %s", dev, strerror(e));
		if (mount(dev, "/mnt", "f2fs", 0, NULL))
			return 0;
	}
	if (save_to_mount(text, len) == 0) {
		if (!find_partition("boot", boot, sizeof(boot)))
			copy_raw(boot, "/mnt/boot-stock.img", 64 << 20);
		{
			char cbuf[1024];
			int n = readfile("/proc/cmdline", cbuf, sizeof(cbuf));

			if (n > 0)
				write_text("/mnt/cmdline.txt", cbuf, n);
		}
		dump_pstore("/mnt");
		dump_android("/mnt");
		ret = 1;
		snprintf(saved_where, sizeof(saved_where),
			 "cache %s:/whyred-klog.txt", dev);
	}
	sync();
	umount2("/mnt", MNT_DETACH);
	return ret;
}

/*
 * Last resort: cache may not hold a filesystem at all (mount failed above).
 * The partition is expendable, so stream the log to it raw.  OrangeFox can
 * read it back with dd, no filesystem needed.
 */
static int save_cache_raw(const char *text, size_t len)
{
	char dev[64] = "", hdr[512];
	int fd;

	if (find_partition("cache", dev, sizeof(dev)))
		return 0;
	fd = open(dev, O_WRONLY | O_SYNC);
	if (fd < 0)
		return 0;
	memset(hdr, 0, sizeof(hdr));
	memcpy(hdr, "WYREDLOG", 8);
	if (write_all(fd, hdr, sizeof(hdr)) || write_all(fd, text, len)) {
		close(fd);
		return 0;
	}
	fsync(fd);
	close(fd);
	snprintf(saved_where, sizeof(saved_where), "cache raw %s", dev);
	return 1;
}

static void usb_step(const char *step, int rc)
{
	line("USB", "%s : rc=%d errno=%d (%s)", step, rc, errno,
	     strerror(errno));
}

/* Best-effort USB CDC-ACM gadget; laptop reads /dev/ttyACM0. */
static int usb_gadget_up(void)
{
	char udc[64] = "";
	DIR *d = opendir("/sys/class/udc");
	struct dirent *de;
	int rc;

	if (!d) {
		usb_step("opendir udc", -1);
		return -1;
	}
	while ((de = readdir(d)))
		if (de->d_name[0] != '.') {
			snprintf(udc, sizeof(udc), "%s", de->d_name);
			break;
		}
	closedir(d);
	if (!udc[0]) {
		usb_step("find udc", -1);
		return -1;
	}

	rc = mkdir("/sys/kernel/config", 0755);
	usb_step("mkdir config", rc);
	rc = mount("configfs", "/sys/kernel/config", "configfs", 0, NULL);
	usb_step("mount configfs", rc);

	/* A stale binding from an earlier run would make bind fail EBUSY. */
	writefile("/sys/kernel/config/usb_gadget/g1/UDC", "\n");
	rc = mkdir("/sys/kernel/config/usb_gadget/g1", 0755);
	usb_step("gadget g1", rc);
	if (rc && errno != EEXIST)
		return -1;
	rc = writefile("/sys/kernel/config/usb_gadget/g1/idVendor", "0x18d1");
	usb_step("idVendor", rc);
	rc = writefile("/sys/kernel/config/usb_gadget/g1/idProduct", "0x4ee7");
	usb_step("idProduct", rc);
	rc = mkdir("/sys/kernel/config/usb_gadget/g1/strings/0x409", 0755);
	usb_step("strings", rc);
	rc = writefile("/sys/kernel/config/usb_gadget/g1/strings/0x409/serialnumber",
		       "whyred-mainline");
	usb_step("serial", rc);
	rc = mkdir("/sys/kernel/config/usb_gadget/g1/configs/c.1", 0755);
	usb_step("config c.1", rc);
	rc = mkdir("/sys/kernel/config/usb_gadget/g1/functions/acm.usb0", 0755);
	usb_step("acm function", rc);
	rc = symlink("../../functions/acm.usb0",
		     "/sys/kernel/config/usb_gadget/g1/configs/c.1/acm.usb0");
	usb_step("link acm", rc);
	rc = writefile("/sys/kernel/config/usb_gadget/g1/UDC", udc);
	usb_step("bind UDC", rc);
	{
		char p[128], st[64] = "?";

		snprintf(p, sizeof(p), "/sys/class/udc/%s/state", udc);
		if (readfile(p, st, sizeof(st)) > 0)
			line("USB", "udc state : %s", st);
	}

	sleep(1);
	gs_fd = open("/dev/ttyGS0", O_RDWR | O_NONBLOCK);
	usb_step("open ttyGS0", gs_fd < 0 ? -1 : 0);
	return gs_fd >= 0 ? 0 : -1;
}

#define RING_LINES 16

static void print_filtered(void)
{
	static const char *const keys[] = {
		"mmc", "sdhci", "regulator", "defer", "rmi4", "i2c",
		"dwc3", "udc", "panel", "td4310", "msm", "drm",
		"backlight", "usb",
	};
	static const char *const skip[] = {
		"simpledrm", "simple-framebuffer", "Fixed dependency",
		"reserved mem",
	};
	char *ring[RING_LINES] = { 0 };
	char *save = NULL, *ln = strtok_r(klog, "\n", &save);
	int n = 0, i;

	while (ln) {
		int match = 0, bad = 0;

		for (i = 0; i < (int)(sizeof(keys) / sizeof(keys[0])); i++)
			if (strstr(ln, keys[i]))
				match = 1;
		for (i = 0; i < (int)(sizeof(skip) / sizeof(skip[0])); i++)
			if (strstr(ln, skip[i]))
				bad = 1;
		if (match && !bad) {
			free(ring[n % RING_LINES]);
			ring[n % RING_LINES] = strndup(ln, 180);
			n++;
		}
		ln = strtok_r(NULL, "\n", &save);
	}

	int count = n < RING_LINES ? n : RING_LINES;
	int start = n - count;

	for (i = 0; i < count; i++) {
		puts(ring[(start + i) % RING_LINES]);
		free(ring[(start + i) % RING_LINES]);
	}
	printf("--- %d of %d matched lines ---\n", count, n);
}

static void show_page(const char *text)
{
	printf("\033[2J\033[H");
	fputs(text, stdout);
	fflush(stdout);
}

/* Full GPT name -> device map; the Android fstab needs the real numbers. */static void list_partitions(void)
{
	DIR *d = opendir("/sys/class/block");
	struct dirent *de;

	if (!d)
		return;
	while ((de = readdir(d))) {
		char p[256], u[768], name[64] = "";
		char *k, *e;
		unsigned long long sectors = 0;

		if (strncmp(de->d_name, "mmcblk", 6))
			continue;
		snprintf(p, sizeof(p), "/sys/class/block/%s/uevent",
			 de->d_name);
		if (readfile(p, u, sizeof(u)) <= 0)
			continue;
		k = strstr(u, "PARTNAME=");
		if (k) {
			k += strlen("PARTNAME=");
			e = strchr(k, '\n');
			if (e)
				*e = 0;
			snprintf(name, sizeof(name), "%s", k);
		}
		snprintf(p, sizeof(p), "/sys/class/block/%s/size",
			 de->d_name);
		if (readfile(p, u, sizeof(u)) > 0)
			sectors = strtoull(u, NULL, 10);
		line("INFO", "blk %s %s %.1f MiB", de->d_name,
		     name[0] ? name : "-", sectors * 512.0 / (1 << 20));
	}
	closedir(d);
}

/*
 * Print the end of the previous boot's console (ramoops).  The phone can be
 * photographed right here, so a failed Android boot explains itself.
 */
static void pstore_tail(void)
{
	static const char *const paths[] = {
		"/sys/fs/pstore/console-ramoops-0",
		"/sys/fs/pstore/console-ramoops",
	};
	size_t i;

	for (i = 0; i < sizeof(paths) / sizeof(paths[0]); i++) {
		char *buf = malloc(2 << 20);
		char *p, *end;
		int n, lines = 0;

		if (!buf)
			return;
		n = readfile(paths[i], buf, 2 << 20);
		if (n <= 0) {
			free(buf);
			continue;
		}
		end = buf + n;
		p = end;
		while (p > buf && lines < 24) {
			p--;
			if (*p == '\n')
				lines++;
		}
		printf("\n--- previous boot console tail (%s) ---\n",
		       paths[i]);
		fwrite(p, 1, end - p, stdout);
		printf("--- end ---\n");
		free(buf);
		return;
	}
	printf("\n--- pstore: no previous console ---\n");
}

int main(void)
{
	char buf[512];
	char *page1, *page2;
	size_t p1len = 0, p2len = 0;

	con_fd = dup(1);
	mkdir("/proc", 0755);
	mkdir("/sys", 0755);
	mkdir("/dev", 0755);
	mount("proc", "/proc", "proc", 0, NULL);
	mount("sysfs", "/sys", "sysfs", 0, NULL);
	mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);

	/* Let deferred probes finish: eMMC and the PMIC regulators need it. */
	sleep(6);

	cap_begin();
	puts("==============================================");
	puts(" whyred mainline diagnostic");
	puts("==============================================");

	if (readfile("/proc/cmdline", buf, sizeof(buf)) > 0)
		note("cmdline", buf);
	if (readfile("/proc/device-tree/model", buf, sizeof(buf)) > 0)
		note("model", buf);

	{
		static const char *const names[] = {
			"boot", "cache", "system", "vendor", "userdata"
		};
		size_t i;

		for (i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
			char p[64];

			if (!find_partition(names[i], p, sizeof(p)))
				line("INFO", "part %s : %s", names[i], p);
		}
	}
	list_partitions();

	int fb = open("/dev/fb0", O_RDWR);
	if (fb >= 0) {
		struct fb_var_screeninfo vi;

		memset(&vi, 0, sizeof(vi));
		if (ioctl(fb, FBIOGET_VSCREENINFO, &vi) == 0) {
			snprintf(buf, sizeof(buf), "%ux%u %ubpp",
				 vi.xres, vi.yres, vi.bits_per_pixel);
			ok("framebuffer /dev/fb0", vi.xres > 0 && vi.yres > 0, buf);
		} else {
			ok("framebuffer /dev/fb0", 0, strerror(errno));
		}
		close(fb);
	} else {
		ok("framebuffer /dev/fb0", 0, strerror(errno));
	}

	DIR *drm = opendir("/sys/class/drm");
	if (drm) {
		struct dirent *de;

		while ((de = readdir(drm))) {
			char p[256], st[64];

			if (strncmp(de->d_name, "card", 4))
				continue;
			snprintf(p, sizeof(p), "/sys/class/drm/%s/status",
				 de->d_name);
			if (readfile(p, st, sizeof(st)) > 0) {
				snprintf(buf, sizeof(buf), "%s %s", de->d_name, st);
				note("drm", buf);
			}
		}
		closedir(drm);
	}

	int inputs = 0;
	for (int i = 0; i < 16; i++) {
		char p[64], name[128];

		snprintf(p, sizeof(p), "/sys/class/input/input%d/name", i);
		if (readfile(p, name, sizeof(name)) > 0) {
			note("input", name);
			inputs++;
		}
	}
	ok("input devices", inputs > 0, NULL);

	for (int i = 0; i < 2; i++) {
		char p[64];

		snprintf(p, sizeof(p), "/sys/block/mmcblk%d/size", i);
		if (readfile(p, buf, sizeof(buf)) > 0) {
			unsigned long long sectors = strtoull(buf, NULL, 10);

			snprintf(buf, sizeof(buf), "mmcblk%d %.2f GiB",
				 i, sectors * 512.0 / (1024 * 1024 * 1024));
			ok("eMMC/SD", sectors > 0, buf);
		}
	}

	DIR *u = opendir("/sys/class/udc");
	int udcs = 0;
	if (u) {
		struct dirent *de;

		while ((de = readdir(u)))
			if (de->d_name[0] != '.') {
				note("udc", de->d_name);
				udcs++;
			}
		closedir(u);
	}
	ok("USB gadget UDC", udcs > 0, NULL);

	DIR *b = opendir("/sys/class/backlight");
	if (b) {
		struct dirent *de;

		while ((de = readdir(b)))
			if (de->d_name[0] != '.')
				note("backlight", de->d_name);
		closedir(b);
	}

	if (grab_klog() > 0) {
		memcpy(usb_copy, klog, KLOG_MAX);
		ok("kernel log", 1, "ring buffer read");
	} else {
		ok("kernel log", 0, strerror(errno));
		usb_copy[0] = 0;
	}

	saved_where[0] = 0;
	if (save_sd(klog, strlen(klog)))
		ok("log saved", 1, saved_where);
	else if (save_cache(klog, strlen(klog)))
		ok("log saved", 1, saved_where);
	else if (save_cache_raw(klog, strlen(klog)))
		ok("log saved", 1, saved_where);
	else if (usb_gadget_up() == 0) {
		snprintf(saved_where, sizeof(saved_where),
			 "USB serial: host /dev/ttyACM0");
		ok("log saved", 1, saved_where);
	} else {
		line("WARN", "no SD/cache/USB; log shown on screen only");
	}

	printf("==============================================\n");
	printf(" result: %s (%d failures)\n", fails ? "FAIL" : "PASS", fails);
	if (saved_where[0])
		printf(" log: %s\n", saved_where);
	printf(" pages alternate every 20 s\n");
	printf("==============================================\n");
	pstore_tail();
	page1 = cap_end(&p1len);
	if (!page1)
		page1 = "page 1 allocation failed\n";

	cap_begin();
	puts("=== kernel log (filtered) ===");
	print_filtered();
	page2 = cap_end(&p2len);
	if (!page2)
		page2 = "page 2 allocation failed\n";

	for (;;) {
		show_page(page1);
		if (gs_fd >= 0)
			write(gs_fd, usb_copy, strlen(usb_copy));
		sleep(20);
		show_page(page2);
		if (gs_fd >= 0)
			write(gs_fd, usb_copy, strlen(usb_copy));
		sleep(20);
	}
	return 0;
}
