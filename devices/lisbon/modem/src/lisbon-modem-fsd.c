// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * lisbon-modem-fsd - file service for the MT6785 modem (CCCI FS port /dev/ccci_fs).
 *
 * The modem keeps its NVRAM (calibration, IMEI, network settings) in files that the AP serves
 * over the CCCI FS channel. On lisbon the files come from a COPY on userdata
 * (/var/lib/lisbon-modem/nv, made by lisbon-modem-nvcopy); the original partitions nvdata, nvcfg,
 * protect1/2 are never opened here. The modem writes only into the copy.
 *
 * Wire format (CCCI header 16 bytes, then op, block count and length-prefixed 4-byte aligned
 * blocks; replies carry op|0xFFFF0000 on channel CCCI_FS_TX=15 with the request's sequence and
 * reserved word; messages longer than one CCCI packet (CCCI_MTU 3456 payload bytes) are split,
 * every packet but the last with data[0] bit 31 set) and the reply layouts per operation follow
 * mtk-ccci-userspace (MT6895-Mainline, src/mtk_ccci_userspace/mdinit.py, GPL-2.0-or-later,
 * https://github.com/MT6895-Mainline/mtk-ccci-userspace), rewritten in C for a writable copy
 * instead of a copy-on-write overlay. The drives are Z X Y W V U T S R Q. Not verified on this modem yet; every request and its result go to the
 * log (paths and status only, never file contents).
 *
 *   lisbon-modem-fsd [-r <root>] [-l <log>] [-d <device>]
 *   lisbon-modem-fsd -T <request> [-r <root>]   host test: one request from a file, reply on stdout
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#define CCCI_FS_TX		15
#define CCCI_MTU		3456
#define FS_PKT_LIMIT		(CCCI_MTU + 16 + 4)
#define SEND_AGAIN		0x80000000u
#define MAX_REQ			(256 * 1024)
#define MAX_BLOCKS		64
#define MAX_HANDLE		64
#define MAX_FIND		64
#define CMPT_MAX		(1 << 20)

/* FS error codes */
#define FS_OK			0
#define FS_PARAM_ERROR		-2
#define FS_NO_MORE_FILES	-6
#define FS_FILE_NOT_FOUND	-9
#define FS_INVALID_HANDLE	-10
#define FS_ACCESS_DENIED	-16
#define FS_IO_ERROR		-18
#define FS_PATH_NOT_FOUND	-19
#define FS_DISK_FULL		-22

#define FS_OPEN_RO		0x100
#define FS_CREATE_MASK		0x30000

enum {
	OP_OPEN = 0x1001, OP_SEEK, OP_READ, OP_WRITE, OP_CLOSE, OP_CLOSE_ALL, OP_MKDIR,
	OP_RMDIR, OP_GET_SIZE, OP_FOLDER_SIZE, OP_RENAME, OP_MOVE, OP_COUNT, OP_DISK_INFO,
	OP_DELETE, OP_GETATTR, OP_OPEN_HINT, OP_FIND_FIRST, OP_FIND_NEXT, OP_FIND_CLOSE,
	OP_LOCK_FAT, OP_UNLOCK_ALL, OP_SHUTDOWN, OP_XDELETE, OP_CLEAR_DISK_FLAG, OP_GET_DRIVE,
	OP_CLUSTER_SIZE, OP_SET_DISK_FLAG, OP_OTP_WRITE, OP_OTP_READ, OP_OTP_QUERY_LEN,
	OP_OTP_LOCK, OP_RESTORE, OP_CMPT_READ, OP_BIN_REGION, OP_CMPT_WRITE, OP_GET_DETAIL,
};

struct drive {
	char letter;
	const char *sub;	/* below the copy root, or absolute */
	int writable;
};

/*
 * Stock (lisbon ccci_mdinit, drive table in .data): Z nvdata/md, X protect_f/md, Y protect_s/md,
 * W /vendor/firmware, V nvdata/md_cmn, U /data/vendor/mdlpm, T /vendor/etc/mdota,
 * S /mnt/vendor/nvcfg, R /vendor/etc/md, Q /data/vendor_de/md.
 */
static const struct drive drives[] = {
	{ 'Z', "nvdata/md", 1 },
	{ 'X', "protect_f/md", 1 },
	{ 'Y', "protect_s/md", 1 },
	{ 'W', "/vendor/firmware", 0 },
	{ 'V', "nvdata/md_cmn", 1 },
	{ 'U', "mdlpm", 1 },
	{ 'T', "/vendor/etc/mdota", 0 },
	{ 'S', "nvcfg", 1 },
	{ 'R', "/vendor/etc/md", 0 },
	{ 'Q', "vendor_de_md", 1 },
};

struct handle {
	int fd;
	int writable;
	char path[512];
};

struct finder {
	int used;
	char dir[512];
	char **names;
	int n, idx;
	unsigned char last[52];
};

static const char *root = "/var/lib/lisbon-modem/nv";
static const char *logpath = "/var/log/lisbon-modem-fsd.log";
static const char *devpath = "/dev/ccci_fs";
static FILE *logf;
static int log_requests = 1;	/* one line per request; off when logging to the journal */
static int fs_fd = -1;
static struct handle handles[MAX_HANDLE + 1];
static struct finder finders[MAX_FIND + 1];
static unsigned long nreq;

static void logm(const char *fmt, ...)
{
	struct timespec ts;
	va_list ap;

	if (!logf || (!log_requests && fmt[0] == '#'))	/* request lines start with "#<n>" */
		return;
	clock_gettime(CLOCK_BOOTTIME, &ts);
	fprintf(logf, "[%5ld.%03ld] ", (long)ts.tv_sec, ts.tv_nsec / 1000000);
	va_start(ap, fmt);
	vfprintf(logf, fmt, ap);
	va_end(ap);
	fputc('\n', logf);
	fflush(logf);
}

static uint32_t rd32(const unsigned char *p)
{
	return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24;
}

static void wr32(unsigned char *p, uint32_t v)
{
	p[0] = v;
	p[1] = v >> 8;
	p[2] = v >> 16;
	p[3] = v >> 24;
}

/* errno -> FS code: only these three are produced by the stock service */
static int fs_err(int e)
{
	if (e == ENOENT)
		return FS_FILE_NOT_FOUND;
	if (e == EACCES || e == EPERM || e == EROFS)
		return FS_ACCESS_DENIED;
	if (e == ENOSPC)
		return FS_DISK_FULL;
	return FS_IO_ERROR;
}

/* ------------------------------------------------------------------ paths */

static void wcs2cs(const unsigned char *b, uint32_t len, char *out, size_t outsz)
{
	size_t n = 0;
	uint32_t i;

	for (i = 0; i + 1 < len && n + 1 < outsz; i += 2) {
		unsigned int cp = b[i] | b[i + 1] << 8;

		if (!cp)
			break;
		out[n++] = cp == '\\' ? '/' : (cp >= 32 && cp < 127 ? (char)cp : '?');
	}
	out[n] = '\0';
}

static const struct drive *drive_of(char c)
{
	size_t i;

	if (c >= 'a' && c <= 'z')
		c -= 'a' - 'A';
	for (i = 0; i < sizeof(drives) / sizeof(drives[0]); i++)
		if (drives[i].letter == c)
			return &drives[i];
	return NULL;
}

static void drive_root(const struct drive *d, char *out, size_t sz)
{
	if (d->sub[0] == '/')
		snprintf(out, sz, "%s", d->sub);
	else
		snprintf(out, sz, "%s/%s", root, d->sub);
}

/* "Z:/NVRAM/x" -> AP path; NULL for unmapped drives and escapes */
static const struct drive *map_path(const char *mpath, char *ap, size_t sz)
{
	const struct drive *d;
	const char *rest;
	char base[512];

	if (strlen(mpath) < 2 || mpath[1] != ':')
		return NULL;
	d = drive_of(mpath[0]);
	if (!d)
		return NULL;
	rest = mpath + 2;
	if (*rest && *rest != '/')
		return NULL;
	if (strstr(rest, "/../") || !strcmp(rest, "/..") ||
	    (strlen(rest) >= 3 && !strcmp(rest + strlen(rest) - 3, "/..")))
		return NULL;
	drive_root(d, base, sizeof(base));
	if ((size_t)snprintf(ap, sz, "%s%s", base, rest) >= sz)
		return NULL;
	return d;
}

static int mkdirs_for(const char *path)
{
	char tmp[512];
	char *p;

	snprintf(tmp, sizeof(tmp), "%s", path);
	p = strrchr(tmp, '/');
	if (!p)
		return 0;
	*p = '\0';
	for (p = tmp + 1; *p; p++) {
		if (*p == '/') {
			*p = '\0';
			if (mkdir(tmp, 0770) && errno != EEXIST)
				return -1;
			*p = '/';
		}
	}
	if (mkdir(tmp, 0770) && errno != EEXIST)
		return -1;
	return 0;
}

/* ---------------------------------------------------------------- replies */

struct reply {
	unsigned char *buf;
	size_t len, cap;
	int nblocks;
};

static void rep_init(struct reply *r, uint32_t op)
{
	r->cap = 4096;
	r->buf = malloc(r->cap);
	r->len = 24;
	r->nblocks = 0;
	wr32(r->buf + 16, op | 0xFFFF0000u);
}

static void rep_block(struct reply *r, const void *data, uint32_t len)
{
	size_t need = r->len + 4 + ((len + 3) & ~3u);

	if (need > r->cap) {
		while (r->cap < need)
			r->cap *= 2;
		r->buf = realloc(r->buf, r->cap);
	}
	wr32(r->buf + r->len, len);
	memcpy(r->buf + r->len + 4, data, len);
	memset(r->buf + r->len + 4 + len, 0, ((len + 3) & ~3u) - len);
	r->len = need;
	r->nblocks++;
}

static void rep_i32(struct reply *r, int32_t v)
{
	unsigned char b[4];

	wr32(b, (uint32_t)v);
	rep_block(r, b, 4);
}

/* header from the (last fragment of the) request: sequence and reserved word */
static int rep_send(struct reply *r, const unsigned char *req)
{
	uint32_t chw = rd32(req + 8), resv = rd32(req + 12);
	uint32_t seq = (chw >> 16) & 0xFFFF;
	size_t body = r->len - 20, off = 0;
	unsigned char pkt[FS_PKT_LIMIT];
	ssize_t w;

	wr32(r->buf + 20, r->nblocks);
	do {
		size_t chunk = body - off > CCCI_MTU ? CCCI_MTU : body - off;
		int last = off + chunk >= body;

		wr32(pkt, last ? 0 : SEND_AGAIN);
		wr32(pkt + 4, 20 + chunk);
		wr32(pkt + 8, CCCI_FS_TX | seq << 16);
		wr32(pkt + 12, resv);
		memcpy(pkt + 16, r->buf + 16, 4);
		memcpy(pkt + 20, r->buf + 20 + off, chunk);
		w = write(fs_fd, pkt, 20 + chunk);
		if (w != (ssize_t)(20 + chunk)) {
			logm("reply write failed: %zd (%s)", w, strerror(errno));
			free(r->buf);
			return -1;
		}
		off += chunk;
	} while (off < body);
	free(r->buf);
	return 0;
}

/* ---------------------------------------------------------------- handles */

static int h_alloc(int fd, int writable, const char *path)
{
	int i;

	for (i = 1; i <= MAX_HANDLE; i++) {
		if (!handles[i].fd && !finders[i].used) {
			handles[i].fd = fd;
			handles[i].writable = writable;
			snprintf(handles[i].path, sizeof(handles[i].path), "%s", path);
			return i;
		}
	}
	close(fd);
	return FS_PARAM_ERROR;
}

static struct handle *h_get(int32_t h)
{
	if (h < 1 || h > MAX_HANDLE || !handles[h].fd)
		return NULL;
	return &handles[h];
}

static int h_close(int32_t h)
{
	struct handle *e = h_get(h);

	if (!e)
		return FS_INVALID_HANDLE;
	close(e->fd);
	memset(e, 0, sizeof(*e));
	return FS_OK;
}

static void h_close_all(void)
{
	int i;

	for (i = 1; i <= MAX_HANDLE; i++)
		if (handles[i].fd)
			h_close(i);
}

/* ------------------------------------------------------------- operations */

static int32_t do_open(const char *mpath, uint32_t mode, char *note, size_t nsz)
{
	const struct drive *d;
	char ap[512];
	int fd, ro = mode & FS_OPEN_RO, create = mode & FS_CREATE_MASK;
	int32_t h;

	d = map_path(mpath, ap, sizeof(ap));
	if (!d) {
		snprintf(note, nsz, "unmapped");
		return FS_PATH_NOT_FOUND;
	}
	if (!d->writable)
		ro = 1;
	fd = open(ap, ro ? O_RDONLY : O_RDWR);
	if (fd < 0 && errno == ENOENT && create && !ro) {
		if (mkdirs_for(ap) == 0)
			fd = open(ap, O_RDWR | O_CREAT, 0660);
		snprintf(note, nsz, "created");
	} else if (fd < 0 && errno == ENOENT) {
		snprintf(note, nsz, "absent");
		return FS_FILE_NOT_FOUND;
	}
	if (fd < 0) {
		snprintf(note, nsz, "%s", strerror(errno));
		return fs_err(errno);
	}
	h = h_alloc(fd, !ro, ap);
	if (h < 0)
		snprintf(note, nsz, "handle table full");
	return h;
}

static int32_t do_seek(int32_t h, int32_t off, uint32_t whence)
{
	struct handle *e = h_get(h);
	off_t pos;

	if (!e || whence > 2)
		return FS_INVALID_HANDLE;
	pos = lseek(e->fd, off, whence == 0 ? SEEK_SET : whence == 1 ? SEEK_CUR : SEEK_END);
	if (pos < 0)
		return fs_err(errno);
	return (int32_t)pos;
}

static void entry52(const char *ap, size_t namelen, uint32_t cap, unsigned char *b)
{
	struct stat st;
	struct tm t;
	uint32_t d;
	time_t mt;

	memset(b, 0, 52);
	if (stat(ap, &st))
		return;
	b[11] = ((st.st_mode & 0444) && !(st.st_mode & 0333)) ? 0x01 : 0;
	if (S_ISDIR(st.st_mode))
		b[11] |= 0x10;
	b[12] = namelen < cap ? 1 : 0;
	mt = st.st_mtime;
	gmtime_r(&mt, &t);
	d = (t.tm_sec & 0x1F) | (t.tm_min & 0x3F) << 5 | (t.tm_hour & 0x1F) << 11;
	d = (d | 0x60000000u) + ((uint32_t)(t.tm_year) << 25);
	d = (d & ~0x01FF0000u) | (t.tm_mday & 0x1F) << 16 | ((t.tm_mon + 1) & 0x0F) << 21;
	wr32(b + 14, d);
	wr32(b + 22, d);
	wr32(b + 28, (uint32_t)st.st_size);
}

static uint8_t attr_of(const char *ap, int *ok)
{
	struct stat st;
	uint8_t a;

	*ok = !stat(ap, &st);
	if (!*ok)
		return 0;
	a = ((st.st_mode & 0444) && !(st.st_mode & 0333)) ? 0x01 : 0;
	return a | (S_ISDIR(st.st_mode) ? 0x10 : 0);
}

static void name_blk(const char *name, uint32_t cap, unsigned char *out, uint32_t *olen)
{
	uint32_t maxc = cap ? cap - 1 : 0, i, n = strlen(name);

	if (n > maxc)
		n = maxc;
	for (i = 0; i < n; i++) {
		out[2 * i] = name[i];
		out[2 * i + 1] = 0;
	}
	out[2 * n] = 0;
	out[2 * n + 1] = 0;
	*olen = 2 * n + 2;
}

static int32_t find_advance(int32_t h, uint32_t cap, unsigned char *e, unsigned char *nb,
			    uint32_t *nblen)
{
	struct finder *f;
	char ap[1024];
	const char *n;

	*nblen = 0;
	memset(e, 0, 52);
	if (h < 1 || h > MAX_FIND || !finders[h].used)
		return FS_FILE_NOT_FOUND;
	f = &finders[h];
	if (f->idx >= f->n) {
		memcpy(e, f->last, 52);
		return FS_NO_MORE_FILES;
	}
	n = f->names[f->idx++];
	snprintf(ap, sizeof(ap), "%s/%s", f->dir, n);
	entry52(ap, strlen(n), cap, e);
	memcpy(f->last, e, 52);
	name_blk(n, cap, nb, nblen);
	return 0;
}

static void find_free(int32_t h)
{
	int i;

	if (h < 1 || h > MAX_FIND || !finders[h].used)
		return;
	for (i = 0; i < finders[h].n; i++)
		free(finders[h].names[i]);
	free(finders[h].names);
	memset(&finders[h], 0, sizeof(finders[h]));
}

static int32_t do_find_first(const char *mpath, uint8_t req, uint8_t forbid, char *note,
			     size_t nsz)
{
	char ap[512], dir[512], pat[256], full[1024];
	struct dirent *de;
	DIR *dp;
	int h, ok;
	char *slash;
	struct finder *f;

	if (!map_path(mpath, ap, sizeof(ap)))
		return FS_FILE_NOT_FOUND;
	slash = strrchr(ap, '/');
	if (!slash)
		return FS_FILE_NOT_FOUND;
	snprintf(pat, sizeof(pat), "%s", slash + 1);
	*slash = '\0';
	snprintf(dir, sizeof(dir), "%s", ap);
	for (h = 1; h <= MAX_FIND; h++)
		if (!finders[h].used && !handles[h].fd)
			break;
	if (h > MAX_FIND)
		return FS_NO_MORE_FILES;
	dp = opendir(dir);
	if (!dp) {
		snprintf(note, nsz, "opendir %s", strerror(errno));
		return FS_NO_MORE_FILES;
	}
	f = &finders[h];
	memset(f, 0, sizeof(*f));
	snprintf(f->dir, sizeof(f->dir), "%s", dir);
	while ((de = readdir(dp))) {
		uint8_t a;

		if (fnmatch(pat, de->d_name, 0))
			continue;
		snprintf(full, sizeof(full), "%s/%s", dir, de->d_name);
		a = attr_of(full, &ok);
		if (!ok || (req & ~a) || (forbid & a))
			continue;
		f->names = realloc(f->names, (f->n + 1) * sizeof(char *));
		f->names[f->n++] = strdup(de->d_name);
	}
	closedir(dp);
	snprintf(note, nsz, "%d match", f->n);
	if (!f->n) {
		free(f->names);
		memset(f, 0, sizeof(*f));
		return FS_NO_MORE_FILES;
	}
	f->used = 1;
	return h;
}

static int64_t tree_size(const char *ap)
{
	struct stat st;
	struct dirent *de;
	char p[1024];
	int64_t total = 0;
	DIR *dp;

	if (stat(ap, &st))
		return 0;
	if (!S_ISDIR(st.st_mode))
		return st.st_size;
	dp = opendir(ap);
	if (!dp)
		return 0;
	while ((de = readdir(dp))) {
		if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, ".."))
			continue;
		snprintf(p, sizeof(p), "%s/%s", ap, de->d_name);
		total += tree_size(p);
	}
	closedir(dp);
	return total;
}

static int copy_file(const char *src, const char *dst)
{
	char buf[65536];
	int in, out, ret = 0;
	ssize_t n;

	in = open(src, O_RDONLY);
	if (in < 0)
		return fs_err(errno);
	if (mkdirs_for(dst)) {
		close(in);
		return fs_err(errno);
	}
	out = open(dst, O_WRONLY | O_CREAT | O_TRUNC, 0660);
	if (out < 0) {
		ret = fs_err(errno);
		close(in);
		return ret;
	}
	while ((n = read(in, buf, sizeof(buf))) > 0)
		if (write(out, buf, n) != n) {
			ret = fs_err(errno);
			break;
		}
	if (n < 0)
		ret = fs_err(errno);
	if (fsync(out))
		ret = fs_err(errno);
	close(out);
	close(in);
	return ret;
}

/* ---------------------------------------------------------------- dispatch */

struct blk {
	const unsigned char *p;
	uint32_t len;
};

static uint32_t blk_u32(const struct blk *b)
{
	unsigned char t[4] = { 0 };

	memcpy(t, b->p, b->len < 4 ? b->len : 4);
	return rd32(t);
}

static void blk_path(const struct blk *b, char *out, size_t sz)
{
	wcs2cs(b->p, b->len, out, sz);
}

static void handle_req(const unsigned char *req, size_t len)
{
	struct blk b[MAX_BLOCKS];
	uint32_t op = rd32(req + 16), nb = rd32(req + 20), i;
	size_t off = 24;
	char p0[512] = "", p1[512] = "", note[160] = "", ap[512], ap2[512];
	const struct drive *d, *d2;
	struct reply r;
	int32_t st = 0;

	if (nb > MAX_BLOCKS)
		nb = MAX_BLOCKS;
	for (i = 0; i < nb; i++) {
		if (off + 4 > len || rd32(req + off) > len - off - 4) {
			nb = i;
			break;
		}
		b[i].len = rd32(req + off);
		b[i].p = req + off + 4;
		off += 4 + ((b[i].len + 3) & ~3u);
	}
	nreq++;
	rep_init(&r, op);

	switch (op) {
	case OP_OPEN:
		if (nb < 2)
			goto param;
		blk_path(&b[0], p0, sizeof(p0));
		st = do_open(p0, blk_u32(&b[1]), note, sizeof(note));
		logm("#%lu open %s mode 0x%x -> %d %s", nreq, p0, blk_u32(&b[1]), st, note);
		rep_i32(&r, st);
		break;
	case OP_SEEK:
		if (nb < 3)
			goto param;
		st = do_seek(blk_u32(&b[0]), blk_u32(&b[1]), blk_u32(&b[2]));
		logm("#%lu seek h%d off %d wh %u -> %d", nreq, blk_u32(&b[0]), blk_u32(&b[1]),
		     blk_u32(&b[2]), st);
		rep_i32(&r, st);
		break;
	case OP_READ: {
		struct handle *e;
		int32_t want;
		unsigned char *buf = NULL;
		ssize_t n = 0;
		unsigned char cnt[4];

		if (nb < 2)
			goto param;
		e = h_get(blk_u32(&b[0]));
		want = blk_u32(&b[1]);
		if (!e) {
			st = FS_INVALID_HANDLE;
		} else if (want > 0) {
			/* the modem names the length: never more than a request can carry */
			if (want > MAX_REQ)
				want = MAX_REQ;
			buf = malloc(want);
			n = buf ? read(e->fd, buf, want) : -1;
			if (!buf)
				errno = ENOMEM;
			if (n < 0) {
				st = fs_err(errno);
				n = 0;
			}
		}
		logm("#%lu read h%d want %d -> %d got %zd", nreq, blk_u32(&b[0]), want, st, n);
		rep_i32(&r, st);
		wr32(cnt, n);
		rep_block(&r, cnt, 4);
		rep_block(&r, buf ? buf : (unsigned char *)"", n);
		free(buf);
		break;
	}
	case OP_WRITE: {
		struct handle *e;
		uint32_t want;
		ssize_t n = 0;
		unsigned char cnt[4];

		if (nb < 3)
			goto param;
		e = h_get(blk_u32(&b[0]));
		want = blk_u32(&b[2]);
		if (want > b[1].len)
			want = b[1].len;
		if (!e) {
			st = FS_INVALID_HANDLE;
		} else if (!e->writable) {
			st = FS_ACCESS_DENIED;
		} else {
			n = write(e->fd, b[1].p, want);
			if (n < 0) {
				st = fs_err(errno);
				n = 0;
			}
		}
		logm("#%lu write h%d len %u -> %d wrote %zd", nreq, blk_u32(&b[0]), want, st, n);
		rep_i32(&r, st);
		wr32(cnt, n);
		rep_block(&r, cnt, 4);
		break;
	}
	case OP_CLOSE:
		if (nb < 1)
			goto param;
		st = h_close(blk_u32(&b[0]));
		logm("#%lu close h%d -> %d", nreq, blk_u32(&b[0]), st);
		rep_i32(&r, st);
		break;
	case OP_CLOSE_ALL:
		h_close_all();
		logm("#%lu closeall", nreq);
		rep_i32(&r, FS_OK);
		break;
	case OP_SHUTDOWN:
		h_close_all();
		logm("#%lu shutdown (closeall, no blocks)", nreq);
		break;
	case OP_GET_SIZE: {
		struct handle *e;
		struct stat sb;
		unsigned char sz[4] = { 0 };

		if (nb < 1)
			goto param;
		e = h_get(blk_u32(&b[0]));
		if (!e || fstat(e->fd, &sb))
			st = FS_INVALID_HANDLE;
		else
			wr32(sz, sb.st_size);
		logm("#%lu getsize h%d -> %d %u", nreq, blk_u32(&b[0]), st, rd32(sz));
		rep_i32(&r, st);
		rep_block(&r, sz, 4);
		break;
	}
	case OP_GETATTR: {
		int ok;
		uint8_t a;

		if (nb < 1)
			goto param;
		blk_path(&b[0], p0, sizeof(p0));
		if (!map_path(p0, ap, sizeof(ap))) {
			st = FS_PATH_NOT_FOUND;
		} else {
			a = attr_of(ap, &ok);
			st = ok ? a : FS_FILE_NOT_FOUND;
		}
		logm("#%lu getattr %s -> %d", nreq, p0, st);
		rep_i32(&r, st);
		break;
	}
	case OP_GET_DETAIL: {
		struct stat sb;
		unsigned char det[24] = { 0 };

		if (nb < 1)
			goto param;
		blk_path(&b[0], p0, sizeof(p0));
		if (!map_path(p0, ap, sizeof(ap)))
			st = FS_PATH_NOT_FOUND;
		else if (stat(ap, &sb))
			st = fs_err(errno);
		else {
			wr32(det, sb.st_mtime);
			wr32(det + 8, sb.st_atime);
			wr32(det + 16, sb.st_ctime);
		}
		logm("#%lu getdetail %s -> %d", nreq, p0, st);
		rep_i32(&r, st);
		rep_block(&r, det, 24);
		break;
	}
	case OP_MKDIR:
		if (nb < 1)
			goto param;
		blk_path(&b[0], p0, sizeof(p0));
		d = map_path(p0, ap, sizeof(ap));
		if (!d)
			st = FS_PATH_NOT_FOUND;
		else if (!d->writable)
			st = FS_ACCESS_DENIED;
		else if (mkdir(ap, 0770))
			st = errno == EEXIST ? FS_IO_ERROR : fs_err(errno);
		logm("#%lu mkdir %s -> %d", nreq, p0, st);
		rep_i32(&r, st);
		break;
	case OP_RMDIR:
		if (nb < 1)
			goto param;
		blk_path(&b[0], p0, sizeof(p0));
		d = map_path(p0, ap, sizeof(ap));
		if (!d)
			st = FS_PATH_NOT_FOUND;
		else if (!d->writable)
			st = FS_ACCESS_DENIED;
		else if (rmdir(ap))
			st = errno == ENOENT ? FS_PATH_NOT_FOUND : fs_err(errno);
		logm("#%lu rmdir %s -> %d", nreq, p0, st);
		rep_i32(&r, st);
		break;
	case OP_DELETE:
		if (nb < 1)
			goto param;
		blk_path(&b[0], p0, sizeof(p0));
		d = map_path(p0, ap, sizeof(ap));
		if (!d)
			st = FS_PATH_NOT_FOUND;
		else if (!d->writable)
			st = FS_ACCESS_DENIED;
		else if (unlink(ap))
			st = errno == ENOENT ? FS_PATH_NOT_FOUND : fs_err(errno);
		logm("#%lu delete %s -> %d", nreq, p0, st);
		rep_i32(&r, st);
		break;
	case OP_RENAME:
	case OP_MOVE: {
		uint32_t flags = op == OP_MOVE && nb >= 3 ? blk_u32(&b[2]) : 2;

		if (nb < 2)
			goto param;
		blk_path(&b[0], p0, sizeof(p0));
		blk_path(&b[1], p1, sizeof(p1));
		d = map_path(p0, ap, sizeof(ap));
		d2 = map_path(p1, ap2, sizeof(ap2));
		if (!d || !d2)
			st = FS_PATH_NOT_FOUND;
		else if (!d2->writable || ((flags & 2) && !d->writable))
			st = FS_ACCESS_DENIED;
		else if (access(ap, F_OK))
			st = FS_PATH_NOT_FOUND;
		else if (flags & 2)	/* rename / move with kill */
			st = (mkdirs_for(ap2) || rename(ap, ap2)) ? fs_err(errno) : FS_OK;
		else			/* move as copy (stock flag 0x10001) */
			st = copy_file(ap, ap2);
		logm("#%lu %s %s -> %s flags 0x%x -> %d", nreq, op == OP_MOVE ? "move" : "rename",
		     p0, p1, flags, st);
		rep_i32(&r, st);
		break;
	}
	case OP_FIND_FIRST: {
		unsigned char e[52] = { 0 }, nbuf[1024];
		uint32_t nlen = 0, cap;

		if (nb < 4)
			goto param;
		blk_path(&b[0], p0, sizeof(p0));
		cap = blk_u32(&b[3]);
		if (cap > 500)
			cap = 500;
		st = do_find_first(p0, b[1].len ? b[1].p[0] : 0, b[2].len ? b[2].p[0] : 0, note,
				   sizeof(note));
		if (st > 0) {
			int32_t h = st;

			st = find_advance(h, cap, e, nbuf, &nlen);
			if (st)
				find_free(h);
			else
				st = h;
		}
		logm("#%lu findfirst %s -> %d %s", nreq, p0, st, note);
		rep_i32(&r, st);
		rep_block(&r, e, 52);
		rep_block(&r, nbuf, nlen);
		break;
	}
	case OP_FIND_NEXT: {
		unsigned char e[52] = { 0 }, nbuf[1024];
		uint32_t nlen = 0, cap;
		int32_t h;

		if (nb < 2)
			goto param;
		h = blk_u32(&b[0]);
		cap = blk_u32(&b[1]);
		if (cap > 500)
			cap = 500;
		st = find_advance(h, cap, e, nbuf, &nlen);
		if (st == FS_NO_MORE_FILES || st == FS_FILE_NOT_FOUND)
			find_free(h);
		logm("#%lu findnext h%d -> %d", nreq, h, st);
		rep_i32(&r, st);
		rep_block(&r, e, 52);
		rep_block(&r, nbuf, nlen);
		break;
	}
	case OP_FIND_CLOSE:
		if (nb >= 1)
			find_free(blk_u32(&b[0]));
		logm("#%lu findclose", nreq);
		rep_i32(&r, FS_OK);
		break;
	case OP_UNLOCK_ALL:
		rep_i32(&r, 1);
		logm("#%lu unlockall -> 1", nreq);
		break;
	case OP_SET_DISK_FLAG:
	case OP_LOCK_FAT:
	case OP_CLEAR_DISK_FLAG:
		rep_i32(&r, 0);
		logm("#%lu op 0x%x -> 0", nreq, op);
		break;
	case OP_GET_DRIVE: {
		uint32_t t, s, m;

		if (nb < 3)
			goto param;
		t = blk_u32(&b[0]);
		s = blk_u32(&b[1]);
		m = blk_u32(&b[2]);
		st = -2;
		if ((t & 0x1C) && !(t & 0xFFFFFFE3u) && s && !(t != 0x10 && s > 2) &&
		    !(t == 0x10 && s > 1) && !(m != 1 && (m & 1)) && !(m != 2 && (m & 2)) && t == 4)
			st = 0x5A;	/* 'Z' */
		logm("#%lu getdrive type 0x%x serial %u mask 0x%x -> %d", nreq, t, s, m, st);
		rep_i32(&r, st);
		break;
	}
	case OP_DISK_INFO: {
		unsigned char info[84] = { 0 };
		struct statvfs sv;
		char base[512];

		if (nb < 1)
			goto param;
		blk_path(&b[0], p0, sizeof(p0));
		d = strlen(p0) >= 2 ? drive_of(p0[0]) : NULL;
		if (!d) {
			st = FS_PATH_NOT_FOUND;
		} else {
			drive_root(d, base, sizeof(base));
			if (statvfs(base, &sv)) {
				st = -1;
			} else {
				unsigned long bs = sv.f_frsize ? sv.f_frsize : 512;

				wr32(info + 48, 512);
				wr32(info + 52, bs / 512 ? bs / 512 : 1);
				wr32(info + 56, sv.f_blocks);
				wr32(info + 64, 512);
			}
		}
		logm("#%lu diskinfo %s -> %d", nreq, p0, st);
		rep_i32(&r, st);
		rep_block(&r, info, 84);
		break;
	}
	case OP_FOLDER_SIZE:
	case OP_COUNT: {
		struct stat sb;

		if (nb < 1)
			goto param;
		blk_path(&b[0], p0, sizeof(p0));
		if (!map_path(p0, ap, sizeof(ap)) || stat(ap, &sb)) {
			st = FS_PATH_NOT_FOUND;
		} else if (op == OP_FOLDER_SIZE) {
			st = (int32_t)tree_size(ap);
		} else if (S_ISDIR(sb.st_mode)) {
			DIR *dp = opendir(ap);

			st = 0;
			if (dp) {
				while (readdir(dp))
					st++;
				closedir(dp);
			}
		} else {
			st = 1;
		}
		logm("#%lu %s %s -> %d", nreq, op == OP_COUNT ? "count" : "foldersize", p0, st);
		rep_i32(&r, st);
		break;
	}
	case OP_CLUSTER_SIZE: {
		struct statvfs sv;
		char base[512];

		drive_root(&drives[0], base, sizeof(base));
		st = statvfs(base, &sv) ? -1 : (int32_t)(sv.f_frsize ? sv.f_frsize : 512);
		logm("#%lu clustersize -> %d", nreq, st);
		rep_i32(&r, st);
		break;
	}
	case OP_OPEN_HINT: {
		if (nb < 3)
			goto param;
		blk_path(&b[0], p0, sizeof(p0));
		st = (map_path(p0, ap, sizeof(ap)) && !access(ap, F_OK)) ? FS_OK :
		     FS_PATH_NOT_FOUND;
		logm("#%lu openhint %s -> %d", nreq, p0, st);
		rep_i32(&r, st);
		rep_block(&r, b[2].p, b[2].len);
		break;
	}
	case OP_CMPT_READ: {
		unsigned char desc[40] = { 0 }, ret0[8], z[4] = { 0 }, cnt[4];
		uint32_t steps, off, ln;
		unsigned char *data = NULL;
		ssize_t n = 0;
		int fd;

		if (nb < 2)
			goto param;
		blk_path(&b[0], p0, sizeof(p0));
		memcpy(desc, b[1].p, b[1].len < 40 ? b[1].len : 40);
		steps = rd32(desc);
		off = rd32(desc + 20);
		ln = rd32(desc + 32);
		if (ln > CMPT_MAX)
			ln = CMPT_MAX;
		if (!map_path(p0, ap, sizeof(ap))) {
			st = FS_PATH_NOT_FOUND;
		} else if ((fd = open(ap, O_RDONLY)) < 0) {
			st = fs_err(errno);
		} else {
			data = malloc(ln ? ln : 1);
			n = pread(fd, data, ln, off);
			if (n < 0) {
				st = fs_err(errno);
				n = 0;
			}
			close(fd);
		}
		logm("#%lu cmpt_read %s off %u len %u -> %d got %zd", nreq, p0, off, ln, st, n);
		wr32(ret0, st ? 0 : steps);
		wr32(ret0 + 4, (uint32_t)st);
		rep_block(&r, ret0, 8);
		rep_block(&r, z, 4);
		wr32(cnt, n);
		rep_block(&r, cnt, 4);
		rep_block(&r, data ? data : z, n);
		free(data);
		break;
	}
	case OP_CMPT_WRITE: {
		unsigned char desc[48] = { 0 }, ret0[8], hb[4], wb[4];
		uint32_t flags, retops = 0, ln, pl;
		int32_t soff, h;
		uint32_t whence;
		ssize_t written = 0;
		struct handle *e;
		int fd;

		if (nb < 3)
			goto param;
		blk_path(&b[0], p0, sizeof(p0));
		memcpy(desc, b[1].p, b[1].len < 48 ? b[1].len : 48);
		flags = rd32(desc);
		soff = (int32_t)rd32(desc + 16);
		whence = rd32(desc + 20);
		ln = rd32(desc + 28);
		h = (int32_t)rd32(desc + 32);
		pl = b[2].len;
		if (ln && ln < pl)
			pl = ln;
		e = h_get(h);
		if (!e) {
			if (flags & 0x1) {
				d = map_path(p0, ap, sizeof(ap));
				if (!d) {
					st = FS_FILE_NOT_FOUND;
				} else if (!d->writable) {
					st = FS_ACCESS_DENIED;
				} else if (mkdirs_for(ap) ||
					   (fd = open(ap, O_RDWR | O_CREAT, 0660)) < 0) {
					st = fs_err(errno);
				} else {
					h = h_alloc(fd, 1, ap);
					if (h < 0) {
						st = h;
						h = FS_FILE_NOT_FOUND;
					} else {
						retops |= 0x1;
						e = h_get(h);
					}
				}
			} else {
				st = FS_FILE_NOT_FOUND;
			}
		}
		if (!st && (flags & 0x4) && e) {
			if (lseek(e->fd, soff, (whence & 3) == 1 ? SEEK_CUR :
				  (whence & 3) == 2 ? SEEK_END : SEEK_SET) < 0)
				st = fs_err(errno);
			else
				retops |= 0x4;
		}
		if (!st && (flags & 0x20) && e) {
			written = write(e->fd, b[2].p, pl);
			if (written < 0) {
				st = fs_err(errno);
				written = 0;
			} else {
				retops |= 0x20;
			}
		}
		if ((flags & 0x10) && h_get(h)) {
			if (!h_close(h))
				retops |= 0x10;
		}
		logm("#%lu cmpt_write %s flags 0x%x len %u -> %d wrote %zd h%d", nreq, p0, flags,
		     pl, st, written, h);
		wr32(ret0, retops);
		wr32(ret0 + 4, (uint32_t)st);
		rep_block(&r, ret0, 8);
		wr32(hb, (uint32_t)h);
		rep_block(&r, hb, 4);
		wr32(wb, written);
		rep_block(&r, wb, 4);
		break;
	}
	case OP_XDELETE:
	case OP_RESTORE:
		/* never wipe or restore the NVRAM copy on request of the modem */
		if (nb >= 1)
			blk_path(&b[0], p0, sizeof(p0));
		logm("#%lu op 0x%x %s -> refused (-16)", nreq, op, p0);
		rep_i32(&r, FS_ACCESS_DENIED);
		break;
	case OP_OTP_QUERY_LEN: {
		unsigned char z[4] = { 0 };

		logm("#%lu otp query -> -2", nreq);
		rep_i32(&r, FS_PARAM_ERROR);
		rep_block(&r, z, 4);
		break;
	}
	case OP_OTP_READ:
		logm("#%lu otp read -> -2", nreq);
		rep_i32(&r, FS_PARAM_ERROR);
		rep_block(&r, "", 0);
		break;
	default:
		goto param;
	}
	rep_send(&r, req);
	return;

param:
	/* every FS op gets an answer: the modem's FS client waits synchronously */
	logm("#%lu op 0x%x (%u blocks) -> -2 (not handled)", nreq, op, nb);
	free(r.buf);
	rep_init(&r, op);
	if (op >= 0x1000 && op <= 0x10FF)
		rep_i32(&r, FS_PARAM_ERROR);
	rep_send(&r, req);
}

/* complete request at buf? returns its length or 0 */
static size_t frame_len(const unsigned char *buf, size_t len)
{
	uint32_t nb, i, l;
	size_t off = 24;

	if (len < 24)
		return 0;
	nb = rd32(buf + 20);
	if (nb > MAX_BLOCKS)
		return 0;
	for (i = 0; i < nb; i++) {
		if (off + 4 > len)
			return 0;
		l = rd32(buf + off);
		off += 4;
		if (l > len - off)
			return 0;
		off += (l + 3) & ~3u;
	}
	return off <= len ? off : len;
}

static volatile sig_atomic_t stop;

static void on_sig(int s)
{
	(void)s;
	stop = 1;
}

int main(int argc, char **argv)
{
	static unsigned char pkt[65536];
	unsigned char *pend = NULL;
	size_t plen = 0;
	int c;

	const char *testreq = NULL;

	while ((c = getopt(argc, argv, "r:l:d:T:v")) != -1) {
		if (c == 'T')
			testreq = optarg;
		else if (c == 'r')
			root = optarg;
		else if (c == 'l')
			logpath = optarg;
		else if (c == 'd')
			devpath = optarg;
		else if (c == 'v')
			log_requests = 2;
		else
			return 2;
	}
	if (testreq) {
		FILE *f = fopen(testreq, "rb");
		size_t n;

		if (!f)
			return 1;
		n = fread(pkt, 1, sizeof(pkt), f);
		fclose(f);
		logf = stderr;
		fs_fd = STDOUT_FILENO;
		if (frame_len(pkt, n) != n)
			logm("test request incomplete (%zu bytes)", n);
		handle_req(pkt, n);
		return 0;
	}
	/* "-l -": standard error (the journal of the modem service), requests only with -v */
	if (!strcmp(logpath, "-")) {
		logf = stderr;
		if (log_requests < 2)
			log_requests = 0;
	} else {
		logf = fopen(logpath, "a");
	}
	signal(SIGTERM, on_sig);
	signal(SIGINT, on_sig);
	signal(SIGPIPE, SIG_IGN);
	if (access(root, F_OK)) {
		logm("copy root %s missing (lisbon-modem-nvcopy)", root);
		fprintf(stderr, "lisbon-modem-fsd: %s missing\n", root);
		return 1;
	}
	fs_fd = open(devpath, O_RDWR);
	if (fs_fd < 0) {
		logm("open %s: %s", devpath, strerror(errno));
		perror(devpath);
		return 1;
	}
	logm("fsd start, root %s", root);
	pend = malloc(MAX_REQ);
	while (!stop) {
		ssize_t n = read(fs_fd, pkt, sizeof(pkt));
		size_t used;

		if (n < 0) {
			if (errno == EINTR)
				continue;
			logm("read: %s", strerror(errno));
			break;
		}
		if (n < 20)
			continue;
		/* continuation: keep the first header, take the newest sequence, drop hdr+op */
		if (plen && plen + n - 20 <= MAX_REQ) {
			memcpy(pend + 8, pkt + 8, 4);
			memcpy(pend + plen, pkt + 20, n - 20);
			plen += n - 20;
		} else {
			if (plen)
				logm("dropping %zu bytes of an incomplete request", plen);
			memcpy(pend, pkt, n);
			plen = n;
		}
		while (plen && (used = frame_len(pend, plen))) {
			handle_req(pend, used);
			memmove(pend, pend + used, plen - used);
			plen -= used;
			if (plen && plen < 24)
				plen = 0;
		}
	}
	h_close_all();
	logm("fsd stop after %lu requests", nreq);
	close(fs_fd);
	return 0;
}
