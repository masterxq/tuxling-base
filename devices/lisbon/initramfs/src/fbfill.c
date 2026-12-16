// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * fbfill - writes test patterns directly into the frame buffer set up by lk (through /dev/mem),
 * independent of simpledrm. This shows without a display driver and on all
 * three pages of lk whether and which page the panel shows.
 *
 * Tool for use by hand: write() to /dev/mem does not work on arm64,
 * mmap is untested.
 *
 * Geometry of lk (measured on the device): base 0x78230000, pages of 1088 x 2464 pixels
 * (page distance 1088*2464*4 bytes), visible in them 1080 x 2460 with 4320 bytes per line, 32 bpp,
 * byte order B,G,R,A; lk shows page 1 (0x78c6a000). Can be overridden through the environment:
 *   FB_BASE FB_W FB_H FB_STRIDE FB_PAGESZ FB_PAGES
 *
 * Usage:
 *   fbfill solid RRGGBB [first_page]    all pages from first_page on in one colour
 *   fbfill ident [first_page]           page n: colour n (0 red, 1 green, 2 blue) with n+1 wide
 *                                       white horizontal bars -> a camera can tell the scanned page
 *   fbfill bars [first_page]            four vertical bars red/green/blue/white
 *   fbfill info                         only print the geometry
 */
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

static unsigned long env(const char *n, unsigned long d)
{
	const char *v = getenv(n);
	return v ? strtoul(v, NULL, 0) : d;
}

static inline uint32_t px(uint32_t rgb)
{
	/* little endian 0xAARRGGBB -> Bytes B,G,R,A */
	return 0xff000000u | rgb;
}

int main(int argc, char **argv)
{
	unsigned long base = env("FB_BASE", 0x78230000);
	unsigned long w = env("FB_W", 1080), h = env("FB_H", 2460);
	unsigned long stride = env("FB_STRIDE", 4320), pages = env("FB_PAGES", 3);
	unsigned long pagesz = env("FB_PAGESZ", 1088UL * 2464 * 4), len = pagesz * pages;
	const char *cmd = argc > 1 ? argv[1] : "info";
	unsigned long first = 0;
	uint32_t color = 0;

	if (!strcmp(cmd, "solid")) {
		if (argc < 3)
			return 2;
		color = strtoul(argv[2], NULL, 16);
		first = argc > 3 ? strtoul(argv[3], NULL, 0) : 0;
	} else if (argc > 2) {
		first = strtoul(argv[2], NULL, 0);
	}
	printf("fbfill: base=%#lx %lux%lu stride=%lu pages=%lu cmd=%s first=%lu\n",
	       base, w, h, stride, pages, cmd, first);
	if (!strcmp(cmd, "info"))
		return 0;

	int fd = open("/dev/mem", O_RDWR | O_SYNC);
	if (fd < 0) {
		perror("fbfill: /dev/mem");
		return 1;
	}
	uint8_t *fb = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, base);
	if (fb == MAP_FAILED) {
		perror("fbfill: mmap");
		return 1;
	}
	static const uint32_t pc[3] = { 0xff0000, 0x00ff00, 0x0000ff };
	static const uint32_t bc[4] = { 0xff0000, 0x00ff00, 0x0000ff, 0xffffff };

	for (unsigned long p = first; p < pages; p++) {
		for (unsigned long y = 0; y < h; y++) {
			uint32_t *row = (uint32_t *)(fb + p * pagesz + y * stride);
			for (unsigned long x = 0; x < w; x++) {
				uint32_t c;
				if (!strcmp(cmd, "solid")) {
					c = color;
				} else if (!strcmp(cmd, "bars")) {
					c = bc[x * 4 / w];
				} else { /* ident */
					unsigned long band = h / 16;	/* white bars of 1/16 of the height each */
					unsigned long k = y / band;
					c = (k % 2 == 1 && k / 2 < p % 3 + 1) ? 0xffffff : pc[p % 3];
				}
				row[x] = px(c);
			}
		}
	}
	munmap(fb, len);
	close(fd);
	return 0;
}
