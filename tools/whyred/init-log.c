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

static int partition_by_name(const char *want, char *out, size_t n)
{
	int i;

	for (i = 1; i < 128; i++) {
		char p[128], u[768], *k, *e;
		char name[64];

		snprintf(p, sizeof(p), "/sys/class/block/mmcblk0p%d/uevent", i);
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
			snprintf(out, n, "/dev/mmcblk0p%d", i);
			return 0;
		}
	}
	return -1;
}

/* SD card first: removable and safe. Never touches mmcblk0 userdata. */
static int save_sd(const char *text, size_t len)
{
	int i;

	mkdir("/mnt", 0755);
	for (i = 1; i <= 4; i++) {
		char dev[64];

		snprintf(dev, sizeof(dev), "/dev/mmcblk1p%d", i);
		if (access(dev, F_OK))
			continue;
		if (try_mount_write(dev, text, len) == 0) {
			snprintf(saved_where, sizeof(saved_where),
				 "SD %s:/whyred-klog.txt", dev);
			return 1;
		}
	}
	if (access("/dev/mmcblk1", F_OK) == 0 &&
	    try_mount_write("/dev/mmcblk1", text, len) == 0) {
		snprintf(saved_where, sizeof(saved_where),
			 "SD /dev/mmcblk1:/whyred-klog.txt");
		return 1;
	}
	return 0;
}

/* Cache partition is expendable; only the partition named "cache" is used. */
static int save_cache(const char *text, size_t len)
{
	char dev[64] = "";

	if (partition_by_name("cache", dev, sizeof(dev)))
		return 0;
	mkdir("/mnt", 0755);
	if (try_mount_write(dev, text, len) == 0) {
		snprintf(saved_where, sizeof(saved_where),
			 "cache %s:/whyred-klog.txt", dev);
		return 1;
	}
	return 0;
}

/* Best-effort USB CDC-ACM gadget; laptop reads /dev/ttyACM0. */
static int usb_gadget_up(void)
{
	char udc[64] = "";
	DIR *d = opendir("/sys/class/udc");
	struct dirent *de;

	if (!d)
		return -1;
	while ((de = readdir(d)))
		if (de->d_name[0] != '.') {
			snprintf(udc, sizeof(udc), "%s", de->d_name);
			break;
		}
	closedir(d);
	if (!udc[0])
		return -1;

	mkdir("/sys/kernel/config", 0755);
	mount("configfs", "/sys/kernel/config", "configfs", 0, NULL);

	if (mkdir("/sys/kernel/config/usb_gadget/g1", 0755) && errno != EEXIST)
		return -1;
	writefile("/sys/kernel/config/usb_gadget/g1/idVendor", "0x18d1");
	writefile("/sys/kernel/config/usb_gadget/g1/idProduct", "0x4ee7");
	mkdir("/sys/kernel/config/usb_gadget/g1/strings/0x409", 0755);
	writefile("/sys/kernel/config/usb_gadget/g1/strings/0x409/serialnumber",
		  "whyred-mainline");
	writefile("/sys/kernel/config/usb_gadget/g1/strings/0x409/manufacturer",
		  "whyred");
	writefile("/sys/kernel/config/usb_gadget/g1/strings/0x409/product",
		  "whyred klog");
	mkdir("/sys/kernel/config/usb_gadget/g1/configs/c.1", 0755);
	mkdir("/sys/kernel/config/usb_gadget/g1/functions/acm.usb0", 0755);
	symlink("../../functions/acm.usb0",
		"/sys/kernel/config/usb_gadget/g1/configs/c.1/acm.usb0");

	if (writefile("/sys/kernel/config/usb_gadget/g1/UDC", udc))
		return -1;

	sleep(1);
	gs_fd = open("/dev/ttyGS0", O_RDWR | O_NONBLOCK);
	return gs_fd >= 0 ? 0 : -1;
}

static void print_filtered(void)
{
	static const char *const keys[] = {
		"panel", "td4310", "synaptics", "msm", "drm", "fb0",
		"simple-framebuffer", "EEXIST", "duplicate", "backlight",
		"dsi", "DSI", "regulator", "rmi4",
	};
	char *save = NULL, *ln = strtok_r(klog, "\n", &save);
	int shown = 0;

	while (ln && shown < 20) {
		size_t i;

		for (i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
			if (strstr(ln, keys[i])) {
				puts(ln);
				shown++;
				break;
			}
		}
		ln = strtok_r(NULL, "\n", &save);
	}
	printf("--- %d filtered lines ---\n", shown);
}

static void show_page(const char *text)
{
	printf("\033[2J\033[H");
	fputs(text, stdout);
	fflush(stdout);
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

	cap_begin();
	puts("==============================================");
	puts(" whyred mainline diagnostic");
	puts("==============================================");

	if (readfile("/proc/cmdline", buf, sizeof(buf)) > 0)
		note("cmdline", buf);
	if (readfile("/proc/device-tree/model", buf, sizeof(buf)) > 0)
		note("model", buf);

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
