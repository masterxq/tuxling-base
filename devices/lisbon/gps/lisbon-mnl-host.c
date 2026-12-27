// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * lisbon-mnl-host: minimal host for the MediaTek GNSS positioning engine libmnl.so of the
 * Moto G60s (lisbon), as a replacement for the Android daemon mnld. Runs under the bionic
 * linker in a small chroot (built by build/gps/make-host.sh). The engine reads
 * and writes /dev/stpgps itself (kernel driver mtk-connac1-gps); this program only
 *  - registers the 20 host callbacks (mtk_gps_sys_function_register),
 *  - opens /dev/stpgps, asks the clock type and the LNA pin,
 *  - fills the two configuration blocks and starts the engine (mtk_gps_mnl_run),
 *  - forwards the NMEA sentences of every second as UDP datagrams to gpsd
 *    (default 127.0.0.1:10110, gpsd source udp://127.0.0.1:10110),
 *  - stops the engine on SIGTERM/SIGINT; exit code 3 when the engine asks for a restart.
 *
 * Socket mode (-S, systemd socket activation, one listening Unix stream socket in fd 3): the
 * host serves the NMEA sentences to every connected client (geoclue "nmea-socket", like
 * gnss-share) and runs the receiver only while there are clients:
 *  - the first client switches the receiver on (open of /dev/stpgps, engine start),
 *  - after the last client has gone, the host waits the linger time (-l, default 10 s), stops
 *    the engine, closes the device (receiver off) and exits; systemd listens again,
 *  - while the rfkill switch of the receiver is blocked, open() fails with ERFKILL: clients stay
 *    connected and get nothing, the host retries every 2 s,
 *  - an rfkill block under the running engine (the device reports an error) stops the engine
 *    and ends the host; clients reconnect (geoclue retries every 5 s) and wait as above.
 *  - with -H a client may send the position of the network (geoclue: cell, WLAN) as a line
 *    "HINT <lat> <lon> <s> <m>": 1e-6 degrees, time since 1970, accuracy. The less uncertain of
 *    it and the last own position goes to the engine.
 *
 * The engine opens a TCP debug port (7000, all addresses) and contains AGPS/SUPL network code.
 * Therefore the engine runs in a network namespace of its own (unshare(CLONE_NEWNET) after the
 * UDP socket to gpsd was created in the original one): no port is reachable from outside and
 * the engine has no network access. Without the capability for that, a namespace that the
 * caller made private (systemd PrivateNetwork=yes: only the loopback interface) is accepted;
 * otherwise the host refuses to start (-N overrides for tests).
 *
 * The configuration blocks (init 0x74 bytes, driver 0x434 bytes), the callback table and the start
 * sequence are the interface of the engine for chip 0x6785. The approach follows TitanPocket-OpenLinux,
 * docs/gnss.md (titan-mnld, 32 bit). No vendor code is contained.
 *
 * Additional permission under section 7 of the GNU General Public License, version 3: this file is written to
 * be loaded together with libraries of the device manufacturer that are not free software (the GNSS positioning engine libmnl.so and its C library).
 * You may load, run and convey it in that combination; those libraries need not be covered by this license.
 *
 * Built freestanding against bionic (no NDK headers): the few libc functions are declared here
 * with plain C types, whose ABI is the same for any aarch64 C library.
 *
 * Privacy: coordinates are never printed. The status line (-s) shows only fix state, satellite
 * counts and the time to the first fix.
 */

typedef unsigned long size_t;
typedef long ssize_t;
typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
typedef unsigned long long u64;

/* bionic (libc.so, libdl.so) */
int open(const char *path, int flags, ...);
int close(int fd);
int ioctl(int fd, int req, ...);
ssize_t read(int fd, void *buf, size_t n);
ssize_t write(int fd, const void *buf, size_t n);
long lseek(int fd, long off, int whence);
int socket(int domain, int type, int proto);
ssize_t sendto(int fd, const void *buf, size_t n, int flags, const void *addr, u32 alen);
int dprintf(int fd, const char *fmt, ...);
int snprintf(char *buf, size_t n, const char *fmt, ...);
void *memset(void *s, int c, size_t n);
void *memcpy(void *d, const void *s, size_t n);
size_t strlen(const char *s);
int strncmp(const char *a, const char *b, size_t n);
char *strncpy(char *d, const char *s, size_t n);
long strtol(const char *s, char **end, int base);
unsigned long strtoul(const char *s, char **end, int base);
void (*signal(int sig, void (*h)(int)))(int);
unsigned int sleep(unsigned int s);
int clock_gettime(int clk, void *ts);
int rename(const char *from, const char *to);
void *fopen(const char *path, const char *mode);
char *fgets(char *buf, int size, void *stream);
int fclose(void *stream);
void *dlsym(void *handle, const char *symbol);
int unshare(int flags);
int getpid(void);
unsigned int alarm(unsigned int s);
struct pollfd { int fd; short events, revents; };
int poll(struct pollfd *fds, unsigned long n, int timeout);
int accept4(int fd, void *addr, void *alen, int flags);
int pipe2(int *fds, int flags);
int fcntl(int fd, int cmd, ...);
ssize_t recvfrom(int fd, void *buf, size_t n, int flags, void *addr, void *alen);
void exit(int code) __attribute__((noreturn));
int *__errno(void);
void __libc_init(void *raw_args, void (*onexit)(void), int (*slingshot)(int, char **, char **),
		 const void *structors) __attribute__((noreturn));

/* libmnl.so */
int mtk_gps_sys_function_register(void *table);
int mtk_gps_mnl_run(const void *init_cfg, const void *driver_cfg);
int mtk_gps_mnl_stop(void);
int mtk_gps_set_param(int key, const void *value);
int mtk_gps_delete_nv_data(u32 bitmap);
int mtk_gps_inject_nlp_location(const void *location);

#define O_RDWR		2
#define O_RDONLY	0
#define O_WRONLY	01
#define O_CREAT		0100
#define O_TRUNC		01000
#define SIGINT		2
#define SIGTERM		15
#define SIGPIPE		13
#define O_NMEA		(01 | 0100 | 02000 | 04000)	/* WRONLY|CREAT|APPEND|NONBLOCK */
#define AF_INET		2
#define SOCK_DGRAM	2
#define CLOCK_REALTIME	0
#define CLOCK_MONOTONIC	1
#define CLONE_NEWNET	0x40000000
#define O_NONBLOCK	04000
#define O_CLOEXEC	02000000
#define F_GETFL		3
#define F_SETFL		4
#define POLLIN		0x001
#define POLLERR		0x008
#define POLLHUP		0x010
#define POLLNVAL	0x020
#define MSG_DONTWAIT	0x40
#define MSG_NOSIGNAL	0x4000
#define EINTR		4
#define EAGAIN		11
#define ERFKILL		132
#define SD_LISTEN_FD	3		/* first fd passed by systemd (LISTEN_FDS) */
#define MAX_CLIENTS	8

/* /dev/stpgps ioctls (vendor stp_chrdev_gps.c) */
#define GPS_IOC_RTC_FLAG	10
#define GPS_IOC_CO_CLOCK_FLAG	11
#define GPS_IOC_GET_LNA_PIN	16

#define MNL_RUN_OK		0x12	/* mtk_gps_mnl_run() success */
#define MNL_MSG_NEED_RESTART	13	/* callback 0 type */
#define MNL_SET_EPO_RECORD	0x16

#define EPO_PATH		"/lisbon/epo/EPO.DAT"
#define GPS_EPOCH		315964800L
#define NTP_EPOCH_DELTA		2208988800UL
#define TAI_GPS_DELTA		19
#define EPO_GPS_RECORDS		32
#define EPO_MAX_RECORDS		56
#define EPO_RECORD_SIZE		76
#define EPO_RECORD_WORDS	18	/* words of a record in the file; the last one is the xor of the others */

/* orbits predicted for the next hours, all systems; valid for 6 hours from the hour in the first word */
#define QEPO_PATH		"/lisbon/epo/QG_R.DAT"		/* GPS, GLONASS */
#define QEPO_BD_PATH		"/lisbon/epo/QBD2.DAT"		/* BeiDou */
#define QEPO_GA_PATH		"/lisbon/epo/QGA.DAT"		/* Galileo */

/*
 * Assistance handed over right after mtk_gps_mnl_run() is lost: the engine is not ready yet and then
 * searches the sky without a prediction.
 */
#define ASSIST_DELAY		3	/* s after the engine start */
#define HINT_REPEAT		15	/* s between two hints of the position before the first fix */
#define HINT_WAIT		8	/* s after the start that an old own position waits for that of the network */
#define HINT_UNTIL		60	/* s after the start or a new hint; it may be wrong, then leave the search alone */
#define ASSIST_REFRESH		120	/* s after the start in which a newly downloaded file is still taken */

#define LAST_FIX_PATH		"/data/vendor/gps/last-fix"
#define LAST_FIX_EVERY		60	/* s */
#define LAST_FIX_MIN_SATS	4
#define HINT_BASE		2000	/* m, uncertainty of a fresh hint */
#define HINT_NETWORK		10000	/* m, the same for a position from the network: a cell can be this large */
#define HINT_SPEED		30	/* m/s, assumed movement since the last fix */
#define HINT_MAX		200000	/* m */

#define INIT_CFG_SIZE		0x74
#define DRIVER_CFG_SIZE		0x434

/* ------------------------------------------------------------------ program entry (bionic) */

int main(int argc, char **argv, char **envp);

static const struct { void *preinit, *init, *fini; } structors;

__attribute__((used)) static void c_start(void *raw)
{
	__libc_init(raw, 0, main, &structors);
}

__asm__(".text\n"
	".global _start\n"
	".type _start, %function\n"
	"_start:\n"
	"	mov x0, sp\n"
	"	b c_start\n");

/* ------------------------------------------------------------------ state */

static volatile int stop_req, restart_req;
static int verbose, status_every, epo_enabled, hint_enabled, udp_fd = -1, nmea_fd = -1;
static int pipe_wr = -1;	/* socket mode: NMEA from the engine thread to the main loop */
static const char *nmea_path;
static struct {
	u16 family, port;
	u32 addr;
	u8 zero[8];
} udp_to;
static long t0;
static long first_fix = -1;
static int fix_q, sats_used, view_gp, view_gl, view_bd, view_ga, nmea_bytes;

static long now_s(void)
{
	struct { long s, ns; } ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.s;
}

static void on_signal(int sig)
{
	(void)sig;
	stop_req = 1;
}

/* the engine reads one property (ro.build.type, per TitanPocket); everything gets its default */
__attribute__((visibility("default"))) int property_get(const char *key, char *value,
							 const char *def)
{
	int n = 0;

	if (def)
		for (; def[n] && n < 91; n++)
			value[n] = def[n];
	value[n] = 0;
	if (verbose > 1)
		dprintf(2, "property_get(%s) -> \"%s\"\n", key, value);
	return n;
}

/* ------------------------------------------------------------------ NMEA */

/* field i (0 = sentence id) of one sentence, copied into buf */
static int nmea_field(const char *s, int len, int i, char *buf, int max)
{
	int f = 0, n = 0, k;

	for (k = 0; k < len && s[k] != '*' && s[k] != '\r' && s[k] != '\n'; k++) {
		if (s[k] == ',') {
			if (f == i)
				break;
			f++;
			continue;
		}
		if (f == i && n < max - 1)
			buf[n++] = s[k];
	}
	buf[n] = 0;
	return f == i ? n : -1;
}

/* "5412.3456" (degrees and minutes) in micro degrees */
static long nmea_angle(const char *v)
{
	long deg_min = 0, frac = 0, scale = 1000000;	/* minutes in units of 1e-6 */

	for (; *v >= '0' && *v <= '9'; v++)
		deg_min = deg_min * 10 + *v - '0';
	if (*v == '.')
		for (v++; *v >= '0' && *v <= '9' && scale > 1; v++) {
			scale /= 10;
			frac += (*v - '0') * scale;
		}
	return deg_min / 100 * 1000000 + (deg_min % 100 * 1000000 + frac) / 60;
}

/* the last position, kept as the hint for the next start (private directory of the service) */
static void save_fix(const char *s, int len)
{
	static long last = -LAST_FIX_EVERY;
	struct { long s, ns; } ts;
	char lat[16], lon[16], ns[4], ew[4];
	long t = now_s();
	int fd;

	if (t - last < LAST_FIX_EVERY || nmea_field(s, len, 2, lat, sizeof(lat)) < 4 ||
	    nmea_field(s, len, 3, ns, sizeof(ns)) != 1 || nmea_field(s, len, 4, lon, sizeof(lon)) < 5 ||
	    nmea_field(s, len, 5, ew, sizeof(ew)) != 1 || clock_gettime(CLOCK_REALTIME, &ts))
		return;
	last = t;
	fd = open(LAST_FIX_PATH ".new", O_WRONLY | O_CREAT | O_TRUNC, 0600);
	if (fd < 0)
		return;
	dprintf(fd, "%ld %ld %ld\n", ns[0] == 'S' ? -nmea_angle(lat) : nmea_angle(lat),
		ew[0] == 'W' ? -nmea_angle(lon) : nmea_angle(lon), ts.s);
	close(fd);
	rename(LAST_FIX_PATH ".new", LAST_FIX_PATH);
}

/* fix and satellite counts; the position itself only goes to the hint file, never to the journal */
static void nmea_stats(const char *s, int len)
{
	char id[8], v[16];

	/* skip the '$': field 0 is the talker and sentence id ("GNGGA", "GPGSV") */
	if (len < 7 || s[0] != '$')
		return;
	s++;
	len--;
	if (nmea_field(s, len, 0, id, sizeof(id)) < 5)
		return;
	if (!strncmp(id + 2, "GGA", 3)) {
		nmea_field(s, len, 6, v, sizeof(v));
		fix_q = (int)strtol(v, 0, 10);
		nmea_field(s, len, 7, v, sizeof(v));
		sats_used = (int)strtol(v, 0, 10);
		if (fix_q > 0 && first_fix < 0) {
			first_fix = now_s() - t0;
			dprintf(2, "lisbon-mnl-host: first fix after %ld s (%d satellites used)\n",
				first_fix, sats_used);
		}
		if (hint_enabled && fix_q > 0 && sats_used >= LAST_FIX_MIN_SATS)
			save_fix(s, len);
	} else if (!strncmp(id + 2, "GSV", 3)) {
		int n;

		nmea_field(s, len, 3, v, sizeof(v));
		n = (int)strtol(v, 0, 10);
		if (!strncmp(id, "GP", 2))
			view_gp = n;
		else if (!strncmp(id, "GL", 2))
			view_gl = n;
		else if (!strncmp(id, "GB", 2) || !strncmp(id, "BD", 2))
			view_bd = n;
		else if (!strncmp(id, "GA", 2))
			view_ga = n;
	}
}

/*
 * The engine reports its error estimate in a sentence of its own ("$GNACCURACY,<horizontal m>,..."). Builds
 * the standard GST sentence from it for an epoch with a fix; the horizontal error is split evenly between
 * latitude and longitude. Returns the length, 0 = nothing to report.
 */
static int make_gst(const char *buf, int len, char *out, int max)
{
	char v[16], time[16] = "", *p;
	long mm = 0, scale = 1000;
	int i, start = 0, fix = 0, n;
	u8 sum = 0;

	for (i = 0; i <= len; i++) {
		if (i < len && buf[i] != '\n')
			continue;
		if (i - start > 7 && buf[start] == '$') {
			const char *s = buf + start + 1;
			int l = i - start - 1;

			if (!strncmp(s + 2, "GGA,", 4)) {
				nmea_field(s, l, 1, time, sizeof(time));
				fix = nmea_field(s, l, 6, v, sizeof(v)) > 0 && v[0] != '0';
			} else if (!strncmp(s + 2, "ACCURACY,", 9) && nmea_field(s, l, 1, v, sizeof(v)) > 0) {
				mm = strtol(v, &p, 10) * 1000;
				if (*p == '.')
					for (p++; *p >= '0' && *p <= '9' && scale > 1; p++) {
						scale /= 10;
						mm += (*p - '0') * scale;
					}
			}
		}
		start = i + 1;
	}
	if (!fix || !time[0] || mm <= 0 || mm > 100000000)
		return 0;
	mm = mm * 7071 / 10000;		/* 1 / sqrt(2) */
	n = snprintf(out, max, "$GNGST,%s,,,,,%ld.%03ld,%ld.%03ld,", time, mm / 1000, mm % 1000, mm / 1000, mm % 1000);
	if (n <= 0 || n > max - 6)
		return 0;
	for (i = 1; i < n; i++)
		sum ^= (u8)out[i];
	return n + snprintf(out + n, max - n, "*%02X\r\n", sum);
}

static void nmea_out(const char *buf, int len)
{
	int i, start = 0, gst_len;
	char gst[96];

	if (len <= 0)
		return;
	/* ahead of the epoch, so that a reader knows the error when the position arrives */
	gst_len = make_gst(buf, len, gst, sizeof(gst));
	if (gst_len > 0 && pipe_wr >= 0)
		write(pipe_wr, gst, gst_len);
	nmea_bytes += len;
	/* socket mode: the main loop hands the data to the clients; dropped when the pipe is full */
	if (pipe_wr >= 0)
		write(pipe_wr, buf, len);
	if (udp_fd >= 0 && sendto(udp_fd, buf, len, 0, &udp_to, sizeof(udp_to)) < 0 && verbose)
		dprintf(2, "lisbon-mnl-host: sendto failed: %d\n", *__errno());
	/*
	 * File or FIFO (gpsd reads a FIFO as its device). Opened non-blocking, so a FIFO without a
	 * reader (ENXIO) or a full one does not stop the engine; reopened after a reader went away.
	 */
	if (nmea_path && nmea_fd < 0)
		nmea_fd = open(nmea_path, O_NMEA, 0600);
	if (nmea_fd >= 0 && write(nmea_fd, buf, len) < 0 && *__errno() != 11 /* EAGAIN */) {
		close(nmea_fd);
		nmea_fd = -1;
	}
	for (i = 0; i <= len; i++) {
		if (i == len || buf[i] == '\n') {
			nmea_stats(buf + start, i - start);
			start = i + 1;
		}
	}
}

/* ------------------------------------------------------------------ callbacks (20 slots) */

/* 0: engine events */
static long cb_mnl_event(long type)
{
	if (verbose)
		dprintf(2, "lisbon-mnl-host: engine event %ld\n", type);
	if (type == MNL_MSG_NEED_RESTART) {
		restart_req = 1;
		stop_req = 1;
	}
	return 0;
}

/* 1: debug text of the engine (mnld prints it only in its debug mode) */
static long cb_dbg_print(const char *buf, long len)
{
	if (verbose > 1 && buf && len > 0 && buf[0] != '$')
		dprintf(2, "mnl: %.*s%s", (int)len, buf, buf[len - 1] == '\n' ? "" : "\n");
	return 0;
}

/* 2: the NMEA sentences of one epoch */
static long cb_nmea(const char *buf, long len)
{
	nmea_out(buf, (int)len);
	return 0;
}

/* 3..5: frame sync with the modem (PMTK to the AGPS daemon in mnld): not available */
static long cb_frame_sync(void)
{
	return 0;
}

/* 6: AGPS dispatcher: no AGPS daemon, requests are dropped */
static long cb_agps(long type, long len, const void *data)
{
	(void)len;
	(void)data;
	if (verbose > 1)
		dprintf(2, "lisbon-mnl-host: AGPS request %ld dropped\n", type & 0xffff);
	return 0;
}

static void cb_void(void)
{
}

/* 8, 9: byte cipher (as in mnld): enc rotates right by 2 and xors 0x63, dec is the inverse */
static long cb_enc(const u8 *src, u8 *dst, u32 len)
{
	u32 i;

	for (i = 0; i < len; i++) {
		u8 c = src[i];

		dst[i] = (u8)(((c >> 2) | (c << 6)) ^ 0x63);
	}
	return len;
}

static long cb_dec(u8 *dst, const u8 *src, u32 len)
{
	u32 i;

	for (i = 0; i < len; i++) {
		u8 c = src[i] ^ 0x63;

		dst[i] = (u8)((c << 2) | (c >> 6));
	}
	return len;
}

/* 10, 11, 13: offload (the engine on the sensor hub): not supported, as in mnld */
static long cb_offload(void)
{
	return 0;
}

/* 12: engine debug log to file: dropped */
static long cb_dbg2file(const void *buf, long len)
{
	(void)buf;
	(void)len;
	return 0;
}

/* 14: message to the mnld main loop: nothing to do */
static long cb_main_msg(const void *buf, long len)
{
	(void)buf;
	(void)len;
	return 0;
}

/* 15, 16: hardware suspend and clock extension: disabled in the driver config */
static long cb_suspend(void)
{
	return 0;
}

static void *cb_table[20] = {
	(void *)cb_mnl_event, (void *)cb_dbg_print, (void *)cb_nmea, (void *)cb_frame_sync,
	(void *)cb_frame_sync, (void *)cb_frame_sync, (void *)cb_agps, (void *)cb_void,
	(void *)cb_enc, (void *)cb_dec, (void *)cb_offload, (void *)cb_offload,
	(void *)cb_dbg2file, (void *)cb_offload, (void *)cb_main_msg, (void *)cb_suspend,
	(void *)cb_suspend, 0, 0, 0,
};

/* ------------------------------------------------------------------ configuration blocks */

static u8 init_cfg[INIT_CFG_SIZE] __attribute__((aligned(8)));
static u8 drv_cfg[DRIVER_CFG_SIZE] __attribute__((aligned(8)));

static void put8(u8 *b, int off, u32 v) { b[off] = (u8)v; }
static void put16(u8 *b, int off, u32 v) { memcpy(b + off, &(u16){ (u16)v }, 2); }
static void put32(u8 *b, int off, u32 v) { memcpy(b + off, &v, 4); }
static void put64(u8 *b, int off, u64 v) { memcpy(b + off, &v, 8); }

static void putstr(u8 *b, int off, int size, const char *s)
{
	strncpy((char *)b + off, s, size - 1);
	b[off + size - 1] = 0;
}

/*
 * Values for chip "0x6785" with the default configuration (no mnl.prop, no HAL client
 * settings): see the offsets below. Fields that are not named stay zero.
 */
static void fill_init_cfg(int clock_type, u32 lna_pin, const u8 *cal16)
{
	put32(init_cfg, 0x00, 1);
	put32(init_cfg, 0x0c, 2);
	put16(init_cfg, 0x14, 100);
	/* clock: ioctl 11 = 1 (co-clock) -> 0xfe as mnld; TCXO 0xff */
	put8(init_cfg, 0x17, clock_type == 1 ? 0xfe : 0xff);
	put16(init_cfg, 0x18, 2000);
	put32(init_cfg, 0x1c, 26000000);		/* reference clock, Hz */
	put32(init_cfg, 0x20, 115200);
	put32(init_cfg, 0x24, 1000);
	put32(init_cfg, 0x2c, 0x800001f0);		/* chip capability for 0x6785 | option bit */
	put64(init_cfg, 0x34, 0xffff6785);		/* chip id */
	put32(init_cfg, 0x44, 8);
	if (cal16)
		memcpy(init_cfg + 0x48, cal16, 16);	/* MD NVRAM GPS calibration (ML4A_000 @0x40) */
	put32(init_cfg, 0x58, 1);
	put32(init_cfg, 0x60, lna_pin);
	put8(init_cfg, 0x66, 1);			/* not META/factory mode */
}

static void fill_driver_cfg(int dsp_fd)
{
	static const char * const epo[] = {
		"/data/vendor/gps/EPO.DAT", "/data/vendor/gps/EPOHAL.DAT",
		"/data/vendor/gps/QEPO.DAT", "/data/vendor/gps/QEPOHAL.DAT",
		"/data/vendor/gps/QEPO_BD.DAT", "/data/vendor/gps/QEPOTMP_BD.DAT",
	};
	static const char * const nav[] = {
		"/data/vendor/gps/MTKNAV.DAT", "/data/vendor/gps/MTKNAVHAL.DAT",
		"/data/vendor/gps/QEPO_GA.DAT", "/data/vendor/gps/QEPOTMP_GA.DAT",
	};
	int i;

	put8(drv_cfg, 0x004, 0x10);					/* flags (mnld default) */
	putstr(drv_cfg, 0x005, 30, "/data/vendor/gps/mtkgps.dat");	/* NV store */
	putstr(drv_cfg, 0x023, 30, "/data/vendor/gps/mtkgps_ofl.dat");
	putstr(drv_cfg, 0x041, 128, "/mnt/sdcard/debuglogger/connsyslog/gpshost/GPS_HOST");
	putstr(drv_cfg, 0x0c1, 30, "/dev/stpgps");			/* DSP port name */
	putstr(drv_cfg, 0x0fd, 30, "UseCallback");
	putstr(drv_cfg, 0x11b, 30, "/dev/ttygserial");			/* debug port, flag bit 3 off */
	putstr(drv_cfg, 0x139, 30, "/data/vendor/gps/");
	for (i = 0; i < 6; i++)
		putstr(drv_cfg, 0x157 + 0x30 * i, 0x30, epo[i]);
	if (epo_enabled) {
		putstr(drv_cfg, 0x157, 0x30, EPO_PATH);
		putstr(drv_cfg, 0x157 + 0x30 * 2, 0x30, QEPO_PATH);
		putstr(drv_cfg, 0x157 + 0x30 * 4, 0x30, QEPO_BD_PATH);
	}
	put32(drv_cfg, 0x280, (u32)dsp_fd);
	put32(drv_cfg, 0x284, 0);					/* no L5 port (as mnld) */
	put32(drv_cfg, 0x28c, 0x1900000);				/* debug log limits */
	put32(drv_cfg, 0x290, 0x12c00000);
	put32(drv_cfg, 0x294, 7000);
	putstr(drv_cfg, 0x298, 30, "0.0");				/* HAL version */
	putstr(drv_cfg, 0x2b6, 30, "11_1.01");				/* mnld version */
	for (i = 0; i < 4; i++)
		putstr(drv_cfg, 0x2d4 + 0x30 * i, 0x30, nav[i]);
	if (epo_enabled)
		putstr(drv_cfg, 0x2d4 + 0x30 * 2, 0x30, QEPO_GA_PATH);
	/* extension block: offset, size, magic, version; no hardware suspend */
	put16(drv_cfg, 0x394, 0x396);
	put16(drv_cfg, 0x396, 0x9e);
	put16(drv_cfg, 0x398, 0xaa55);
	put16(drv_cfg, 0x39a, 0x102);
	put32(drv_cfg, 0x3a0, 0x50000);					/* ADC EMI end (no ADC) */
	putstr(drv_cfg, 0x3ec, 30, "/vendor/etc/");			/* MNL_Config.xml */
	putstr(drv_cfg, 0x40a, 30, "/data/vendor/gps/");
}

/* ------------------------------------------------------------------ network isolation */

/*
 * Fallback tunnel devices that the kernel puts into every new network namespace (sit0, ip6tnl0, ...,
 * unless net.core.fb_tunnels_only_for_init_net is set); they stay down and unconfigured there.
 */
static int fallback_tunnel(const char *name)
{
	static const char * const fb[] = {
		"sit0:", "ip6tnl0:", "tunl0:", "gre0:", "gretap0:", "erspan0:", "ip_vti0:",
		"ip6_vti0:", "ip6gre0:", "ip6gretap0:", "ip6erspan0:",
	};
	unsigned int i;

	for (i = 0; i < sizeof(fb) / sizeof(fb[0]); i++)
		if (!strncmp(name, fb[i], strlen(fb[i])))
			return 1;
	return 0;
}

/*
 * Only the loopback interface (and fallback tunnels) in /proc/net/dev: the namespace is private
 * (systemd PrivateNetwork=yes) and nothing in it reaches the outside.
 */
static int netns_private(void)
{
	char buf[2048], *p;
	int fd = open("/proc/net/dev", O_RDONLY), n, ifs = 0, lo = 0;

	if (fd < 0)
		return 0;
	n = (int)read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (n <= 0)
		return 0;
	buf[n] = 0;
	for (p = buf; *p; ) {
		char *q = p, *name;
		int colon = 0;

		while (*q && *q != '\n') {
			if (*q == ':')
				colon = 1;
			q++;
		}
		if (colon) {
			for (name = p; *name == ' '; name++)
				;
			ifs++;
			if (!strncmp(name, "lo:", 3) || fallback_tunnel(name))
				lo++;
		}
		p = *q ? q + 1 : q;
	}
	return n < (int)sizeof(buf) - 1 && ifs == lo;
}

static int isolate(int no_netns)
{
	if (no_netns)
		return 0;
	if (!unshare(CLONE_NEWNET))
		return 0;
	if (netns_private()) {
		dprintf(2, "lisbon-mnl-host: network namespace private (loopback and fallback tunnels only)\n");
		return 0;
	}
	dprintf(2, "lisbon-mnl-host: unshare(CLONE_NEWNET) failed: %d and the namespace has interfaces or no /proc/net/dev (no start without isolation, -N overrides)\n",
		*__errno());
	return -1;
}

/* ------------------------------------------------------------------ engine */

static u32 gps_time(void)
{
	struct { long sec, nsec; } now;
	unsigned long ntp_now, expires = 0, effective = 0, offset = 0;
	char line[128], *end;
	void *file;

	if (clock_gettime(CLOCK_REALTIME, &now) || now.sec < GPS_EPOCH)
		return 0;
	file = fopen("/lisbon/leap-seconds.list", "r");
	if (!file)
		return 0;
	ntp_now = (unsigned long)now.sec + NTP_EPOCH_DELTA;
	while (fgets(line, sizeof(line), file)) {
		unsigned long stamp, candidate;

		if (!strncmp(line, "#@", 2)) {
			expires = strtoul(line + 2, 0, 10);
			continue;
		}
		stamp = strtoul(line, &end, 10);
		if (end == line || stamp <= effective || stamp > ntp_now)
			continue;
		candidate = strtoul(end, 0, 10);
		if (candidate < TAI_GPS_DELTA)
			continue;
		effective = stamp;
		offset = candidate;
	}
	fclose(file);
	if (!offset || ntp_now >= expires ||
	    now.sec - GPS_EPOCH + offset - TAI_GPS_DELTA > 0xffffffffUL)
		return 0;
	return (u32)(now.sec - GPS_EPOCH + offset - TAI_GPS_DELTA);
}

/* hands the orbits of one file, which the engine reads and checks for its age itself, to the engine */
static void load_orbits(const char *path, const char *symbol, const char *name, int max)
{
	/* The extractor of a GPS file can also return GLONASS records after the GPS slots. */
	static u8 records[EPO_MAX_RECORDS][EPO_RECORD_SIZE] __attribute__((aligned(8)));
	int (*extract)(u32 time, void *records);
	int fd, i, k, valid = 0, accepted = 0;
	u32 time, w[EPO_RECORD_WORDS], sum;

	fd = open(path, O_RDONLY);
	if (fd < 0)
		return;
	close(fd);
	time = gps_time();
	if (!time) {
		dprintf(2, "lisbon-mnl-host: %s unavailable: GPS time unknown\n", name);
		return;
	}
	extract = (int (*)(u32, void *))dlsym(0, symbol);
	if (!extract) {
		dprintf(2, "lisbon-mnl-host: %s unavailable: engine has no extractor\n", name);
		return;
	}
	memset(records, 0, sizeof(records));
	if (extract(time, records)) {
		dprintf(2, "lisbon-mnl-host: %s unavailable: no valid data for current GPS time\n", name);
		return;
	}
	for (i = 0; i < max; i++) {
		memcpy(w, records[i], sizeof(w));
		for (sum = 0, k = 0; k < EPO_RECORD_WORDS - 1; k++)
			sum ^= w[k];
		if (!w[0] || sum != w[EPO_RECORD_WORDS - 1])
			continue;
		valid++;
		if (!mtk_gps_set_param(MNL_SET_EPO_RECORD, records[i]))
			accepted++;
	}
	dprintf(2, "lisbon-mnl-host: %s records accepted: %d/%d\n", name, accepted, valid);
}

/* first word of the QEPO file (the hour it starts at), 0 = no file */
static u32 qepo_start(void)
{
	u32 w = 0;
	int fd = open(QEPO_PATH, O_RDONLY);

	if (fd < 0)
		return 0;
	if (read(fd, &w, sizeof(w)) != sizeof(w))
		w = 0;
	close(fd);
	return w;
}

struct hint {
	long lat, lon;		/* 1e-6 degrees */
	long time;		/* s, CLOCK_REALTIME; 0 = none */
	long base;		/* m, uncertainty at that time */
};

/* position from the network (cell, WLAN), sent by a client of the socket */
static struct hint net_hint;
static int hint_new;

/* "<lat> <lon> <s>" in 1e-6 degrees and CLOCK_REALTIME */
static int parse_hint(const char *line, struct hint *h, char **end)
{
	h->lat = strtol(line, end, 10);
	h->lon = strtol(*end, end, 10);
	h->time = strtol(*end, end, 10);
	return h->time > 0 && h->lat >= -90000000 && h->lat <= 90000000 && h->lon >= -180000000 &&
	       h->lon <= 180000000;
}

/* m, grows with the age; HINT_MAX also for a time in the future */
static long hint_uncertainty(const struct hint *h, long now)
{
	long age = now - h->time;

	if (age < 0 || h->base >= HINT_MAX || age >= (HINT_MAX - h->base) / HINT_SPEED)
		return HINT_MAX;
	return h->base + age * HINT_SPEED;
}

/* a line of a client: "HINT <lat> <lon> <s> <accuracy in m>" */
static void client_line(const char *line)
{
	struct hint h;
	char *p;

	if (!hint_enabled || strncmp(line, "HINT ", 5) || !parse_hint(line + 5, &h, &p))
		return;
	h.base = strtol(p, 0, 10);
	if (h.base < HINT_NETWORK)
		h.base = HINT_NETWORK;
	if (h.time < net_hint.time)
		return;
	hint_new |= !net_hint.time;
	net_hint = h;
}

/*
 * The last own position or that of the network, whichever is less uncertain, and the system time as a hint,
 * as from a network location provider. A wrong hint costs the engine more time than a late one: an old own
 * position is held back while that of the network may still come. Returns 1 if there was a hint.
 */
static int hint_position(long age, int report)
{
	struct {
		double lat, lon;	/* degrees */
		float accuracy;		/* m */
		u32 sec, nsec;		/* CLOCK_MONOTONIC */
		u8 type, valid;
		u8 reserved[18];
	} loc;
	struct { long s, ns; } now, mono;
	struct hint h = { 0 };
	char line[80], *p;
	int network = 0;
	void *f;

	if (clock_gettime(CLOCK_REALTIME, &now) || clock_gettime(CLOCK_MONOTONIC, &mono))
		return 0;
	f = fopen(LAST_FIX_PATH, "r");
	if (f) {
		p = fgets(line, sizeof(line), f);
		fclose(f);
		if (!p || !parse_hint(line, &h, &p) || h.time > now.s)
			h.time = 0;
		h.base = HINT_BASE;
	}
	if (net_hint.time && (!h.time || hint_uncertainty(&net_hint, now.s) < hint_uncertainty(&h, now.s))) {
		h = net_hint;
		network = 1;
	}
	if (!h.time || (!network && age < HINT_WAIT && hint_uncertainty(&h, now.s) > HINT_NETWORK))
		return 0;
	memset(&loc, 0, sizeof(loc));
	loc.lat = (double)h.lat / 1e6;
	loc.lon = (double)h.lon / 1e6;
	loc.accuracy = (float)hint_uncertainty(&h, now.s);
	loc.sec = (u32)mono.s;
	loc.nsec = (u32)mono.ns;
	loc.valid = 1;
	mtk_gps_inject_nlp_location(&loc);
	if (report)
		dprintf(2, "lisbon-mnl-host: %s position handed over as a hint, uncertainty %ld km\n",
			network ? "network" : "last", hint_uncertainty(&h, now.s) / 1000);
	return 1;
}

/* assistance for the running engine; called about once a second with the seconds since its start */
static void assist(long age)
{
	static long done;	/* age of the last call that did something, 0 = nothing yet */
	static long hint_first, hint_last;	/* age of the first and the last hint, 0 = none yet */
	static u32 qepo;
	u32 start;

	if (age < done) {
		done = 0;
		qepo = 0;
		hint_first = hint_last = 0;
	}
	if (age < ASSIST_DELAY || age == done)
		return;
	if (epo_enabled && !done)
		load_orbits(EPO_PATH, "mtk_agps_agent_epo_extract_data", "EPO", EPO_GPS_RECORDS);
	if (epo_enabled && (!done || age < ASSIST_REFRESH)) {
		start = qepo_start();
		if (start && start != qepo) {
			load_orbits(QEPO_PATH, "mtk_agps_agent_qepo_extract_data", "QEPO GPS+GLONASS",
				    EPO_MAX_RECORDS);
			load_orbits(QEPO_BD_PATH, "mtk_agps_agent_qepo_bd_extract_data", "QEPO BeiDou",
				    EPO_MAX_RECORDS);
			load_orbits(QEPO_GA_PATH, "mtk_agps_agent_qepo_ga_extract_data", "QEPO Galileo",
				    EPO_MAX_RECORDS);
			qepo = start;
		}
	}
	if (hint_new)
		hint_first = 0;
	if (hint_enabled && first_fix < 0 && (!hint_first || (age - hint_first < HINT_UNTIL &&
	    age - hint_last >= HINT_REPEAT)) && hint_position(age, !hint_first)) {
		if (!hint_first)
			hint_first = age;
		hint_last = age;
	}
	hint_new = 0;
	done = age;
}

struct engine {
	int fd;			/* /dev/stpgps, -1 while off */
	const u8 *cal;
	u32 del;
};

/* 0 running, -ERFKILL receiver blocked, other < 0 error */
static int engine_start(struct engine *e)
{
	u32 lna_pin = 0;
	int clk, ret;

	e->fd = open("/dev/stpgps", O_RDWR);
	if (e->fd < 0) {
		ret = *__errno();
		if (ret != ERFKILL)
			dprintf(2, "lisbon-mnl-host: /dev/stpgps: error %d\n", ret);
		return -ret;
	}
	clk = ioctl(e->fd, GPS_IOC_CO_CLOCK_FLAG, 0);
	ioctl(e->fd, GPS_IOC_RTC_FLAG, 0);
	if (ioctl(e->fd, GPS_IOC_GET_LNA_PIN, &lna_pin) < 0)
		dprintf(2, "lisbon-mnl-host: LNA pin ioctl failed: %d\n", *__errno());
	dprintf(2, "lisbon-mnl-host: clock type %d, LNA pin %u, calibration %s\n", clk, lna_pin,
		e->cal ? "from NVRAM" : "none");

	fill_init_cfg(clk, lna_pin, e->cal);
	fill_driver_cfg(e->fd);
	ret = mtk_gps_delete_nv_data(e->del);
	if (verbose)
		dprintf(2, "lisbon-mnl-host: delete_nv_data(0x%x) = %d\n", e->del, ret);

	t0 = now_s();
	first_fix = -1;
	ret = mtk_gps_mnl_run(init_cfg, drv_cfg);
	if (ret != MNL_RUN_OK) {
		dprintf(2, "lisbon-mnl-host: mtk_gps_mnl_run failed: 0x%x\n", ret);
		close(e->fd);
		e->fd = -1;
		return -1;
	}
	dprintf(2, "lisbon-mnl-host: engine running\n");
	{
		u8 off = 0;

		mtk_gps_set_param(0x3b, &off);	/* SIB8/16 off */
		mtk_gps_set_param(0x49, &off);	/* debug to app off */
		mtk_gps_set_param(0x4a, &off);	/* full tracking off */
		mtk_gps_set_param(0x67, &off);	/* correction vector output off */
	}
	return 0;
}

static void engine_stop(struct engine *e)
{
	if (e->fd < 0)
		return;
	/* the engine saves its NV data here; a stop that hangs on a dead device ends the process */
	alarm(10);
	mtk_gps_mnl_stop();
	mtk_gps_set_param(0, 0);
	alarm(0);
	close(e->fd);
	e->fd = -1;
	dprintf(2, "lisbon-mnl-host: engine stopped, receiver off\n");
}

static void status_line(void)
{
	dprintf(2, "lisbon-mnl-host: t=%lds nmea=%d fix=%d used=%d view GP=%d GL=%d BD=%d GA=%d first_fix=%lds\n",
		now_s() - t0, nmea_bytes, fix_q, sats_used, view_gp, view_gl, view_bd, view_ga,
		first_fix);
}

/* ------------------------------------------------------------------ socket mode */

static int env_int(char **envp, const char *key)
{
	size_t n = strlen(key);

	for (; envp && *envp; envp++)
		if (!strncmp(*envp, key, n) && (*envp)[n] == '=')
			return (int)strtol(*envp + n + 1, 0, 10);
	return -1;
}

static int serve(struct engine *e, int linger, char **envp)
{
	struct pollfd pfd[3 + MAX_CLIENTS];
	int cl[MAX_CLIENTS], ncl = 0, pp[2], i, n, ret = 0;
	long idle_since, next_try = 0, last = 0;
	static char buf[8192];

	if (env_int(envp, "LISTEN_FDS") != 1 || env_int(envp, "LISTEN_PID") != getpid()) {
		dprintf(2, "lisbon-mnl-host: -S needs exactly one socket from systemd (LISTEN_FDS=1)\n");
		return 1;
	}
	fcntl(SD_LISTEN_FD, F_SETFL, fcntl(SD_LISTEN_FD, F_GETFL) | O_NONBLOCK);
	if (pipe2(pp, O_NONBLOCK | O_CLOEXEC)) {
		dprintf(2, "lisbon-mnl-host: pipe: %d\n", *__errno());
		return 1;
	}
	pipe_wr = pp[1];
	idle_since = now_s();
	dprintf(2, "lisbon-mnl-host: serving NMEA on the systemd socket (linger %d s)\n", linger);

	while (!stop_req) {
		long t;

		pfd[0] = (struct pollfd){ SD_LISTEN_FD, POLLIN, 0 };
		pfd[1] = (struct pollfd){ pp[0], POLLIN, 0 };
		pfd[2] = (struct pollfd){ e->fd, 0, 0 };	/* errors only: an rfkill block */
		for (i = 0; i < ncl; i++)
			pfd[3 + i] = (struct pollfd){ cl[i], POLLIN, 0 };
		n = poll(pfd, 3 + ncl, 1000);
		if (n < 0 && *__errno() != EINTR) {
			dprintf(2, "lisbon-mnl-host: poll: %d\n", *__errno());
			ret = 1;
			break;
		}
		t = now_s();

		/* clients may send the position of the network; EOF or an error drops them */
		for (i = ncl - 1; n > 0 && i >= 0; i--) {
			short r = pfd[3 + i].revents;

			if (!r)
				continue;
			if (!(r & (POLLERR | POLLHUP | POLLNVAL))) {
				ssize_t len = recvfrom(cl[i], buf, sizeof(buf) - 1, MSG_DONTWAIT, 0, 0);

				if (len > 0) {
					buf[len] = 0;
					client_line(buf);
					continue;
				}
			}
			close(cl[i]);
			cl[i] = cl[--ncl];
			dprintf(2, "lisbon-mnl-host: client gone (%d left)\n", ncl);
			if (!ncl)
				idle_since = t;
		}
		if (n > 0 && (pfd[0].revents & POLLIN)) {
			int c;

			while ((c = accept4(SD_LISTEN_FD, 0, 0, O_NONBLOCK | O_CLOEXEC)) >= 0) {
				if (ncl == MAX_CLIENTS) {
					close(c);
					continue;
				}
				cl[ncl++] = c;
				dprintf(2, "lisbon-mnl-host: client connected (%d)\n", ncl);
			}
		}
		/* NMEA of the engine to all clients; a client that cannot take it loses data */
		if (n > 0 && (pfd[1].revents & POLLIN)) {
			ssize_t len;

			while ((len = read(pp[0], buf, sizeof(buf))) > 0)
				for (i = 0; i < ncl; i++)
					sendto(cl[i], buf, len, MSG_DONTWAIT | MSG_NOSIGNAL, 0, 0);
		}
		if (e->fd >= 0 && n > 0 && (pfd[2].revents & (POLLERR | POLLHUP))) {
			dprintf(2, "lisbon-mnl-host: receiver switched off (rfkill)\n");
			break;
		}
		if (restart_req)
			break;

		if (!ncl) {
			if (t - idle_since >= linger)
				break;
			continue;
		}
		if (e->fd < 0 && t >= next_try) {
			int r = engine_start(e);

			if (r == -ERFKILL) {
				if (!next_try)
					dprintf(2, "lisbon-mnl-host: receiver blocked by rfkill, waiting\n");
				next_try = t + 2;
			} else if (r) {
				ret = 1;
				break;
			} else {
				next_try = 0;
				last = t;
			}
		}
		if (e->fd >= 0)
			assist(t - t0);
		if (e->fd >= 0 && status_every > 0 && t - last >= status_every) {
			last = t;
			status_line();
		}
	}
	engine_stop(e);
	for (i = 0; i < ncl; i++)
		close(cl[i]);
	if (restart_req)
		dprintf(2, "lisbon-mnl-host: engine asked for a restart, ending (the next client starts it again)\n");
	return ret;
}

/* ------------------------------------------------------------------ main */

static void usage(void)
{
	dprintf(2, "lisbon-mnl-host [-v[v]] [-s <s>] [-p <udp port>|-p 0] [-n <nmea file>] [-c <calib file>] [-d <bitmap>] [-E] [-H] [-N]\n"
		   "lisbon-mnl-host -S [-l <s>] [-v[v]] [-s <s>] [-c <calib file>] [-d <bitmap>] [-E] [-H] [-N]\n"
		   "  -S      socket mode: NMEA to the clients of the systemd socket, receiver on only while\n"
		   "          clients are connected (geoclue nmea-socket)\n"
		   "  -l <s>  socket mode: stop the receiver <s> seconds after the last client (default 10)\n"
		   "  -s <s>  status line every <s> seconds (fix, satellites; never coordinates)\n"
		   "  -p      UDP port on 127.0.0.1 for gpsd (default 10110, 0 = off)\n"
		   "  -n      also write the NMEA sentences to this file or FIFO (gpsd; contains positions!)\n"
		   "  -c      MD NVRAM file with the GPS calibration (ML4A_000), 16 bytes at 0x40\n"
		   "  -d      mtk_gps_delete_nv_data bitmap before the start (default 0)\n"
		   "  -E      use cached EPO and QEPO orbit assistance when available\n"
		   "  -H      keep the last position and hand it to the engine at the next start;\n"
		   "          socket mode: or that of a client, \"HINT <lat> <lon> <s> <m>\" (1e-6 degrees, time, accuracy)\n"
		   "  -N      do not isolate the engine in a network namespace (opens TCP port 7000!)\n");
	exit(2);
}

int main(int argc, char **argv, char **envp)
{
	const char *cal_path = 0;
	struct engine e = { .fd = -1 };
	int port = 10110, ret, i, no_netns = 0, sock_mode = 0, linger = 10;
	u8 cal[16];
	long last = 0;

	for (i = 1; i < argc; i++) {
		const char *a = argv[i];

		if (!strncmp(a, "-v", 2)) {
			verbose += (int)strlen(a) - 1;
		} else if (i + 1 < argc && !strncmp(a, "-s", 3)) {
			status_every = (int)strtol(argv[++i], 0, 10);
		} else if (i + 1 < argc && !strncmp(a, "-p", 3)) {
			port = (int)strtol(argv[++i], 0, 10);
		} else if (i + 1 < argc && !strncmp(a, "-n", 3)) {
			nmea_path = argv[++i];
		} else if (i + 1 < argc && !strncmp(a, "-c", 3)) {
			cal_path = argv[++i];
		} else if (i + 1 < argc && !strncmp(a, "-d", 3)) {
			e.del = (u32)strtoul(argv[++i], 0, 0);
		} else if (i + 1 < argc && !strncmp(a, "-l", 3)) {
			linger = (int)strtol(argv[++i], 0, 10);
		} else if (!strncmp(a, "-S", 3)) {
			sock_mode = 1;
		} else if (!strncmp(a, "-E", 3)) {
			epo_enabled = 1;
		} else if (!strncmp(a, "-H", 3)) {
			hint_enabled = 1;
		} else if (!strncmp(a, "-N", 3)) {
			no_netns = 1;
		} else {
			usage();
		}
	}
	signal(SIGTERM, on_signal);
	signal(SIGINT, on_signal);
	signal(SIGPIPE, (void (*)(int))1);	/* SIG_IGN: a FIFO reader may go away */

	if (!sock_mode && port > 0 && port < 65536) {
		udp_fd = socket(AF_INET, SOCK_DGRAM, 0);
		udp_to.family = AF_INET;
		udp_to.port = (u16)(((port & 0xff) << 8) | (port >> 8));
		udp_to.addr = 0x0100007f;	/* 127.0.0.1, network order */
	}
	/* the UDP socket (and the systemd socket) stay in the original namespace, the engine does not */
	if (isolate(no_netns))
		return 1;
	if (cal_path) {
		int cfd = open(cal_path, O_RDONLY);

		if (cfd >= 0 && lseek(cfd, 0x40, 0) == 0x40 && read(cfd, cal, 16) == 16)
			e.cal = cal;
		else
			dprintf(2, "lisbon-mnl-host: no calibration from %s, zeros\n", cal_path);
		if (cfd >= 0)
			close(cfd);
	}

	ret = mtk_gps_sys_function_register(cb_table);
	if (ret) {
		dprintf(2, "lisbon-mnl-host: callback registration failed: %d\n", ret);
		return 1;
	}
	if (sock_mode)
		return serve(&e, linger, envp);

	ret = engine_start(&e);
	if (ret)
		return 1;
	while (!stop_req) {
		long t;

		sleep(1);
		t = now_s() - t0;
		assist(t);
		if (status_every > 0 && t - last >= status_every) {
			last = t;
			status_line();
		}
	}
	dprintf(2, "lisbon-mnl-host: stopping%s\n", restart_req ? " (engine asked for a restart)" : "");
	engine_stop(&e);
	return restart_req ? 3 : 0;
}
