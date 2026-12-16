// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * enchilada-gpt - userdata and the root file system partition "linux" in the GPT of the UFS LU that holds userdata
 * (enchilada, OnePlus 6).
 *
 *   enchilada-gpt [--geraet <lu>] zeigen
 *   enchilada-gpt [--geraet <lu>] einrichten <userdata-bytes> --ja
 *
 * <lu> is the whole logical unit that holds userdata (default: found through /sys/class/block), or an image file of
 * it (tests; block size from ENCHILADA_GPT_BS, default 4096).
 *
 * On the OnePlus 6, userdata is the last partition of its LU and reaches up to the last usable LBA. The layout for
 * Linux keeps userdata at its start, ends it after <userdata-bytes> (rounded up to the next MiB boundary) and puts
 * the partition "linux" (type Linux file system data) from there to the last usable LBA.
 *
 * zeigen prints key=value lines: lu, bs, letzte_lba (last usable LBA), userdata_start, userdata_ende,
 * userdata_bytes, linux_start, linux_ende, linux_bytes (empty without "linux"), layout (stock: userdata up to the end;
 * linux: userdata + linux up to the end; other: anything else, einrichten refuses), max_userdata_bytes.
 *
 * einrichten changes the end of the userdata entry and creates or moves the entry "linux" (first free entry, new
 * random unique GUID; an existing entry keeps its GUID) in both copies, with the entry and header CRCs. Required:
 * primary and backup header valid (signature, header CRC, entry CRC), both entry arrays equal, exactly one entry
 * "userdata", at most one "linux", no other partition behind the start of userdata, <userdata-bytes> a multiple of
 * 4 KiB and of the block size, at least 1 GiB, and "linux" at least 8 GiB. Is the table already in the requested
 * layout, nothing is written. Write order: backup entries, backup header, primary entries, primary header; every
 * block is read back. On a device the LU must be writable (BLKROSET off), the caller sets it read-only again and
 * lets the kernel read the table anew (BLKRRPART).
 * Exit codes: 0 done (or nothing to do), 1 table invalid or request refused (nothing written), 2 usage, 3 write or
 * read-back failed.
 * Test environment: ENCHILADA_SYS and ENCHILADA_DEV replace /sys and /dev, ENCHILADA_GPT_GUID (32 hex digits) the
 * random GUID of a new entry.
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
#define HDR_FIRST_USABLE 40
#define HDR_LAST_USABLE 48
#define HDR_ENTRY_LBA 72
#define HDR_NUM_ENTRIES 80
#define HDR_ENTRY_SIZE 84
#define HDR_ENTRIES_CRC 88
#define ENT_TYPE 0		/* type GUID, 16 bytes */
#define ENT_GUID 16		/* unique GUID, 16 bytes */
#define ENT_START 32
#define ENT_END 40
#define ENT_ATTR 48
#define ENT_NAME 56		/* UTF-16LE, 36 characters */
#define MIN_USERDATA (1ULL << 30)
#define MIN_LINUX (8ULL << 30)
#define ALIGN_BYTES (1ULL << 20)

/* 0FC63DAF-8483-4772-8E79-3D69D8477DE4 (Linux file system data), on-disk byte order */
static const unsigned char linux_type[16] = {
	0xaf, 0x3d, 0xc6, 0x0f, 0x83, 0x84, 0x72, 0x47, 0x8e, 0x79, 0x3d, 0x69, 0xd8, 0x47, 0x7d, 0xe4,
};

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
	uint64_t my, alt, entry_lba, first, last;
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
	t->first = le64(t->hdr + HDR_FIRST_USABLE);
	t->last = le64(t->hdr + HDR_LAST_USABLE);
	t->entry_lba = le64(t->hdr + HDR_ENTRY_LBA);
	t->num = le32(t->hdr + HDR_NUM_ENTRIES);
	t->esize = le32(t->hdr + HDR_ENTRY_SIZE);
	if (t->my != lba || t->esize < 128 || t->esize % 8 || !t->num || t->num > 1024 || t->last >= lbas ||
	    t->first > t->last)
		return fail("invalid header fields", what);
	t->ent_bytes = ((size_t)t->num * t->esize + bs - 1) / bs * bs;
	if (t->entry_lba + t->ent_bytes / bs > lbas)
		return fail("entries outside", what);
	t->ent = calloc(1, t->ent_bytes);
	if (!t->ent || rd(t->entry_lba, t->ent, t->ent_bytes))
		return fail("entries not readable", what);
	if (crc32(t->ent, (size_t)t->num * t->esize) != le32(t->hdr + HDR_ENTRIES_CRC))
		return fail("wrong entry CRC", what);
	return 0;
}

static int name_is(const unsigned char *e, const char *n)
{
	for (size_t i = 0; i < 36; i++) {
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
		if (e[ENT_TYPE + i])
			return 0;
	return 1;
}

/* random version-4 GUID in on-disk order (ENCHILADA_GPT_GUID: fixed, for tests) */
static int new_guid(unsigned char *g)
{
	const char *f = getenv("ENCHILADA_GPT_GUID");

	if (f) {
		if (strlen(f) != 32)
			return -1;
		for (int i = 0; i < 16; i++) {
			unsigned int v;
			if (sscanf(f + 2 * i, "%2x", &v) != 1)
				return -1;
			g[i] = (unsigned char)v;
		}
		return 0;
	}
	int r = open("/dev/urandom", O_RDONLY);
	if (r < 0 || read(r, g, 16) != 16)
		return -1;
	close(r);
	g[7] = (unsigned char)((g[7] & 0x0f) | 0x40);	/* version 4 (time_hi_and_version, little endian) */
	g[8] = (unsigned char)((g[8] & 0x3f) | 0x80);	/* variant 10 */
	return 0;
}

/* LU that holds the partition userdata: parent of the block device with PARTNAME=userdata */
static int find_lu(char *out, size_t n)
{
	const char *sys = getenv("ENCHILADA_SYS") ? getenv("ENCHILADA_SYS") : "/sys";
	const char *dv = getenv("ENCHILADA_DEV") ? getenv("ENCHILADA_DEV") : "/dev";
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

static int write_block(uint64_t lba, const unsigned char *d, const char *what)
{
	unsigned char *chk = malloc(bs);
	int ok = chk && pwrite(fd, d, bs, (off_t)(lba * bs)) == (ssize_t)bs && !fsync(fd) &&
		 !(isblk && ioctl(fd, BLKFLSBUF, 0)) && !rd(lba, chk, bs) && !memcmp(chk, d, bs);

	free(chk);
	if (!ok) {
		printf("FEHLER: block %llu (%s) not written or check failed\n", (unsigned long long)lba, what);
		return -1;
	}
	return 0;
}

int main(int argc, char **argv)
{
	const char *dev = NULL;
	char lu[300], nn[40];
	struct table p, b;
	int i = 1, ud = -1, lx = -1, write_mode = 0;
	uint64_t want = 0, ud_start, ud_end, lx_start = 0, lx_end = 0, new_ud_end, new_lx_start, align;
	const char *layout;
	struct stat st;

	crc_init();
	if (argc > 2 && !strcmp(argv[1], "--geraet")) {
		dev = argv[2];
		i = 3;
	}
	if (argc == i + 1 && !strcmp(argv[i], "zeigen")) {
		write_mode = 0;
	} else if (argc == i + 3 && !strcmp(argv[i], "einrichten") && !strcmp(argv[i + 2], "--ja")) {
		char *end;
		write_mode = 1;
		want = strtoull(argv[i + 1], &end, 10);
		if (*end || !want) {
			printf("FEHLER: invalid size %s\n", argv[i + 1]);
			return 2;
		}
	} else {
		fprintf(stderr, "enchilada-gpt [--geraet <lu>] zeigen | einrichten <userdata-bytes> --ja\n");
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
		uint64_t bytes;

		isblk = 1;
		if (ioctl(fd, BLKSSZGET, &s) || ioctl(fd, BLKGETSIZE64, &bytes)) {
			printf("FEHLER: %s: size unknown\n", dev);
			return 1;
		}
		bs = (uint64_t)s;
		lbas = bytes / bs;
	} else {
		bs = getenv("ENCHILADA_GPT_BS") ? strtoull(getenv("ENCHILADA_GPT_BS"), NULL, 10) : 4096;
		lbas = (uint64_t)st.st_size / bs;
	}
	if (bs < 512 || bs > 65536 || lbas < 64) {
		printf("FEHLER: %s: invalid block size %llu\n", dev, (unsigned long long)bs);
		return 1;
	}
	align = ALIGN_BYTES / bs ? ALIGN_BYTES / bs : 1;
	if (load(1, &p, "primaere GPT"))
		return 1;
	if (p.alt != lbas - 1) {
		printf("FEHLER: backup copy not at the end of the LU (alternate %llu, last %llu)\n",
		       (unsigned long long)p.alt, (unsigned long long)(lbas - 1));
		return 1;
	}
	if (load(p.alt, &b, "Sicherungs-GPT"))
		return 1;
	if (b.alt != 1 || b.num != p.num || b.esize != p.esize || b.first != p.first || b.last != p.last ||
	    memcmp(p.ent, b.ent, (size_t)p.num * p.esize)) {
		printf("FEHLER: primary and backup GPT differ\n");
		return 1;
	}
	for (uint32_t k = 0; k < p.num; k++) {
		const unsigned char *e = p.ent + (size_t)k * p.esize;
		if (empty(e))
			continue;
		if (name_is(e, "userdata")) {
			if (ud >= 0) {
				printf("FEHLER: userdata twice\n");
				return 1;
			}
			ud = (int)k;
		} else if (name_is(e, "linux")) {
			if (lx >= 0) {
				printf("FEHLER: linux twice\n");
				return 1;
			}
			lx = (int)k;
		}
	}
	if (ud < 0) {
		printf("FEHLER: no entry userdata\n");
		return 1;
	}
	ud_start = le64(p.ent + (size_t)ud * p.esize + ENT_START);
	ud_end = le64(p.ent + (size_t)ud * p.esize + ENT_END);
	if (lx >= 0) {
		lx_start = le64(p.ent + (size_t)lx * p.esize + ENT_START);
		lx_end = le64(p.ent + (size_t)lx * p.esize + ENT_END);
	}
	/* nothing else may lie behind the start of userdata */
	for (uint32_t k = 0; k < p.num; k++) {
		const unsigned char *e = p.ent + (size_t)k * p.esize;
		if ((int)k == ud || (int)k == lx || empty(e))
			continue;
		if (le64(e + ENT_END) >= ud_start) {
			name_of(e, nn);
			printf("FEHLER: partition %s lies behind the start of userdata\n", nn);
			return 1;
		}
	}
	if (ud_end < ud_start || ud_end > p.last || (lx >= 0 && (lx_start <= ud_end || lx_end < lx_start || lx_end > p.last))) {
		printf("FEHLER: userdata/linux outside the usable range or in the wrong order\n");
		return 1;
	}
	if (lx < 0 && ud_end == p.last)
		layout = "stock";
	else if (lx >= 0 && lx_start == ud_end + 1 && lx_end == p.last)
		layout = "linux";
	else
		layout = "other";
	if (!write_mode) {
		uint64_t max_ud = (p.last + 1 - ud_start) * bs > MIN_LINUX + ALIGN_BYTES ?
				  ((p.last + 1 - ud_start) * bs - MIN_LINUX - ALIGN_BYTES) / ALIGN_BYTES * ALIGN_BYTES : 0;

		printf("lu=%s\nbs=%llu\nletzte_lba=%llu\nuserdata_start=%llu\nuserdata_ende=%llu\nuserdata_bytes=%llu\n",
		       dev, (unsigned long long)bs, (unsigned long long)p.last, (unsigned long long)ud_start,
		       (unsigned long long)ud_end, (unsigned long long)((ud_end - ud_start + 1) * bs));
		if (lx >= 0)
			printf("linux_start=%llu\nlinux_ende=%llu\nlinux_bytes=%llu\n", (unsigned long long)lx_start,
			       (unsigned long long)lx_end, (unsigned long long)((lx_end - lx_start + 1) * bs));
		else
			printf("linux_start=\nlinux_ende=\nlinux_bytes=\n");
		printf("layout=%s\nmax_userdata_bytes=%llu\n", layout, (unsigned long long)max_ud);
		return 0;
	}
	if (!strcmp(layout, "other")) {
		printf("FEHLER: table neither stock nor userdata + linux up to the end: nothing written\n");
		return 1;
	}
	if (want % bs || want % 4096 || want < MIN_USERDATA) {
		printf("FEHLER: %llu bytes: multiple of %llu and 4096, at least 1 GiB\n", (unsigned long long)want,
		       (unsigned long long)bs);
		return 1;
	}
	new_lx_start = (ud_start + want / bs + align - 1) / align * align;
	new_ud_end = new_lx_start - 1;
	if (new_lx_start > p.last || (p.last - new_lx_start + 1) * bs < MIN_LINUX) {
		printf("FEHLER: userdata of %llu bytes leaves less than %llu bytes for linux\n", (unsigned long long)want,
		       (unsigned long long)MIN_LINUX);
		return 1;
	}
	if (new_ud_end == ud_end && lx >= 0 && lx_start == new_lx_start && lx_end == p.last) {
		printf("unchanged: userdata %llu bytes, linux %llu bytes, nothing written\n",
		       (unsigned long long)((ud_end - ud_start + 1) * bs), (unsigned long long)((lx_end - lx_start + 1) * bs));
		return 0;
	}
	int neu = lx < 0;
	unsigned char guid[16];
	if (neu) {
		for (uint32_t k = 0; k < p.num; k++)
			if (empty(p.ent + (size_t)k * p.esize)) {
				lx = (int)k;
				break;
			}
		if (lx < 0) {
			printf("FEHLER: no free entry for linux\n");
			return 1;
		}
		if (new_guid(guid)) {
			printf("FEHLER: no GUID for linux\n");
			return 1;
		}
	}
	/* change both copies: entries, entry CRC, header CRC */
	struct table *tabs[2] = { &b, &p };
	for (int t = 0; t < 2; t++) {
		struct table *x = tabs[t];
		uint32_t hsize = le32(x->hdr + 12);
		unsigned char *e = x->ent + (size_t)lx * x->esize;

		put64(x->ent + (size_t)ud * x->esize + ENT_END, new_ud_end);
		if (neu) {
			memset(e, 0, x->esize);
			memcpy(e + ENT_TYPE, linux_type, 16);
			memcpy(e + ENT_GUID, guid, 16);
			for (size_t c = 0; c < 5; c++)
				e[ENT_NAME + 2 * c] = (unsigned char)"linux"[c];
		}
		put64(e + ENT_START, new_lx_start);
		put64(e + ENT_END, x->last);
		put32(x->hdr + HDR_ENTRIES_CRC, crc32(x->ent, (size_t)x->num * x->esize));
		put32(x->hdr + HDR_CRC, 0);
		put32(x->hdr + HDR_CRC, crc32(x->hdr, hsize));
	}
	for (int t = 0; t < 2; t++) {
		struct table *x = tabs[t];
		const char *w = t ? "primaer" : "Sicherung";
		for (size_t o = 0; o < x->ent_bytes; o += bs)
			if (write_block(x->entry_lba + o / bs, x->ent + o, w))
				return 3;
		if (write_block(x->my, x->hdr, w))
			return 3;
		printf("written: %s (entries from block %llu, header block %llu)\n", w,
		       (unsigned long long)x->entry_lba, (unsigned long long)x->my);
	}
	printf("userdata: %llu -> %llu bytes (end %llu -> %llu); linux %s: %llu..%llu (%llu bytes)\n",
	       (unsigned long long)((ud_end - ud_start + 1) * bs),
	       (unsigned long long)((new_ud_end - ud_start + 1) * bs), (unsigned long long)ud_end,
	       (unsigned long long)new_ud_end, neu ? "neu" : "verschoben", (unsigned long long)new_lx_start,
	       (unsigned long long)p.last, (unsigned long long)((p.last - new_lx_start + 1) * bs));
	return 0;
}
