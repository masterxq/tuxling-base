// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * lisbon-mdlog - probe for the internal log of the MT6785 modem over the CCB shared memory (eccci.ko).
 *
 *   lisbon-mdlog info                 CCB layout, control headers of the log user, modem state (read only;
 *                                     the log port stays closed, so the kernel status poller stays off)
 *   lisbon-mdlog run [options]        register as AP reader, start the modem log, record raw pages
 *       -o FILE      recording (default /root/mdlog/mdlog-<boottime>.bin)
 *       -t SEC       recording time after the start sequence (default 60)
 *       -f FILE      filter file sent over the PS buffer ("-f none": no filter)
 *       -m N         value in the "host ready" message (default 1)
 *       -2           second form of the "host ready" message
 *       -v           ask the modem for its version string before the start
 *       -O VER,FLAGS send the logging option message (two bytes)
 *       -c           control path only: reset, ready, stop (no filter, no recording time)
 *       -L MIB       size limit of the recording (default 64)
 *       -R           also map /dev/ccci_raw_dhl (read only): its first 4 KiB at the start, a copy of
 *                    the whole area after the stop (the data pages of the buffers only describe chunks
 *                    in that area); during the run the chunk named by every data page is recorded
 *   lisbon-mdlog mark TEXT            mark in the running recording (AP time)
 *   lisbon-mdlog bootmode 0|1|2       boot log mode for the next modem start (read by lisbon-mdinit)
 *   lisbon-mdlog dump FILE [-x BUF]   summary of a recording, -x: first bytes of every page of BUF
 *
 * Kernel side (vendor eccci 4.14, GPL-2.0, unchanged in our port): /dev/ccci_ccb_ctrl maps the control
 * headers (struct buffer_header, 64 bytes per buffer, port/port_smem.h), /dev/ccci_ccb_dhl maps the data
 * area of the log user and offers CCCI_IOC_SMEM_RX_POLL (blocks until the modem rings the CCB doorbell
 * over CCIF), CCCI_IOC_SMEM_TX_NOTIFY (rings it towards the modem) and CCCI_IOC_SMEM_GET_STATE. Data area
 * layout: for every buffer of the user (ccb_configs[], mt6785/ccci_platform.c) the modem->AP ring, then the
 * AP->modem ring. Opening /dev/ccci_ccb_dhl marks the log as a critical user: the kernel then polls the modem
 * status every 15 s and forces a modem assert if it does not answer within 15 s (fsm/ccci_fsm_poller.c).
 *
 * Ring and control protocol:
 *   page:     u32 state (0x11111111 reserved, 0x22222222 complete), u32 length, payload
 *   ring:     modem->AP: the modem advances write, the reader advances read and then free (one page at a
 *             time); AP->modem: the writer reserves with alloc, completes in order and advances write;
 *             one page stays empty. +0x00 of both halves 0xDDBBCCAA (modem side set up), +0x1c 0x1100FFEE
 *             while an AP reader is registered, 0xEEFF0011 otherwise (set by lisbon-mdinit).
 *   control:  buffer 0, 12 byte header: 0x59, 0, u16 payload length, u32 parameter, result (0 = request,
 *             else answer), message id, token, XOR of bytes 0..10; payload up to 244 bytes.
 *   filter:   file with u32 0x2454abcd, u32 version 2, then the filter body, sent in blocks of 1024 bytes
 *             into the AP->modem ring of buffer 2 (pages of at most page size - 8 bytes).
 *
 * Recording: 32 byte file header, then records (24 byte header + payload padded to 8 bytes), see
 * struct rec_hdr. Pages are stored raw; nothing is decoded here. Identifiers that the modem may write into
 * its log stay in the recording: recordings are kept locally and never published.
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

/* ------------------------------------------------------------------ kernel ABI (eccci/inc/ccci_core.h) */
#define CCCI_IOC_MAGIC			'C'
#define CCCI_IOC_GET_MD_STATE		_IOR(CCCI_IOC_MAGIC, 1, unsigned int)
#define CCCI_IOC_SMEM_LEN		_IOR(CCCI_IOC_MAGIC, 49, unsigned int)
#define CCCI_IOC_SMEM_TX_NOTIFY		_IOW(CCCI_IOC_MAGIC, 50, unsigned int)
#define CCCI_IOC_SMEM_RX_POLL		_IOR(CCCI_IOC_MAGIC, 51, unsigned int)
#define CCCI_IOC_SMEM_GET_STATE		_IOR(CCCI_IOC_MAGIC, 53, unsigned int)
#define CCCI_IOC_MDLOG_DUMP_DONE	_IO(CCCI_IOC_MAGIC, 56)
#define CCCI_IOC_GET_CCB_CONFIG_LENGTH	_IOR(CCCI_IOC_MAGIC, 63, unsigned int)

struct ccci_ccb_config {		/* natural alignment, 24 bytes */
	unsigned int user_id;
	unsigned char core_id;
	unsigned int dl_page_size;
	unsigned int ul_page_size;
	unsigned int dl_buff_size;
	unsigned int ul_buff_size;
};

struct ccb_ctrl_info {
	unsigned int user_id;
	unsigned int ctrl_offset;
	unsigned int ctrl_addr;
	unsigned int ctrl_length;
};

#define CCCI_IOC_GET_CCB_CONFIG		_IOWR(CCCI_IOC_MAGIC, 64, struct ccci_ccb_config)
#define CCCI_IOC_CCB_CTRL_INFO		_IOWR(CCCI_IOC_MAGIC, 71, struct ccb_ctrl_info)

enum { MDS_INVALID = 0, MDS_BOOTING = 1, MDS_READY = 2, MDS_EXCEPTION = 3 };
#define CCB_USER_OK		1	/* port state after CCCI_IOC_CCB_CTRL_INFO (port_smem.h) */
#define LOG_USER		0	/* CCB users count from SMEM_USER_CCB_START: 0 = log user */

/* struct buffer_header (port/port_smem.h): offsets of one half; modem->AP at +0, AP->modem at +0x20 */
#define HDR_SIZE	64
#define HALF_UL		0x20
enum { H_GUARD = 0x00, H_ALLOC = 0x04, H_FREE = 0x08, H_READ = 0x0c, H_WRITE = 0x10, H_PAGE = 0x14,
       H_SIZE = 0x18, H_GUARD_E = 0x1c };

/* ------------------------------------------------------------------ ring and control protocol values */
#define GUARD_MODEM		0xDDBBCCAAu	/* +0x00: modem side of the half set up */
#define GUARD_IDLE		0xEEFF0011u	/* +0x1c: no AP reader (as written by lisbon-mdinit) */
#define GUARD_READER		0x1100FFEEu	/* +0x1c: AP reader registered */
#define PAGE_RESERVED		0x11111111u
#define PAGE_DONE		0x22222222u
#define PAGE_HDR		8

#define CTL_MAGIC		0x59
#define CTL_HDR			12
#define CTL_MAX_PAYLOAD		244

/* message ids, own names; direction AP->modem unless noted */
#define MSG_HOST_READY		0x00	/* payload u32 mode */
#define MSG_HOST_STOP		0x01
#define MSG_RESET		0x05	/* payload u32 3 */
#define MSG_MD_TEXT_A		0x06	/* modem->AP notification with text, no answer */
#define MSG_MD_QUERY_STATE	0x08	/* modem->AP: is the AP logging? */
#define MSG_HOST_READY_2	0x09	/* second form of MSG_HOST_READY */
#define MSG_QUERY_VERSION	0x0e
#define MSG_MD_TEXT_B		0x14	/* modem->AP notification with text, no answer */
#define MSG_OPTION		0x20	/* payload two bytes: version, flags */

#define RES_OK			1	/* answer codes seen in the stock user space */
#define RES_NOT_LOGGING		2
#define RES_UNKNOWN		3

#define FILTER_MAGIC		0x2454abcdu
#define FILTER_VERSION		2
#define FILTER_BLOCK		1024

#define BUF_CTRL		0
#define BUF_PS			2
#define MAX_BUFS		32

/* ------------------------------------------------------------------ recording format */
#define FILE_MAGIC		"LMDLOG\0\1"
#define FILE_HDR		32

enum rec_type {
	REC_DL_PAGE = 1,	/* complete modem->AP page: payload = page payload, len = page length */
	REC_STALE_PAGE = 2,	/* page that was pending when the probe registered */
	REC_UL_PAGE = 3,	/* page written by the probe (control, filter) */
	REC_MARK = 4,		/* AP mark (text) */
	REC_NOTE = 5,		/* probe event (text) */
	REC_BAD_PAGE = 6,	/* page with a wrong state word or length: raw 8 byte page header + payload */
	REC_HEADERS = 7,	/* snapshot of the control headers of the log user */
	REC_RAW_HEAD = 8,	/* first bytes of the raw log area (/dev/ccci_raw_dhl) at the start */
	REC_RAW_SNAP = 9,	/* part of the raw log area after the stop, index = offset */
	REC_RAW_CHUNK = 10,	/* chunk of the raw log area named by a data page: u32 offset, u32 length, data */
};

/*
 * Data pages of the buffers 2..5 are descriptors of chunks in the raw log area (seen on the device):
 * word 2 = 2: PS, chunk in slot (word 4 >> 17) mod RAW_PS_SLOTS of RAW_SLOT bytes, at word 4 & 0xffff,
 * length word 9; word 2 = 1: chunk at offset word 3, length word 8.
 */
#define RAW_SLOT		0x20000
#define RAW_PS_SLOTS		56

struct rec_hdr {		/* little endian, 24 bytes */
	uint16_t type;
	uint16_t buf;
	uint32_t len;
	uint32_t index;		/* page index in the ring */
	uint32_t seq;		/* running record number */
	uint64_t t_ns;		/* CLOCK_BOOTTIME of the AP when the probe saw the page */
};

/* ------------------------------------------------------------------ state */
struct ring {
	volatile uint32_t *h;		/* half of the control header */
	volatile uint32_t *base;	/* first page */
	uint32_t pages, psize;
};

struct cbuf {
	struct ring dl, ul;
	uint8_t core_id;
	uint64_t pages, bytes, bad;
};

struct ccb {
	unsigned char *ctrl_map;
	size_t ctrl_len;
	unsigned char *data_map;
	size_t data_len;
	volatile uint32_t *hdrs;	/* control headers of the log user */
	unsigned int nbuf;
	struct cbuf b[MAX_BUFS];
};

struct io {
	/* > 0: doorbell rang, 0: timeout or signal, < 0: -errno (-ENODEV: modem stops) */
	int (*wait)(struct io *io, uint32_t mask, int timeout_ms);
	int (*notify)(struct io *io, uint8_t core_id);
	int (*md_state)(struct io *io);
	void (*dump_done)(struct io *io);
	int fd;
	void *priv;
};

struct opts {
	const char *out, *filter;
	long run_ms, ack_ms, limit;
	uint32_t ready_value;
	int ready2, version, ctl_only, option, opt_ver, opt_flags, retries_ready, raw;
};

enum step { ST_RESET, ST_VERSION, ST_READY, ST_OPTION, ST_FILTER, ST_RUN, ST_STOP, ST_DONE };
static const char *const step_name[] = { "reset", "version", "ready", "option", "filter", "run", "stop", "done" };

struct session {
	struct ccb *c;
	const volatile uint32_t *raw;	/* raw log area or NULL */
	size_t raw_len;
	struct io *io;
	const struct opts *o;
	FILE *rec;
	uint32_t seq;
	uint64_t rec_bytes;
	uint8_t token;
	int running;		/* answer to the modem's state query */
	/* pending control request */
	int want_id, want_token, want_result, retries_left;
	unsigned char want_msg[CTL_HDR + CTL_MAX_PAYLOAD];
	unsigned int want_len;
	uint64_t want_deadline;
	unsigned char answer[1024];	/* answers can be longer than requests (version: 384 bytes) */
	unsigned int answer_len;
	/* results */
	int failed_step, failed_result;
	uint64_t t_start, t_run, t_stop;
	uint64_t ctl_in, ctl_answers, ctl_requests, ctl_bad;
	int md_stopped, md_exception;
};

static volatile sig_atomic_t stop_req, mark_req;
static int stop_handled;		/* the session took the stop request: waits block again */
static const char *run_dir = "/run/lisbon-mdlog";

/* ------------------------------------------------------------------ helpers */
static uint64_t now_ns(clockid_t c)
{
	struct timespec ts;

	clock_gettime(c, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ull + ts.tv_nsec;
}

static uint64_t boot_ns(void)
{
	return now_ns(CLOCK_BOOTTIME);
}

static uint64_t mono_ms(void)
{
	return now_ns(CLOCK_MONOTONIC) / 1000000ull;
}

static void logm(const char *fmt, ...)
{
	uint64_t t = boot_ns();
	va_list ap;

	fprintf(stderr, "[%5llu.%03llu] ", (unsigned long long)(t / 1000000000ull),
		(unsigned long long)(t / 1000000ull % 1000));
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
}

static uint32_t le32(const unsigned char *p)
{
	return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24;
}

static void put32(unsigned char *p, uint32_t v)
{
	p[0] = v;
	p[1] = v >> 8;
	p[2] = v >> 16;
	p[3] = v >> 24;
}

/*
 * The data area is mapped non-cached (device memory on arm64): only aligned 32-bit accesses, no memcpy
 * (unaligned loads and stores fault there).
 */
static void copy_in(unsigned char *dst, const volatile uint32_t *src, uint32_t len)
{
	uint32_t i, w;

	for (i = 0; i < len; i += 4) {
		w = src[i / 4];
		memcpy(dst + i, &w, len - i < 4 ? len - i : 4);
	}
}

static void copy_out(volatile uint32_t *dst, const unsigned char *src, uint32_t len)
{
	uint32_t i, w;

	for (i = 0; i < len; i += 4) {
		w = 0;
		memcpy(&w, src + i, len - i < 4 ? len - i : 4);
		dst[i / 4] = w;
	}
}

static inline void mb(void)
{
	__sync_synchronize();
}

static uint32_t hget(const struct ring *r, int off)
{
	return r->h[off / 4];
}

static void hset(const struct ring *r, int off, uint32_t v)
{
	r->h[off / 4] = v;
}

static volatile uint32_t *page_at(const struct ring *r, uint32_t i)
{
	return r->base + (size_t)r->psize * i / 4;
}

/* ------------------------------------------------------------------ recording */
static void rec_write(struct session *s, int type, int buf, uint32_t index, const void *data, uint32_t len)
{
	static const unsigned char zero[8];
	struct rec_hdr h;
	uint32_t pad = (8 - (len & 7)) & 7;

	if (!s->rec)
		return;
	if (s->o->limit && s->rec_bytes + sizeof(h) + len > (uint64_t)s->o->limit) {
		if (!stop_req)
			logm("size limit %ld bytes reached, stopping", s->o->limit);
		stop_req = 1;
		return;
	}
	memset(&h, 0, sizeof(h));
	h.type = type;
	h.buf = buf;
	h.len = len;
	h.index = index;
	h.seq = s->seq++;
	h.t_ns = boot_ns();
	fwrite(&h, sizeof(h), 1, s->rec);
	if (len)
		fwrite(data, 1, len, s->rec);
	if (pad)
		fwrite(zero, 1, pad, s->rec);
	s->rec_bytes += sizeof(h) + len + pad;
}

static void note(struct session *s, const char *fmt, ...)
{
	char t[512];
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vsnprintf(t, sizeof(t), fmt, ap);
	va_end(ap);
	if (n < 0)
		return;
	if (n >= (int)sizeof(t))
		n = sizeof(t) - 1;
	logm("%s", t);
	rec_write(s, REC_NOTE, 0, 0, t, n);
}

static void rec_headers(struct session *s)
{
	unsigned char snap[MAX_BUFS * HDR_SIZE];
	unsigned int n = s->c->nbuf * HDR_SIZE;

	copy_in(snap, s->c->hdrs, n);
	rec_write(s, REC_HEADERS, 0, 0, snap, n);
}

static FILE *rec_open(const char *path)
{
	unsigned char h[FILE_HDR];
	FILE *f = fopen(path, "wbx");

	if (!f)
		return NULL;
	memset(h, 0, sizeof(h));
	memcpy(h, FILE_MAGIC, 8);
	put32(h + 8, FILE_HDR);
	put32(h + 12, sizeof(struct rec_hdr));
	{
		uint64_t b = boot_ns(), r = now_ns(CLOCK_REALTIME);

		memcpy(h + 16, &b, 8);
		memcpy(h + 24, &r, 8);
	}
	fwrite(h, 1, sizeof(h), f);
	return f;
}

/* ------------------------------------------------------------------ CCB layout */
/*
 * Fill the ring descriptors from the kernel configuration of the log user. cfg: all CCB buffers
 * (GET_CCB_CONFIG), hdrs: control headers of the log user, data: its data area.
 */
static int ccb_layout(struct ccb *c, const struct ccci_ccb_config *cfg, unsigned int ncfg,
		      volatile uint32_t *hdrs, unsigned char *data, size_t data_len)
{
	size_t off = 0;
	unsigned int i;

	c->nbuf = 0;
	c->hdrs = hdrs;
	for (i = 0; i < ncfg; i++) {
		struct cbuf *b;

		if (cfg[i].user_id != LOG_USER)
			continue;
		if (c->nbuf == MAX_BUFS)
			return -1;
		if (!cfg[i].dl_page_size || !cfg[i].ul_page_size || cfg[i].dl_page_size % 4 ||
		    cfg[i].ul_page_size % 4 || cfg[i].dl_buff_size % cfg[i].dl_page_size ||
		    cfg[i].ul_buff_size % cfg[i].ul_page_size)
			return -1;
		b = &c->b[c->nbuf];
		memset(b, 0, sizeof(*b));
		b->core_id = cfg[i].core_id;
		b->dl.h = hdrs + c->nbuf * HDR_SIZE / 4;
		b->ul.h = b->dl.h + HALF_UL / 4;
		b->dl.psize = cfg[i].dl_page_size;
		b->dl.pages = cfg[i].dl_buff_size / cfg[i].dl_page_size;
		b->ul.psize = cfg[i].ul_page_size;
		b->ul.pages = cfg[i].ul_buff_size / cfg[i].ul_page_size;
		if (off + cfg[i].dl_buff_size + cfg[i].ul_buff_size > data_len)
			return -1;
		b->dl.base = (volatile uint32_t *)(data + off);
		off += cfg[i].dl_buff_size;
		b->ul.base = (volatile uint32_t *)(data + off);
		off += cfg[i].ul_buff_size;
		c->nbuf++;
	}
	return c->nbuf > BUF_PS ? 0 : -1;
}

/* modem side set up and kernel values (page size, buffer size) as configured */
static int ccb_check(const struct ccb *c, char *why, size_t n)
{
	unsigned int i;

	for (i = 0; i < c->nbuf; i++) {
		const struct cbuf *b = &c->b[i];

		if (hget(&b->dl, H_PAGE) != b->dl.psize || hget(&b->ul, H_PAGE) != b->ul.psize ||
		    hget(&b->dl, H_SIZE) != b->dl.psize * b->dl.pages ||
		    hget(&b->ul, H_SIZE) != b->ul.psize * b->ul.pages) {
			snprintf(why, n, "buffer %u: header sizes differ from the kernel configuration", i);
			return -1;
		}
		if (hget(&b->dl, H_GUARD) != GUARD_MODEM || hget(&b->ul, H_GUARD) != GUARD_MODEM) {
			snprintf(why, n, "buffer %u: modem side not set up (guard %08x/%08x)", i,
				 hget(&b->dl, H_GUARD), hget(&b->ul, H_GUARD));
			return -1;
		}
	}
	return 0;
}

/* ------------------------------------------------------------------ ring access */
static int ring_avail(const struct ring *r)
{
	uint32_t rd = hget(r, H_READ), wr = hget(r, H_WRITE);

	if (rd >= r->pages || wr >= r->pages)
		return -1;
	return (wr + r->pages - rd) % r->pages;
}

/*
 * Take the next complete modem->AP page. Returns the page length (>= 0) with the payload in out
 * (out holds psize bytes), -1 if empty, -2 on a page with a wrong state word or length (raw page header
 * in out[0..7], payload clipped behind it, *len_out = bytes in out), -3 on indices out of range.
 */
static int ring_get(struct ring *r, unsigned char *out, uint32_t *index, uint32_t *len_out)
{
	uint32_t rd, st, len, max = r->psize - PAGE_HDR;
	volatile uint32_t *p;
	int a = ring_avail(r), ret;

	if (a < 0)
		return -3;
	if (a == 0)
		return -1;
	rd = hget(r, H_READ);
	p = page_at(r, rd);
	mb();
	st = p[0];
	len = p[1];
	*index = rd;
	if (st != PAGE_DONE || len > max) {
		put32(out, st);
		put32(out + 4, len);
		copy_in(out + PAGE_HDR, p + 2, max);
		*len_out = r->psize;
		ret = -2;
	} else {
		copy_in(out, p + 2, len);
		*len_out = len;
		ret = len;
	}
	mb();
	rd = (rd + 1) % r->pages;
	hset(r, H_READ, rd);
	hset(r, H_FREE, rd);
	mb();
	return ret;
}

/* free pages in an AP->modem ring (one stays empty) */
static int ring_room(const struct ring *r)
{
	uint32_t al = hget(r, H_ALLOC), fr = hget(r, H_FREE);

	if (al >= r->pages || fr >= r->pages)
		return -1;
	return (fr + r->pages - al - 1) % r->pages;
}

/* write one page into an AP->modem ring; 0 ok, -1 full, -2 broken ring, -3 too long */
static int ring_put(struct ring *r, const unsigned char *data, uint32_t len, uint32_t *index)
{
	uint32_t al;
	volatile uint32_t *p;
	int room = ring_room(r);

	if (len > r->psize - PAGE_HDR)
		return -3;
	if (room < 0 || hget(r, H_GUARD) != GUARD_MODEM || hget(r, H_GUARD_E) != GUARD_READER)
		return -2;
	if (room == 0)
		return -1;
	al = hget(r, H_ALLOC);
	p = page_at(r, al);
	p[0] = PAGE_RESERVED;
	hset(r, H_ALLOC, (al + 1) % r->pages);
	copy_out(p + 2, data, len);
	p[1] = len;
	mb();
	p[0] = PAGE_DONE;
	mb();
	/* single writer: everything up to alloc is complete */
	hset(r, H_WRITE, hget(r, H_ALLOC));
	mb();
	*index = al;
	return 0;
}

/* ------------------------------------------------------------------ control messages */
static unsigned int ctl_build(unsigned char *m, int id, uint32_t param, int result, int token,
			      const void *payload, unsigned int plen)
{
	unsigned int i;
	unsigned char x = 0;

	memset(m, 0, CTL_HDR);
	m[0] = CTL_MAGIC;
	m[2] = plen;
	m[3] = plen >> 8;
	put32(m + 4, param);
	m[8] = result;
	m[9] = id;
	m[10] = token;
	for (i = 0; i < 11; i++)
		x ^= m[i];
	m[11] = x;
	if (plen)
		memcpy(m + CTL_HDR, payload, plen);
	return CTL_HDR + plen;
}

/* 0 ok, -1 too short / wrong magic / payload length, -2 checksum */
static int ctl_parse(const unsigned char *m, uint32_t len, unsigned int *plen)
{
	unsigned int i;
	unsigned char x = 0;

	if (len < CTL_HDR || m[0] != CTL_MAGIC)
		return -1;
	*plen = m[2] | m[3] << 8;
	if (*plen > len - CTL_HDR)
		return -1;
	for (i = 0; i < 11; i++)
		x ^= m[i];
	return x == m[11] ? 0 : -2;
}

static int send_page(struct session *s, int buf, const unsigned char *m, uint32_t len, int wait_ms)
{
	struct ring *r = &s->c->b[buf].ul;
	uint64_t until = mono_ms() + wait_ms;
	uint32_t idx;
	int ret;

	for (;;) {
		ret = ring_put(r, m, len, &idx);
		if (ret != -1 || mono_ms() >= until || stop_req)
			break;
		usleep(10000);
	}
	if (ret)
		return ret;
	rec_write(s, REC_UL_PAGE, buf, idx, m, len);
	s->io->notify(s->io, s->c->b[buf].core_id);
	return 0;
}

static int request(struct session *s, int id, const void *payload, unsigned int plen, int retries)
{
	s->token++;
	s->want_len = ctl_build(s->want_msg, id, 0, 0, s->token, payload, plen);
	s->want_id = id;
	s->want_token = s->token;
	s->want_result = -1;
	s->answer_len = 0;
	s->retries_left = retries;
	s->want_deadline = mono_ms() + s->o->ack_ms;
	if (send_page(s, BUF_CTRL, s->want_msg, s->want_len, 200)) {
		note(s, "control: message 0x%02x not written (ring full or not set up)", id);
		return -1;
	}
	logm("control: sent 0x%02x token %d (%u bytes payload)", id, s->token, plen);
	return 0;
}

static void printable(char *dst, size_t n, const unsigned char *src, unsigned int len)
{
	unsigned int i, k = 0;

	for (i = 0; i < len && src[i] && k + 1 < n; i++)
		dst[k++] = isprint(src[i]) ? src[i] : '.';
	dst[k] = 0;
}

static void ctl_in(struct session *s, const unsigned char *m, uint32_t len)
{
	unsigned int plen;
	int r = ctl_parse(m, len, &plen);
	char txt[256];

	s->ctl_in++;
	if (r == -1) {
		s->ctl_bad++;
		note(s, "control in: malformed page (%u bytes, first byte 0x%02x)", len, len ? m[0] : 0);
		return;
	}
	if (r == -2) {
		s->ctl_bad++;
		note(s, "control in: checksum mismatch (id 0x%02x)", m[9]);
	}
	if (m[8]) {
		/* answer */
		s->ctl_answers++;
		if (m[9] == s->want_id && m[10] == s->want_token && s->want_result < 0) {
			s->want_result = m[8];
			s->answer_len = plen < sizeof(s->answer) - 1 ? plen : sizeof(s->answer) - 1;
			memcpy(s->answer, m + CTL_HDR, s->answer_len);
			s->answer[s->answer_len] = 0;
			note(s, "control: answer to 0x%02x token %d: result %d, param 0x%08x, %u bytes", m[9],
			     m[10], m[8], le32(m + 4), plen);
		} else {
			note(s, "control: unexpected answer id 0x%02x token %d result %d", m[9], m[10], m[8]);
		}
		return;
	}
	/* request or notification of the modem */
	s->ctl_requests++;
	if (m[9] == MSG_MD_TEXT_A || m[9] == MSG_MD_TEXT_B) {
		printable(txt, sizeof(txt), m + CTL_HDR, plen);
		note(s, "control: modem text 0x%02x: %s", m[9], txt);
		return;
	}
	{
		unsigned char a[CTL_HDR];
		int res = m[9] == MSG_MD_QUERY_STATE ? (s->running ? RES_OK : RES_NOT_LOGGING) : RES_UNKNOWN;

		ctl_build(a, m[9], le32(m + 4), res, m[10], NULL, 0);
		note(s, "control: modem request 0x%02x token %d param 0x%08x (%u bytes), answered %d", m[9],
		     m[10], le32(m + 4), plen, res);
		if (send_page(s, BUF_CTRL, a, sizeof(a), 200))
			note(s, "control: answer to modem request 0x%02x not written", m[9]);
	}
}

static void raw_chunk(struct session *s, int buf, const unsigned char *d)
{
	static unsigned char c[RAW_SLOT + 8];
	uint32_t kind = le32(d + 8), off, len;

	if (kind == 2) {
		uint32_t w4 = le32(d + 16);

		off = ((w4 >> 17) % RAW_PS_SLOTS) * RAW_SLOT + (w4 & 0xffff);
		len = le32(d + 36);
		if ((w4 & 0xffff) + len > RAW_SLOT)
			len = RAW_SLOT - (w4 & 0xffff);
	} else if (kind == 1) {
		off = le32(d + 12);
		len = le32(d + 32);
		if (len > RAW_SLOT)
			len = RAW_SLOT;
	} else {
		return;
	}
	if (off & 3) {			/* aligned reads only: start one word earlier */
		len += off & 3;
		off &= ~3u;
	}
	if (off >= s->raw_len)
		return;
	if (len > s->raw_len - off)
		len = s->raw_len - off;
	put32(c, off);
	put32(c + 4, len);
	copy_in(c + 8, s->raw + off / 4, len);
	rec_write(s, REC_RAW_CHUNK, buf, off, c, len + 8);
}

/* read everything the modem completed; returns pages read */
static int drain(struct session *s, int record_type)
{
	static unsigned char pg[1 << 18];
	unsigned int i;
	int total = 0;

	for (i = 0; i < s->c->nbuf; i++) {
		struct cbuf *b = &s->c->b[i];
		uint32_t idx, len;
		int n, guard = b->dl.pages * 2;

		if (b->dl.psize > sizeof(pg))
			continue;
		while (guard-- > 0) {
			n = ring_get(&b->dl, pg, &idx, &len);
			if (n == -1)
				break;
			if (n == -3) {
				b->bad++;
				note(s, "buffer %u: read/write index out of range (%u/%u of %u)", i,
				     hget(&b->dl, H_READ), hget(&b->dl, H_WRITE), b->dl.pages);
				break;
			}
			total++;
			if (n == -2) {
				b->bad++;
				rec_write(s, REC_BAD_PAGE, i, idx, pg, len);
				note(s, "buffer %u page %u: state 0x%08x length %u (page size %u)", i, idx,
				     le32(pg), le32(pg + 4), b->dl.psize);
				continue;
			}
			b->pages++;
			b->bytes += len;
			rec_write(s, record_type, i, idx, pg, len);
			if (s->raw && i >= BUF_PS && len >= 40 && record_type == REC_DL_PAGE)
				raw_chunk(s, i, pg);
			if (i == BUF_CTRL)
				ctl_in(s, pg, len);
		}
	}
	return total;
}

/* ------------------------------------------------------------------ register / unregister */
static void ccb_register(struct session *s)
{
	unsigned int i;
	int n;

	/* pages the modem completed before anybody read them: record, then start fresh */
	n = drain(s, REC_STALE_PAGE);
	if (n)
		note(s, "register: %d pending pages recorded as stale", n);
	for (i = 0; i < s->c->nbuf; i++) {
		struct cbuf *b = &s->c->b[i];

		hset(&b->dl, H_READ, hget(&b->dl, H_WRITE));
		hset(&b->dl, H_FREE, hget(&b->dl, H_READ));
		hset(&b->ul, H_ALLOC, hget(&b->ul, H_WRITE));
		hset(&b->dl, H_GUARD_E, GUARD_READER);
		hset(&b->ul, H_GUARD_E, GUARD_READER);
		b->pages = b->bytes = b->bad = 0;
	}
	mb();
}

static void ccb_unregister(struct ccb *c)
{
	unsigned int i;

	for (i = 0; i < c->nbuf; i++) {
		hset(&c->b[i].dl, H_GUARD_E, GUARD_IDLE);
		hset(&c->b[i].ul, H_GUARD_E, GUARD_IDLE);
	}
	mb();
}

/* ------------------------------------------------------------------ session */
static int send_filter(struct session *s, const char *path)
{
	unsigned char blk[FILTER_BLOCK], hdr[8];
	uint32_t chunk = s->c->b[BUF_PS].ul.psize - PAGE_HDR;
	size_t n, total = 0;
	int pages = 0, ret = 0;
	FILE *f = fopen(path, "rb");

	if (!f) {
		note(s, "filter: %s: %s", path, strerror(errno));
		return -1;
	}
	if (fread(hdr, 1, 8, f) != 8 || le32(hdr) != FILTER_MAGIC || le32(hdr + 4) != FILTER_VERSION) {
		note(s, "filter: %s: header %08x version %u not accepted", path, le32(hdr), le32(hdr + 4));
		fclose(f);
		return -1;
	}
	while (!ret && (n = fread(blk, 1, sizeof(blk), f)) > 0) {
		size_t off = 0;

		while (off < n) {
			uint32_t l = n - off < chunk ? n - off : chunk;
			int r = send_page(s, BUF_PS, blk + off, l, 2000);

			if (r) {
				note(s, "filter: page %d not written (%d)", pages, r);
				ret = -1;
				break;
			}
			off += l;
			pages++;
			/* answers of the modem may come in between */
			drain(s, REC_DL_PAGE);
		}
		total += off;
	}
	fclose(f);
	if (!ret)
		note(s, "filter: %zu bytes in %d pages sent", total, pages);
	return ret;
}

static void print_stats(struct session *s, uint64_t since_ms)
{
	uint64_t dt = mono_ms() - since_ms;
	unsigned int i;

	for (i = 0; i < s->c->nbuf; i++) {
		struct cbuf *b = &s->c->b[i];

		if (!b->pages && !b->bad)
			continue;
		note(s, "buffer %u: %llu pages, %llu bytes, %llu bad, %.1f bytes/s", i,
		     (unsigned long long)b->pages, (unsigned long long)b->bytes, (unsigned long long)b->bad,
		     dt ? b->bytes * 1000.0 / dt : 0.0);
	}
}

static void read_marks(struct session *s, off_t *pos)
{
	char path[256], line[512];
	FILE *f;

	snprintf(path, sizeof(path), "%s/marks", run_dir);
	f = fopen(path, "r");
	if (!f)
		return;
	if (fseeko(f, *pos, SEEK_SET) == 0) {
		while (fgets(line, sizeof(line), f)) {
			size_t n = strcspn(line, "\n");

			line[n] = 0;
			rec_write(s, REC_MARK, 0, 0, line, n);
			logm("mark: %s", line);
		}
		*pos = ftello(f);
	}
	fclose(f);
}

/* returns 0 when the start sequence and the recording ran, else the number of the failed step + 1 */
static int session_run(struct session *s)
{
	const struct opts *o = s->o;
	enum step st = ST_RESET;
	uint64_t run_until = 0, stats_at = 0, run_since = 0, stop_deadline = 0;
	uint32_t all = 0;
	off_t mark_pos = 0;
	unsigned int i;
	int stopping = 0;

	for (i = 0; i < s->c->nbuf && i < 32; i++)
		all |= 1u << i;
	s->failed_step = -1;
	s->want_id = -1;
	s->want_result = -1;
	s->t_start = boot_ns();
	rec_headers(s);
	if (s->raw) {
		static unsigned char rh[4096];
		size_t n = s->raw_len < sizeof(rh) ? s->raw_len : sizeof(rh);

		copy_in(rh, s->raw, n);
		rec_write(s, REC_RAW_HEAD, 0, 0, rh, n);
		note(s, "raw area: %zu bytes, head %08x %08x %08x %08x", s->raw_len, le32(rh), le32(rh + 4),
		     le32(rh + 8), le32(rh + 12));
	}
	ccb_register(s);
	note(s, "registered as AP reader (%u buffers)", s->c->nbuf);

	while (st != ST_DONE) {
		uint64_t now;
		int md, timeout, w, waiting;

		drain(s, REC_DL_PAGE);
		waiting = s->want_id >= 0 && s->want_result < 0;
		if (mark_req) {
			mark_req = 0;
			read_marks(s, &mark_pos);
		}
		md = s->io->md_state(s->io);
		if (md != MDS_READY && !s->md_stopped) {
			s->md_stopped = 1;
			s->md_exception = md == MDS_EXCEPTION;
			note(s, "modem state %d (not READY): stopping without control messages", md);
			if (s->md_exception)
				s->io->dump_done(s->io);
			if (s->failed_step < 0)
				s->failed_step = st;
			break;
		}
		now = mono_ms();

		/* stop request (signal, time, size): finish the step in progress through STOP */
		if (stop_req && !stopping) {
			stopping = 1;
			stop_handled = 1;
		}
		if (stopping && st < ST_STOP) {
			if (st != ST_RUN && s->failed_step < 0) {
				s->failed_step = st;
				note(s, "start interrupted in step %s", step_name[st]);
			}
			st = ST_STOP;
			s->want_id = -1;
			waiting = 0;
		}

		if (waiting) {
			if (now >= s->want_deadline) {
				if (s->retries_left-- > 0) {
					logm("control: no answer to 0x%02x, retry", s->want_id);
					if (send_page(s, BUF_CTRL, s->want_msg, s->want_len, 200))
						note(s, "control: retry not written");
					s->want_deadline = now + o->ack_ms;
				} else {
					note(s, "control: no answer to 0x%02x token %d (step %s)", s->want_id,
					     s->want_token, step_name[st]);
					s->want_id = -1;
					if (st == ST_STOP) {
						st = ST_DONE;
						continue;
					}
					if (s->failed_step < 0)
						s->failed_step = st;
					st = ST_STOP;
					continue;
				}
			}
		} else if (s->want_id >= 0) {
			/* answer arrived */
			int res = s->want_result;

			s->want_id = -1;
			if (st == ST_VERSION) {
				char v[sizeof(s->answer)];

				printable(v, sizeof(v), s->answer, s->answer_len);
				note(s, "modem version answer: %s", v);
				st = ST_READY;
				continue;
			}
			if (st == ST_STOP) {
				st = ST_DONE;
				continue;
			}
			if (res != RES_OK && (st == ST_READY || st == ST_RESET)) {
				s->failed_step = st;
				s->failed_result = res;
				note(s, "step %s refused with result %d", step_name[st], res);
				st = ST_STOP;
				continue;
			}
			if (res != RES_OK)
				note(s, "step %s: result %d, going on", step_name[st], res);
			st = st == ST_RESET ? (o->version ? ST_VERSION : ST_READY) :
			     st == ST_READY ? (o->option ? ST_OPTION : (o->ctl_only ? ST_STOP : ST_FILTER)) :
			     st == ST_OPTION ? (o->ctl_only ? ST_STOP : ST_FILTER) : st + 1;
			continue;
		} else {
			/* issue the next step */
			unsigned char pl[4];
			int r = 0;

			switch (st) {
			case ST_RESET:
				put32(pl, 3);
				r = request(s, MSG_RESET, pl, 4, 3);
				break;
			case ST_VERSION:
				r = request(s, MSG_QUERY_VERSION, NULL, 0, 1);
				break;
			case ST_READY:
				put32(pl, o->ready_value);
				r = request(s, o->ready2 ? MSG_HOST_READY_2 : MSG_HOST_READY, pl, 4, o->retries_ready);
				break;
			case ST_OPTION:
				pl[0] = o->opt_ver;
				pl[1] = o->opt_flags;
				r = request(s, MSG_OPTION, pl, 2, 0);
				break;
			case ST_FILTER:
				s->running = 1;
				if (o->filter && strcmp(o->filter, "none") && send_filter(s, o->filter)) {
					s->failed_step = ST_FILTER;
					st = ST_STOP;
					continue;
				}
				st = ST_RUN;
				s->t_run = boot_ns();
				run_since = now;
				run_until = now + o->run_ms;
				stats_at = now + 10000;
				note(s, "recording for %ld ms", o->run_ms);
				continue;
			case ST_RUN:
				if (now >= run_until) {
					st = ST_STOP;
					continue;
				}
				if (now >= stats_at) {
					print_stats(s, run_since);
					stats_at = now + 10000;
				}
				break;
			case ST_STOP:
				s->running = 0;
				s->t_stop = boot_ns();
				if (run_since)
					print_stats(s, run_since);
				stop_deadline = now + 4 * o->ack_ms + 500;
				r = request(s, MSG_HOST_STOP, NULL, 0, 3);
				if (r)
					st = ST_DONE;
				continue;
			default:
				break;
			}
			if (r) {
				if (s->failed_step < 0)
					s->failed_step = st;
				st = ST_STOP;
				continue;
			}
		}

		/* block until the doorbell, the next deadline or a signal */
		timeout = 1000;
		if (s->want_id >= 0 && s->want_result < 0)
			timeout = s->want_deadline > now ? (int)(s->want_deadline - now) : 0;
		if (st == ST_RUN && run_until - now < (uint64_t)timeout)
			timeout = run_until > now ? (int)(run_until - now) : 0;
		if (stop_deadline && now >= stop_deadline)
			break;
		if (timeout == 0)
			continue;
		w = s->io->wait(s->io, all, timeout);
		if (w == -ENODEV) {
			s->md_stopped = 1;
			note(s, "doorbell wait: modem stops (ENODEV)");
			if (s->failed_step < 0 && st != ST_RUN && st != ST_STOP)
				s->failed_step = st;
			break;
		}
	}
	drain(s, REC_DL_PAGE);
	if (s->raw) {
		static unsigned char chunk[1 << 20];
		size_t off;

		for (off = 0; off < s->raw_len; off += sizeof(chunk)) {
			size_t n = s->raw_len - off < sizeof(chunk) ? s->raw_len - off : sizeof(chunk);

			copy_in(chunk, s->raw + off / 4, n);
			rec_write(s, REC_RAW_SNAP, 0, off, chunk, n);
		}
		note(s, "raw area copied (%zu bytes)", s->raw_len);
	}
	ccb_unregister(s->c);
	rec_headers(s);
	note(s, "unregistered; control pages in %llu (answers %llu, modem requests %llu, malformed %llu)",
	     (unsigned long long)s->ctl_in, (unsigned long long)s->ctl_answers,
	     (unsigned long long)s->ctl_requests, (unsigned long long)s->ctl_bad);
	if (s->failed_step >= 0) {
		note(s, "first failed step: %s (result %d)", step_name[s->failed_step], s->failed_result);
		return s->failed_step + 1;
	}
	return 0;
}

#ifndef MDLOG_NO_MAIN
/* ------------------------------------------------------------------ device */
static timer_t wake_timer;
static volatile sig_atomic_t in_wait;

/*
 * A signal (or the timer) between the last check and the start of the blocking ioctl would be lost:
 * while the probe is in the doorbell wait every signal arms the timer again for 5 ms, so the ioctl
 * returns soon after.
 */
static void on_signal(int sig)
{
	if (sig == SIGUSR1)
		mark_req = 1;
	else if (sig != SIGALRM)
		stop_req = 1;
	if (in_wait) {
		struct itimerspec its = { { 0, 0 }, { 0, 5000000 } };

		timer_settime(wake_timer, 0, &its, NULL);
	}
}

static int dev_wait(struct io *io, uint32_t mask, int timeout_ms)
{
	struct itimerspec its = { { 0, 0 }, { timeout_ms / 1000, (timeout_ms % 1000) * 1000000L } };
	unsigned int m = mask;
	int r;

	in_wait = 1;
	if ((stop_req && !stop_handled) || mark_req) {
		in_wait = 0;
		return 0;
	}
	timer_settime(wake_timer, 0, &its, NULL);
	r = ioctl(io->fd, CCCI_IOC_SMEM_RX_POLL, &m);
	if (r < 0)
		r = -errno;
	in_wait = 0;
	memset(&its, 0, sizeof(its));
	timer_settime(wake_timer, 0, &its, NULL);
	if (r == -EINTR)
		return 0;
	return r < 0 ? r : 1;
}

static int dev_notify(struct io *io, uint8_t core_id)
{
	unsigned int c = core_id;

	return ioctl(io->fd, CCCI_IOC_SMEM_TX_NOTIFY, &c);
}

static int dev_md_state(struct io *io)
{
	unsigned int st = 0;

	if (ioctl(io->fd, CCCI_IOC_GET_MD_STATE, &st))
		return -1;
	return st;
}

static void dev_dump_done(struct io *io)
{
	if (ioctl(io->fd, CCCI_IOC_MDLOG_DUMP_DONE))
		logm("MDLOG_DUMP_DONE: %s", strerror(errno));
}

struct ctrl_dev {
	int fd;
	struct ccci_ccb_config cfg[64];
	unsigned int ncfg;
	struct ccb_ctrl_info info;
	unsigned char *map;
};

static int ctrl_open(struct ctrl_dev *d)
{
	unsigned int i, n;

	memset(d, 0, sizeof(*d));
	d->fd = open("/dev/ccci_ccb_ctrl", O_RDWR | O_CLOEXEC);
	if (d->fd < 0) {
		logm("/dev/ccci_ccb_ctrl: %s", strerror(errno));
		return -1;
	}
	if (ioctl(d->fd, CCCI_IOC_GET_CCB_CONFIG_LENGTH, &d->ncfg) || !d->ncfg || d->ncfg > 64) {
		logm("CCB config length %u: %s", d->ncfg, strerror(errno));
		return -1;
	}
	for (i = 0; i < d->ncfg; i++) {
		d->cfg[i].user_id = i;
		if (ioctl(d->fd, CCCI_IOC_GET_CCB_CONFIG, &d->cfg[i])) {
			logm("CCB config %u: %s", i, strerror(errno));
			return -1;
		}
	}
	d->info.user_id = LOG_USER;
	if (ioctl(d->fd, CCCI_IOC_CCB_CTRL_INFO, &d->info)) {
		logm("CCB control info: %s", strerror(errno));
		return -1;
	}
	for (i = 0, n = 0; i < d->ncfg; i++)
		n += d->cfg[i].user_id == LOG_USER;
	if ((d->info.ctrl_offset + n) * HDR_SIZE > d->info.ctrl_length) {
		logm("CCB control area too small (0x%x for %u headers from %u)", d->info.ctrl_length, n,
		     d->info.ctrl_offset);
		return -1;
	}
	d->map = mmap(NULL, d->info.ctrl_length, PROT_READ | PROT_WRITE, MAP_SHARED, d->fd, 0);
	if (d->map == MAP_FAILED) {
		logm("mmap control area: %s", strerror(errno));
		d->map = NULL;
		return -1;
	}
	return 0;
}

static void ctrl_close(struct ctrl_dev *d)
{
	if (d->map)
		munmap(d->map, d->info.ctrl_length);
	if (d->fd >= 0)
		close(d->fd);
}

static size_t log_user_size(const struct ctrl_dev *d)
{
	size_t n = 0;
	unsigned int i;

	for (i = 0; i < d->ncfg; i++)
		if (d->cfg[i].user_id == LOG_USER)
			n += d->cfg[i].dl_buff_size + d->cfg[i].ul_buff_size;
	return n;
}

static const char *state_name(int st)
{
	static const char *const n[] = { "OFF", "BOOTING", "READY", "EXCEPTION" };

	return st >= 0 && st < 4 ? n[st] : "?";
}

static int cmd_info(void)
{
	struct ctrl_dev d;
	struct ccb c;
	unsigned int i, st = 0;

	if (ctrl_open(&d)) {
		ctrl_close(&d);
		return 1;
	}
	if (ioctl(d.fd, CCCI_IOC_GET_MD_STATE, &st) == 0)
		printf("modem state: %s\n", state_name(st));
	printf("CCB config: %u buffers, log user: control offset %u, control area 0x%x at 0x%x, data %zu bytes\n",
	       d.ncfg, d.info.ctrl_offset, d.info.ctrl_length, d.info.ctrl_addr, log_user_size(&d));
	if (ccb_layout(&c, d.cfg, d.ncfg, (volatile uint32_t *)(d.map + d.info.ctrl_offset * HDR_SIZE),
		       NULL, log_user_size(&d))) {
		printf("layout of the log user not usable\n");
		ctrl_close(&d);
		return 1;
	}
	printf("buf  half  guard     alloc free  read  write page   size     guard_e\n");
	for (i = 0; i < c.nbuf; i++) {
		const struct ring *r[2] = { &c.b[i].dl, &c.b[i].ul };
		int k;

		for (k = 0; k < 2; k++)
			printf("%3u  %-4s  %08x  %5u %5u %5u %5u %6u %8u %08x\n", i, k ? "ap" : "md",
			       hget(r[k], H_GUARD), hget(r[k], H_ALLOC), hget(r[k], H_FREE), hget(r[k], H_READ),
			       hget(r[k], H_WRITE), hget(r[k], H_PAGE), hget(r[k], H_SIZE), hget(r[k], H_GUARD_E));
	}
	{
		char why[160];

		if (ccb_check(&c, why, sizeof(why)))
			printf("check: %s\n", why);
		else
			printf("check: modem side set up, sizes as configured\n");
	}
	ctrl_close(&d);
	return 0;
}

static int cmd_run(int argc, char **argv)
{
	struct opts o = { .run_ms = 60000, .ack_ms = 1000, .limit = 64L << 20, .ready_value = 1,
			  .retries_ready = 5 };
	struct ctrl_dev d;
	struct ccb c;
	struct session s;
	struct io io = { dev_wait, dev_notify, dev_md_state, dev_dump_done, -1, NULL };
	struct sigaction sa;
	struct sigevent sev;
	char out[256], why[160], pidp[256];
	unsigned int state = 0, len = 0;
	unsigned char *data = MAP_FAILED;
	size_t need;
	int opt, ret = 1;
	FILE *pf;

	while ((opt = getopt(argc, argv, "o:t:f:m:2vO:cL:a:R")) != -1) {
		switch (opt) {
		case 'o': o.out = optarg; break;
		case 't': o.run_ms = (long)(atof(optarg) * 1000); break;
		case 'f': o.filter = optarg; break;
		case 'm': o.ready_value = strtoul(optarg, NULL, 0); break;
		case '2': o.ready2 = 1; break;
		case 'v': o.version = 1; break;
		case 'O':
			o.option = 1;
			if (sscanf(optarg, "%i,%i", &o.opt_ver, &o.opt_flags) != 2)
				goto usage;
			break;
		case 'c': o.ctl_only = 1; break;
		case 'L': o.limit = atol(optarg) << 20; break;
		case 'a': o.ack_ms = atol(optarg); break;
		case 'R': o.raw = 1; o.limit += 24L << 20; break;	/* -L after -R sets the total */
		default: goto usage;
		}
	}
	if (!o.filter && !o.ctl_only) {
		fprintf(stderr, "lisbon-mdlog run: filter missing (-f FILE or -f none)\n");
		return 2;
	}
	if (!o.out) {
		mkdir("/root/mdlog", 0700);
		snprintf(out, sizeof(out), "/root/mdlog/mdlog-%llu.bin",
			 (unsigned long long)(boot_ns() / 1000000000ull));
		o.out = out;
	}

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_signal;	/* no SA_RESTART: interrupts the doorbell wait */
	sigaction(SIGINT, &sa, NULL);
	sigaction(SIGTERM, &sa, NULL);
	sigaction(SIGHUP, &sa, NULL);
	sigaction(SIGUSR1, &sa, NULL);
	sigaction(SIGALRM, &sa, NULL);
	memset(&sev, 0, sizeof(sev));
	sev.sigev_notify = SIGEV_SIGNAL;
	sev.sigev_signo = SIGALRM;
	if (timer_create(CLOCK_MONOTONIC, &sev, &wake_timer)) {
		logm("timer_create: %s", strerror(errno));
		return 1;
	}

	if (ctrl_open(&d))
		goto out_ctrl;
	need = log_user_size(&d);
	if (ccb_layout(&c, d.cfg, d.ncfg, (volatile uint32_t *)(d.map + d.info.ctrl_offset * HDR_SIZE),
		       NULL, need) || ccb_check(&c, why, sizeof(why))) {
		logm("CCB not usable: %s", c.nbuf ? why : "layout");
		goto out_ctrl;
	}
	/* from here on the kernel treats the log as a critical user (status poller) */
	io.fd = open("/dev/ccci_ccb_dhl", O_RDWR | O_CLOEXEC);
	if (io.fd < 0) {
		logm("/dev/ccci_ccb_dhl: %s", strerror(errno));
		goto out_ctrl;
	}
	logm("log port open (kernel status poller active while open)");
	if (ioctl(io.fd, CCCI_IOC_SMEM_GET_STATE, &state) || state != CCB_USER_OK) {
		logm("log port state %u (%s): control headers not set up by lisbon-mdinit?", state,
		     strerror(errno));
		goto out_dhl;
	}
	if (ioctl(io.fd, CCCI_IOC_SMEM_LEN, &len) || len < need) {
		logm("log port length %u < %zu", len, need);
		goto out_dhl;
	}
	data = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, io.fd, 0);
	if (data == MAP_FAILED) {
		logm("mmap log data: %s", strerror(errno));
		goto out_dhl;
	}
	if (ccb_layout(&c, d.cfg, d.ncfg, (volatile uint32_t *)(d.map + d.info.ctrl_offset * HDR_SIZE),
		       data, len)) {
		logm("layout");
		goto out_map;
	}

	memset(&s, 0, sizeof(s));
	s.c = &c;
	s.io = &io;
	s.o = &o;
	if (o.raw) {
		unsigned int rl = 0;
		int rfd = open("/dev/ccci_raw_dhl", O_RDONLY | O_CLOEXEC);
		void *rm = MAP_FAILED;

		if (rfd < 0 || ioctl(rfd, CCCI_IOC_SMEM_LEN, &rl) || !rl ||
		    (rm = mmap(NULL, rl, PROT_READ, MAP_SHARED, rfd, 0)) == MAP_FAILED)
			logm("raw log area not mapped (%s), going on without", strerror(errno));
		else {
			s.raw = rm;
			s.raw_len = rl & ~3u;
		}
		if (rfd >= 0)
			close(rfd);	/* the mapping stays */
	}
	s.rec = rec_open(o.out);
	if (!s.rec) {
		logm("%s: %s", o.out, strerror(errno));
		goto out_map;
	}
	mkdir(run_dir, 0700);
	snprintf(pidp, sizeof(pidp), "%s/pid", run_dir);
	pf = fopen(pidp, "w");
	if (pf) {
		fprintf(pf, "%d\n", getpid());
		fclose(pf);
	}
	snprintf(pidp, sizeof(pidp), "%s/marks", run_dir);
	unlink(pidp);
	note(&s, "start: modem %s, data area %u bytes (log user %zu), filter %s, ready 0x%02x value %u",
	     state_name(dev_md_state(&io)), len, need, o.filter ? o.filter : "-",
	     o.ready2 ? MSG_HOST_READY_2 : MSG_HOST_READY, o.ready_value);
	ret = session_run(&s);
	fclose(s.rec);
	snprintf(pidp, sizeof(pidp), "%s/pid", run_dir);
	unlink(pidp);
	logm("recording %s (%llu bytes)", o.out, (unsigned long long)s.rec_bytes);
	if (s.md_exception)
		ret = 100;
out_map:
	munmap(data, len);
out_dhl:
	close(io.fd);
	logm("log port closed");
out_ctrl:
	ctrl_close(&d);
	return ret;
usage:
	fprintf(stderr, "lisbon-mdlog run [-o FILE] [-t SEC] [-f FILE|none] [-m N] [-2] [-v] [-O VER,FLAGS] [-c] "
		"[-L MIB]\n");
	return 2;
}

static int cmd_mark(const char *text)
{
	char path[256];
	FILE *f;
	long pid = 0;

	snprintf(path, sizeof(path), "%s/pid", run_dir);
	f = fopen(path, "r");
	if (!f || fscanf(f, "%ld", &pid) != 1 || pid <= 0) {
		fprintf(stderr, "lisbon-mdlog: no recording running\n");
		if (f)
			fclose(f);
		return 1;
	}
	fclose(f);
	snprintf(path, sizeof(path), "%s/marks", run_dir);
	f = fopen(path, "a");
	if (!f)
		return 1;
	fprintf(f, "%s\n", text);
	fclose(f);
	return kill(pid, SIGUSR1) ? 1 : 0;
}

static int cmd_bootmode(const char *v)
{
	char path[256];
	FILE *f;

	mkdir(run_dir, 0700);
	snprintf(path, sizeof(path), "%s/boot-log-mode", run_dir);
	if (!strcmp(v, "0")) {
		unlink(path);
		printf("boot log mode 0 (default) for the next modem start\n");
		return 0;
	}
	if (strcmp(v, "1") && strcmp(v, "2"))
		return 2;
	f = fopen(path, "w");
	if (!f)
		return 1;
	fprintf(f, "%s\n", v);
	fclose(f);
	printf("boot log mode %s for the next modem starts (until \"bootmode 0\" or reboot)\n", v);
	return 0;
}
#endif /* MDLOG_NO_MAIN */

/* ------------------------------------------------------------------ offline: dump a recording */
static int cmd_dump(const char *path, int hexbuf)
{
	static const char *const tn[] = { "?", "page", "stale", "ap-page", "mark", "note", "bad", "headers",
					  "raw-head", "raw", "chunk" };
	unsigned char fh[FILE_HDR], *p = NULL;
	uint64_t cnt[11][MAX_BUFS] = { { 0 } }, bytes[11][MAX_BUFS] = { { 0 } }, t0 = 0, first = 0, last = 0;
	struct rec_hdr h;
	FILE *f = fopen(path, "rb");
	unsigned int i, k;

	if (!f || fread(fh, 1, FILE_HDR, f) != FILE_HDR || memcmp(fh, FILE_MAGIC, 8)) {
		fprintf(stderr, "%s: not a recording\n", path);
		if (f)
			fclose(f);
		return 1;
	}
	memcpy(&t0, fh + 16, 8);
	printf("recording %s, started at AP boot time %.3f s\n", path, t0 / 1e9);
	while (fread(&h, sizeof(h), 1, f) == 1) {
		uint32_t pad = (8 - (h.len & 7)) & 7;
		double t = (h.t_ns - t0) / 1e9;

		if (h.len > (1u << 25))
			break;
		p = realloc(p, h.len + pad + 1);
		if (!p || fread(p, 1, h.len + pad, f) != h.len + pad)
			break;
		p[h.len] = 0;
		if (h.type < 11 && h.buf < MAX_BUFS) {
			cnt[h.type][h.buf]++;
			bytes[h.type][h.buf] += h.len;
		}
		if (h.type == REC_DL_PAGE) {
			if (!first)
				first = h.t_ns;
			last = h.t_ns;
		}
		if (h.type == REC_MARK || h.type == REC_NOTE) {
			printf("%9.3f %-5s %s\n", t, tn[h.type], p);
		} else if ((h.type == REC_DL_PAGE || h.type == REC_STALE_PAGE || h.type == REC_UL_PAGE) &&
			   h.buf == BUF_CTRL) {
			unsigned int plen = 0;
			int r = ctl_parse(p, h.len, &plen);

			printf("%9.3f %-7s ctl  len %3u magic %02x id 0x%02x token %3u result %u param 0x%08x plen %u%s\n",
			       t, tn[h.type], h.len, p[0], h.len > 9 ? p[9] : 0, h.len > 10 ? p[10] : 0,
			       h.len > 8 ? p[8] : 0, h.len >= 8 ? le32(p + 4) : 0, r == 0 || r == -2 ? plen : 0,
			       r == -1 ? " MALFORMED" : r == -2 ? " XOR" : "");
		} else if (h.type == REC_BAD_PAGE) {
			printf("%9.3f bad     buf %u page %u state 0x%08x len %u\n", t, h.buf, h.index, le32(p),
			       le32(p + 4));
		}
		if (hexbuf >= 0 && h.buf == hexbuf && (h.type == REC_DL_PAGE || h.type == REC_STALE_PAGE)) {
			printf("%9.3f buf %u page %3u len %4u:", t, h.buf, h.index, h.len);
			for (k = 0; k < h.len && k < 48; k++)
				printf("%s%02x", k % 4 ? "" : " ", p[k]);
			printf("\n");
		}
	}
	free(p);
	fclose(f);
	printf("summary (records / bytes per buffer):\n");
	for (k = 1; k < 11; k++)
		for (i = 0; i < MAX_BUFS; i++)
			if (cnt[k][i])
				printf("  %-7s buf %2u: %6llu records %9llu bytes\n", tn[k], i,
				       (unsigned long long)cnt[k][i], (unsigned long long)bytes[k][i]);
	if (last > first)
		printf("modem->AP pages from %.3f s to %.3f s\n", (first - t0) / 1e9, (last - t0) / 1e9);
	return 0;
}

#ifndef MDLOG_NO_MAIN
int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	if (argc >= 2 && !strcmp(argv[1], "info"))
		return cmd_info();
	if (argc >= 2 && !strcmp(argv[1], "run"))
		return cmd_run(argc - 1, argv + 1);
	if (argc >= 3 && !strcmp(argv[1], "mark"))
		return cmd_mark(argv[2]);
	if (argc >= 3 && !strcmp(argv[1], "bootmode"))
		return cmd_bootmode(argv[2]);
	if (argc >= 3 && !strcmp(argv[1], "dump"))
		return cmd_dump(argv[2], argc >= 5 && !strcmp(argv[3], "-x") ? atoi(argv[4]) : -1);
	fprintf(stderr, "Aufruf: %s info | run [Optionen] | mark TEXT | bootmode 0|1|2 | dump DATEI [-x PUFFER]\n",
		argv[0]);
	return 2;
}
#endif
