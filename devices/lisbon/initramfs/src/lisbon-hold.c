// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * lisbon-hold - waits until the power key or a finger on the touch screen
 * is held for some time (charger mode: "go on starting into the full system").
 *
 *   lisbon-hold [-k seconds] [-f seconds] [-t timeout]
 *     -k  hold time of the power key (KEY_POWER), default 2 s
 *     -f  hold time of a finger (touch, ABS_MT_TRACKING_ID/BTN_TOUCH), default 3 s
 *     -t  time limit in s, 0 = none (default)
 *
 * Prints "power" or "touch" and returns 0 when held; 1 on the time limit; 2 without fitting
 * input devices (searches again every 5 s). Only reads, writes nothing to the devices.
 */
#include <dirent.h>
#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#define MAXDEV 16
#define SLOTS 16
#define BITS_PER_LONG (sizeof(long) * 8)
#define NLONGS(x) (((x) + BITS_PER_LONG - 1) / BITS_PER_LONG)
#define TEST(bit, arr) ((arr[(bit) / BITS_PER_LONG] >> ((bit) % BITS_PER_LONG)) & 1)

struct dev {
	int fd;
	int is_key, is_touch;
	int slot;
	int ids[SLOTS];
	int btn_touch;
};

static double now(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}

static int scan(struct dev *d)
{
	DIR *dir = opendir("/dev/input");
	struct dirent *e;
	int n = 0;

	if (!dir)
		return 0;
	while ((e = readdir(dir)) && n < MAXDEV) {
		unsigned long evb[NLONGS(EV_MAX + 1)] = { 0 }, keyb[NLONGS(KEY_MAX + 1)] = { 0 },
			      absb[NLONGS(ABS_MAX + 1)] = { 0 };
		char path[300];
		int fd, i;

		if (strncmp(e->d_name, "event", 5))
			continue;
		snprintf(path, sizeof(path), "/dev/input/%s", e->d_name);
		fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
		if (fd < 0)
			continue;
		ioctl(fd, EVIOCGBIT(0, sizeof(evb)), evb);
		if (TEST(EV_KEY, evb))
			ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(keyb)), keyb);
		if (TEST(EV_ABS, evb))
			ioctl(fd, EVIOCGBIT(EV_ABS, sizeof(absb)), absb);
		memset(&d[n], 0, sizeof(d[n]));
		d[n].fd = fd;
		d[n].is_key = TEST(EV_KEY, evb) && TEST(KEY_POWER, keyb);
		d[n].is_touch = TEST(EV_ABS, evb) && (TEST(ABS_MT_TRACKING_ID, absb) ||
						      (TEST(EV_KEY, evb) && TEST(BTN_TOUCH, keyb)));
		for (i = 0; i < SLOTS; i++)
			d[n].ids[i] = -1;
		if (d[n].is_key || d[n].is_touch)
			n++;
		else
			close(fd);
	}
	closedir(dir);
	return n;
}

static int touching(const struct dev *d)
{
	int i;

	if (d->btn_touch)
		return 1;
	for (i = 0; i < SLOTS; i++)
		if (d->ids[i] >= 0)
			return 1;
	return 0;
}

int main(int argc, char **argv)
{
	double hold_key = 2, hold_touch = 3, timeout = 0, start = now(), key_since = 0, touch_since = 0;
	struct dev d[MAXDEV];
	struct pollfd p[MAXDEV];
	int n = 0, c, i;

	while ((c = getopt(argc, argv, "k:f:t:")) != -1) {
		switch (c) {
		case 'k': hold_key = atof(optarg); break;
		case 'f': hold_touch = atof(optarg); break;
		case 't': timeout = atof(optarg); break;
		default:
			fprintf(stderr, "Aufruf: %s [-k s] [-f s] [-t s]\n", argv[0]);
			return 2;
		}
	}
	for (;;) {
		double t = now();

		if (timeout > 0 && t - start >= timeout)
			return 1;
		if (!n) {
			n = scan(d);
			if (!n) {
				sleep(5);
				continue;
			}
			for (i = 0; i < n; i++) {
				p[i].fd = d[i].fd;
				p[i].events = POLLIN;
			}
		}
		poll(p, n, 200);
		for (i = 0; i < n; i++) {
			struct input_event ev[64];
			ssize_t r;
			int k;

			if (!(p[i].revents & POLLIN))
				continue;
			r = read(d[i].fd, ev, sizeof(ev));
			for (k = 0; r > 0 && k < (int)(r / sizeof(ev[0])); k++) {
				if (ev[k].type == EV_KEY && ev[k].code == KEY_POWER && d[i].is_key)
					key_since = ev[k].value ? (key_since ? key_since : now()) : 0;
				else if (ev[k].type == EV_KEY && ev[k].code == BTN_TOUCH)
					d[i].btn_touch = ev[k].value;
				else if (ev[k].type == EV_ABS && ev[k].code == ABS_MT_SLOT)
					d[i].slot = ev[k].value;
				else if (ev[k].type == EV_ABS && ev[k].code == ABS_MT_TRACKING_ID &&
					 d[i].slot >= 0 && d[i].slot < SLOTS)
					d[i].ids[d[i].slot] = ev[k].value;
			}
		}
		t = now();
		c = 0;
		for (i = 0; i < n; i++)
			c |= d[i].is_touch && touching(&d[i]);
		touch_since = c ? (touch_since ? touch_since : t) : 0;
		if (key_since && t - key_since >= hold_key) {
			puts("power");
			return 0;
		}
		if (touch_since && t - touch_since >= hold_touch) {
			puts("touch");
			return 0;
		}
	}
}
