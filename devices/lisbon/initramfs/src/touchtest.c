// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * touchtest - touch test tool for the lisbon initramfs.
 *
 *   touchtest [-t seconds] [-n part of the name] [-q]
 *
 * Looks for the input device (default: name contains "ILITEK"), counts multitouch reports,
 * prints coordinates (stdout, and at most twice a second as "LISBON-ML step=touch-ev" to
 * /dev/kmsg) and paints every finger as a coloured square into /dev/fb0 (if present).
 * Ends after -t seconds (0 = never) with a summary "step=touch-summary".
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/fb.h>
#include <linux/input.h>
#include <poll.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define SLOTS 10

static int kmsg = -1;

static double now(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}

static void klog(const char *fmt, ...)
{
	char buf[256];
	va_list ap;
	int n;

	n = snprintf(buf, sizeof(buf), "LISBON-ML ");
	va_start(ap, fmt);
	n += vsnprintf(buf + n, sizeof(buf) - n, fmt, ap);
	va_end(ap);
	if (n >= (int)sizeof(buf))
		n = sizeof(buf) - 1;
	printf("%s\n", buf);
	fflush(stdout);
	if (kmsg >= 0)
		(void)!write(kmsg, buf, n);
}

static int find_dev(const char *part, char *path, size_t len, char *name, size_t nlen)
{
	DIR *d = opendir("/dev/input");
	struct dirent *e;
	int fd;

	if (!d)
		return -1;
	while ((e = readdir(d))) {
		if (strncmp(e->d_name, "event", 5))
			continue;
		snprintf(path, len, "/dev/input/%s", e->d_name);
		fd = open(path, O_RDONLY | O_NONBLOCK);
		if (fd < 0)
			continue;
		name[0] = 0;
		ioctl(fd, EVIOCGNAME(nlen), name);
		if (strstr(name, part)) {
			closedir(d);
			return fd;
		}
		close(fd);
	}
	closedir(d);
	return -1;
}

struct fb {
	uint8_t *mem;
	unsigned int w, h, stride, bpp;
};

static int fb_open(struct fb *fb)
{
	struct fb_var_screeninfo v;
	struct fb_fix_screeninfo f;
	int fd = open("/dev/fb0", O_RDWR);

	if (fd < 0)
		return -1;
	if (ioctl(fd, FBIOGET_VSCREENINFO, &v) || ioctl(fd, FBIOGET_FSCREENINFO, &f)) {
		close(fd);
		return -1;
	}
	fb->w = v.xres;
	fb->h = v.yres;
	fb->stride = f.line_length;
	fb->bpp = v.bits_per_pixel;
	fb->mem = mmap(NULL, (size_t)f.line_length * v.yres, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	close(fd);
	if (fb->mem == MAP_FAILED || fb->bpp != 32) {
		fb->mem = NULL;
		return -1;
	}
	return 0;
}

static void fb_box(struct fb *fb, int x, int y, uint32_t col)
{
	int i, j;

	if (!fb->mem)
		return;
	for (j = y - 6; j <= y + 6; j++) {
		if (j < 0 || j >= (int)fb->h)
			continue;
		for (i = x - 6; i <= x + 6; i++) {
			if (i < 0 || i >= (int)fb->w)
				continue;
			*(uint32_t *)(fb->mem + (size_t)j * fb->stride + i * 4) = col;
		}
	}
}

int main(int argc, char **argv)
{
	static const uint32_t colors[SLOTS] = {
		0xffff0000, 0xff00ff00, 0xff0000ff, 0xffffff00, 0xffff00ff,
		0xff00ffff, 0xffffffff, 0xffff8000, 0xff80ff00, 0xff0080ff,
	};
	const char *part = "ILITEK";
	int timeout = 0, quiet = 0, opt, fd, slot = 0, i;
	int x[SLOTS], y[SLOTS], id[SLOTS];
	long reports = 0, downs = 0, events = 0;
	int minx = 1 << 30, miny = 1 << 30, maxx = -1, maxy = -1, maxfingers = 0;
	char path[64], name[128];
	struct input_absinfo ax, ay;
	struct fb fb = { 0 };
	double t0, tlast = 0;

	while ((opt = getopt(argc, argv, "t:n:q")) != -1) {
		switch (opt) {
		case 't': timeout = atoi(optarg); break;
		case 'n': part = optarg; break;
		case 'q': quiet = 1; break;
		default:
			fprintf(stderr, "usage: %s [-t sekunden] [-n name] [-q]\n", argv[0]);
			return 2;
		}
	}
	kmsg = open("/dev/kmsg", O_WRONLY);

	fd = find_dev(part, path, sizeof(path), name, sizeof(name));
	if (fd < 0) {
		klog("step=touch-test FEHLER kein Eingabegeraet mit '%s'", part);
		return 1;
	}
	memset(&ax, 0, sizeof(ax));
	memset(&ay, 0, sizeof(ay));
	ioctl(fd, EVIOCGABS(ABS_MT_POSITION_X), &ax);
	ioctl(fd, EVIOCGABS(ABS_MT_POSITION_Y), &ay);
	fb_open(&fb);
	klog("step=touch-test dev=%s name=\"%s\" x=%d..%d y=%d..%d fb=%s",
	     path, name, ax.minimum, ax.maximum, ay.minimum, ay.maximum,
	     fb.mem ? "ja" : "nein");

	for (i = 0; i < SLOTS; i++)
		id[i] = -1, x[i] = y[i] = 0;
	t0 = now();

	for (;;) {
		struct pollfd p = { .fd = fd, .events = POLLIN };
		struct input_event ev[64];
		ssize_t n;
		int k;

		if (timeout && now() - t0 > timeout)
			break;
		if (poll(&p, 1, 500) <= 0)
			continue;
		n = read(fd, ev, sizeof(ev));
		if (n < 0) {
			if (errno == EAGAIN)
				continue;
			klog("step=touch-test FEHLER read %s", strerror(errno));
			return 1;
		}
		for (k = 0; k < n / (ssize_t)sizeof(ev[0]); k++) {
			struct input_event *e = &ev[k];

			events++;
			if (e->type == EV_ABS) {
				switch (e->code) {
				case ABS_MT_SLOT:
					slot = (e->value >= 0 && e->value < SLOTS) ? e->value : 0;
					break;
				case ABS_MT_TRACKING_ID:
					if (e->value >= 0 && id[slot] < 0)
						downs++;
					id[slot] = e->value;
					break;
				case ABS_MT_POSITION_X:
					x[slot] = e->value;
					break;
				case ABS_MT_POSITION_Y:
					y[slot] = e->value;
					break;
				}
			} else if (e->type == EV_SYN && e->code == SYN_REPORT) {
				int fingers = 0, s0 = -1;

				reports++;
				for (i = 0; i < SLOTS; i++) {
					if (id[i] < 0)
						continue;
					fingers++;
					if (s0 < 0)
						s0 = i;
					if (x[i] < minx) minx = x[i];
					if (y[i] < miny) miny = y[i];
					if (x[i] > maxx) maxx = x[i];
					if (y[i] > maxy) maxy = y[i];
					if (fb.mem && ax.maximum > 0 && ay.maximum > 0)
						fb_box(&fb, (long)x[i] * (fb.w - 1) / ax.maximum,
						       (long)y[i] * (fb.h - 1) / ay.maximum, colors[i]);
				}
				if (fingers > maxfingers)
					maxfingers = fingers;
				if (!quiet && s0 >= 0 && now() - tlast > 0.5) {
					tlast = now();
					klog("step=touch-ev n=%ld finger=%d slot%d x=%d y=%d", reports,
					     fingers, s0, x[s0], y[s0]);
				}
			}
		}
	}

	klog("step=touch-summary berichte=%ld beruehrungen=%ld events=%ld max_finger=%d x=%d..%d y=%d..%d",
	     reports, downs, events, maxfingers, maxx < 0 ? 0 : minx, maxx, maxy < 0 ? 0 : miny, maxy);
	return 0;
}
