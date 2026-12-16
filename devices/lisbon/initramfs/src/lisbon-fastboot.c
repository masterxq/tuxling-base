// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * lisbon-fastboot - fastboot protocol in userspace for the installer image.
 *
 *   lisbon-fastboot -h <helper> -d <dir> [-f <functionfs-dir> | -t <tcp-port>] [-m <max-download>]
 *                   [-s <serial>] [-p <product>]
 *
 *   -f  USB: FunctionFS instance mounted at <dir> (ep0); the descriptors are written at start, then the file
 *       <dir-of-buffers>/bereit is created and the caller may bind the UDC
 *   -t  TCP: fastboot TCP transport on 127.0.0.1:<port> ("fastboot -s tcp:127.0.0.1:<port>")
 *   -h  helper program for all device-specific work (getvar, flash, oem, stream targets, reboot)
 *   -d  directory for the download buffer ("staged") and the upload file (tmpfs)
 *   -m  max-download-size in bytes (default 256 MiB)
 *
 * Protocol (AOSP fastboot): commands up to 4096 bytes, answers up to 256 bytes ("OKAY", "FAIL", "INFO", "DATA").
 * Built in: getvar (version, is-userspace, product, serialno, max-download-size, all), download, upload, flash,
 * reboot, reboot-bootloader, oem. Everything else goes to the helper:
 *   <helper> getvar <name>                 first output line is the value; exit code != 0: unknown variable
 *   <helper> getvar-alle                   lines "name: value"
 *   <helper> flash <partition>             data in $FASTBOOT_STAGED ($FASTBOOT_STAGED_BYTES bytes)
 *   <helper> oem <word>...                 the same environment; data for "upload" goes to $FASTBOOT_UPLOAD
 *   <helper> strom-pruefen <art> <bytes>   before a stream starts (may prepare the target)
 *   <helper> strom-ziel <art> <bytes>      reads the stream on stdin, runs while chunks arrive
 *   <helper> lesestrom-quelle <art>        writes a stream to stdout (for oem lesestrom)
 *   <helper> neustart system|bootloader    after the answer OKAY
 * Every output line of the helper goes to the host as INFO, except lines "FEHLER: <text>": the last one is the text
 * of FAIL when the helper exits with a code != 0.
 *
 * Streams (data larger than one download, e.g. a root file system as tar.gz):
 *   oem strom-start <art> <bytes> <sha256>  starts <helper> strom-ziel; the same call again resumes the stream and
 *                                           answers INFO naechstes=<index> empfangen=<bytes>
 *   oem strom-stueck <index> <bytes> <sha256>
 *                                           the downloaded chunk must have exactly this length and sha256, then it
 *                                           goes to the target; repeating the last accepted chunk is answered OKAY
 *   oem strom-ende                          all bytes received: closes the stream and waits for the target
 *   oem strom-stand | strom-abbrechen
 *   oem lesestrom-start <art>               starts <helper> lesestrom-quelle <art>
 *   oem lesestrom <index> <max>             next chunk of at most <max> bytes for "upload" (INFO bytes=, sha256=,
 *                                           ende=1 after the last one); the same index again gives the same chunk
 * The sha256 of the whole stream identifies it on resume; integrity comes from the chunk checksums and the order.
 * A broken connection (USB disabled, TCP closed) loses only the command in flight; the stream stays.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/reboot.h>
#include <linux/usb/ch9.h>
#include <linux/usb/functionfs.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include "lisbon-sha256.h"

#define CMD_MAX 4096
#define RESP_MAX 256
#define CHUNK (1024 * 1024)
/* largest single FunctionFS request: UDCs limit the length of one request (mtu3: 65532 bytes); a multiple of the
 * bulk packet sizes 512 (high speed) and 1024 (super speed) */
#define USB_REQ (60 * 1024)
/* a host that stops reading (process ended during a transfer) would block an IN request for ever and the next host
 * would read the stale data as its answer; IN requests and OUT requests of a data phase are given up after these
 * times, the request is then dequeued by FunctionFS */
#define USB_IN_MS 3000
#define USB_DATA_MS 10000
/* after such a timeout, OUT data that the controller took in meanwhile (commands of hosts that already gave up) is
 * read and dropped until the host side is quiet for this long; FIFO flush is not available on every UDC */
#define USB_QUIET_MS 500
#define FB_CLASS 0xff
#define FB_SUBCLASS 0x42
#define FB_PROTOCOL 0x03

/* descriptors are little endian; the initializers need constants (arm64 and x86 are little endian) */
#if __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
#error little endian only
#endif
#define LE(x) (x)

static const char *helper, *dir, *ffs_dir, *serial = "", *product = "";
static unsigned long long max_download = 256ULL * 1024 * 1024;
static int tcp_port = -1;
static char staged_path[4096], upload_path[4096], ready_path[4096], strom_result_path[4096], lese_path[4096];
static long long staged_bytes = -1;
static unsigned char *iobuf;

static void logm(const char *fmt, ...)
{
	va_list ap;

	fprintf(stderr, "lisbon-fastboot: ");
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
}

/* ---------------------------------------------------------------------------------------------------------------- */
/* transport                                                                                                         */

static int lsock = -1, csock = -1;
static size_t tcp_pending;		/* bytes left in the current TCP message */
static int ep0 = -1, ep_out = -1, ep_in = -1;
static pthread_mutex_t usb_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t usb_cond = PTHREAD_COND_INITIALIZER;
static int usb_enabled;
static volatile sig_atomic_t usb_timeout;
static int usb_read_ms;			/* time limit of OUT requests, 0 = none (waiting for a command) */

static void on_alarm(int sig)
{
	(void)sig;
	usb_timeout = 1;
}

/* arms (ms > 0, clears the flag) or stops the timer; stopping keeps the flag for the caller */
static void usb_timer(int ms)
{
	struct itimerval t = { .it_value = { .tv_sec = ms / 1000, .tv_usec = (ms % 1000) * 1000 } };

	if (ms)
		usb_timeout = 0;
	setitimer(ITIMER_REAL, &t, NULL);
}

/* one FunctionFS request with a time limit (ms, 0 = none); -1 on error or timeout */
static ssize_t usb_io(int fd, void *b, size_t n, int out, int ms)
{
	ssize_t r;

	for (;;) {
		if (ms)
			usb_timer(ms);
		r = out ? write(fd, b, n) : read(fd, b, n);
		if (ms)
			usb_timer(0);
		if (r < 0 && errno == EINTR && !(ms && usb_timeout))
			continue;
		if (r < 0 && errno == EINTR && ms > USB_QUIET_MS)
			logm("USB: Zeitlimit, der Host liest bzw. sendet nicht mehr");
		return r;
	}
}

static void usb_drain(void)
{
	static char b[USB_REQ];
	long long n = 0;
	ssize_t r;

	while ((r = usb_io(ep_out, b, sizeof(b), 0, USB_QUIET_MS)) > 0)
		n += r;
	logm("USB: %lld alte Byte verworfen", n);
}

static int read_full(int fd, void *b, size_t n)
{
	size_t d = 0;

	while (d < n) {
		ssize_t r = read(fd, (char *)b + d, n - d);
		if (r < 0 && errno == EINTR)
			continue;
		if (r <= 0)
			return -1;
		d += (size_t)r;
	}
	return 0;
}

static int write_full(int fd, const void *b, size_t n)
{
	size_t d = 0;

	while (d < n) {
		ssize_t r = write(fd, (const char *)b + d, n - d);
		if (r < 0 && errno == EINTR)
			continue;
		if (r <= 0)
			return -1;
		d += (size_t)r;
	}
	return 0;
}

static void tcp_drop(void)
{
	if (csock >= 0)
		close(csock);
	csock = -1;
	tcp_pending = 0;
}

/* TCP transport: handshake "FB01", then messages of an 8-byte big-endian length and the payload */
static int tcp_connect(void)
{
	char hs[4];

	while (csock < 0) {
		csock = accept(lsock, NULL, NULL);
		if (csock < 0) {
			if (errno != EINTR)
				sleep(1);
			continue;
		}
		if (read_full(csock, hs, 4) || memcmp(hs, "FB", 2) || write_full(csock, "FB01", 4)) {
			tcp_drop();
			continue;
		}
		logm("TCP-Verbindung");
	}
	return 0;
}

static void *ep0_thread(void *arg)
{
	struct usb_functionfs_event ev[4];

	(void)arg;
	for (;;) {
		ssize_t r = read(ep0, ev, sizeof(ev));
		if (r < 0) {
			if (errno == EINTR)
				continue;
			logm("ep0: %s", strerror(errno));
			sleep(1);
			continue;
		}
		for (size_t i = 0; i < (size_t)r / sizeof(ev[0]); i++) {
			switch (ev[i].type) {
			case FUNCTIONFS_ENABLE:
				pthread_mutex_lock(&usb_lock);
				usb_enabled = 1;
				pthread_cond_broadcast(&usb_cond);
				pthread_mutex_unlock(&usb_lock);
				logm("USB verbunden");
				break;
			case FUNCTIONFS_DISABLE:
			case FUNCTIONFS_UNBIND:
				pthread_mutex_lock(&usb_lock);
				usb_enabled = 0;
				pthread_mutex_unlock(&usb_lock);
				logm("USB getrennt");
				break;
			case FUNCTIONFS_SETUP:
				/* no class or vendor requests: acknowledge with zero length */
				if (ev[i].u.setup.bRequestType & USB_DIR_IN) {
					if (write(ep0, "", 0) < 0)
						logm("ep0 setup: %s", strerror(errno));
				} else {
					char b[256];
					if (read(ep0, b, sizeof(b)) < 0)
						logm("ep0 setup: %s", strerror(errno));
				}
				break;
			default:
				break;
			}
		}
	}
	return NULL;
}

static void usb_wait(void)
{
	pthread_mutex_lock(&usb_lock);
	while (!usb_enabled)
		pthread_cond_wait(&usb_cond, &usb_lock);
	pthread_mutex_unlock(&usb_lock);
}

/* reads at most n bytes of one transfer (USB) or message (TCP); -1 on a broken connection */
static ssize_t t_read(void *b, size_t n)
{
	if (tcp_port >= 0) {
		if (tcp_connect())
			return -1;
		if (!tcp_pending) {
			uint64_t len;
			if (read_full(csock, &len, 8)) {
				tcp_drop();
				return -1;
			}
			tcp_pending = (size_t)be64toh(len);
			if (!tcp_pending)
				return 0;
		}
		if (n > tcp_pending)
			n = tcp_pending;
		if (read_full(csock, b, n)) {
			tcp_drop();
			return -1;
		}
		tcp_pending -= n;
		return (ssize_t)n;
	}
	usb_wait();
	if (n > USB_REQ)
		n = USB_REQ;
	{
		ssize_t r = usb_io(ep_out, b, n, 0, usb_read_ms);
		if (r < 0 && usb_timeout)
			usb_drain();
		return r < 0 ? -1 : r;
	}
}

static int t_write(const void *b, size_t n)
{
	if (tcp_port >= 0) {
		uint64_t len = htobe64(n);
		if (csock < 0 || write_full(csock, &len, 8) || write_full(csock, b, n)) {
			tcp_drop();
			return -1;
		}
		return 0;
	}
	while (n) {
		size_t k = n > USB_REQ ? USB_REQ : n;
		ssize_t r = usb_io(ep_in, (void *)b, k, 1, USB_IN_MS);
		if (r <= 0) {
			if (usb_timeout)
				usb_drain();
			return -1;
		}
		b = (const char *)b + r;
		n -= (size_t)r;
	}
	return 0;
}

static int send_resp(const char *kind, const char *fmt, ...)
{
	char b[RESP_MAX + 1];
	va_list ap;
	int n;

	n = snprintf(b, sizeof(b), "%s", kind);
	va_start(ap, fmt);
	vsnprintf(b + n, sizeof(b) - (size_t)n, fmt, ap);
	va_end(ap);
	b[RESP_MAX] = 0;
	return t_write(b, strlen(b));
}

/* INFO lines are limited to 252 bytes of text: longer lines go out in pieces */
static int send_info(const char *s)
{
	size_t l = strlen(s);

	do {
		char b[RESP_MAX - 4 + 1];
		size_t n = l > RESP_MAX - 4 ? RESP_MAX - 4 : l;
		memcpy(b, s, n);
		b[n] = 0;
		if (send_resp("INFO", "%s", b))
			return -1;
		s += n;
		l -= n;
	} while (l);
	return 0;
}

/* FunctionFS descriptors: one interface (class ff/42/03, the fastboot interface), bulk OUT ep1 and bulk IN ep2 */
static const struct {
	struct usb_functionfs_descs_head_v2 header;
	__le32 fs_count, hs_count, ss_count;
	struct {
		struct usb_interface_descriptor intf;
		struct usb_endpoint_descriptor_no_audio out, in;
	} __attribute__((packed)) fs, hs;
	struct {
		struct usb_interface_descriptor intf;
		struct usb_endpoint_descriptor_no_audio out;
		struct usb_ss_ep_comp_descriptor out_comp;
		struct usb_endpoint_descriptor_no_audio in;
		struct usb_ss_ep_comp_descriptor in_comp;
	} __attribute__((packed)) ss;
} __attribute__((packed)) descriptors = {
	.header = {
		.magic = LE(FUNCTIONFS_DESCRIPTORS_MAGIC_V2),
		.length = LE(sizeof(descriptors)),
		.flags = LE(FUNCTIONFS_HAS_FS_DESC | FUNCTIONFS_HAS_HS_DESC | FUNCTIONFS_HAS_SS_DESC),
	},
	.fs_count = LE(3),
	.hs_count = LE(3),
	.ss_count = LE(5),
#define INTF { .bLength = sizeof(struct usb_interface_descriptor), .bDescriptorType = USB_DT_INTERFACE, \
	.bInterfaceNumber = 0, .bNumEndpoints = 2, .bInterfaceClass = FB_CLASS, \
	.bInterfaceSubClass = FB_SUBCLASS, .bInterfaceProtocol = FB_PROTOCOL, .iInterface = 1 }
#define EP(addr, size) { .bLength = USB_DT_ENDPOINT_SIZE, .bDescriptorType = USB_DT_ENDPOINT, \
	.bEndpointAddress = (addr), .bmAttributes = USB_ENDPOINT_XFER_BULK, .wMaxPacketSize = LE(size) }
#define COMP { .bLength = sizeof(struct usb_ss_ep_comp_descriptor), .bDescriptorType = USB_DT_SS_ENDPOINT_COMP, \
	.bMaxBurst = 4 }
	.fs = { .intf = INTF, .out = EP(1 | USB_DIR_OUT, 64), .in = EP(2 | USB_DIR_IN, 64) },
	.hs = { .intf = INTF, .out = EP(1 | USB_DIR_OUT, 512), .in = EP(2 | USB_DIR_IN, 512) },
	.ss = { .intf = INTF, .out = EP(1 | USB_DIR_OUT, 1024), .out_comp = COMP,
		.in = EP(2 | USB_DIR_IN, 1024), .in_comp = COMP },
};

#define STR_INTERFACE "fastboot"
static const struct {
	struct usb_functionfs_strings_head header;
	struct {
		__le16 code;
		char str1[sizeof(STR_INTERFACE)];
	} __attribute__((packed)) lang0;
} __attribute__((packed)) strings = {
	.header = {
		.magic = LE(FUNCTIONFS_STRINGS_MAGIC),
		.length = LE(sizeof(strings)),
		.str_count = LE(1),
		.lang_count = LE(1),
	},
	.lang0 = { LE(0x0409), STR_INTERFACE },
};

static int usb_open(void)
{
	char p[4200];
	pthread_t t;

	snprintf(p, sizeof(p), "%s/ep0", ffs_dir);
	ep0 = open(p, O_RDWR);
	if (ep0 < 0) {
		logm("%s: %s", p, strerror(errno));
		return -1;
	}
	if (write_full(ep0, &descriptors, sizeof(descriptors)) || write_full(ep0, &strings, sizeof(strings))) {
		logm("Deskriptoren: %s", strerror(errno));
		return -1;
	}
	snprintf(p, sizeof(p), "%s/ep1", ffs_dir);
	ep_out = open(p, O_RDONLY);
	snprintf(p, sizeof(p), "%s/ep2", ffs_dir);
	ep_in = open(p, O_WRONLY);
	if (ep_out < 0 || ep_in < 0) {
		logm("Endpunkte: %s", strerror(errno));
		return -1;
	}
	{
		/* SIGALRM (time limits) must reach this thread, not the ep0 thread */
		sigset_t m, alt;
		struct sigaction sa = { .sa_handler = on_alarm };
		int rc;

		sigemptyset(&m);
		sigaddset(&m, SIGALRM);
		pthread_sigmask(SIG_BLOCK, &m, &alt);
		rc = pthread_create(&t, NULL, ep0_thread, NULL);
		pthread_sigmask(SIG_SETMASK, &alt, NULL);
		if (rc)
			return -1;
		sigaction(SIGALRM, &sa, NULL);	/* no SA_RESTART: a blocked request returns EINTR */
	}
	return 0;
}

static int tcp_open(void)
{
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)tcp_port) };
	int one = 1;

	a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	lsock = socket(AF_INET, SOCK_STREAM, 0);
	if (lsock < 0)
		return -1;
	setsockopt(lsock, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	if (bind(lsock, (struct sockaddr *)&a, sizeof(a)) || listen(lsock, 1)) {
		logm("TCP %d: %s", tcp_port, strerror(errno));
		return -1;
	}
	return 0;
}

/* ---------------------------------------------------------------------------------------------------------------- */
/* helper                                                                                                            */

static void helper_env(void)
{
	char b[32];

	if (staged_bytes >= 0) {
		setenv("FASTBOOT_STAGED", staged_path, 1);
		snprintf(b, sizeof(b), "%lld", staged_bytes);
		setenv("FASTBOOT_STAGED_BYTES", b, 1);
	} else {
		unsetenv("FASTBOOT_STAGED");
		unsetenv("FASTBOOT_STAGED_BYTES");
	}
	setenv("FASTBOOT_UPLOAD", upload_path, 1);
	setenv("FASTBOOT_DIR", dir, 1);
}

/*
 * Runs the helper with argv[1..]; output lines go to the host as INFO (forward) or into first (first line only).
 * fehler receives the last "FEHLER: " line. Returns the exit code, -1 if it could not run, -2 if the connection
 * broke while forwarding.
 */
static int run_helper(char *const argv[], int forward, char *first, size_t firstlen, char *fehler, size_t fehlerlen)
{
	int pfd[2], st, broken = 0, got_first = 0;
	pid_t pid;
	FILE *f;
	char line[4096];

	if (fehler)
		fehler[0] = 0;
	if (pipe(pfd))
		return -1;
	pid = fork();
	if (pid < 0)
		return -1;
	if (!pid) {
		close(pfd[0]);
		dup2(pfd[1], 1);
		close(pfd[1]);
		helper_env();
		execv(helper, argv);
		_exit(127);
	}
	close(pfd[1]);
	f = fdopen(pfd[0], "r");
	while (f && fgets(line, sizeof(line), f)) {
		line[strcspn(line, "\n")] = 0;
		if (!strncmp(line, "FEHLER: ", 8)) {
			if (fehler)
				snprintf(fehler, fehlerlen, "%.250s", line + 8);
			logm("%s", line);
			continue;
		}
		if (first && !got_first) {
			snprintf(first, firstlen, "%.250s", line);
			got_first = 1;
		}
		if (forward && !broken && send_info(line))
			broken = 1;
	}
	if (f)
		fclose(f);
	while (waitpid(pid, &st, 0) < 0)
		if (errno != EINTR)
			return -1;
	if (broken)
		return -2;
	return WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
}

#define ARGV(...) ((char *const[]){ (char *)helper, __VA_ARGS__, NULL })

static int finish(int rc, const char *fehler, const char *was)
{
	if (rc == -2)
		return -1;
	if (rc == 0)
		return send_resp("OKAY", "");
	if (fehler && fehler[0])
		return send_resp("FAIL", "%s", fehler);
	return send_resp("FAIL", "%s failed (rc=%d)", was, rc);
}

/* ---------------------------------------------------------------------------------------------------------------- */
/* commands                                                                                                          */

static int cmd_getvar(const char *name)
{
	char v[RESP_MAX], fehler[RESP_MAX];
	int rc;

	if (!strcmp(name, "version"))
		return send_resp("OKAY", "0.4");
	if (!strcmp(name, "is-userspace"))
		return send_resp("OKAY", "yes");
	if (!strcmp(name, "product"))
		return send_resp("OKAY", "%s", product);
	if (!strcmp(name, "serialno"))
		return send_resp("OKAY", "%s", serial);
	if (!strcmp(name, "max-download-size"))
		return send_resp("OKAY", "0x%llx", max_download);
	if (!strcmp(name, "all")) {
		char l[RESP_MAX];
		snprintf(l, sizeof(l), "version: 0.4");
		if (send_info(l) || send_info("is-userspace: yes"))
			return -1;
		snprintf(l, sizeof(l), "product: %s", product);
		if (send_info(l))
			return -1;
		snprintf(l, sizeof(l), "serialno: %s", serial);
		if (send_info(l))
			return -1;
		snprintf(l, sizeof(l), "max-download-size: 0x%llx", max_download);
		if (send_info(l))
			return -1;
		rc = run_helper(ARGV("getvar-alle"), 1, NULL, 0, fehler, sizeof(fehler));
		return finish(rc, fehler, "getvar all");
	}
	v[0] = 0;
	rc = run_helper(ARGV("getvar", (char *)name), 0, v, sizeof(v), fehler, sizeof(fehler));
	if (rc)
		return send_resp("FAIL", "%s", fehler[0] ? fehler : "unknown variable");
	return send_resp("OKAY", "%s", v);
}

static int cmd_download(const char *arg)
{
	char *end;
	unsigned long long n = strtoull(arg, &end, 16), d = 0;
	int fd;

	if (!*arg || *end || !n || n > max_download)
		return send_resp("FAIL", "invalid length %s (at most 0x%llx)", arg, max_download);
	staged_bytes = -1;
	fd = open(staged_path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	if (fd < 0)
		return send_resp("FAIL", "buffer: %s", strerror(errno));
	if (send_resp("DATA", "%08llx", n)) {
		close(fd);
		return -1;
	}
	usb_read_ms = USB_DATA_MS;
	while (d < n) {
		size_t want = n - d > CHUNK ? CHUNK : (size_t)(n - d);
		ssize_t r = t_read(iobuf, want);
		if (r <= 0) {
			usb_read_ms = 0;
			close(fd);
			logm("download abgebrochen nach %llu von %llu Byte", d, n);
			return -1;
		}
		if (write_full(fd, iobuf, (size_t)r)) {
			close(fd);
			/* the host keeps sending; drain to stay in step */
			while (d < n) {
				r = t_read(iobuf, n - d > CHUNK ? CHUNK : (size_t)(n - d));
				if (r <= 0) {
					usb_read_ms = 0;
					return -1;
				}
				d += (unsigned long long)r;
			}
			usb_read_ms = 0;
			return send_resp("FAIL", "buffer full");
		}
		d += (unsigned long long)r;
	}
	usb_read_ms = 0;
	close(fd);
	staged_bytes = (long long)n;
	return send_resp("OKAY", "");
}

static int send_file(const char *path)
{
	struct stat st;
	int fd = open(path, O_RDONLY);
	unsigned long long d = 0;

	if (fd < 0 || fstat(fd, &st)) {
		if (fd >= 0)
			close(fd);
		return send_resp("FAIL", "nothing to upload (oem lesen, oem protokoll or oem lesestrom first)");
	}
	if (send_resp("DATA", "%08llx", (unsigned long long)st.st_size)) {
		close(fd);
		return -1;
	}
	while (d < (unsigned long long)st.st_size) {
		ssize_t r = read(fd, iobuf, CHUNK);
		if (r <= 0) {
			close(fd);
			logm("upload: Datei endet frueh");
			return -1;	/* the host waits for the announced length; only a new connection helps */
		}
		if (t_write(iobuf, (size_t)r)) {
			close(fd);
			return -1;
		}
		d += (unsigned long long)r;
	}
	close(fd);
	return send_resp("OKAY", "");
}

static int cmd_reboot(const char *target)
{
	char fehler[RESP_MAX];

	if (send_resp("OKAY", ""))
		logm("OKAY fuer reboot nicht gesendet");
	usleep(300000);
	return run_helper(ARGV("neustart", (char *)target), 0, NULL, 0, fehler, sizeof(fehler)) == 0 ? 0 : 0;
}

/* ---------------------------------------------------------------------------------------------------------------- */
/* streams                                                                                                           */

static struct {
	int active;
	char art[64], sha[65], last_sha[65];
	unsigned long long bytes, received;
	long next;
	pid_t pid;
	int fd;
} strom = { .fd = -1 };

static struct {
	int active, done;
	char art[64];
	long index;			/* index of the chunk in lese_path, -1 = none yet */
	pid_t pid;
	int fd;
} lese = { .fd = -1, .index = -1 };

static int sha_file(const char *path, long long expect, char hex[65])
{
	struct sha256 s;
	int fd = open(path, O_RDONLY);
	long long n = 0;
	ssize_t r;

	if (fd < 0)
		return -1;
	sha256_init(&s);
	while ((r = read(fd, iobuf, CHUNK)) > 0) {
		sha256_update(&s, iobuf, (size_t)r);
		n += r;
	}
	close(fd);
	if (r < 0 || n != expect)
		return -1;
	sha256_hex(&s, hex);
	return 0;
}

static int valid_sha(const char *s)
{
	if (strlen(s) != 64)
		return 0;
	for (; *s; s++)
		if (!((*s >= '0' && *s <= '9') || (*s >= 'a' && *s <= 'f')))
			return 0;
	return 1;
}

static void read_result(char *b, size_t n)
{
	FILE *f = fopen(strom_result_path, "r");

	b[0] = 0;
	if (f) {
		if (fgets(b, (int)n, f))
			b[strcspn(b, "\n")] = 0;
		fclose(f);
	}
}

static void strom_reset(void)
{
	if (strom.fd >= 0)
		close(strom.fd);
	strom.fd = -1;
	strom.active = 0;
	strom.pid = 0;
}

static int strom_start(char **w, int n)
{
	char fehler[RESP_MAX], bytes[32], *end;
	unsigned long long b;
	int pfd[2], rc;
	pid_t pid;

	if (n != 4 || !valid_sha(w[3]) || strlen(w[1]) >= sizeof(strom.art) || strchr(w[1], '/'))
		return send_resp("FAIL", "oem strom-start <art> <bytes> <sha256>");
	b = strtoull(w[2], &end, 10);
	if (*end || !b)
		return send_resp("FAIL", "invalid length %s", w[2]);
	if (strom.active) {
		char l[RESP_MAX];
		if (strcmp(strom.art, w[1]) || strom.bytes != b || strcmp(strom.sha, w[3]))
			return send_resp("FAIL", "another stream (%s, %llu bytes) is running: oem strom-abbrechen", strom.art,
					 strom.bytes);
		snprintf(l, sizeof(l), "naechstes=%ld empfangen=%llu", strom.next, strom.received);
		if (send_info(l))
			return -1;
		return send_resp("OKAY", "");
	}
	snprintf(bytes, sizeof(bytes), "%llu", b);
	rc = run_helper(ARGV("strom-pruefen", w[1], bytes), 1, NULL, 0, fehler, sizeof(fehler));
	if (rc)
		return finish(rc, fehler, "strom-pruefen");
	unlink(strom_result_path);
	if (pipe(pfd))
		return send_resp("FAIL", "pipe: %s", strerror(errno));
	pid = fork();
	if (pid < 0)
		return send_resp("FAIL", "fork: %s", strerror(errno));
	if (!pid) {
		close(pfd[1]);
		dup2(pfd[0], 0);
		close(pfd[0]);
		dup2(2, 1);
		helper_env();
		setenv("FASTBOOT_ERGEBNIS", strom_result_path, 1);
		execv(helper, ARGV("strom-ziel", w[1], bytes));
		_exit(127);
	}
	close(pfd[0]);
	strom.active = 1;
	strom.fd = pfd[1];
	strom.pid = pid;
	strom.bytes = b;
	strom.received = 0;
	strom.next = 0;
	strom.last_sha[0] = 0;
	snprintf(strom.art, sizeof(strom.art), "%s", w[1]);
	snprintf(strom.sha, sizeof(strom.sha), "%s", w[3]);
	logm("Strom %s gestartet (%llu Byte)", strom.art, b);
	if (send_info("naechstes=0 empfangen=0"))
		return -1;
	return send_resp("OKAY", "");
}

static int strom_dead(void)
{
	int st;
	char r[RESP_MAX];

	if (waitpid(strom.pid, &st, WNOHANG) != strom.pid)
		return 0;
	read_result(r, sizeof(r));
	strom_reset();
	return send_resp("FAIL", "target ended (rc=%d)%s%s", WIFEXITED(st) ? WEXITSTATUS(st) : 128,
			 r[0] ? ": " : "", r) ? -1 : 1;
}

static int strom_stueck(char **w, int n)
{
	char *end, hex[65];
	long idx;
	long long b;
	int fd, rc;
	ssize_t r;

	if (!strom.active)
		return send_resp("FAIL", "no stream (oem strom-start)");
	if (n != 4 || !valid_sha(w[3]))
		return send_resp("FAIL", "oem strom-stueck <index> <bytes> <sha256>");
	idx = strtol(w[1], &end, 10);
	if (*end)
		return send_resp("FAIL", "invalid index %s", w[1]);
	b = strtoll(w[2], &end, 10);
	if (*end || b <= 0)
		return send_resp("FAIL", "invalid length %s", w[2]);
	if (idx == strom.next - 1 && !strcmp(w[3], strom.last_sha))
		return send_resp("OKAY", "chunk %ld taken already", idx);
	if (idx != strom.next)
		return send_resp("FAIL", "expected chunk %ld (received %llu bytes)", strom.next, strom.received);
	if (staged_bytes != b)
		return send_resp("FAIL", "chunk %ld: buffer holds %lld bytes, expected %lld", idx, staged_bytes, b);
	if (strom.received + (unsigned long long)b > strom.bytes)
		return send_resp("FAIL", "chunk %ld exceeds the length of the stream", idx);
	if (sha_file(staged_path, b, hex))
		return send_resp("FAIL", "chunk %ld: buffer not readable", idx);
	if (strcmp(hex, w[3]))
		return send_resp("FAIL", "chunk %ld: sha256 %s does not match (send again)", idx, hex);
	rc = strom_dead();
	if (rc)
		return rc < 0 ? -1 : 0;
	fd = open(staged_path, O_RDONLY);
	if (fd < 0)
		return send_resp("FAIL", "buffer: %s", strerror(errno));
	while ((r = read(fd, iobuf, CHUNK)) > 0) {
		if (write_full(strom.fd, iobuf, (size_t)r)) {
			close(fd);
			rc = strom_dead();
			if (!rc) {
				usleep(200000);
				rc = strom_dead();
			}
			if (rc)
				return rc < 0 ? -1 : 0;
			return send_resp("FAIL", "target takes no more data: %s", strerror(errno));
		}
	}
	close(fd);
	staged_bytes = -1;
	strom.received += (unsigned long long)b;
	strom.next++;
	snprintf(strom.last_sha, sizeof(strom.last_sha), "%s", hex);
	return send_resp("OKAY", "");
}

static int strom_ende(void)
{
	int st;
	char r[RESP_MAX];

	if (!strom.active)
		return send_resp("FAIL", "no stream");
	if (strom.received != strom.bytes)
		return send_resp("FAIL", "only %llu of %llu bytes received", strom.received, strom.bytes);
	close(strom.fd);
	strom.fd = -1;
	while (waitpid(strom.pid, &st, 0) < 0)
		if (errno != EINTR)
			break;
	read_result(r, sizeof(r));
	logm("Strom %s beendet, Ziel rc=%d", strom.art, WIFEXITED(st) ? WEXITSTATUS(st) : -1);
	strom_reset();
	if (WIFEXITED(st) && !WEXITSTATUS(st)) {
		if (r[0] && send_info(r))
			return -1;
		return send_resp("OKAY", "");
	}
	return send_resp("FAIL", "%s", r[0] ? r : "target failed");
}

static int strom_abbrechen(void)
{
	if (strom.active) {
		kill(strom.pid, SIGTERM);
		close(strom.fd);
		strom.fd = -1;
		waitpid(strom.pid, NULL, 0);
		logm("Strom %s abgebrochen", strom.art);
		strom_reset();
	}
	return send_resp("OKAY", "");
}

static int strom_stand(void)
{
	char l[RESP_MAX];

	if (!strom.active)
		return send_info("aktiv=nein") ? -1 : send_resp("OKAY", "");
	snprintf(l, sizeof(l), "aktiv=ja art=%s bytes=%llu sha256=%s naechstes=%ld empfangen=%llu", strom.art,
		 strom.bytes, strom.sha, strom.next, strom.received);
	return send_info(l) ? -1 : send_resp("OKAY", "");
}

static void lese_reset(void)
{
	if (lese.fd >= 0)
		close(lese.fd);
	if (lese.pid > 0) {
		kill(lese.pid, SIGTERM);
		waitpid(lese.pid, NULL, 0);
	}
	lese.fd = -1;
	lese.pid = 0;
	lese.active = 0;
	lese.done = 0;
	lese.index = -1;
	unlink(lese_path);
}

static int lese_start(char **w, int n)
{
	int pfd[2];
	pid_t pid;

	if (n != 2 || strchr(w[1], '/') || strlen(w[1]) >= sizeof(lese.art))
		return send_resp("FAIL", "oem lesestrom-start <art>");
	lese_reset();
	if (pipe(pfd))
		return send_resp("FAIL", "pipe: %s", strerror(errno));
	pid = fork();
	if (pid < 0)
		return send_resp("FAIL", "fork: %s", strerror(errno));
	if (!pid) {
		close(pfd[0]);
		dup2(pfd[1], 1);
		close(pfd[1]);
		helper_env();
		setenv("FASTBOOT_ERGEBNIS", strom_result_path, 1);
		execv(helper, ARGV("lesestrom-quelle", w[1]));
		_exit(127);
	}
	close(pfd[1]);
	unlink(strom_result_path);
	lese.active = 1;
	lese.fd = pfd[0];
	lese.pid = pid;
	snprintf(lese.art, sizeof(lese.art), "%s", w[1]);
	return send_resp("OKAY", "");
}

static int lese_chunk(char **w, int n)
{
	char *end, l[RESP_MAX], hex[65];
	long idx;
	unsigned long long max, d = 0;
	int fd, st;
	struct stat sb;

	if (!lese.active)
		return send_resp("FAIL", "no read stream (oem lesestrom-start)");
	if (n != 3)
		return send_resp("FAIL", "oem lesestrom <index> <max>");
	idx = strtol(w[1], &end, 10);
	if (*end)
		return send_resp("FAIL", "invalid index");
	max = strtoull(w[2], &end, 10);
	if (*end || !max || max > max_download)
		return send_resp("FAIL", "invalid length");
	if (idx == lese.index) {
		/* repeated request: the same chunk again */
	} else if (idx == lese.index + 1 && !lese.done) {
		fd = open(lese_path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
		if (fd < 0)
			return send_resp("FAIL", "buffer: %s", strerror(errno));
		while (d < max) {
			size_t want = max - d > CHUNK ? CHUNK : (size_t)(max - d);
			ssize_t r = read(lese.fd, iobuf, want);
			if (r < 0 && errno == EINTR)
				continue;
			if (r <= 0) {
				lese.done = 1;
				break;
			}
			if (write_full(fd, iobuf, (size_t)r)) {
				close(fd);
				return send_resp("FAIL", "buffer full");
			}
			d += (unsigned long long)r;
		}
		close(fd);
		lese.index = idx;
		if (lese.done) {
			char r[RESP_MAX];
			while (waitpid(lese.pid, &st, 0) < 0)
				if (errno != EINTR)
					break;
			lese.pid = 0;
			if (!WIFEXITED(st) || WEXITSTATUS(st)) {
				read_result(r, sizeof(r));
				lese_reset();
				return send_resp("FAIL", "source failed%s%s", r[0] ? ": " : "", r);
			}
		}
	} else {
		return send_resp("FAIL", "expected index %ld", lese.index + 1);
	}
	if (stat(lese_path, &sb) || sha_file(lese_path, sb.st_size, hex))
		return send_resp("FAIL", "buffer not readable");
	unlink(upload_path);
	if (link(lese_path, upload_path))
		return send_resp("FAIL", "buffer: %s", strerror(errno));
	snprintf(l, sizeof(l), "bytes=%lld sha256=%s ende=%d", (long long)sb.st_size, hex, lese.done);
	return send_info(l) ? -1 : send_resp("OKAY", "");
}

/* ---------------------------------------------------------------------------------------------------------------- */

static int split(char *s, char **w, int max)
{
	int n = 0;

	for (char *t = strtok(s, " "); t && n < max - 1; t = strtok(NULL, " "))
		w[n++] = t;
	w[n] = NULL;
	return n;
}

static int cmd_oem(char *args)
{
	char *w[64], fehler[RESP_MAX], *argv[70];
	int n = split(args, w, 64), rc;

	if (!n)
		return send_resp("FAIL", "oem without a command");
	if (!strcmp(w[0], "strom-start"))
		return strom_start(w, n);
	if (!strcmp(w[0], "strom-stueck"))
		return strom_stueck(w, n);
	if (!strcmp(w[0], "strom-ende"))
		return strom_ende();
	if (!strcmp(w[0], "strom-stand"))
		return strom_stand();
	if (!strcmp(w[0], "strom-abbrechen"))
		return strom_abbrechen();
	if (!strcmp(w[0], "lesestrom-start"))
		return lese_start(w, n);
	if (!strcmp(w[0], "lesestrom"))
		return lese_chunk(w, n);
	argv[0] = (char *)helper;
	argv[1] = "oem";
	for (int i = 0; i < n; i++)
		argv[i + 2] = w[i];
	argv[n + 2] = NULL;
	if (strcmp(w[0], "lesen") && strcmp(w[0], "protokoll"))
		unlink(upload_path);
	rc = run_helper(argv, 1, NULL, 0, fehler, sizeof(fehler));
	return finish(rc, fehler, w[0]);
}

static int handle(char *c)
{
	char fehler[RESP_MAX];

	logm("Befehl: %.100s", c);
	if (!strncmp(c, "getvar:", 7))
		return cmd_getvar(c + 7);
	if (!strncmp(c, "download:", 9))
		return cmd_download(c + 9);
	if (!strcmp(c, "upload"))
		return send_file(upload_path);
	if (!strncmp(c, "flash:", 6)) {
		if (staged_bytes < 0)
			return send_resp("FAIL", "no data (download missing)");
		return finish(run_helper(ARGV("flash", c + 6), 1, NULL, 0, fehler, sizeof(fehler)), fehler, "flash");
	}
	if (!strncmp(c, "oem ", 4))
		return cmd_oem(c + 4);
	if (!strcmp(c, "reboot"))
		return cmd_reboot("system");
	if (!strcmp(c, "reboot-bootloader"))
		return cmd_reboot("bootloader");
	if (!strncmp(c, "erase:", 6))
		return send_resp("FAIL", "no erase in the installer image");
	if (!strncmp(c, "set_active:", 11))
		return send_resp("FAIL", "set_active only in the bootloader");
	return send_resp("FAIL", "unknown command");
}

int main(int argc, char **argv)
{
	char cmd[CMD_MAX + 1];
	int o;

	while ((o = getopt(argc, argv, "h:d:f:t:m:s:p:")) != -1) {
		switch (o) {
		case 'h': helper = optarg; break;
		case 'd': dir = optarg; break;
		case 'f': ffs_dir = optarg; break;
		case 't': tcp_port = atoi(optarg); break;
		case 'm': max_download = strtoull(optarg, NULL, 0); break;
		case 's': serial = optarg; break;
		case 'p': product = optarg; break;
		default: return 2;
		}
	}
	if (!helper || !dir || (!ffs_dir) == (tcp_port < 0)) {
		fprintf(stderr, "lisbon-fastboot -h <helper> -d <dir> (-f <functionfs> | -t <port>) [-m <bytes>] "
			"[-s <serial>] [-p <product>]\n");
		return 2;
	}
	signal(SIGPIPE, SIG_IGN);
	snprintf(staged_path, sizeof(staged_path), "%s/staged", dir);
	snprintf(upload_path, sizeof(upload_path), "%s/upload", dir);
	snprintf(ready_path, sizeof(ready_path), "%s/bereit", dir);
	snprintf(strom_result_path, sizeof(strom_result_path), "%s/strom-ergebnis", dir);
	snprintf(lese_path, sizeof(lese_path), "%s/lesestrom", dir);
	iobuf = malloc(CHUNK);
	if (!iobuf)
		return 1;
	unlink(staged_path);
	unlink(upload_path);
	if (ffs_dir ? usb_open() : tcp_open())
		return 1;
	close(open(ready_path, O_WRONLY | O_CREAT | O_TRUNC, 0644));
	logm("bereit (%s)", ffs_dir ? "USB" : "TCP");
	for (;;) {
		ssize_t n = t_read(cmd, CMD_MAX);
		if (n <= 0) {
			if (n < 0 && tcp_port < 0)
				usleep(100000);
			continue;
		}
		cmd[n] = 0;
		if (handle(cmd))
			logm("Verbindung waehrend des Befehls verloren");
	}
}
