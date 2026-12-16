// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * lisbon-gpt - size of the partition userdata in the GPT of its UFS LU (lisbon, Moto G60s).
 *
 *   lisbon-gpt [--geraet <lu>] zeigen
 *   lisbon-gpt [--geraet <lu>] userdata <bytes> --ja
 *
 * <lu> is the whole logical unit that holds userdata (default: found through /sys/class/block), or an image file
 * of it (tests; block size from LISBON_GPT_BS, default 4096).
 *
 * zeigen prints key=value lines: lu, bs, userdata_start, userdata_ende (LBAs, inclusive), userdata_bytes, naechste
 * (name of the following partition), naechste_start, hinter_bytes (space between userdata and the following
 * partition), max_userdata_bytes (userdata up to the following partition).
 *
 * userdata changes only the ending LBA of the userdata entry in both copies of the table and the two CRCs of each
 * header. Required: primary and backup header valid (signature, header CRC, entry CRC), both entry arrays equal,
 * exactly one entry "userdata", the following partition on the LU starts behind it, <bytes> is a multiple of the
 * block size and of 4 KiB, at least 1 GiB, and userdata stays in front of the following partition. Write order:
 * backup entry block, backup header, primary entry block, primary header; every block is read back. On a device
 * the LU must be writable (BLKROSET off) and the caller sets it read-only again. The kernel keeps its old view of
 * the partitions until the next start.
 * Exit codes: 0 done, 1 table invalid or request refused (nothing written), 2 usage, 3 write or read-back failed.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <linux/fs.h>

#define GPT_SIG "EFI PART"
#define HDR_SIZE_MIN 92
#define HDR_CRC 16		/* header CRC32, computed with this field zero */
#define HDR_MY_LBA 24
#define HDR_ALT_LBA 32
#define HDR_ENTRY_LBA 72
#define HDR_NUM_ENTRIES 80
#define HDR_ENTRY_SIZE 84
#define HDR_ENTRIES_CRC 88
#define ENT_START 32
#define ENT_END 40
#define ENT_NAME 56		/* UTF-16LE, 36 characters */
#define MIN_USERDATA (1ULL << 30)

static uint32_t crc_tab[256];

static void crc_init(void)
{
	for (uint32_t i = 0; i < 256; i++) {
		uint32_t c = i;
		for (int k = 0; k < 8; k++)
			c = c & 1 ? 0xedb88320U ^ (c >> 1) : c >> 1;
		crc_tab[i] = c;
	}
}

static uint32_t crc32(const unsigned char *p, size_t n)
{
	uint32_t c = 0xffffffffU;

	while (n--)
		c = crc_tab[(c ^ *p++) & 0xff] ^ (c >> 8);
	return c ^ 0xffffffffU;
}

static uint32_t le32(const unsigned char *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t le64(const unsigned char *p) { return le32(p) | (uint64_t)le32(p + 4) << 32; }
static void put32(unsigned char *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (unsigned char)(v >> 8 * i); }
static void put64(unsigned char *p, uint64_t v) { for (int i = 0; i < 8; i++) p[i] = (unsigned char)(v >> 8 * i); }

static int fd = -1, isblk;
static uint64_t bs, lbas;

static int rd(uint64_t lba, void *b, size_t n)
{
	return pread(fd, b, n, (off_t)(lba * bs)) == (ssize_t)n ? 0 : -1;
}

struct table {
	unsigned char *hdr, *ent;
	uint64_t my, alt, entry_lba;
	uint32_t num, esize;
	size_t ent_bytes;
};

static int fail(const char *m, const char *what)
{
	printf("FEHLER: %s: %s\n", what, m);
	return -1;
}

static int load(uint64_t lba, struct table *t, const char *what)
{
	uint32_t hsize, c;

	t->hdr = malloc(bs);
	if (!t->hdr || rd(lba, t->hdr, bs))
		return fail("not readable", what);
	if (memcmp(t->hdr, GPT_SIG, 8))
		return fail("no GPT signature", what);
	hsize = le32(t->hdr + 12);
	if (hsize < HDR_SIZE_MIN || hsize > bs)
		return fail("invalid header size", what);
	c = le32(t->hdr + HDR_CRC);
	put32(t->hdr + HDR_CRC, 0);
	if (crc32(t->hdr, hsize) != c)
		return fail("wrong header CRC", what);
	put32(t->hdr + HDR_CRC, c);
	t->my = le64(t->hdr + HDR_MY_LBA);
	t->alt = le64(t->hdr + HDR_ALT_LBA);
	t->entry_lba = le64(t->hdr + HDR_ENTRY_LBA);
	t->num = le32(t->hdr + HDR_NUM_ENTRIES);
	t->esize = le32(t->hdr + HDR_ENTRY_SIZE);
	if (t->my != lba || t->esize < 128 || t->esize % 8 || !t->num || t->num > 1024)
		return fail("invalid header fields", what);
	t->ent_bytes = ((size_t)t->num * t->esize + bs - 1) / bs * bs;
	if (t->entry_lba + t->ent_bytes / bs > lbas)
		return fail("entries outside", what);
	t->ent = malloc(t->ent_bytes);
	if (!t->ent || rd(t->entry_lba, t->ent, t->ent_bytes))
		return fail("entries not readable", what);
	if (crc32(t->ent, (size_t)t->num * t->esize) != le32(t->hdr + HDR_ENTRIES_CRC))
		return fail("wrong entry CRC", what);
	return 0;
}

static int name_is(const unsigned char *e, const char *n)
{
	size_t i;

	for (i = 0; i < 36; i++) {
		uint16_t ch = (uint16_t)(e[ENT_NAME + 2 * i] | e[ENT_NAME + 2 * i + 1] << 8);
		if (ch != (unsigned char)n[i])
			return 0;
		if (!ch)
			return 1;
	}
	return 0;
}

static void name_of(const unsigned char *e, char *out)
{
	size_t i;

	for (i = 0; i < 36; i++) {
		uint16_t ch = (uint16_t)(e[ENT_NAME + 2 * i] | e[ENT_NAME + 2 * i + 1] << 8);
		if (!ch)
			break;
		out[i] = ch < 128 ? (char)ch : '?';
	}
	out[i] = 0;
}

static int empty(const unsigned char *e)
{
	for (int i = 0; i < 16; i++)
		if (e[i])
			return 0;
	return 1;
}

/* LU that holds the partition userdata: parent of the block device with PARTNAME=userdata (LISBON_SYS and
 * LISBON_DEV replace /sys and /dev in tests) */
static int find_lu(char *out, size_t n)
{
	const char *sys = getenv("LISBON_SYS") ? getenv("LISBON_SYS") : "/sys";
	const char *dv = getenv("LISBON_DEV") ? getenv("LISBON_DEV") : "/dev";
	char p[PATH_MAX + 300], l[256], t[PATH_MAX], cb[300];
	struct dirent *e;
	DIR *d;

	snprintf(cb, sizeof(cb), "%s/class/block", sys);
	d = opendir(cb);
	if (!d)
		return -1;
	while ((e = readdir(d))) {
		FILE *f;
		int hit = 0;
		snprintf(p, sizeof(p), "%s/%s/uevent", cb, e->d_name);
		f = fopen(p, "r");
		if (!f)
			continue;
		while (fgets(l, sizeof(l), f))
			if (!strcmp(l, "PARTNAME=userdata\n"))
				hit = 1;
		fclose(f);
		if (!hit)
			continue;
		snprintf(p, sizeof(p), "%s/%s/..", cb, e->d_name);
		if (!realpath(p, t))
			break;
		snprintf(out, n, "%s/%s", dv, strrchr(t, '/') + 1);
		closedir(d);
		return 0;
	}
	closedir(d);
	return -1;
}

int main(int argc, char **argv)
{
	const char *dev = NULL;
	char lu[300], nn[40];
	struct table p, b;
	int i = 1, ud = -1, next = -1, write_mode = 0;
	uint64_t want = 0, ud_start, ud_end, next_start = 0, new_end;
	struct stat st;

	crc_init();
	if (argc > 2 && !strcmp(argv[1], "--geraet")) {
		dev = argv[2];
		i = 3;
	}
	if (argc == i + 1 && !strcmp(argv[i], "zeigen")) {
		write_mode = 0;
	} else if (argc == i + 3 && !strcmp(argv[i], "userdata") && !strcmp(argv[i + 2], "--ja")) {
		char *end;
		write_mode = 1;
		want = strtoull(argv[i + 1], &end, 10);
		if (*end || !want) {
			printf("FEHLER: invalid size %s\n", argv[i + 1]);
			return 2;
		}
	} else {
		fprintf(stderr, "lisbon-gpt [--geraet <lu>] zeigen | userdata <bytes> --ja\n");
		return 2;
	}
	if (!dev) {
		if (find_lu(lu, sizeof(lu))) {
			printf("FEHLER: no partition userdata\n");
			return 1;
		}
		dev = lu;
	}
	fd = open(dev, write_mode ? O_RDWR | O_SYNC : O_RDONLY);
	if (fd < 0 || fstat(fd, &st)) {
		printf("FEHLER: %s: %s\n", dev, strerror(errno));
		return 1;
	}
	if (S_ISBLK(st.st_mode)) {
		int s;

		isblk = 1;
		uint64_t bytes;
		if (ioctl(fd, BLKSSZGET, &s) || ioctl(fd, BLKGETSIZE64, &bytes)) {
			printf("FEHLER: %s: size unknown\n", dev);
			return 1;
		}
		bs = (uint64_t)s;
		lbas = bytes / bs;
	} else {
		bs = getenv("LISBON_GPT_BS") ? strtoull(getenv("LISBON_GPT_BS"), NULL, 10) : 4096;
		lbas = (uint64_t)st.st_size / bs;
	}
	if (bs < 512 || bs > 65536 || lbas < 64) {
		printf("FEHLER: %s: invalid block size %llu\n", dev, (unsigned long long)bs);
		return 1;
	}
	if (load(1, &p, "primaere GPT"))
		return 1;
	if (p.alt != lbas - 1) {
		printf("FEHLER: backup copy not at the end of the LU (alternate %llu, last %llu)\n",
		       (unsigned long long)p.alt, (unsigned long long)(lbas - 1));
		return 1;
	}
	if (load(p.alt, &b, "Sicherungs-GPT"))
		return 1;
	if (b.alt != 1 || b.num != p.num || b.esize != p.esize || memcmp(p.ent, b.ent, (size_t)p.num * p.esize)) {
		printf("FEHLER: primary and backup GPT differ\n");
		return 1;
	}
	for (uint32_t k = 0; k < p.num; k++) {
		if (name_is(p.ent + k * p.esize, "userdata")) {
			if (ud >= 0) {
				printf("FEHLER: userdata twice\n");
				return 1;
			}
			ud = (int)k;
		}
	}
	if (ud < 0) {
		printf("FEHLER: no entry userdata\n");
		return 1;
	}
	ud_start = le64(p.ent + (size_t)ud * p.esize + ENT_START);
	ud_end = le64(p.ent + (size_t)ud * p.esize + ENT_END);
	for (uint32_t k = 0; k < p.num; k++) {
		const unsigned char *e = p.ent + k * p.esize;
		uint64_t s = le64(e + ENT_START);
		if ((int)k == ud || empty(e))
			continue;
		if (s > ud_start && (next < 0 || s < next_start)) {
			next = (int)k;
			next_start = s;
		}
	}
	if (next < 0 || ud_end >= next_start) {
		printf("FEHLER: no partition behind userdata, or an overlap\n");
		return 1;
	}
	name_of(p.ent + (size_t)next * p.esize, nn);
	if (!write_mode) {
		printf("lu=%s\nbs=%llu\nuserdata_start=%llu\nuserdata_ende=%llu\nuserdata_bytes=%llu\nnaechste=%s\n"
		       "naechste_start=%llu\nhinter_bytes=%llu\nmax_userdata_bytes=%llu\n", dev, (unsigned long long)bs,
		       (unsigned long long)ud_start, (unsigned long long)ud_end,
		       (unsigned long long)((ud_end - ud_start + 1) * bs), nn, (unsigned long long)next_start,
		       (unsigned long long)((next_start - ud_end - 1) * bs),
		       (unsigned long long)((next_start - ud_start) * bs));
		return 0;
	}
	if (want % bs || want % 4096 || want < MIN_USERDATA) {
		printf("FEHLER: %llu bytes: multiple of %llu and 4096, at least 1 GiB\n", (unsigned long long)want,
		       (unsigned long long)bs);
		return 1;
	}
	new_end = ud_start + want / bs - 1;
	if (new_end >= next_start) {
		printf("FEHLER: userdata of %llu bytes reaches into %s\n", (unsigned long long)want, nn);
		return 1;
	}
	if (new_end == ud_end) {
		printf("userdata has %llu bytes already, nothing written\n", (unsigned long long)want);
		return 0;
	}
	/* change both copies: entry, entry CRC, header CRC */
	struct table *tabs[2] = { &b, &p };
	for (int t = 0; t < 2; t++) {
		struct table *x = tabs[t];
		uint32_t hsize = le32(x->hdr + 12);
		put64(x->ent + (size_t)ud * x->esize + ENT_END, new_end);
		put32(x->hdr + HDR_ENTRIES_CRC, crc32(x->ent, (size_t)x->num * x->esize));
		put32(x->hdr + HDR_CRC, 0);
		put32(x->hdr + HDR_CRC, crc32(x->hdr, hsize));
	}
	for (int t = 0; t < 2; t++) {
		struct table *x = tabs[t];
		size_t off = (size_t)ud * x->esize / bs * bs;
		uint64_t blk = x->entry_lba + off / bs;
		unsigned char *chk = malloc(bs);
		struct { uint64_t lba; const unsigned char *d; } w[2] = {
			{ blk, x->ent + off }, { x->my, x->hdr },
		};
		for (int k = 0; k < 2; k++) {
			if (!chk || pwrite(fd, w[k].d, bs, (off_t)(w[k].lba * bs)) != (ssize_t)bs || fsync(fd) ||
			    (isblk && ioctl(fd, BLKFLSBUF, 0)) ||
			    rd(w[k].lba, chk, bs) || memcmp(chk, w[k].d, bs)) {
				printf("FEHLER: block %llu (%s) not written or check failed\n",
				       (unsigned long long)w[k].lba, t ? "primaer" : "Sicherung");
				return 3;
			}
			printf("written: block %llu (%s %s)\n", (unsigned long long)w[k].lba,
			       t ? "primaer" : "Sicherung", k ? "Kopf" : "Eintraege");
		}
		free(chk);
	}
	printf("userdata: %llu -> %llu bytes (end %llu -> %llu)\n", (unsigned long long)((ud_end - ud_start + 1) * bs),
	       (unsigned long long)want, (unsigned long long)ud_end, (unsigned long long)new_end);
	return 0;
}
