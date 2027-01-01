// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * lisbon-mdinit - starter for the MT6785 modem (eccci.ko), free replacement of ccci_mdinit.
 *
 *   lisbon-mdinit run [-n]            start the modem and stay as its owner (lisbon-modem.service)
 *         -n  no CCB control headers (diagnosis)
 *   lisbon-mdinit at '<AT command>' [timeout_s] [sim]   one AT command, answer masked: on /dev/ttyC0,
 *         in dual SIM mode on the spare multiplexer channel of SIM 1 or 2 (default 1)
 *   lisbon-mdinit state               modem state (GET_MD_STATE)
 *
 * Sequence (kernel ABI of the vendor driver, eccci/fsm/ccci_fsm_ioctl.c):
 *   1. /dev/ccci_monitor open (exclusive, closing it stops the modem), comm "lisbon-mdinit"
 *   2. CCCI_IOC_SET_BOOT_DATA: MD log mode 0, SBP 0, dump flag invalid, RAT "Lf/Lt/W/G"
 *      (boot data: index 0 log mode, 1 SBP, 2 dump flag, 3 SBP sub id, 4 RAT check, 5..10 RAT
 *      string, 11 WM index)
 *   3. CCB control headers for the users DHL, MD monitor, META (64-byte header per buffer,
 *      +0x14 dl page, +0x18 dl buffer, +0x1c/+0x3c 0xEEFF0011, +0x34 ul page, +0x38 ul buffer;
 *      layout as documented by mtk-ccci-userspace, GPL-2.0-or-later)
 *   4. lisbon-modem-fsd starts (file service on the NVRAM copy)
 *   5. /dev/ccci_rpc served for the two user space RPCs (system property: empty; SAR table
 *      index: 1 for carrier "retca", else 0, see sar_table_index())
 *   6. CCCI_IOC_DO_START_MD, then the FSM handshake HS1/HS2 in the kernel
 *   7. READY: time to the modem (ccci_ipc_5), then tell systemd (sd_notify READY=1, Type=notify).
 *      The kernel offers the AT channel as WWAN port /dev/wwan0at0 from then on; ModemManager
 *      (plugin mtk-eccci) does everything on it: flight mode, packet service set-up before the
 *      radio goes on, SMS storage. Nothing here sends AT commands.
 *   7a. Dual SIM (only when /run/lisbon-modem/modus says "dual", see mux_setup()): before READY=1
 *      the 27.010 multiplexer goes up on /dev/ttyCCCI0 and this process keeps it, so that
 *      ModemManager finds one command and one URC channel per SIM (one modem object per SIM
 *      slot, also for an empty one).
 *   8. Then the service waits for events: a modem exception reported on the monitor channel
 *      (lasting 10 s: stop, exit code 4, the service manager restarts), the end of the file
 *      service (stop, exit code 1), SIGTERM (CCCI_IOC_DO_STOP_MD, FSD off), the end of the
 *      multiplexer (stop; exit code 5 and single SIM at the next start while the modem stays
 *      READY, else exit code 4), SIGHUP (the SIMs in /run/lisbon-modem/karten were taken over).
 *      With the multiplexer it checks the SIM slots after each SIM slot report (sim_event()).
 * State for scripts: /run/lisbon-modem/state; log on standard error (journal).
 * Identifiers (IMEI, IMSI, ICCID, phone numbers) never go to the log; AT answers are masked.
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/eventfd.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <dirent.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include <linux/gsmmux.h>
#include <linux/tty.h>

/* vendor eccci/inc/ccci_core.h */
#define CCCI_IOC_MAGIC 'C'
#define CCCI_IOC_GET_MD_STATE		_IOR(CCCI_IOC_MAGIC, 1, unsigned int)
#define CCCI_IOC_DO_STOP_MD		_IO(CCCI_IOC_MAGIC, 12)
#define CCCI_IOC_DO_START_MD		_IO(CCCI_IOC_MAGIC, 13)
#define CCCI_IOC_SET_BOOT_DATA		_IOW(CCCI_IOC_MAGIC, 47, unsigned int[16])
#define CCCI_IOC_GET_CCB_CONFIG_LENGTH	_IOR(CCCI_IOC_MAGIC, 63, unsigned int)
#define CCCI_IPC_MAGIC 'P'
#define CCCI_IPC_UPDATE_TIME		_IO(CCCI_IPC_MAGIC, 4)
#define CCCI_IPC_UPDATE_TIMEZONE	_IO(CCCI_IPC_MAGIC, 6)

struct ccci_ccb_config {		/* layout of the kernel struct (natural alignment) */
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

/* enum MD_STATE_FOR_USER (mtk_ccci_common.h) */
enum { MDS_INVALID = 0, MDS_BOOTING = 1, MDS_READY = 2, MDS_EXCEPTION = 3 };

/* boot data indices (eccci/inc/ccci_modem.h) */
enum { CFG_MDLOG_MODE, CFG_SBP_CODE, CFG_DUMP_FLAG, CFG_SBP_SUB_ID, CFG_RAT_CHK_FLAG,
       CFG_RAT_STR0 };
#define MD_DBG_DUMP_INVALID		0xFFFFFFFFu

/*
 * CCB users DHL, MD monitor, META: the kernel counts them from SMEM_USER_CCB_START (0, 1, 2)
 * in CCCI_IOC_CCB_CTRL_INFO and in the user_id that CCCI_IOC_GET_CCB_CONFIG returns.
 */
#define CCB_USERS			3
#define CCB_GUARD			0xEEFF0011u

#define RPC_QUERY_PROP			0x400F
#define RPC_SAR_QUERY			0x4010
#define CCCI_RPC_TX			33

static const char *rundir = "/run/lisbon-modem";
static char fsd_bin[512] = "/usr/local/bin/lisbon-modem-fsd";	/* next to this binary, see main() */
static const char *nvroot = "/var/lib/lisbon-modem/nv";
static const char *radio_allow = "/etc/lisbon/allow-modem-radio";
static const char *rat = "Lf/Lt/W/G";

static FILE *logf;
static int mon_fd = -1, rpc_fd = -1, exc_fd = -1;
static pid_t fsd_pid;
static volatile sig_atomic_t stop_req;
static pthread_t mon_thr, rpc_thr;
static int have_mon_thr, have_rpc_thr;

/* dual SIM: multiplexer on the AT tty (see mux_setup()) */
#define MODE_FILE	"/run/lisbon-modem/modus"
#define MUX_DIR		"/run/lisbon-modem/mux"
#define MUX_FAIL_FILE	"/run/lisbon-modem/mux-fehler"
/* SIMs present: "LISBON_KARTEN=<slots>" (12, 1, 2 or 0 for none), imported by 77-mm-mtk-eccci.rules */
#define SIMS_FILE	"/run/lisbon-modem/karten"
#define SIMS_NEW_FILE	"/run/lisbon-modem/karten-neu"
/* written by the mtk-eccci plugin when the modem object of a SIM gets a SIM slot report */
#define SIMS_CHECK_NAME	"karten-pruefen"
/* written by lisbon-modem before the start: the installed plugin takes a channel for the SIM card of each SIM */
#define CARD_FILE	"/run/lisbon-modem/card-channels"
#define RUN_DIR		"/run/lisbon-modem"
#define SIM_POLL_MS	2000	/* slot checks after a report, for SIM_WINDOW_MS after the last one */
#define SIM_WINDOW_MS	40000
#define SIM_FALLBACK_MS	10000	/* without slot reports (AT+ESIMS=1 refused): checks all the time */
#define MUX_TTY		"/dev/ttyCCCI0"
#define MUX_NDLCI	64
/*
 * DLCIs of the modem in the order they are opened. SIM 1: 1-5, 26, 61-58, 43; SIM 2: 6-10, 27,
 * 57-54, 42; 45/44 for both. Measured on lisbon: URCs of a SIM come only once all its DLCIs are
 * open (with only 2/3 and 7/8 open SIM 2 sent none), so all of them are opened and kept.
 */
static const unsigned char mux_dlcis[] = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 26, 27, 61, 60, 59, 58,
					   43, 57, 56, 55, 54, 42, 45, 44 };
/* ModemManager: command channel (primary) and URC channel (secondary) per SIM, and the two network
 * channels both SIMs share (interface reports +EIF on 44, interface commands on 45; they belong to the
 * data SIM's modem object); spare channel per SIM for "lisbon-mdinit at" and AT+EPOF. The card channel
 * of each SIM goes to ModemManager only if its plugin knows it (CARD_FILE): it asks the SIM card there for
 * the registration at IMS, and a command that hangs blocks no other channel. All other DLCIs are read here
 * and the lines logged. */
enum { MUX_CARD1 = 1, MUX_URC1 = 2, MUX_CMD1 = 3, MUX_AT1 = 4, MUX_POLL1 = 5, MUX_CARD2 = 6, MUX_URC2 = 7,
       MUX_CMD2 = 8, MUX_AT2 = 9, MUX_POLL2 = 10, MUX_NWURC = 44, MUX_NWCMD = 45 };
static int mux_fd = -1, mux_base = -1, mux_broken, card_channels;
/* SIM slots as bit mask (bit 0: SIM 1): taken over by lisbon-modem (sims_cur), last written to
 * SIMS_NEW_FILE (sims_proposed), last measured (sims_meas), a new result seen sims_cand_n times */
static unsigned int sims_cur, sims_proposed, sims_meas, sims_cand, sims_cand_n;
static long long sim_poll_next, sim_window_end;
static int sim_recheck, sim_fallback, inot_fd = -1;
static int dlci_fd[MUX_NDLCI];
static unsigned int dlci_lines[MUX_NDLCI];

static long long now_ms(void);
static void sim_event(const char *why);
static void sim_setup(void);

static void logm(const char *fmt, ...)
{
	struct timespec ts;
	va_list ap;

	clock_gettime(CLOCK_BOOTTIME, &ts);
	va_start(ap, fmt);
	if (logf) {
		fprintf(logf, "[%5ld.%03ld] ", (long)ts.tv_sec, ts.tv_nsec / 1000000);
		vfprintf(logf, fmt, ap);
		fputc('\n', logf);
		fflush(logf);
	}
	va_end(ap);
}

/* sd_notify(3) without libsystemd: one datagram to $NOTIFY_SOCKET, if the service manager set it */
static void notify(const char *msg)
{
	const char *path = getenv("NOTIFY_SOCKET");
	struct sockaddr_un sa = { .sun_family = AF_UNIX };
	socklen_t len;
	int fd;

	if (!path || (path[0] != '/' && path[0] != '@') || strlen(path) >= sizeof(sa.sun_path))
		return;
	strcpy(sa.sun_path, path);
	if (sa.sun_path[0] == '@')
		sa.sun_path[0] = '\0';	/* abstract namespace */
	len = offsetof(struct sockaddr_un, sun_path) + strlen(path);
	fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	if (fd < 0)
		return;
	if (sendto(fd, msg, strlen(msg), MSG_NOSIGNAL, (struct sockaddr *)&sa, len) < 0)
		logm("sd_notify: %s", strerror(errno));
	close(fd);
}

static void set_state(const char *fmt, ...)
{
	char path[256], tmp[256], line[256];
	va_list ap;
	FILE *f;

	va_start(ap, fmt);
	vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	snprintf(path, sizeof(path), "%s/state", rundir);
	snprintf(tmp, sizeof(tmp), "%s/state.tmp", rundir);
	f = fopen(tmp, "w");
	if (f) {
		fprintf(f, "%s pid=%d\n", line, getpid());
		fclose(f);
		rename(tmp, path);
	}
	logm("state: %s", line);
}

/*
 * Mask identifiers by '#': decimal runs of 6 or more digits (IMEI, IMSI, numbers), hex runs of 12
 * or more (ICCID with F filler, SIM file contents) and the whole payload of +ESIMIND (SIM file
 * reads the modem reports unasked, e.g. EF_ICCID/EF_IMSI after the SIM init).
 */
static void mask_ids(char *s)
{
	char *p = s, *q;
	int digits;

	for (p = s; (p = strstr(p, "+ESIMIND:")) != NULL; ) {
		for (p += 9; *p && *p != '\r' && *p != '\n'; p++)
			*p = '#';
	}
	p = s;
	while (*p) {
		if (isxdigit((unsigned char)*p) && (p == s || !isalnum((unsigned char)p[-1]))) {
			digits = 1;
			for (q = p; isxdigit((unsigned char)*q); q++)
				if (!isdigit((unsigned char)*q))
					digits = 0;
			if (q - p >= 12 || (digits && q - p >= 6))
				memset(p, '#', q - p);
			p = q;
		} else if (isdigit((unsigned char)*p)) {
			for (q = p; isdigit((unsigned char)*q); q++)
				;
			if (q - p >= 6)
				memset(p, '#', q - p);
			p = q;
		} else {
			p++;
		}
	}
}

static int md_state(void)
{
	unsigned int st = 0;
	int fd = mon_fd, own = 0, ret;

	if (fd < 0) {
		/* any char port answers GET_MD_STATE; ccci_ioctl0 is not a critical user */
		fd = open("/dev/ccci_ioctl0", O_RDWR | O_NONBLOCK);
		own = 1;
	}
	if (fd < 0)
		return -1;
	ret = ioctl(fd, CCCI_IOC_GET_MD_STATE, &st);
	if (own)
		close(fd);
	return ret ? -1 : (int)st;
}

static const char *state_name(int s)
{
	switch (s) {
	case MDS_INVALID: return "OFF";
	case MDS_BOOTING: return "BOOTING";
	case MDS_READY: return "READY";
	case MDS_EXCEPTION: return "EXCEPTION";
	default: return "UNKNOWN";
	}
}

/* ---------------------------------------------------------------- AT */

/* raw mode for a tty (ttyCCCI0, gsmtty); the char port /dev/ttyC0 is no tty, nothing to do */
static void tty_raw(int fd)
{
	struct termios t;

	if (tcgetattr(fd, &t))
		return;
	cfmakeraw(&t);
	t.c_cflag |= CLOCAL | CREAD;
	tcsetattr(fd, TCSANOW, &t);
}

/*
 * One command on an open AT channel (non-blocking fd). Collects the answer until a final result
 * code (OK, ERROR, +CME ERROR, +CMS ERROR) or the timeout. Returns 0 on OK, 1 on error, -1 on
 * timeout or I/O error. The answer is masked before it leaves this function.
 */
static int at_fd(int fd, const char *cmd, char *ans, size_t anssz, int timeout_ms)
{
	char line[512];
	size_t n = 0;
	int ret = -1;
	struct timespec t0, t;

	ans[0] = '\0';
	/*
	 * Drop unsolicited result codes queued since the last command (after the SIM init the
	 * modem reports several hundred bytes: +ECPIN, +ESIMIND, ...); they would fill the answer
	 * buffer before the final result code arrives.
	 */
	while (read(fd, line, sizeof(line)) > 0)
		;
	snprintf(line, sizeof(line), "%s\r", cmd);
	if (write(fd, line, strlen(line)) != (ssize_t)strlen(line)) {
		snprintf(ans, anssz, "write: %s", strerror(errno));
		return -1;
	}
	clock_gettime(CLOCK_MONOTONIC, &t0);
	for (;;) {
		struct pollfd pfd = { .fd = fd, .events = POLLIN };
		long el;
		ssize_t r;

		clock_gettime(CLOCK_MONOTONIC, &t);
		el = (t.tv_sec - t0.tv_sec) * 1000 + (t.tv_nsec - t0.tv_nsec) / 1000000;
		if (el >= timeout_ms)
			break;
		if (poll(&pfd, 1, timeout_ms - el) <= 0)
			continue;
		r = read(fd, ans + n, anssz - 1 - n);
		if (r <= 0) {
			if (r < 0 && errno != EAGAIN && errno != EINTR)
				break;
			continue;
		}
		n += r;
		ans[n] = '\0';
		if (strstr(ans, "\r\nOK\r\n") || !strncmp(ans, "OK\r\n", 4)) {
			ret = 0;
			break;
		}
		if (strstr(ans, "ERROR")) {
			ret = 1;
			break;
		}
		if (n >= anssz - 1) {
			/* keep the newest half: the final result code comes last */
			size_t keep = anssz / 2;

			memmove(ans, ans + n - keep, keep);
			n = keep;
			ans[n] = '\0';
		}
	}
	mask_ids(ans);
	return ret;
}

/*
 * One command on the AT channel of the modem: /dev/ttyC0, or in dual SIM mode the spare
 * multiplexer channel of SIM 1 or 2 (path in /run/lisbon-modem/mux/basis, written by mux_setup()).
 */
static int at_cmd(const char *cmd, char *ans, size_t anssz, int timeout_ms, int sim)
{
	char dev[64] = "/dev/ttyC0", key[8], buf[64];
	FILE *f = fopen(MUX_DIR "/basis", "r");
	int fd, ret;

	if (f) {
		snprintf(key, sizeof(key), "at%d=", sim);
		while (fgets(buf, sizeof(buf), f))
			if (!strncmp(buf, key, strlen(key)))
				snprintf(dev, sizeof(dev), "%s", buf + strlen(key));
		fclose(f);
		dev[strcspn(dev, "\r\n")] = '\0';
	} else if (sim != 1) {
		snprintf(ans, anssz, "SIM %d: only in dual SIM operation", sim);
		return -1;
	}
	fd = open(dev, O_RDWR | O_NOCTTY | O_NONBLOCK);
	if (fd < 0) {
		snprintf(ans, anssz, "open %s: %s", dev, strerror(errno));
		return -1;
	}
	tty_raw(fd);
	ret = at_fd(fd, cmd, ans, anssz, timeout_ms);
	close(fd);
	return ret;
}

/* ---------------------------------------------------------------- dual SIM multiplexer */

/*
 * Dual SIM: the modem has one AT channel (CCCI UART2) and serves
 * both SIMs on it through the 3GPP TS 27.010 multiplexer, basic option, frames of 512 bytes; the
 * SIM follows from the DLCI. Here the kernel line discipline n_gsm runs it on the tty
 * /dev/ttyCCCI0 (eccci), and the DLCIs appear as /dev/gsmtty<first + DLCI - 1>.
 *
 * lisbon-modem.service decides before the start (ExecStartPre, lisbon-modem modus) and writes
 * "dual" or "einzel <reason>" to /run/lisbon-modem/modus; the WWAN port /dev/wwan0at0 stays away
 * in dual mode (eccci wwan_at=0), because the channel has one owner. After READY:
 *   1. /dev/ttyCCCI0 in AT mode: AT+EFUN=0 powers both SIMs with the radio off (after the modem
 *      start AT+CFUN? is 0 and AT+CPIN? fails); AT+CPIN? for SIM 1, the same for SIM 2 with the
 *      AT channel switched to it (AT+ESUO=5, back with AT+ESUO=4). The multiplexer goes up with
 *      any number of SIMs: only it gives each SIM its own channels, and SIMs can be pushed in or
 *      pulled out later (sim_poll()). The SIMs found go to /run/lisbon-modem/karten before the
 *      gsmtty devices appear; 77-mm-mtk-eccci.rules hands only their channels to ModemManager.
 *   2. AT+CMUX=0,0,5,512 (the modem offers only the basic option; it answers "+CMUX: READY" and
 *      "OK" without line ends and is in mux mode right after it). Never send AT+CMUX? either:
 *      the query switches to mux mode as well.
 *   3. n_gsm: initiator, basic option, adaption 1, MRU/MTU 512, UIH frames, timers as n_gsm
 *      sets them, no keep-alive. Before the configuration activates the mux (and registers the
 *      gsmtty devices), the udev properties of the ModemManager channels go to
 *      /run/lisbon-modem/mux/gsmtty<n> (77-mm-mtk-eccci.rules imports them): the device numbers
 *      depend on the mux index, the names alone do not say which SIM a channel belongs to.
 *   4. All DLCIs of the stock table are opened in its order and kept; each URC channel reports
 *      "+EIND: 128" shortly after. The channels of ModemManager (command and URC channel of each
 *      SIM with a card, the network channels 44/45 of the data SIM, and the card channels, DLCI 1
 *      and 6, with a plugin that knows them) are not read here any more once the set-up is done, the
 *      spare channels (DLCI 4, 9) only by "lisbon-mdinit at", the slot check channels (DLCI 5, 10)
 *      only by sim_poll(); all others are read and their lines logged.
 * Closing the multiplexer (27.010 close-down or DISC on DLCI 0) leaves the AT channel dead until
 * the modem restarts (measured), so the mux ends only with the modem. Failures after AT+CMUX
 * mark /run/lisbon-modem/mux-fehler (kept over restarts of the service) and end the service with
 * exit code 5: the next start runs in single SIM mode.
 */
static int mux_mode_dual(void)
{
	char buf[64] = "";
	FILE *f = fopen(MODE_FILE, "r");

	if (!f)
		return 0;
	if (!fgets(buf, sizeof(buf), f))
		buf[0] = '\0';
	fclose(f);
	return !strncmp(buf, "dual", 4);
}

static void mode_write(const char *fmt, ...)
{
	char line[256];
	va_list ap;
	FILE *f;

	va_start(ap, fmt);
	vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	f = fopen(MODE_FILE ".tmp", "w");
	if (f) {
		fprintf(f, "%s\n", line);
		fclose(f);
		rename(MODE_FILE ".tmp", MODE_FILE);
	}
	logm("mode: %s", line);
}

static void mux_dir_clear(void)
{
	DIR *d = opendir(MUX_DIR);
	struct dirent *e;

	if (!d)
		return;
	while ((e = readdir(d)))
		if (e->d_name[0] != '.')
			unlinkat(dirfd(d), e->d_name, 0);
	closedir(d);
}

static int mux_file(const char *name, const char *fmt, ...)
{
	char path[128];
	va_list ap;
	FILE *f;
	int ret;

	snprintf(path, sizeof(path), MUX_DIR "/%s", name);
	f = fopen(path, "w");
	if (!f) {
		logm("mux: %s: %s", path, strerror(errno));
		return -1;
	}
	va_start(ap, fmt);
	vfprintf(f, fmt, ap);
	va_end(ap);
	ret = fclose(f);
	return ret ? -1 : 0;
}

static const char *sims_str(unsigned int m)
{
	static const char *const s[] = { "0", "1", "2", "12" };

	return s[m & 3];
}

static int sims_write(const char *path, unsigned int m)
{
	char tmp[128];
	FILE *f;

	snprintf(tmp, sizeof(tmp), "%s.tmp", path);
	f = fopen(tmp, "w");
	if (!f) {
		logm("sim: %s: %s", tmp, strerror(errno));
		return -1;
	}
	fprintf(f, "LISBON_KARTEN=%s\n", sims_str(m));
	if (fclose(f) || rename(tmp, path)) {
		logm("sim: %s: %s", path, strerror(errno));
		unlink(tmp);
		return -1;
	}
	return 0;
}

static int sims_read(const char *path)
{
	char buf[64] = "";
	FILE *f = fopen(path, "r");
	int m = 0;
	char *p;

	if (!f)
		return -1;
	if (!fgets(buf, sizeof(buf), f))
		buf[0] = '\0';
	fclose(f);
	if (strncmp(buf, "LISBON_KARTEN=", 14))
		return -1;
	for (p = buf + 14; *p && *p != '\n'; p++)
		if (*p == '1' || *p == '2')
			m |= 1 << (*p - '1');
	return m;
}

/* udev properties of the ModemManager channels (imported by 77-mm-mtk-eccci.rules). The network
 * channels get the physdev uid of the data SIM there, from /run/lisbon-modem/netz like the net ports. */
static int mux_udev_files(void)
{
	static const struct { int dlci, sim; const char *type; } ch[] = {
		{ MUX_CMD1, 1, "AT_PRIMARY" }, { MUX_URC1, 1, "AT_SECONDARY" },
		{ MUX_CMD2, 2, "AT_PRIMARY" }, { MUX_URC2, 2, "AT_SECONDARY" },
	};
	static const int card[] = { MUX_CARD1, MUX_CARD2 };
	char name[32];
	unsigned int i;

	for (i = 0; i < sizeof(ch) / sizeof(ch[0]); i++) {
		snprintf(name, sizeof(name), "gsmtty%d", mux_base + ch[i].dlci);
		if (mux_file(name, "ID_MM_MTK_ECCCI_SIM=%d\nID_MM_PHYSDEV_UID=mtk-eccci-sim%d\n"
			     "ID_MM_PORT_TYPE_%s=1\n", ch[i].sim, ch[i].sim, ch[i].type))
			return -1;
	}
	/* neither primary nor secondary port: only the code for the card uses it */
	for (i = 0; card_channels && i < 2; i++) {
		snprintf(name, sizeof(name), "gsmtty%d", mux_base + card[i]);
		if (mux_file(name, "ID_MM_MTK_ECCCI_SIM=%d\nID_MM_PHYSDEV_UID=mtk-eccci-sim%d\n"
			     "ID_MM_MTK_ECCCI_CARD=1\n", i + 1, i + 1))
			return -1;
	}
	snprintf(name, sizeof(name), "gsmtty%d", mux_base + MUX_NWURC);
	if (mux_file(name, "ID_MM_MTK_ECCCI_NETAGENT=urc\n"))
		return -1;
	snprintf(name, sizeof(name), "gsmtty%d", mux_base + MUX_NWCMD);
	if (mux_file(name, "ID_MM_MTK_ECCCI_NETAGENT=cmd\n"))
		return -1;
	return 0;
}

/* AT+CPIN? until the SIM answers (+CPIN: READY, SIM PIN, ...) or reports it is missing */
static int mux_sim_present(int fd, int timeout_ms)
{
	long long end = now_ms() + timeout_ms;
	char ans[512];

	do {
		at_fd(fd, "AT+CPIN?", ans, sizeof(ans), 3000);
		if (strstr(ans, "+CPIN:"))
			return 1;
		if (strstr(ans, "CME ERROR: 10"))	/* SIM not inserted */
			return 0;
		usleep(500000);
	} while (now_ms() < end);
	return 0;
}

/* DLCIs the main loop reads: all but those of ModemManager (both SIMs, also of an empty slot) and
 * those read only for the answer to an own command */
static int mux_reads(int d)
{
	switch (d) {
	case MUX_AT1: case MUX_AT2: case MUX_POLL1: case MUX_POLL2:
	case MUX_CMD1: case MUX_URC1: case MUX_CMD2: case MUX_URC2: case MUX_NWURC: case MUX_NWCMD:
		return 0;
	case MUX_CARD1: case MUX_CARD2:
		return !card_channels;
	default:
		return 1;
	}
}

/* lines that arrived on a DLCI this process reads: logged (masked), at most 40 per DLCI */
static void mux_read(int d)
{
	char buf[1024], *p, *e;
	ssize_t n = read(dlci_fd[d], buf, sizeof(buf) - 1);

	if (n <= 0)
		return;
	buf[n] = '\0';
	mask_ids(buf);
	for (p = buf; *p; p = e) {
		e = p + strcspn(p, "\r\n");
		if ((d == MUX_URC1 || d == MUX_URC2) && !strncmp(p, "+ESIMS:", 7)) {
			logm("mux d%d: %.*s", d, (int)(e - p), p);
			sim_event(d == MUX_URC1 ? "SIM 1" : "SIM 2");
		} else if (e > p && dlci_lines[d] < 40) {
			logm("mux d%d: %.*s", d, (int)(e - p), p);
			if (++dlci_lines[d] == 40)
				logm("mux d%d: further lines not logged", d);
		}
		e += strspn(e, "\r\n");
	}
}

static void mux_close(void)
{
	int i;

	for (i = 0; i < MUX_NDLCI; i++)
		if (dlci_fd[i] >= 0) {
			close(dlci_fd[i]);
			dlci_fd[i] = -1;
		}
	if (mux_fd >= 0)
		close(mux_fd);	/* n_gsm sends nothing on close; the modem stays in mux mode */
	mux_fd = -1;
	if (inot_fd >= 0)
		close(inot_fd);
	inot_fd = -1;
	mux_dir_clear();
}

/* returns 0: multiplexer up; 1: single SIM (AT channel untouched or still in AT mode);
 * -1: failed after AT+CMUX (the AT channel is lost until the modem restarts) */
static int mux_setup(void)
{
	char ans[1024], path[32];
	struct gsm_config c;
	int fd, i, r, ldisc = N_GSM0710, p1, p2, eind = 0;
	unsigned int first;
	long long end;
	size_t n;

	if (!mux_mode_dual())
		return 1;
	mkdir(MUX_DIR, 0755);
	mux_dir_clear();
	fd = open(MUX_TTY, O_RDWR | O_NOCTTY | O_NONBLOCK);
	if (fd < 0) {
		mode_write("einzel %s: %s", MUX_TTY, strerror(errno));
		return 1;
	}
	tty_raw(fd);
	tcflush(fd, TCIOFLUSH);
	for (i = 0; i < 3 && at_fd(fd, "AT", ans, sizeof(ans), 2000); i++)
		;
	if (i == 3) {
		close(fd);
		mode_write("einzel no AT answer on %s", MUX_TTY);
		return 1;
	}

	/* 1. SIMs on without radio, both present? */
	r = at_fd(fd, "AT+EFUN=0", ans, sizeof(ans), 15000);
	logm("mux: AT+EFUN=0 -> %d", r);
	p1 = mux_sim_present(fd, 10000);
	p2 = -1;
	if (!at_fd(fd, "AT+ESUO=5", ans, sizeof(ans), 3000)) {
		p2 = mux_sim_present(fd, 6000);
		r = at_fd(fd, "AT+ESUO=4", ans, sizeof(ans), 3000);
		if (r || at_fd(fd, "AT+ESUO?", ans, sizeof(ans), 3000) || !strstr(ans, "+ESUO: 4")) {
			/* the channel may still talk to SIM 2: not usable as it is */
			logm("mux: AT channel not back on SIM 1 (%s)", ans);
			close(fd);
			return -1;
		}
	}
	logm("mux: SIM 1 %s, SIM 2 %s", p1 ? "present" : "missing",
	     p2 > 0 ? "present" : p2 ? "unknown" : "missing");
	sims_cur = (p1 > 0 ? 1 : 0) | (p2 > 0 ? 2 : 0);
	sims_proposed = sims_meas = sims_cur;
	sims_cand_n = 0;
	unlink(SIMS_NEW_FILE);
	if (sims_write(SIMS_FILE, sims_cur)) {
		close(fd);
		mode_write("einzel %s not written", SIMS_FILE);
		return 1;
	}

	/* 2. AT+CMUX */
	tcflush(fd, TCIFLUSH);
	if (write(fd, "AT+CMUX=0,0,5,512\r", 18) != 18) {
		logm("mux: write AT+CMUX: %s", strerror(errno));
		close(fd);
		mode_write("einzel AT+CMUX not sent");
		return 1;
	}
	n = 0;
	ans[0] = '\0';
	end = now_ms() + 3000;
	while (now_ms() < end && !strstr(ans, "+CMUX: READY")) {
		struct pollfd pf = { .fd = fd, .events = POLLIN };
		ssize_t k;

		if (poll(&pf, 1, 100) <= 0)
			continue;
		k = read(fd, ans + n, sizeof(ans) - 1 - n);
		if (k > 0) {
			n += k;
			ans[n] = '\0';
		}
		if (n >= sizeof(ans) - 1)
			n = 0;
	}
	if (!strstr(ans, "+CMUX: READY")) {
		logm("mux: no +CMUX: READY (%zu bytes)", n);
		close(fd);
		return -1;
	}
	usleep(100000);		/* "OK" follows without line end */
	tcflush(fd, TCIFLUSH);

	/* 3. n_gsm */
	if (ioctl(fd, TIOCSETD, &ldisc) || ioctl(fd, GSMIOC_GETCONF, &c)) {
		logm("mux: n_gsm: %s", strerror(errno));
		close(fd);
		return -1;
	}
	if (ioctl(fd, GSMIOC_GETFIRST, &first) || first < 1) {
		logm("mux: GSMIOC_GETFIRST: %s", strerror(errno));
		close(fd);
		return -1;
	}
	mux_base = (int)first - 1;
	mux_fd = fd;
	card_channels = !access(CARD_FILE, F_OK);
	if (mux_udev_files())
		return -1;
	c.initiator = 1;
	c.encapsulation = 0;	/* basic option */
	c.adaption = 1;
	c.mru = 512;
	c.mtu = 512;
	c.i = 1;		/* UIH frames */
	if (ioctl(fd, GSMIOC_SETCONF, &c)) {
		logm("mux: GSMIOC_SETCONF: %s", strerror(errno));
		return -1;
	}
	logm("mux: n_gsm on %s, first device gsmtty%d%s", MUX_TTY, mux_base + 1,
	     card_channels ? ", with card channels" : "");

	/* 4. DLCIs */
	for (i = 0; i < (int)sizeof(mux_dlcis); i++) {
		int d = mux_dlcis[i], k;

		snprintf(path, sizeof(path), "/dev/gsmtty%d", mux_base + d);
		for (k = 0; k < 20; k++) {
			dlci_fd[d] = open(path, O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
			if (dlci_fd[d] >= 0 || errno != ENOENT)
				break;
			usleep(50000);
		}
		if (dlci_fd[d] < 0) {
			logm("mux: open %s: %s", path, strerror(errno));
			return -1;
		}
		tty_raw(dlci_fd[d]);
		usleep(100000);
	}
	/* "+EIND: 128" on both URC channels (logged by mux_read) */
	end = now_ms() + 6000;
	while (now_ms() < end && eind != 3) {
		struct pollfd pf[2] = { { dlci_fd[MUX_URC1], POLLIN, 0 }, { dlci_fd[MUX_URC2], POLLIN, 0 } };

		if (poll(pf, 2, 200) <= 0)
			continue;
		for (i = 0; i < 2; i++) {
			int d = i ? MUX_URC2 : MUX_URC1;
			char b[512];
			ssize_t k;

			if (!(pf[i].revents & POLLIN))
				continue;
			k = read(dlci_fd[d], b, sizeof(b) - 1);
			if (k <= 0)
				continue;
			b[k] = '\0';
			if (strstr(b, "+EIND: 128"))
				eind |= 1 << i;
			mask_ids(b);
			for (k = 0; b[k]; k++)
				if (b[k] == '\r' || b[k] == '\n')
					b[k] = ' ';
			logm("mux d%d:%s", d, b);
		}
	}
	if (eind != 3)
		logm("mux: no +EIND: 128 on%s%s (continuing)", eind & 1 ? "" : " SIM 1", eind & 2 ? "" : " SIM 2");
	for (i = 0; i < 2; i++) {
		int d = i ? MUX_AT2 : MUX_AT1, k;

		for (k = 0; k < 3 && at_fd(dlci_fd[d], "AT", ans, sizeof(ans), 2000); k++)
			;
		if (k == 3) {
			logm("mux: no answer on DLCI %d", d);
			return -1;
		}
	}
	if (mux_file("basis", "basis=%d\nat1=/dev/gsmtty%d\nat2=/dev/gsmtty%d\n", mux_base,
		     mux_base + MUX_AT1, mux_base + MUX_AT2))
		return -1;
	mode_write("dual gsmtty%d karten %s", mux_base + 1, sims_str(sims_cur));
	sim_setup();
	return 0;
}

/*
 * SIM slots while the multiplexer runs. The modem reports a pulled out or pushed in tray or SIM
 * by itself once AT+ESIMS=1 is set for the SIM: "+ESIMS: <present>,<cause>" on the URC channel
 * of each SIM (0,11 out, 1,12 in, 1,29 ready; the setting holds per SIM, whatever channel it was
 * sent on). sim_setup() sets it for both SIMs on the channels of this process (DLCI 5, 10).
 * The URC channels of both SIMs belong to ModemManager (one modem object per slot, also for an
 * empty one), whose plugin writes SIMS_CHECK_NAME in RUN_DIR (inotify) on each report. Each report
 * starts sim_event(): for SIM_WINDOW_MS after the last report, every SIM_POLL_MS AT+CPIN? for each
 * SIM on DLCI 5, 10: "+CPIN: ..." (READY, SIM PIN, ...) means a card, "+CME ERROR: 10" none; any
 * other answer (SIM busy while it starts up, timeout) keeps the last value. No checks without a
 * report, so nothing wakes the system periodically; only if the modem refuses AT+ESIMS=1, the
 * slots are checked every SIM_FALLBACK_MS. A result that differs from the SIMs taken over and
 * stays the same for two checks goes to SIMS_NEW_FILE; lisbon-modem-karten.path then lets
 * lisbon-modem take it over (roles, connections; ModemManager restarts only when the net ports
 * move to the other slot), which signals SIGHUP here (sims_reload()). Pulling out the tray
 * reports both slots, pushing it in again with other cards is one more change.
 */
static int sim_check(int sim)
{
	char ans[512];
	int d = sim == 1 ? MUX_POLL1 : MUX_POLL2;

	if (dlci_fd[d] < 0)
		return -1;
	at_fd(dlci_fd[d], "AT+CPIN?", ans, sizeof(ans), 2000);
	if (strstr(ans, "+CPIN:"))
		return 1;
	if (strstr(ans, "CME ERROR: 10"))
		return 0;
	return -1;
}

static void sim_poll(void)
{
	unsigned int m = sims_meas;
	int sim, p;

	for (sim = 1; sim <= 2; sim++) {
		p = sim_check(sim);
		if (p > 0)
			m |= 1u << (sim - 1);
		else if (p == 0)
			m &= ~(1u << (sim - 1));
		else {
			sims_cand_n = 0;
			return;
		}
	}
	sims_meas = m;
	if (m == sims_proposed && !sim_recheck) {
		sims_cand_n = 0;
		return;
	}
	if (!sims_cand_n || m != sims_cand) {
		sims_cand = m;
		sims_cand_n = 1;
		logm("sim: slots now %s (taken over %s), checking again", sims_str(m), sims_str(sims_cur));
		return;
	}
	sims_cand_n = 0;
	if (sims_write(SIMS_NEW_FILE, m))
		return;
	sim_recheck = 0;
	sims_proposed = m;
	logm("sim: slots checked: %s (taken over %s): %s written", sims_str(m), sims_str(sims_cur),
	     SIMS_NEW_FILE);
}

static void sim_event(const char *why)
{
	long long t = now_ms();

	if (mux_fd < 0 || mux_broken)
		return;
	logm("sim: slot report (%s), checking the slots", why);
	/* Two different cards can occupy the same slot between polls. Ask
	 * the service to compare the SIM identities after two stable reads. */
	sim_recheck = 1;
	sims_cand_n = 0;
	sim_window_end = t + SIM_WINDOW_MS;
	if (sim_poll_next > t)
		sim_poll_next = t;
}

/* slot reports on for both SIMs; refused: regular checks instead */
static void sim_setup(void)
{
	char ans[512];
	int sim, d;

	for (sim = 1; sim <= 2; sim++) {
		d = sim == 1 ? MUX_POLL1 : MUX_POLL2;
		if (dlci_fd[d] >= 0 && !at_fd(dlci_fd[d], "AT+ESIMS=1", ans, sizeof(ans), 3000))
			continue;
		logm("sim: SIM %d: AT+ESIMS=1 refused (%s): slots checked every %d s", sim, ans,
		     SIM_FALLBACK_MS / 1000);
		sim_fallback = 1;
	}
	inot_fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
	if (inot_fd < 0 || inotify_add_watch(inot_fd, RUN_DIR, IN_CLOSE_WRITE | IN_MOVED_TO) < 0) {
		logm("sim: inotify %s: %s: slots checked every %d s", RUN_DIR, strerror(errno),
		     SIM_FALLBACK_MS / 1000);
		sim_fallback = 1;
	}
	unlink(RUN_DIR "/" SIMS_CHECK_NAME);
	sim_poll_next = now_ms() + (sim_fallback ? SIM_FALLBACK_MS : 0);
	sim_window_end = 0;
}

static void sim_inotify(void)
{
	char buf[4096] __attribute__((aligned(__alignof__(struct inotify_event))));
	const struct inotify_event *ev;
	ssize_t n;
	char *p;

	while ((n = read(inot_fd, buf, sizeof(buf))) > 0)
		for (p = buf; p < buf + n; p += sizeof(*ev) + ev->len) {
			ev = (const struct inotify_event *)p;
			if (ev->len && !strcmp(ev->name, SIMS_CHECK_NAME)) {
				unlink(RUN_DIR "/" SIMS_CHECK_NAME);
				sim_event("ModemManager");
			}
		}
}

/* SIGHUP from lisbon-modem: SIMS_FILE taken over */
static void sims_reload(void)
{
	int m = sims_read(SIMS_FILE);

	if (m < 0 || mux_fd < 0)
		return;
	if ((unsigned int)m != sims_cur)
		logm("sim: slots %s taken over (before %s)", sims_str(m), sims_str(sims_cur));
	sims_cur = m;
	if (access(SIMS_NEW_FILE, F_OK))
		sims_proposed = sims_cur;
}

/* ---------------------------------------------------------------- threads */

static void on_sig(int s)
{
	if (s == SIGTERM || s == SIGINT)
		stop_req = 1;
}

static void *mon_reader(void *arg)
{
	unsigned char b[64];

	(void)arg;
	while (!stop_req) {
		ssize_t n = read(mon_fd, b, sizeof(b));

		if (n < 0) {
			if (errno == EINTR)
				continue;
			logm("monitor read: %s", strerror(errno));
			break;
		}
		if (n >= 16) {
			uint32_t msg = b[4] | b[5] << 8 | b[6] << 16 | (uint32_t)b[7] << 24;

			logm("monitor message 0x%08x%s", msg,
			     msg == 0xFAF50006 ? " (MD exception)" :
			     msg == 0xFAF50001 ? " (force stop request)" :
			     msg == 0xFAF50005 ? " (reset request)" : "");
			if (msg == 0xFAF50006 && exc_fd >= 0) {
				uint64_t one = 1;

				if (write(exc_fd, &one, sizeof(one)) < 0)
					logm("exception event: %s", strerror(errno));
			}
		}
	}
	return NULL;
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

/*
 * SAR table index for IPC_RPC_SAR_TABLE_IDX_QUERY_OP (0x4010): the carrier (default
 * "unknown"), compared without case: "retkr" -> 0, "retca" -> 1, anything else -> 0;
 * status 0. The carrier is androidboot.carrier on the kernel command line; lk passes it to
 * the mainline kernel too.
 */
static unsigned int sar_table_index(char *carrier, size_t len)
{
	char buf[4096];
	const char *key = "androidboot.carrier=";
	char *p = NULL;
	ssize_t n;
	int fd;

	snprintf(carrier, len, "unknown");
	fd = open("/proc/cmdline", O_RDONLY | O_CLOEXEC);
	if (fd >= 0) {
		n = read(fd, buf, sizeof(buf) - 1);
		close(fd);
		if (n > 0) {
			buf[n] = 0;
			for (p = strstr(buf, key); p && p != buf && p[-1] != ' ';)
				p = strstr(p + 1, key);
		}
	}
	if (p) {
		p += strlen(key);
		snprintf(carrier, len, "%.*s", (int)strcspn(p, " \n"), p);
	}
	return strcasecmp(carrier, "retca") == 0 ? 1 : 0;
}

/* user space RPCs (port_rpc.c routes 0x400F and 0x4010 to /dev/ccci_rpc) */
static void *rpc_reader(void *arg)
{
	unsigned char req[4096], rep[128];

	(void)arg;
	while (!stop_req) {
		ssize_t n = read(rpc_fd, req, sizeof(req));
		uint32_t op;
		size_t len = 0;

		if (n < 0) {
			if (errno == EINTR)
				continue;
			logm("rpc read: %s", strerror(errno));
			break;
		}
		if (n < 24)
			continue;
		op = rd32(req + 16);
		memset(rep, 0, sizeof(rep));
		wr32(rep, rd32(req));
		wr32(rep + 8, (rd32(req + 8) & 0xFFFF0000u) | CCCI_RPC_TX);
		wr32(rep + 12, rd32(req + 12));
		wr32(rep + 16, op | 0xFFFF0000u);
		if (op == RPC_QUERY_PROP) {
			char name[96] = "";
			uint32_t nl = rd32(req + 24);

			if (nl && n >= 28 && nl <= (size_t)n - 28) {
				snprintf(name, sizeof(name), "%.*s", (int)nl, (char *)req + 28);
				logm("rpc property query: %s", name);
			}
			/* property_get() of an unset property: length 0, empty string */
			wr32(rep + 20, 2);
			wr32(rep + 24, 4);
			wr32(rep + 28, 0);
			wr32(rep + 32, 1);
			rep[36] = 0;
			len = 40;
		} else if (op == RPC_SAR_QUERY) {
			/* two parameters: status 0, table index */
			char carrier[32];
			unsigned int idx = sar_table_index(carrier, sizeof(carrier));

			logm("rpc sar table query: carrier %s -> index %u", carrier, idx);
			wr32(rep + 20, 2);
			wr32(rep + 24, 4);
			wr32(rep + 28, 0);
			wr32(rep + 32, 4);
			wr32(rep + 36, idx);
			len = 40;
		}
		if (!len) {
			logm("rpc op 0x%x from user space port: no answer known", op);
			continue;
		}
		wr32(rep + 4, len);
		if (write(rpc_fd, rep, len) != (ssize_t)len)
			logm("rpc op 0x%x reply write: %s", op, strerror(errno));
		else
			logm("rpc op 0x%x answered", op);
	}
	return NULL;
}

/* ---------------------------------------------------------------- setup */

static int set_boot_data(void)
{
	unsigned int data[16];
	char rs[24];

	memset(data, 0, sizeof(data));
	memset(rs, 0, sizeof(rs));
	strncpy(rs, rat, sizeof(rs) - 1);
	data[CFG_MDLOG_MODE] = 0;
	data[CFG_SBP_CODE] = 0;
	data[CFG_DUMP_FLAG] = MD_DBG_DUMP_INVALID;
	data[CFG_SBP_SUB_ID] = 0;
	data[CFG_RAT_CHK_FLAG] = 0;
	memcpy(&data[CFG_RAT_STR0], rs, sizeof(rs));
	if (ioctl(mon_fd, CCCI_IOC_SET_BOOT_DATA, data)) {
		logm("SET_BOOT_DATA: %s", strerror(errno));
		return -1;
	}
	logm("SET_BOOT_DATA ok (rat %s, sbp 0)", rat);
	return 0;
}

static void ccb_init(void)
{
	unsigned int n = 0, u, i, k;
	struct ccci_ccb_config *cfg;
	struct ccb_ctrl_info info;
	unsigned char *map;
	unsigned int maplen = 0;
	int fd;

	fd = open("/dev/ccci_ccb_ctrl", O_RDWR);
	if (fd < 0) {
		logm("ccb: open /dev/ccci_ccb_ctrl: %s", strerror(errno));
		return;
	}
	if (ioctl(fd, CCCI_IOC_GET_CCB_CONFIG_LENGTH, &n) || !n || n > 64) {
		logm("ccb: config length %u (%s)", n, strerror(errno));
		close(fd);
		return;
	}
	cfg = calloc(n, sizeof(*cfg));
	for (i = 0; i < n; i++) {
		cfg[i].user_id = i;
		if (ioctl(fd, CCCI_IOC_GET_CCB_CONFIG, &cfg[i]))
			logm("ccb: get config %u: %s", i, strerror(errno));
	}
	for (u = 0; u < CCB_USERS; u++) {
		memset(&info, 0, sizeof(info));
		info.user_id = u;
		if (ioctl(fd, CCCI_IOC_CCB_CTRL_INFO, &info)) {
			logm("ccb: ctrl info user %u: %s", u, strerror(errno));
			continue;
		}
		if (info.ctrl_length > maplen)
			maplen = info.ctrl_length;
		logm("ccb: user %u ctrl_offset %u len 0x%x", u, info.ctrl_offset,
		     info.ctrl_length);
	}
	if (!maplen) {
		free(cfg);
		close(fd);
		return;
	}
	map = mmap(NULL, maplen, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (map == MAP_FAILED) {
		logm("ccb: mmap 0x%x: %s", maplen, strerror(errno));
		free(cfg);
		close(fd);
		return;
	}
	for (u = 0; u < CCB_USERS; u++) {
		memset(&info, 0, sizeof(info));
		info.user_id = u;
		if (ioctl(fd, CCCI_IOC_CCB_CTRL_INFO, &info))
			continue;
		for (i = 0, k = 0; i < n; i++) {
			unsigned char *h;

			if (cfg[i].user_id != u)
				continue;
			if ((info.ctrl_offset + k + 1) * 64 > maplen)
				break;
			h = map + (info.ctrl_offset + k) * 64;
			memset(h, 0, 64);
			wr32(h + 0x14, cfg[i].dl_page_size);
			wr32(h + 0x18, cfg[i].dl_buff_size);
			wr32(h + 0x1c, CCB_GUARD);
			wr32(h + 0x34, cfg[i].ul_page_size);
			wr32(h + 0x38, cfg[i].ul_buff_size);
			wr32(h + 0x3c, CCB_GUARD);
			k++;
		}
		logm("ccb: user %u: %u control headers", u, k);
	}
	munmap(map, maplen);
	free(cfg);
	close(fd);
}

static void start_fsd(void)
{
	fsd_pid = fork();
	if (fsd_pid == 0) {
		execl(fsd_bin, "lisbon-modem-fsd", "-r", nvroot, "-l", "-", (char *)NULL);
		_exit(127);
	}
	logm("fsd started (pid %d)", fsd_pid);
}

static void stop_fsd(void)
{
	int i;

	if (fsd_pid <= 0)
		return;
	kill(fsd_pid, SIGTERM);
	for (i = 0; i < 30; i++) {
		if (waitpid(fsd_pid, NULL, WNOHANG) == fsd_pid) {
			fsd_pid = 0;
			return;
		}
		usleep(100000);
	}
	kill(fsd_pid, SIGKILL);
	waitpid(fsd_pid, NULL, 0);
	fsd_pid = 0;
}

static void time_to_md(void)
{
	int fd = open("/dev/ccci_ipc_5", O_RDWR | O_NONBLOCK), r1, r2;

	if (fd < 0) {
		logm("time: open /dev/ccci_ipc_5: %s", strerror(errno));
		return;
	}
	r1 = ioctl(fd, CCCI_IPC_UPDATE_TIMEZONE, 0);
	r2 = ioctl(fd, CCCI_IPC_UPDATE_TIME, 0);
	logm("time to modem (UTC, kernel clock): ioctl rc timezone %d, time %d", r1, r2);
	close(fd);
}

static void shutdown_modem(const char *why)
{
	unsigned int flight = 0;	/* CCCI_IOC_DO_STOP_MD reads a u32: 0 = normal, 1 = flight mode stop */
	int i, st;

	logm("stopping modem: %s", why);
	set_state("state=STOPPING reason=%s", why);
	/*
	 * Power-off order: AT+EPOF, then the stop
	 * ioctl with the flight mode flag, so md_cd_pre_stop() waits for the MD to sleep before
	 * MTCMOS goes off. Without it a stop shortly after READY left the MD unable to boot again
	 * (stuck before HS1, md_boot_stats 0x54430006) until the next reboot.
	 */
	/* in dual SIM mode on the spare channel of SIM 1; after a failed or lost multiplexer the AT
	 * channel answers nothing (measured: a stop without AT+EPOF then still restarted fine) */
	if (md_state() == MDS_READY && !mux_broken) {
		char ans[512];
		int r;

		if (mux_fd >= 0 && dlci_fd[MUX_AT1] >= 0)
			r = at_fd(dlci_fd[MUX_AT1], "AT+EPOF", ans, sizeof(ans), 15000);
		else
			r = at_cmd("AT+EPOF", ans, sizeof(ans), 15000, 1);
		logm("AT+EPOF -> %d [%s]", r, ans);
		if (r == 0)
			flight = 1;
	}
	if (mon_fd >= 0 && ioctl(mon_fd, CCCI_IOC_DO_STOP_MD, &flight))
		logm("DO_STOP_MD: %s", strerror(errno));
	for (i = 0; i < 100; i++) {
		st = md_state();
		if (st == MDS_INVALID)
			break;
		usleep(100000);
	}
	mux_close();
	stop_req = 1;
	stop_fsd();
	if (have_mon_thr) {
		pthread_kill(mon_thr, SIGUSR1);
		pthread_join(mon_thr, NULL);
	}
	if (have_rpc_thr) {
		pthread_kill(rpc_thr, SIGUSR1);
		pthread_join(rpc_thr, NULL);
	}
	if (rpc_fd >= 0)
		close(rpc_fd);
	if (mon_fd >= 0)
		close(mon_fd);	/* the vendor stops the modem on the last close as well */
	mon_fd = rpc_fd = -1;
	set_state("state=OFF reason=%s", why);
	notify("STATUS=modem off");
}

static long long now_ms(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1000LL + t.tv_nsec / 1000000;
}

static int cmd_run(int no_ccb)
{
	struct sigaction sa;
	sigset_t ss;
	long long t0, exc_since = -1;
	int sfd, st, last = -1, ready_done = 0, started = 0;

	logf = stderr;
	mkdir(rundir, 0755);
	prctl(PR_SET_NAME, "lisbon-mdinit", 0, 0, 0);
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_sig;	/* no SA_RESTART: interrupts the blocked reads of the threads */
	sigaction(SIGUSR1, &sa, NULL);
	signal(SIGPIPE, SIG_IGN);
	/* stop requests and the end of the file service as events; blocked before the threads start */
	sigemptyset(&ss);
	sigaddset(&ss, SIGTERM);
	sigaddset(&ss, SIGINT);
	sigaddset(&ss, SIGCHLD);
	sigaddset(&ss, SIGHUP);
	pthread_sigmask(SIG_BLOCK, &ss, NULL);
	sfd = signalfd(-1, &ss, SFD_CLOEXEC | SFD_NONBLOCK);
	exc_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
	if (sfd < 0 || exc_fd < 0) {
		fprintf(stderr, "lisbon-mdinit: signalfd/eventfd: %s\n", strerror(errno));
		return 1;
	}

	if (access(nvroot, F_OK)) {
		fprintf(stderr, "lisbon-mdinit: %s missing (run lisbon-modem-nvcopy first)\n", nvroot);
		return 2;
	}
	mon_fd = open("/dev/ccci_monitor", O_RDWR);
	if (mon_fd < 0) {
		fprintf(stderr, "lisbon-mdinit: /dev/ccci_monitor: %s\n", strerror(errno));
		return 1;
	}
	logm("lisbon-mdinit start, md state %s", state_name(md_state()));
	set_state("state=STARTING");
	if (set_boot_data()) {
		shutdown_modem("boot data");
		return 1;
	}
	if (!no_ccb)
		ccb_init();
	start_fsd();
	rpc_fd = open("/dev/ccci_rpc", O_RDWR);
	if (rpc_fd >= 0 && !pthread_create(&rpc_thr, NULL, rpc_reader, NULL)) {
		have_rpc_thr = 1;
	} else {
		/* the modem asks for its SAR table during the start: without an answer it hangs */
		logm("rpc port: %s", strerror(errno));
		shutdown_modem("rpc port");
		return 1;
	}
	if (!pthread_create(&mon_thr, NULL, mon_reader, NULL))
		have_mon_thr = 1;

	if (ioctl(mon_fd, CCCI_IOC_DO_START_MD, 0)) {
		logm("DO_START_MD: %s", strerror(errno));
		shutdown_modem("start ioctl failed");
		return 1;
	}
	logm("DO_START_MD sent");
	t0 = now_ms();

	while (!stop_req) {
		struct pollfd p[3 + MUX_NDLCI] = { { sfd, POLLIN, 0 }, { exc_fd, POLLIN, 0 } };
		int map[3 + MUX_NDLCI], np = 2, i;
		struct signalfd_siginfo si;
		uint64_t ev;
		int timeout = -1;
		long long t;

		/* multiplexer: hangup of the tty, lines on the DLCIs nobody else reads */
		if (mux_fd >= 0) {
			if (inot_fd >= 0) {
				p[np].fd = inot_fd;
				p[np].events = POLLIN;
				map[np++] = -1;
			}
			p[np].fd = mux_fd;
			p[np].events = 0;
			map[np++] = 0;
			for (i = 1; i < MUX_NDLCI; i++) {
				if (dlci_fd[i] < 0 || !mux_reads(i))
					continue;
				p[np].fd = dlci_fd[i];
				p[np].events = POLLIN;
				map[np++] = i;
			}
		}
		/* timers while starting (until READY), during an exception and for the SIM slot check */
		if (!ready_done)
			timeout = 200;
		else if (exc_since >= 0)
			timeout = 1000;
		else if (mux_fd >= 0 && !mux_broken && (sim_fallback || now_ms() < sim_window_end)) {
			t = sim_poll_next - now_ms();
			timeout = t < 0 ? 0 : (int)t;
		}
		if (poll(p, np, timeout) < 0 && errno != EINTR) {
			logm("poll: %s", strerror(errno));
			break;
		}
		for (i = 2; i < np; i++) {
			if (!p[i].revents)
				continue;
			if (map[i] < 0) {
				sim_inotify();
			} else if (map[i] && !(p[i].revents & (POLLHUP | POLLERR | POLLNVAL))) {
				mux_read(map[i]);
			} else if (map[i]) {
				logm("mux: DLCI %d closed (revents 0x%x)", map[i], p[i].revents);
				close(dlci_fd[map[i]]);
				dlci_fd[map[i]] = -1;
			} else {
				/* the tty hangs up when the modem leaves READY, else the mux is gone */
				st = md_state();
				logm("mux: hangup on %s, md state %s", MUX_TTY, state_name(st));
				mux_broken = 1;
				if (st == MDS_READY) {
					int fd = open(MUX_FAIL_FILE, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);

					if (fd >= 0)
						close(fd);
					shutdown_modem("multiplexer lost");
					return 5;
				}
				shutdown_modem("modem left READY (multiplexer)");
				return 4;
			}
		}
		while (read(sfd, &si, sizeof(si)) == (ssize_t)sizeof(si)) {
			if (si.ssi_signo == SIGHUP) {
				sims_reload();
				continue;
			}
			if (si.ssi_signo != SIGCHLD) {
				stop_req = 1;
				continue;
			}
			if (fsd_pid > 0 && waitpid(fsd_pid, NULL, WNOHANG) == fsd_pid) {
				fsd_pid = 0;
				logm("fsd exited");
				/*
				 * Without the file service the modem never reaches READY (it reads its
				 * NV during the handshake) and cannot write its NV later on. Stop at
				 * once; Restart=on-failure starts over.
				 */
				shutdown_modem(ready_done ? "file service ended" : "file service ended before READY");
				return 1;
			}
		}
		if (stop_req)
			break;
		if (read(exc_fd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
			/*
			 * An exception before READY ends the boot attempt: the FSM does not
			 * retry the handshake and the state can stay BOOTING. Stop at once;
			 * Restart=on-failure starts over.
			 */
			if (!ready_done) {
				shutdown_modem("modem exception during boot");
				return 4;
			}
			if (exc_since < 0)
				exc_since = now_ms();
		}

		st = md_state();
		t = now_ms();
		/*
		 * The FSM picks the start command up asynchronously: right after
		 * DO_START_MD the state can still read OFF for a few 100 ms (seen
		 * after a stop). Do not publish that as state=OFF. Only an OFF that
		 * lasts 10 s counts.
		 */
		if (st != MDS_INVALID)
			started = 1;
		if (st == MDS_INVALID && !started) {
			if (t - t0 < 10000)
				continue;
			started = 1;
			logm("md state still OFF 10 s after DO_START_MD");
			set_state("state=OFF reason=start not taken");
			last = st;
		}
		if (st != last) {
			logm("md state %s (+%lld ms)", state_name(st), t - t0);
			set_state("state=%s", state_name(st));
			last = st;
		}
		if (st == MDS_READY && !ready_done) {
			int m;

			ready_done = 1;
			time_to_md();
			m = mux_setup();
			if (m < 0) {
				int fd = open(MUX_FAIL_FILE, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);

				if (fd >= 0)
					close(fd);
				mux_broken = 1;
				mode_write("einzel multiplexer failed, from the next start on");
				shutdown_modem("multiplexer set-up failed");
				return 5;
			}
			set_state("state=READY");
			/* from here on the AT channel (WWAN port or mux channels) belongs to ModemManager */
			notify(m == 0 ? "READY=1\nSTATUS=modem READY, dual SIM" : "READY=1\nSTATUS=modem READY");
		}
		if (st == MDS_EXCEPTION && ready_done) {
			if (exc_since < 0)
				exc_since = t;
			else if (t - exc_since >= 10000) {
				shutdown_modem("modem exception");
				return 4;
			}
		} else {
			exc_since = -1;
		}
		if (st == MDS_READY && mux_fd >= 0 && !mux_broken && (sim_fallback || t < sim_window_end) &&
		    t >= sim_poll_next) {
			sim_poll();
			sim_poll_next = now_ms() + (sim_fallback ? SIM_FALLBACK_MS : SIM_POLL_MS);
		}
	}
	notify("STOPPING=1");
	shutdown_modem("stop requested");
	return 0;
}

/*
 * Commands that "lisbon-mdinit at" never sends: calls, PIN/PUK entry or change, facility locks,
 * SIM writes (CRSM/CSIM, preferred lists, phone book) and SMS storage writes; AT+CMUX in any
 * form (also the query AT+CMUX? switches the channel to mux mode until the modem restarts) and
 * AT+ESUO= (would leave the AT channel talking to the other SIM).
 */
static int sim_or_call_cmd(const char *c)
{
	static const char *const bad[] = { "ATD", "+CPIN=", "+CPWD", "+CLCK", "+CRSM", "+CSIM",
		"+CPOL=", "+CPUC=", "+CPBW", "+CMGW", "+CMGD", "+EPIN", "+CMUX", "+ESUO=", NULL };
	int i;

	for (i = 0; bad[i]; i++)
		if (strcasestr(c, bad[i]))
			return 1;
	return 0;
}

/* Commands that switch the radio on or select a network: only with the release file */
static int radio_cmd(const char *c)
{
	static const char *const radio[] = { "CFUN=1", "EFUN=1", "EFUN=3", "+COPS=", "ERAT=", NULL };
	int i;

	for (i = 0; radio[i]; i++)
		if (strcasestr(c, radio[i]))
			return 1;
	return 0;
}

int main(int argc, char **argv)
{
	int i, no_ccb = 0;
	char self[400];
	ssize_t n = readlink("/proc/self/exe", self, sizeof(self) - 1);

	for (i = 0; i < MUX_NDLCI; i++)
		dlci_fd[i] = -1;

	/* the file service lives next to this binary */
	if (n > 0) {
		char *slash;

		self[n] = '\0';
		slash = strrchr(self, '/');
		if (slash) {
			*slash = '\0';
			snprintf(fsd_bin, sizeof(fsd_bin), "%s/lisbon-modem-fsd", self);
		}
	}

	if (argc >= 2 && !strcmp(argv[1], "run")) {
		for (i = 2; i < argc; i++) {
			if (!strcmp(argv[i], "-n"))
				no_ccb = 1;
		}
		return cmd_run(no_ccb);
	}
	if (argc >= 3 && !strcmp(argv[1], "at")) {
		char ans[4096];
		int to = argc >= 4 ? atoi(argv[3]) : 5;
		int sim = argc >= 5 ? atoi(argv[4]) : 1;
		int r;

		if (to <= 0)
			to = 5;
		if (sim != 1 && sim != 2) {
			fprintf(stderr, "lisbon-mdinit: SIM 1 oder 2\n");
			return 2;
		}

		if (sim_or_call_cmd(argv[2])) {
			fprintf(stderr, "lisbon-mdinit: '%s' is blocked (call, PIN/PUK, writing the SIM)\n",
				argv[2]);
			return 2;
		}
		if (radio_cmd(argv[2]) && access(radio_allow, F_OK)) {
			fprintf(stderr, "lisbon-mdinit: '%s' switches the radio on: blocked without %s\n",
				argv[2], radio_allow);
			return 2;
		}
		r = at_cmd(argv[2], ans, sizeof(ans), to * 1000, sim);
		printf("%s", ans);
		if (!ans[0] || ans[strlen(ans) - 1] != '\n')
			printf("\n");
		return r < 0 ? 3 : r;
	}
	if (argc >= 2 && !strcmp(argv[1], "state")) {
		int st = md_state();

		printf("%s\n", st < 0 ? "NO_DRIVER" : state_name(st));
		return st < 0 ? 1 : 0;
	}
	fprintf(stderr, "usage: %s run [-n] | at '<AT command>' [s] [sim] | state\n", argv[0]);
	return 2;
}
