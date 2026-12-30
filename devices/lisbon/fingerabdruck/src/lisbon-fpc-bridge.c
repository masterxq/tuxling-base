// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * lisbon-fpc-bridge: connects the vendor fingerprint HAL (Android HIDL service in the runtime root,
 * docs/fingerabdruck.md) with Linux user space.
 *
 *  - hwbinder side: context manager of /dev/hwbinder (minimal IServiceManager: add/get/getTransport) and client
 *    of android.hardware.biometrics.fingerprint@2.1::IBiometricsFingerprint (public AOSP interface).
 *  - Linux side: two AF_UNIX SOCK_SEQPACKET sockets: one with one client at a time (the libfprint driver
 *    "lisbonfpc"), and one for keyhold, whose backend android-tee opens keys with a finger.
 *
 * Socket protocol (one ASCII message per packet, no newline, version 1):
 *   HELLO          -> OK 1 <enroll stages> | ERR unavailable
 *   ENROLL         -> STAGE <remaining> | ACQ <code> ... then OK <finger id> | ERR <reason>
 *   IDENTIFY       -> ACQ <code> ... then OK <finger id> (0 = no match) | ERR <reason>
 *   LIST           -> OK [<finger id> ...] | ERR <reason>
 *   DELETE <id>    -> OK | ERR <reason>               (id 0: all prints of the device)
 *   CANCEL         -> no answer of its own; a running ENROLL/IDENTIFY ends with ERR canceled
 * One operation at a time; a request while one runs gets ERR busy. A request that comes while an answered
 * operation still waits for the HAL to confirm its cancellation (a rejected finger) is held and served then.
 *
 * Socket for keyhold (several connections; docs/android-tee.md of keyhold):
 *   STATE            -> OK <authenticator id> [<finger id> ...] | ERR unavailable        (from memory, at any time)
 *   AUTH <challenge> -> TOUCH, NOMATCH ... then MATCH <hardware authentication token, hex> | END <reason>
 * AUTH ends with its connection. libfprint always goes first: its request interrupts an AUTH, and an AUTH that does
 * not get the sensor within GUEST_WAIT seconds, or not back, ends with END busy.
 *
 * While the HAL runs, the bridge keeps wakeup_enable of the sensor (kernel driver lisbon-fpc) set, so a touch can wake
 * the system from sleep: during an identification, and also without one (the HAL then waits for gestures), when the
 * lock screen answers the touch with the reason why a finger does not unlock.
 *
 * The template store of the HAL may become unreadable (new TEE firmware): if the HAL refuses it, the bridge moves it
 * aside (STORE.alt, one copy) and starts with an empty store; lisbon-fpc-abgleich then removes the prints fprintd
 * still knows.
 *
 * Enrollment needs a hardware authentication token for the HAL challenge. The bridge gets it from the TEE
 * gatekeeper through a helper in the runtime (lisbon-fpc-gk.so): one-time credential with a random secret,
 * verified against the challenge, deleted again. Who may enroll is decided on the Linux side (fprintd/polkit);
 * the socket is root-only.
 *
 * Nothing biometric passes through here: the HAL keeps the templates sealed by the TEE in its store directory,
 * the bridge only sees finger ids, status codes and tokens. A token counts for the one challenge it was asked for and
 * goes only to the connection that asked. Tokens are never logged.
 *
 * Threads: the looper thread serves the service manager role and receives the HAL callbacks, which it forwards
 * through a pipe. The main thread owns the socket and makes all HAL calls. (A HAL call from the looper thread
 * would deadlock against a HAL that registers its second service at the same moment.)
 *
 * Usage: lisbon-fpc-bridge serve [SOCKET [SOCKET-FOR-KEYHOLD]]   (inside the runtime root, /dev/hwbinder present)
 *        lisbon-fpc-bridge client SOCKET COMMAND   (test client: prints the answers up to the final one)
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <linux/android/binder.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define BINDER_DEV "/dev/hwbinder"
#define SOCK_DEFAULT "/run/lisbon-fpc/bridge.sock"
#define GUEST_SOCK_DEFAULT "/run/lisbon-fpc/keyhold.sock"
#define PROP_READY "/run/lisbon-props/hwservicemanager.ready"
#define MAP_SIZE (256 * 1024)
#define MSG_MAX 512
#define GUESTS 4
#define GUEST_WAIT 2		/* seconds */
#define FINGERS 16

#define MANAGER "android.hidl.manager@1.0::IServiceManager"
#define MANAGER_V12 "android.hidl.manager@1.2::IServiceManager"
#define FP "android.hardware.biometrics.fingerprint@2.1::IBiometricsFingerprint"
#define FP_CB "android.hardware.biometrics.fingerprint@2.1::IBiometricsFingerprintClientCallback"
#define VENDOR_PREFIX "com.motorola.hardware.biometric."

/* One HAL group for the device; the HAL keeps its sealed template store below this path in the runtime. */
#define GROUP 0u
#define STORE_PARENT "/data/vendor_de/0"
#define STORE "/data/vendor_de/0/fpdata"
#define STORE_OLD STORE ".alt"
#define GROUP_TRIES 3
#define WAKEUP_ENABLE "/sys/class/fingerprint/fpc_spi/wakeup_enable"
#define ENROLL_TIMEOUT 60u
#define ENROLL_STAGES 12
#define AUTH_TOKEN_SIZE 69
#define CB_NODE 0x4c4642u	/* our callback object */
#define DEATH_COOKIE 0x4c4644u
#define CANCEL_WAIT 3		/* seconds to wait for onError(CANCELED) after cancel() */

/* Helper for the gatekeeper token (runs under the vendor linker in the runtime root). */
#define LINKER "/system/bin/linker64"
#define GK_HOST "/vendor/bin/hw/fpc_ident"
#define GK_PRELOAD "/lisbon/lib/liblisbon-propshim.so:/lisbon/lib/lisbon-fpc-gk.so"
#define GK_LIBPATH "/vendor/lib64:/system/lib64:/lisbon/lib"

/* IServiceManager methods (1.0 numbering, addWithChain from 1.2) */
enum { SM_GET = 1, SM_GET_TRANSPORT = 3, SM_ADD_WITH_CHAIN = 12 };
/* IBiometricsFingerprint@2.1 methods */
enum { FP_SET_NOTIFY = 1, FP_PRE_ENROLL, FP_ENROLL, FP_POST_ENROLL, FP_AUTH_ID, FP_CANCEL, FP_ENUMERATE,
       FP_REMOVE, FP_SET_GROUP, FP_AUTHENTICATE };
/* IBiometricsFingerprintClientCallback methods */
enum { CB_ENROLL = 1, CB_ACQUIRED, CB_AUTH, CB_ERROR, CB_REMOVED, CB_ENUMERATE };
/* FingerprintError */
enum { FPE_HW = 1, FPE_UNABLE, FPE_TIMEOUT, FPE_NOSPACE, FPE_CANCELED, FPE_UNABLE_REMOVE, FPE_LOCKOUT,
       FPE_VENDOR };

enum op { OP_IDLE, OP_ENROLL, OP_AUTH, OP_ENUM, OP_REMOVE, OP_STATE, OP_GUEST };
static const char *const op_name[] = { "idle", "enroll", "identify", "list", "delete", "state", "keyhold" };

enum { EV_CALLBACK, EV_REGISTERED, EV_DIED };
struct event {
	uint32_t kind;
	uint32_t code;
	uint32_t v[3];
	bool has_token;
	uint8_t token[AUTH_TOKEN_SIZE];
};

/* a connection of keyhold */
struct guest {
	int fd;			/* -1: free */
	bool state;		/* waits for the answer to STATE */
	bool auth;		/* AUTH, waiting for the sensor or using it (st.guest) */
	uint64_t challenge;
	time_t deadline;	/* until when AUTH waits for the sensor */
};

struct parcel_string {
	uint64_t data;
	uint32_t size;
	uint32_t reserved;
};

/* shared by both threads */
static int bfd = -1;
static uintptr_t bmap;
static int ev_pipe[2] = { -1, -1 };
static pthread_mutex_t reg_lock = PTHREAD_MUTEX_INITIALIZER;
static uint32_t reg_hal;	/* handle registered as fingerprint HAL, 0 = none */
static uint32_t reg_vendor;	/* vendor extension service: accepted, not used */

/* main thread only */
static struct state {
	uint32_t hal;		/* handle in use, 0 = not set up */
	bool ready;
	int client;
	enum op op;
	bool cancel_sent;	/* cancel() issued, onError(CANCELED) expected */
	bool answered;		/* the client already got the final answer of this op, or has no part in it */
	bool challenge_open;	/* preEnroll done, postEnroll pending */
	bool credential;	/* gatekeeper one-time credential exists */
	time_t deadline;	/* CLOCK_MONOTONIC seconds, 0 = none */
	bool wakeup;		/* wakeup_enable of the sensor set */
	char pending[MSG_MAX];	/* request held until the answered operation ends, "" = none */
	char list[MSG_MAX];
	size_t list_len;
	/* what STATE tells; every change of the fingers goes through the bridge */
	bool refresh;		/* has to be read from the HAL again */
	bool known;
	uint64_t authenticator;
	uint32_t finger[FINGERS];
	unsigned int fingers;
	struct guest *guest;	/* whose AUTH the HAL works on, NULL: none any more */
	/* waiting for a reply of the HAL */
	bool got_reply;
	int reply_err;
	uint8_t reply[64];
	size_t reply_size;
} st = { .client = -1 };
static struct guest guests[GUESTS] = { [0 ... GUESTS - 1] = { .fd = -1 } };

static void logmsg(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void logmsg(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
}

static time_t now(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec;
}

/* ------------------------------------------------------------------ binder primitives */

static int bwr(const void *send, size_t size, void *rbuf, size_t *rlen)
{
	struct binder_write_read io = {
		.write_size = size, .write_buffer = (uintptr_t)send,
		.read_size = rlen ? *rlen : 0, .read_buffer = (uintptr_t)rbuf,
	};

	while (ioctl(bfd, BINDER_WRITE_READ, &io) < 0) {
		if (errno != EINTR)
			return -1;
	}
	if (io.write_consumed != size) {
		errno = EIO;
		return -1;
	}
	if (rlen)
		*rlen = io.read_consumed;
	return 0;
}

/* what test/bridge-sim.c replaces (BRIDGE_TEST) */
static int hal_call(uint32_t code, const void *args, size_t argsize, const binder_size_t *offs, size_t noffs,
		    binder_size_t buffers, void *result, size_t rsize);
static int gatekeeper(const char *mode, uint64_t challenge, uint8_t token[AUTH_TOKEN_SIZE]);
static int binder_start(void);

static int bc(uint32_t code, const void *data, size_t size)
{
	uint8_t buf[sizeof(code) + sizeof(struct binder_transaction_data_sg) + 16];

	if (size > sizeof(buf) - sizeof(code)) {
		errno = EINVAL;
		return -1;
	}
	memcpy(buf, &code, sizeof(code));
	if (size)
		memcpy(buf + sizeof(code), data, size);
	return bwr(buf, sizeof(code) + size, NULL, NULL);
}

static bool mapped(binder_uintptr_t ptr, binder_size_t size)
{
	return ptr >= bmap && ptr - bmap <= MAP_SIZE && size <= MAP_SIZE - (ptr - bmap);
}

static int free_buffer(const struct binder_transaction_data *tx)
{
	binder_uintptr_t p = tx->data.ptr.buffer;

	return bc(BC_FREE_BUFFER, &p, sizeof(p));
}

static int reply_raw(const void *data, size_t size, const binder_size_t *offs, size_t noffs, uint32_t flags)
{
	struct binder_transaction_data tx = {
		.flags = flags, .data_size = size, .offsets_size = noffs * sizeof(*offs),
		.data.ptr = { (uintptr_t)data, (uintptr_t)offs },
	};

	return bc(BC_REPLY, &tx, sizeof(tx));
}

static int reply_status(int32_t status)
{
	return reply_raw(&status, sizeof(status), NULL, 0, TF_STATUS_CODE);
}

static void post(const struct event *ev)
{
	while (write(ev_pipe[1], ev, sizeof(*ev)) < 0 && errno == EINTR)
		;
}

/* ------------------------------------------------------------------ service manager (both threads) */

static bool text_at(const struct binder_buffer_object *ptr, const char *text)
{
	size_t size = strlen(text) + 1;

	return ptr->length == size && mapped(ptr->buffer, size) &&
	       !memcmp((const void *)(uintptr_t)ptr->buffer, text, size);
}

/* Which known service a request names (1 fingerprint HAL, 2 vendor extension, 0 other) and its binder handle. */
static int service_in(const struct binder_transaction_data *tx, uint32_t *handle)
{
	const uint8_t *bytes = (const void *)(uintptr_t)tx->data.ptr.buffer;
	const binder_size_t *offsets = (const void *)(uintptr_t)tx->data.ptr.offsets;
	bool instance = false;
	int service = 0;

	*handle = 0;
	if (!mapped(tx->data.ptr.offsets, tx->offsets_size) || tx->offsets_size % sizeof(*offsets))
		return 0;
	for (size_t i = 0; i < tx->offsets_size / sizeof(*offsets); i++) {
		struct binder_object_header hdr;
		binder_size_t off = offsets[i];

		if (off > tx->data_size || tx->data_size - off < sizeof(hdr))
			return 0;
		memcpy(&hdr, bytes + off, sizeof(hdr));
		if (hdr.type == BINDER_TYPE_PTR && tx->data_size - off >= sizeof(struct binder_buffer_object)) {
			struct binder_buffer_object ptr;

			memcpy(&ptr, bytes + off, sizeof(ptr));
			if (text_at(&ptr, "default"))
				instance = true;
			else if (text_at(&ptr, FP))
				service = 1;
			else if (!service && ptr.length > sizeof(VENDOR_PREFIX) && mapped(ptr.buffer, ptr.length) &&
				 !memcmp((const void *)(uintptr_t)ptr.buffer, VENDOR_PREFIX, sizeof(VENDOR_PREFIX) - 1))
				service = 2;
		} else if (hdr.type == BINDER_TYPE_HANDLE &&
			   tx->data_size - off >= sizeof(struct flat_binder_object)) {
			struct flat_binder_object obj;

			memcpy(&obj, bytes + off, sizeof(obj));
			*handle = obj.handle;
		}
	}
	return instance ? service : 0;
}

static int manager_add(int service, uint32_t handle)
{
	struct {
		uint32_t handle;
		binder_uintptr_t cookie;
	} __attribute__((packed)) death = { handle, DEATH_COOKIE };
	struct event ev = { .kind = EV_REGISTERED };
	uint32_t old;

	if (bc(BC_ACQUIRE, &handle, sizeof(handle)) < 0)
		return -1;
	pthread_mutex_lock(&reg_lock);
	if (service == 1) {
		old = reg_hal;
		reg_hal = handle;
	} else {
		old = reg_vendor;
		reg_vendor = handle;
	}
	pthread_mutex_unlock(&reg_lock);
	if (old && old != handle)
		bc(BC_RELEASE, &old, sizeof(old));
	if (service == 1) {
		if (bc(BC_REQUEST_DEATH_NOTIFICATION, &death, sizeof(death)) < 0)
			logmsg("death notification: %m");
		ev.v[0] = handle;
		post(&ev);
	}
	return 0;
}

static int manager_request(const struct binder_transaction_data *tx)
{
	const char *name = (const void *)(uintptr_t)tx->data.ptr.buffer;
	uint32_t handle, result[2] = { 0, 0 };
	int service;

	if (tx->sender_euid || !memchr(name, 0, tx->data_size) ||
	    (strcmp(name, MANAGER) && strcmp(name, MANAGER_V12)))
		return reply_status(-EBADMSG);

	service = service_in(tx, &handle);
	switch (tx->code) {
	case SM_ADD_WITH_CHAIN:
		if (service && handle) {
			if (manager_add(service, handle) < 0)
				return -1;
			result[1] = 1;
		}
		return reply_raw(result, sizeof(result), NULL, 0, 0);
	case SM_GET_TRANSPORT:
		result[1] = !!service;	/* Transport::HWBINDER = 1, EMPTY = 0 */
		return reply_raw(result, sizeof(result), NULL, 0, 0);
	case SM_GET: {
		struct flat_binder_object obj = { .hdr.type = BINDER_TYPE_BINDER };
		uint8_t data[sizeof(uint32_t) + sizeof(obj)] = { 0 };
		binder_size_t off = sizeof(uint32_t);
		uint32_t h;

		pthread_mutex_lock(&reg_lock);
		h = service == 1 ? reg_hal : service == 2 ? reg_vendor : 0;
		pthread_mutex_unlock(&reg_lock);
		if (h) {
			obj.hdr.type = BINDER_TYPE_HANDLE;
			obj.handle = h;
		}
		memcpy(data + off, &obj, sizeof(obj));
		return reply_raw(data, sizeof(data), &off, 1, 0);
	}
	default:
		return reply_status(-EBADMSG);
	}
}

static void callback_event(const struct binder_transaction_data *tx)
{
	const size_t header = (sizeof(FP_CB) + 3) & ~(size_t)3;
	const uint8_t *d = (const void *)(uintptr_t)tx->data.ptr.buffer;
	struct event ev = { .kind = EV_CALLBACK, .code = tx->code };
	size_t avail;

	/* interface token, uint64 deviceId, then up to three 32-bit arguments */
	if (tx->data_size < header + 8 + 4 || memcmp(d, FP_CB, sizeof(FP_CB)))
		return;
	avail = tx->data_size - header - 8;
	memcpy(ev.v, d + header + 8, avail < sizeof(ev.v) ? avail : sizeof(ev.v));
	/* a match brings the token as the only buffer of that size */
	if (tx->code == CB_AUTH && mapped(tx->data.ptr.offsets, tx->offsets_size)) {
		const binder_size_t *offs = (const void *)(uintptr_t)tx->data.ptr.offsets;

		for (size_t i = 0; i < tx->offsets_size / sizeof(*offs); i++) {
			struct binder_buffer_object ptr;

			if (offs[i] > tx->data_size || tx->data_size - offs[i] < sizeof(ptr))
				break;
			memcpy(&ptr, d + offs[i], sizeof(ptr));
			if (ptr.hdr.type == BINDER_TYPE_PTR && ptr.length == AUTH_TOKEN_SIZE &&
			    mapped(ptr.buffer, AUTH_TOKEN_SIZE)) {
				memcpy(ev.token, (const void *)(uintptr_t)ptr.buffer, AUTH_TOKEN_SIZE);
				ev.has_token = true;
			}
		}
	}
	post(&ev);
	explicit_bzero(&ev, sizeof(ev));
}

static int on_transaction(const struct binder_transaction_data *tx)
{
	bool oneway = tx->flags & TF_ONE_WAY;
	int ret = 0;

	if (!mapped(tx->data.ptr.buffer, tx->data_size)) {
		if (!oneway)
			ret = reply_status(-EBADMSG);
	} else if (tx->cookie == CB_NODE) {
		if (oneway && !tx->sender_euid)
			callback_event(tx);
		else if (!oneway)
			ret = reply_status(-EBADMSG);
	} else if (!oneway) {
		ret = manager_request(tx);
	}
	if (free_buffer(tx) < 0)
		return -1;
	return ret;
}

static int on_reply(const struct binder_transaction_data *tx)
{
	int32_t status;

	st.got_reply = true;
	if ((tx->flags & TF_STATUS_CODE) || tx->data_size < sizeof(status) + st.reply_size ||
	    !mapped(tx->data.ptr.buffer, tx->data_size)) {
		st.reply_err = EPROTO;
	} else {
		memcpy(&status, (const void *)(uintptr_t)tx->data.ptr.buffer, sizeof(status));
		if (status)
			st.reply_err = EPROTO;
		else if (st.reply_size)
			memcpy(st.reply, (const uint8_t *)(uintptr_t)tx->data.ptr.buffer + sizeof(status),
			       st.reply_size);
	}
	return free_buffer(tx);
}

/* Process binder return commands. BR_REPLY and failed replies only reach the main thread (its own calls). */
static int process(const uint8_t *buf, size_t len)
{
	for (size_t pos = 0; pos < len;) {
		uint32_t code;
		size_t size;

		if (len - pos < sizeof(code))
			return -1;
		memcpy(&code, buf + pos, sizeof(code));
		pos += sizeof(code);
		size = _IOC_SIZE(code);
		if (size > len - pos)
			return -1;
		switch (code) {
		case BR_TRANSACTION:
		case BR_TRANSACTION_SEC_CTX: {
			struct binder_transaction_data tx;

			memcpy(&tx, buf + pos, sizeof(tx));
			if (on_transaction(&tx) < 0)
				return -1;
			break;
		}
		case BR_REPLY: {
			struct binder_transaction_data tx;

			memcpy(&tx, buf + pos, sizeof(tx));
			if (on_reply(&tx) < 0)
				return -1;
			break;
		}
		case BR_INCREFS:
		case BR_ACQUIRE:
			if (bc(code == BR_INCREFS ? BC_INCREFS_DONE : BC_ACQUIRE_DONE, buf + pos, size) < 0)
				return -1;
			break;
		case BR_DEAD_BINDER: {
			binder_uintptr_t cookie;
			struct event ev = { .kind = EV_DIED };

			memcpy(&cookie, buf + pos, sizeof(cookie));
			if (cookie == DEATH_COOKIE) {
				pthread_mutex_lock(&reg_lock);
				ev.v[0] = reg_hal;
				reg_hal = 0;
				pthread_mutex_unlock(&reg_lock);
				post(&ev);
			}
			if (bc(BC_DEAD_BINDER_DONE, &cookie, sizeof(cookie)) < 0)
				return -1;
			break;
		}
		case BR_DEAD_REPLY:
		case BR_FAILED_REPLY:
		case BR_FROZEN_REPLY:
			st.got_reply = true;
			st.reply_err = ECOMM;
			break;
		case BR_ERROR:
			errno = EIO;
			return -1;
		default:	/* NOOP, TRANSACTION_COMPLETE, RELEASE, DECREFS, SPAWN_LOOPER, ... */
			break;
		}
		pos += size;
	}
	return 0;
}

static void *looper(void *unused)
{
	(void)unused;
	if (bc(BC_ENTER_LOOPER, NULL, 0) < 0) {
		logmsg("binder looper: %m");
		exit(1);
	}
	for (;;) {
		uint8_t rbuf[1024];
		size_t rlen = sizeof(rbuf);

		if (bwr(NULL, 0, rbuf, &rlen) < 0 || process(rbuf, rlen) < 0) {
			logmsg("binder looper: %m");
			exit(1);
		}
	}
	return NULL;
}

/* ------------------------------------------------------------------ socket side (main thread) */

static void say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void say(const char *fmt, ...)
{
	char msg[MSG_MAX];
	va_list ap;
	int n;

	if (st.client < 0)
		return;
	va_start(ap, fmt);
	n = vsnprintf(msg, sizeof(msg), fmt, ap);
	va_end(ap);
	if (n < 0)
		return;
	if (n >= (int)sizeof(msg))
		n = sizeof(msg) - 1;
	if (send(st.client, msg, n, MSG_NOSIGNAL | MSG_DONTWAIT) < 0)
		logmsg("client send: %m");
}

static void guest_say(struct guest *g, const char *text)
{
	if (g && g->fd >= 0 && send(g->fd, text, strlen(text), MSG_NOSIGNAL | MSG_DONTWAIT) < 0)
		logmsg("keyhold send: %m");
}

static void guest_end(struct guest *g, const char *reason)
{
	char msg[64];

	if (!g || !g->auth)
		return;
	g->auth = false;
	if (st.guest == g)
		st.guest = NULL;
	snprintf(msg, sizeof(msg), "END %s", reason);
	guest_say(g, msg);
}

static const char *error_word(uint32_t err, int32_t vendor)
{
	static char buf[32];

	switch (err) {
	case FPE_HW: return "hw";
	case FPE_UNABLE: return "unable";
	case FPE_TIMEOUT: return "timeout";
	case FPE_NOSPACE: return "nospace";
	case FPE_CANCELED: return "canceled";
	case FPE_UNABLE_REMOVE: return "unable";
	case FPE_LOCKOUT: return "lockout";
	case FPE_VENDOR:
		snprintf(buf, sizeof(buf), "vendor-%d", vendor);
		return buf;
	default:
		snprintf(buf, sizeof(buf), "error-%u", err);
		return buf;
	}
}

/* ------------------------------------------------------------------ HAL calls (main thread) */

#ifndef BRIDGE_TEST
static int hal_call(uint32_t code, const void *args, size_t argsize, const binder_size_t *offs, size_t noffs,
		    binder_size_t buffers, void *result, size_t rsize)
{
	const size_t header = (sizeof(FP) + 3) & ~(size_t)3;
	uint8_t data[256];
	binder_size_t adj[4];
	struct binder_transaction_data_sg tx = { 0 };

	if (!st.hal || header + argsize > sizeof(data) || noffs > 4 || rsize > sizeof(st.reply)) {
		errno = ENODEV;
		return -1;
	}
	memset(data, 0, sizeof(data));
	memcpy(data, FP, sizeof(FP));
	if (argsize)
		memcpy(data + header, args, argsize);
	for (size_t i = 0; i < noffs; i++)
		adj[i] = offs[i] + header;
	tx.transaction_data.target.handle = st.hal;
	tx.transaction_data.code = code;
	tx.transaction_data.data_size = header + argsize;
	tx.transaction_data.offsets_size = noffs * sizeof(binder_size_t);
	tx.transaction_data.data.ptr.buffer = (uintptr_t)data;
	tx.transaction_data.data.ptr.offsets = (uintptr_t)adj;
	tx.buffers_size = buffers;

	st.got_reply = false;
	st.reply_err = 0;
	st.reply_size = rsize;
	if (bc(BC_TRANSACTION_SG, &tx, sizeof(tx)) < 0)
		return -1;
	/* thread-local work only: the reply and nested calls of the HAL into the manager */
	while (!st.got_reply) {
		uint8_t rbuf[1024];
		size_t rlen = sizeof(rbuf);

		if (bwr(NULL, 0, rbuf, &rlen) < 0 || process(rbuf, rlen) < 0)
			return -1;
	}
	if (st.reply_err) {
		errno = st.reply_err;
		return -1;
	}
	if (rsize)
		memcpy(result, st.reply, rsize);
	return 0;
}
#endif

static int hal_status(uint32_t code, const void *args, size_t argsize)
{
	int32_t status;

	if (hal_call(code, args, argsize, NULL, 0, 0, &status, sizeof(status)) < 0)
		return -1;
	if (status) {
		logmsg("HAL method %u: status %d", code, status);
		errno = EPROTO;
		return -1;
	}
	return 0;
}

static int hal_set_notify(void)
{
	struct flat_binder_object obj = {
		.hdr.type = BINDER_TYPE_BINDER, .binder = CB_NODE, .cookie = CB_NODE,
	};
	binder_size_t off = 0;
	uint64_t device_id = 0;

	if (hal_call(FP_SET_NOTIFY, &obj, sizeof(obj), &off, 1, 0, &device_id, sizeof(device_id)) < 0)
		return -1;
	if (!device_id) {
		errno = ENODEV;
		return -1;
	}
	return 0;
}

static int hal_set_group(void)
{
	struct {
		uint32_t gid;
		struct binder_buffer_object str;
		struct binder_buffer_object chars;
	} __attribute__((packed)) a;
	struct parcel_string path = { (uintptr_t)STORE, sizeof(STORE) - 1, 0 };
	binder_size_t offs[2] = { 4, 4 + sizeof(struct binder_buffer_object) };
	int32_t status;

	memset(&a, 0, sizeof(a));
	a.gid = GROUP;
	a.str.hdr.type = BINDER_TYPE_PTR;
	a.str.buffer = (uintptr_t)&path;
	a.str.length = sizeof(path);
	a.chars.hdr.type = BINDER_TYPE_PTR;
	a.chars.flags = BINDER_BUFFER_FLAG_HAS_PARENT;
	a.chars.buffer = (uintptr_t)STORE;
	a.chars.length = sizeof(STORE);
	a.chars.parent = 0;
	a.chars.parent_offset = 0;
	if (hal_call(FP_SET_GROUP, &a, sizeof(a), offs, 2, sizeof(path) + ((sizeof(STORE) + 7) & ~(size_t)7),
		     &status, sizeof(status)) < 0)
		return -1;
	if (status) {
		logmsg("setActiveGroup: status %d", status);
		errno = EPROTO;
		return -1;
	}
	return 0;
}

static int hal_enroll(const uint8_t token[AUTH_TOKEN_SIZE])
{
	struct {
		struct binder_buffer_object hat;
		uint32_t gid;
		uint32_t timeout;
	} __attribute__((packed)) a;
	binder_size_t off = 0;
	int32_t status;

	memset(&a, 0, sizeof(a));
	a.hat.hdr.type = BINDER_TYPE_PTR;
	a.hat.buffer = (uintptr_t)token;
	a.hat.length = AUTH_TOKEN_SIZE;
	a.gid = GROUP;
	a.timeout = ENROLL_TIMEOUT;
	if (hal_call(FP_ENROLL, &a, sizeof(a), &off, 1, (AUTH_TOKEN_SIZE + 7) & ~(size_t)7, &status,
		     sizeof(status)) < 0)
		return -1;
	if (status) {
		logmsg("enroll: status %d", status);
		errno = EPROTO;
		return -1;
	}
	return 0;
}

static int hal_set_group_retry(void)
{
	for (int i = 0; i < GROUP_TRIES; i++) {
		if (i)
			sleep(1);
		if (hal_set_group() == 0)
			return 0;
		logmsg("HAL setActiveGroup failed: %m");
	}
	return -1;
}

static int remove_entry(const char *path, const struct stat *sb, int flag, struct FTW *ftw)
{
	(void)sb;
	(void)flag;
	(void)ftw;
	return remove(path);
}

/* one copy of the refused store is kept for inspection, an older one is replaced */
static int store_move_aside(void)
{
	if (nftw(STORE_OLD, remove_entry, 16, FTW_DEPTH | FTW_PHYS) < 0 && errno != ENOENT) {
		logmsg("remove %s: %m", STORE_OLD);
		return -1;
	}
	if (rename(STORE, STORE_OLD) < 0 && errno != ENOENT) {
		logmsg("rename %s: %m", STORE);
		return -1;
	}
	if (mkdir(STORE, 0700) < 0) {
		logmsg("mkdir %s: %m", STORE);
		return -1;
	}
	return 0;
}

static void set_wakeup(bool on)
{
	int fd;

	if (st.wakeup == on)
		return;
	st.wakeup = on;
	fd = open(WAKEUP_ENABLE, O_WRONLY | O_CLOEXEC);
	if (fd < 0) {
		if (errno != ENOENT)
			logmsg("%s: %m", WAKEUP_ENABLE);
		return;
	}
	if (write(fd, on ? "1" : "0", 1) != 1)
		logmsg("%s: %m", WAKEUP_ENABLE);
	close(fd);
}

static void hal_setup(uint32_t handle)
{
	st.hal = handle;
	st.ready = false;
	if (mkdir("/data/vendor_de", 0700) < 0 && errno != EEXIST)
		logmsg("mkdir /data/vendor_de: %m");
	if (mkdir(STORE_PARENT, 0700) < 0 && errno != EEXIST)
		logmsg("mkdir %s: %m", STORE_PARENT);
	if (mkdir(STORE, 0700) < 0 && errno != EEXIST)
		logmsg("mkdir %s: %m", STORE);
	if (hal_set_notify() < 0) {
		logmsg("HAL setNotify failed: %m");
		return;
	}
	if (hal_set_group_retry() < 0) {
		/* the HAL refuses its template store (e.g. sealed by another TEE firmware): start with an empty one */
		logmsg("HAL refuses the template store, moving it to %s; fingers have to be enrolled again", STORE_OLD);
		if (store_move_aside() < 0 || hal_set_group() < 0) {
			logmsg("HAL setActiveGroup failed: %m");
			return;
		}
	}
	st.ready = true;
	st.refresh = true;
	set_wakeup(true);
	logmsg("fingerprint HAL ready");
}

/* ------------------------------------------------------------------ gatekeeper helper */

static int read_full(int fd, void *buf, size_t size, int timeout_ms)
{
	uint8_t *p = buf;
	size_t got = 0;

	while (got < size) {
		struct pollfd pfd = { .fd = fd, .events = POLLIN };
		ssize_t n;
		int r = poll(&pfd, 1, timeout_ms);

		if (r < 0 && errno == EINTR)
			continue;
		if (r <= 0) {
			if (!r)
				errno = ETIMEDOUT;
			return -1;
		}
		n = read(fd, p + got, size - got);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0) {
			if (!n)
				errno = ENODATA;
			return -1;
		}
		got += n;
	}
	return 0;
}

#ifndef BRIDGE_TEST
/* mode "token": challenge on stdin, token on stdout, credential stays; mode "delete": remove the credential */
static int gatekeeper(const char *mode, uint64_t challenge, uint8_t token[AUTH_TOKEN_SIZE])
{
	int in[2], out[2], status = 0, ret = -1;
	pid_t pid;

	if (pipe2(in, O_CLOEXEC) < 0)
		return -1;
	if (pipe2(out, O_CLOEXEC) < 0) {
		close(in[0]);
		close(in[1]);
		return -1;
	}
	pid = fork();
	if (pid == 0) {
		char *argv[] = { "linker64", GK_HOST, NULL };
		char gk[32];
		char *envp[] = { "LD_LIBRARY_PATH=" GK_LIBPATH, "LD_PRELOAD=" GK_PRELOAD, gk, "PATH=/system/bin",
				 NULL };

		snprintf(gk, sizeof(gk), "LISBON_FPC_GK=%s", mode);

		dup2(in[0], 0);
		dup2(out[1], 1);
		execve(LINKER, argv, envp);
		_exit(127);
	}
	close(in[0]);
	close(out[1]);
	if (pid < 0) {
		close(in[1]);
		close(out[0]);
		return -1;
	}
	if (!token) {
		uint8_t dummy;

		/* the helper writes nothing in this mode: wait for its end (EOF) */
		close(in[1]);
		in[1] = -1;
		ret = read_full(out[0], &dummy, 1, 20000) < 0 && errno == ENODATA ? 0 : -1;
	} else if (write(in[1], &challenge, sizeof(challenge)) == sizeof(challenge)) {
		ret = read_full(out[0], token, AUTH_TOKEN_SIZE, 20000);
	}
	if (in[1] >= 0)
		close(in[1]);
	close(out[0]);
	if (ret < 0)
		kill(pid, SIGKILL);
	while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
		;
	if (!WIFEXITED(status) || WEXITSTATUS(status)) {
		logmsg("gatekeeper %s failed (status %d)", mode, WIFEXITED(status) ? WEXITSTATUS(status) : -1);
		ret = -1;
	}
	return ret;
}

#endif

/* ------------------------------------------------------------------ operations (main thread) */

static void client_command(const char *msg);
static void cmd_state(void);
static void cmd_guest(struct guest *g);

/* What comes next when the sensor is free: the own list, then libfprint, then keyhold. */
static void next(void)
{
	char held[MSG_MAX];

	if (!st.ready || st.op != OP_IDLE)
		return;
	if (st.refresh) {
		cmd_state();
	} else if (st.pending[0]) {
		memcpy(held, st.pending, sizeof(held));
		st.pending[0] = 0;
		client_command(held);
	} else {
		for (struct guest *g = guests; g < guests + GUESTS; g++) {
			if (g->auth) {
				cmd_guest(g);
				return;
			}
		}
	}
}

static void op_end(void)
{
	/* also after a failure: fingers may have changed all the same */
	if (st.op == OP_ENROLL || st.op == OP_REMOVE)
		st.refresh = true;
	st.guest = NULL;
	if (st.challenge_open) {
		st.challenge_open = false;
		if (hal_status(FP_POST_ENROLL, NULL, 0) < 0)
			logmsg("postEnroll failed: %m");
	}
	if (st.credential) {
		st.credential = false;
		gatekeeper("delete", 0, NULL);
	}
	st.op = OP_IDLE;
	st.cancel_sent = false;
	st.answered = false;
	st.deadline = 0;
	next();
}

static void op_cancel(void)
{
	if (st.cancel_sent)
		return;
	st.cancel_sent = true;
	st.deadline = now() + CANCEL_WAIT;
	if (hal_status(FP_CANCEL, NULL, 0) < 0)
		logmsg("cancel failed: %m");
}

static void answer_state(void)
{
	char msg[MSG_MAX];
	int n = snprintf(msg, sizeof(msg), "OK %llu", (unsigned long long)st.authenticator);

	for (unsigned int i = 0; i < st.fingers; i++)
		n += snprintf(msg + n, sizeof(msg) - n, " %u", st.finger[i]);
	for (struct guest *g = guests; g < guests + GUESTS; g++) {
		if (g->state)
			guest_say(g, st.known ? msg : "ERR unavailable");
		g->state = false;
	}
}

static void op_timeout(void)
{
	for (struct guest *g = guests; g < guests + GUESTS; g++) {
		if (g->auth && st.guest != g && now() >= g->deadline)
			guest_end(g, "busy");
	}
	if (!st.deadline || st.op == OP_IDLE || now() < st.deadline)
		return;
	logmsg("%s: no answer from the HAL", op_name[st.op]);
	if (!st.answered)
		say("ERR %s", st.cancel_sent ? "canceled" : "timeout");
	if (st.op == OP_STATE)
		answer_state();
	guest_end(st.guest, "timeout");
	op_end();
}

static void cmd_enroll(void)
{
	uint8_t token[AUTH_TOKEN_SIZE];
	uint64_t challenge = 0;

	if (hal_call(FP_PRE_ENROLL, NULL, 0, NULL, 0, 0, &challenge, sizeof(challenge)) < 0 || !challenge) {
		logmsg("preEnroll failed: %m");
		say("ERR hw");
		return;
	}
	st.challenge_open = true;	/* postEnroll at the end in any case */
	st.op = OP_ENROLL;
	st.credential = true;	/* the helper may have created it even if it fails later */
	if (gatekeeper("token", challenge, token) < 0) {
		explicit_bzero(token, sizeof(token));
		say("ERR gatekeeper");
		op_end();
		return;
	}
	if (hal_enroll(token) < 0) {
		explicit_bzero(token, sizeof(token));
		say("ERR hw");
		op_end();
		return;
	}
	explicit_bzero(token, sizeof(token));
	logmsg("enroll started");
}

static void cmd_identify(void)
{
	const struct {
		uint64_t operation;
		uint32_t gid;
	} __attribute__((packed)) a = { 0, GROUP };

	st.op = OP_AUTH;
	if (hal_status(FP_AUTHENTICATE, &a, sizeof(a)) < 0) {
		say("ERR hw");
		op_end();
		return;
	}
	logmsg("identify started");
}

static void cmd_list(void)
{
	st.op = OP_ENUM;
	st.list_len = 0;
	st.list[0] = 0;
	st.deadline = now() + 5;
	if (hal_status(FP_ENUMERATE, NULL, 0) < 0) {
		say("ERR hw");
		op_end();
	}
}

static void cmd_delete(uint32_t fid)
{
	const uint32_t a[2] = { GROUP, fid };

	st.op = OP_REMOVE;
	st.deadline = now() + 5;
	if (hal_status(FP_REMOVE, a, sizeof(a)) < 0) {
		say("ERR hw");
		op_end();
	}
}

/* The authenticator id and the fingers for STATE: libfprint has no part in it, and its requests wait the moment. */
static void cmd_state(void)
{
	st.refresh = false;
	st.known = false;
	st.fingers = 0;
	st.op = OP_STATE;
	st.answered = true;
	st.deadline = now() + 5;
	if (hal_call(FP_AUTH_ID, NULL, 0, NULL, 0, 0, &st.authenticator, sizeof(st.authenticator)) < 0 ||
	    hal_status(FP_ENUMERATE, NULL, 0) < 0) {
		logmsg("list of fingers: %m");
		answer_state();
		op_end();
	}
}

static void cmd_guest(struct guest *g)
{
	const struct {
		uint64_t operation;
		uint32_t gid;
	} __attribute__((packed)) a = { g->challenge, GROUP };

	st.op = OP_GUEST;
	st.guest = g;
	st.answered = true;
	if (hal_status(FP_AUTHENTICATE, &a, sizeof(a)) < 0) {
		guest_end(g, "hw");
		op_end();
		return;
	}
	logmsg("keyhold waits for a finger");
}

/* libfprint wants the sensor: stops an AUTH, which gets it back if that does not take long */
static void guest_interrupt(void)
{
	if (st.op != OP_GUEST)
		return;
	if (st.guest)
		st.guest->deadline = now() + GUEST_WAIT;
	st.guest = NULL;
	op_cancel();
}

static void guest_command(struct guest *g, const char *msg)
{
	char *end;

	if (!strcmp(msg, "STATE")) {
		g->state = true;
		if (!st.ready || (st.known && !st.refresh)) {
			answer_state();
		} else if (st.op != OP_STATE) {	/* reading it failed before */
			st.refresh = true;
			next();
		}
		return;
	}
	if (!strncmp(msg, "AUTH ", 5) && !g->auth) {
		errno = 0;
		g->challenge = strtoull(msg + 5, &end, 10);
		g->auth = true;
		g->deadline = now() + GUEST_WAIT;
		if (errno || end == msg + 5 || *end || !g->challenge)	/* 0 is an unlock, whose token proves nothing */
			guest_end(g, "proto");
		else if (!st.ready)
			guest_end(g, "unavailable");
		else
			next();
		return;
	}
	guest_say(g, "ERR proto");
}

static void guest_gone(struct guest *g)
{
	close(g->fd);
	*g = (struct guest){ .fd = -1 };
	if (st.guest == g) {
		st.guest = NULL;
		op_cancel();
	}
}

static void client_command(const char *msg)
{
	unsigned long fid;
	char *end;

	if (!strcmp(msg, "CANCEL")) {
		if (!strcmp(st.pending, "ENROLL") || !strcmp(st.pending, "IDENTIFY")) {
			st.pending[0] = 0;	/* held, not begun yet */
			say("ERR canceled");
			return;
		}
		if ((st.op == OP_ENROLL || st.op == OP_AUTH) && !st.answered)
			op_cancel();
		return;
	}
	if (!strcmp(msg, "HELLO")) {
		if (st.ready)
			say("OK 1 %d", ENROLL_STAGES);
		else
			say("ERR unavailable");
		return;
	}
	if (st.op != OP_IDLE) {
		if (st.answered && !st.pending[0] && strlen(msg) < sizeof(st.pending)) {
			strcpy(st.pending, msg);
			guest_interrupt();
			return;
		}
		say("ERR busy");
		return;
	}
	if (!st.ready) {
		say("ERR unavailable");
		return;
	}
	logmsg("request %.16s", msg);
	if (!strcmp(msg, "ENROLL")) {
		cmd_enroll();
	} else if (!strcmp(msg, "IDENTIFY")) {
		cmd_identify();
	} else if (!strcmp(msg, "LIST")) {
		cmd_list();
	} else if (!strncmp(msg, "DELETE ", 7)) {
		errno = 0;
		fid = strtoul(msg + 7, &end, 10);
		if (errno || end == msg + 7 || *end || fid > UINT32_MAX)
			say("ERR proto");
		else
			cmd_delete(fid);
	} else {
		say("ERR proto");
	}
}

static void on_callback(const struct event *ev)
{
	const uint32_t code = ev->code, *v = ev->v;
	char msg[sizeof("MATCH ") + 2 * AUTH_TOKEN_SIZE];

	switch (code) {
	case CB_ENROLL:		/* fingerId, groupId, remaining */
		if (st.op != OP_ENROLL || st.answered)
			break;
		if (v[2]) {
			say("STAGE %u", v[2]);
		} else {
			logmsg("enroll finished");
			say("OK %u", v[0]);
			op_end();
		}
		break;
	case CB_ACQUIRED:	/* acquiredInfo, vendorCode */
		if ((st.op == OP_ENROLL || st.op == OP_AUTH) && !st.answered && !st.cancel_sent)
			say("ACQ %d", (int32_t)v[0]);
		if (st.op == OP_GUEST)
			guest_say(st.guest, "TOUCH");
		break;
	case CB_AUTH:		/* fingerId, groupId, token */
		if (st.op == OP_GUEST) {
			if (st.cancel_sent)
				break;	/* too late, the end of the cancellation is on its way */
			logmsg("keyhold: %s", v[0] ? "match" : "no match");
			if (!v[0]) {	/* the HAL keeps scanning */
				guest_say(st.guest, "NOMATCH");
				break;
			}
			if (st.guest && ev->has_token) {
				strcpy(msg, "MATCH ");
				for (int i = 0; i < AUTH_TOKEN_SIZE; i++)
					sprintf(msg + 6 + 2 * i, "%02x", ev->token[i]);
				guest_say(st.guest, msg);
				explicit_bzero(msg, sizeof(msg));
				st.guest->auth = false;
			} else {
				guest_end(st.guest, "token");
			}
			op_end();
			break;
		}
		if (st.op != OP_AUTH || st.answered)
			break;
		logmsg("identify: %s", v[0] ? "match" : "no match");
		say("OK %u", v[0]);
		if (v[0]) {
			op_end();	/* the HAL ends authentication after a match */
		} else {
			st.answered = true;	/* the HAL keeps scanning after a reject: stop it */
			op_cancel();
		}
		break;
	case CB_ERROR:		/* error, vendorCode */
		if (st.op == OP_IDLE)
			break;
		if (v[0] != FPE_CANCELED || !st.answered)
			logmsg("%s: HAL error %u/%d", op_name[st.op], v[0], (int32_t)v[1]);
		if (!st.answered)
			say("ERR %s", error_word(v[0], (int32_t)v[1]));
		if (st.op == OP_STATE)
			answer_state();
		guest_end(st.guest, error_word(v[0], (int32_t)v[1]));
		op_end();
		break;
	case CB_REMOVED:	/* fingerId, groupId, remaining */
		if (st.op == OP_REMOVE && !v[2]) {
			say("OK");
			op_end();
		}
		break;
	case CB_ENUMERATE:	/* fingerId, groupId, remaining */
		if (st.op == OP_STATE) {
			if (v[0] && st.fingers < FINGERS)
				st.finger[st.fingers++] = v[0];
			if (!v[2]) {
				st.known = true;
				answer_state();
				op_end();
			}
			break;
		}
		if (st.op != OP_ENUM)
			break;
		if (v[0] && st.list_len + 12 < sizeof(st.list))
			st.list_len += snprintf(st.list + st.list_len, sizeof(st.list) - st.list_len, " %u", v[0]);
		if (!v[2]) {
			say("OK%s", st.list);
			op_end();
		}
		break;
	default:
		break;
	}
}

/* the HAL is new, or gone */
static void guests_reset(void)
{
	st.known = false;
	st.refresh = false;
	for (struct guest *g = guests; g < guests + GUESTS; g++)
		guest_end(g, "unavailable");
	answer_state();
}

static void on_event(const struct event *ev)
{
	switch (ev->kind) {
	case EV_REGISTERED:
		logmsg("fingerprint HAL registered");
		if ((st.op != OP_IDLE && !st.answered) || st.pending[0])
			say("ERR unavailable");
		st.pending[0] = 0;
		set_wakeup(false);
		st.op = OP_IDLE;
		st.challenge_open = false;
		st.cancel_sent = false;
		st.answered = false;
		st.deadline = 0;
		guests_reset();
		hal_setup(ev->v[0]);
		next();
		break;
	case EV_DIED:
		if (ev->v[0] != st.hal)
			break;
		logmsg("fingerprint HAL died");
		bc(BC_RELEASE, &st.hal, sizeof(st.hal));
		st.hal = 0;
		st.ready = false;
		st.challenge_open = false;
		if ((st.op != OP_IDLE && !st.answered) || st.pending[0])
			say("ERR unavailable");
		st.pending[0] = 0;
		set_wakeup(false);
		st.op = OP_IDLE;
		st.cancel_sent = false;
		st.answered = false;
		st.deadline = 0;
		guests_reset();
		break;
	case EV_CALLBACK:
		on_callback(ev);
		break;
	}
}

/* ------------------------------------------------------------------ main loop */

static int listen_on(const char *path)
{
	struct sockaddr_un addr = { .sun_family = AF_UNIX };
	int fd;

	if (strlen(path) >= sizeof(addr.sun_path)) {
		errno = ENAMETOOLONG;
		return -1;
	}
	strcpy(addr.sun_path, path);
	fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
	if (fd < 0)
		return -1;
	unlink(path);
	if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0 || chmod(path, 0600) < 0 || listen(fd, 2) < 0) {
		close(fd);
		return -1;
	}
	return fd;
}

static void client_gone(void)
{
	close(st.client);
	st.client = -1;
	st.pending[0] = 0;
	if ((st.op == OP_ENROLL || st.op == OP_AUTH) && !st.answered) {
		st.answered = true;
		op_cancel();
	}
}

static void mark_ready(void)
{
	int fd = open(PROP_READY, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);

	if (fd < 0 || write(fd, "true", 4) != 4)
		logmsg("%s: %m", PROP_READY);
	if (fd >= 0)
		close(fd);
}

static bool from_root(int fd)
{
	struct ucred cred;
	socklen_t size = sizeof(cred);

	return getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &size) == 0 && (cred.uid == 0 || cred.uid == geteuid());
}

#ifndef BRIDGE_TEST
static int binder_start(void)
{
	struct flat_binder_object manager = { 0 };
	pthread_t thread;
	struct stat sb;
	void *map;

	bfd = open(BINDER_DEV, O_RDWR | O_CLOEXEC);
	if (bfd < 0 || fstat(bfd, &sb) < 0 || !S_ISCHR(sb.st_mode)) {
		logmsg("%s: %m", BINDER_DEV);
		return 1;
	}
	map = mmap(NULL, MAP_SIZE, PROT_READ, MAP_PRIVATE, bfd, 0);
	if (map == MAP_FAILED) {
		logmsg("mmap binder: %m");
		return 1;
	}
	bmap = (uintptr_t)map;
	if (ioctl(bfd, BINDER_SET_CONTEXT_MGR_EXT, &manager) < 0) {
		logmsg("hwbinder context manager: %m");
		return 1;
	}
	if (pipe2(ev_pipe, O_CLOEXEC) < 0 || pthread_create(&thread, NULL, looper, NULL)) {
		logmsg("looper: %m");
		return 1;
	}
	return 0;
}
#endif

static int serve(const char *sock, const char *guest_sock)
{
	int lfd, gfd;

	umask(077);
	signal(SIGPIPE, SIG_IGN);
	if (binder_start())
		return 1;
	lfd = listen_on(sock);
	gfd = listen_on(guest_sock);
	if (lfd < 0 || gfd < 0) {
		logmsg("socket %s: %m", lfd < 0 ? sock : guest_sock);
		return 1;
	}
	mark_ready();
	logmsg("hwbinder manager ready, socket %s", sock);

	for (;;) {
		struct pollfd p[4 + GUESTS] = {
			{ .fd = ev_pipe[0], .events = POLLIN },
			{ .fd = lfd, .events = POLLIN },
			{ .fd = st.client, .events = POLLIN },	/* poll() leaves out -1 */
			{ .fd = gfd, .events = POLLIN },
		};
		bool timing = st.deadline;
		int n;

		for (int i = 0; i < GUESTS; i++) {
			p[4 + i] = (struct pollfd){ .fd = guests[i].fd, .events = POLLIN };
			timing |= guests[i].auth && st.guest != &guests[i];
		}
		n = poll(p, 4 + GUESTS, timing ? 500 : -1);

		if (n < 0) {
			if (errno == EINTR)
				continue;
			logmsg("poll: %m");
			return 1;
		}
		if (p[0].revents & POLLIN) {
			struct event ev;

			if (read(ev_pipe[0], &ev, sizeof(ev)) == sizeof(ev))
				on_event(&ev);
			explicit_bzero(&ev, sizeof(ev));
		}
		op_timeout();
		/* the current client first: a client that hung up while an operation ended (gatekeeper cleanup) must not
		 * turn the next connection into "ERR busy" */
		if (st.client >= 0 && n > 0 && (p[2].revents & (POLLIN | POLLHUP | POLLERR))) {
			char msg[MSG_MAX];
			ssize_t len = recv(st.client, msg, sizeof(msg) - 1, MSG_DONTWAIT);

			if (len > 0) {
				msg[len] = 0;
				client_command(msg);
			} else if (len == 0 || (errno != EAGAIN && errno != EINTR)) {
				client_gone();
			}
		}
		if (p[1].revents & POLLIN) {
			int c = accept4(lfd, NULL, NULL, SOCK_CLOEXEC);
			char peek;

			if (c >= 0 && st.client >= 0 && !recv(st.client, &peek, 1, MSG_PEEK | MSG_DONTWAIT))
				client_gone();	/* hung up after this poll() */
			if (c >= 0 && !from_root(c)) {
				close(c);
			} else if (c >= 0 && st.client >= 0) {
				send(c, "ERR busy", 8, MSG_NOSIGNAL | MSG_DONTWAIT);
				close(c);
			} else if (c >= 0) {
				st.client = c;
			}
		}
		/* keyhold: those that hung up first, so that the next AUTH finds the sensor free */
		for (int i = 0; n > 0 && i < GUESTS; i++) {
			char msg[MSG_MAX];
			ssize_t len;

			if (p[4 + i].fd < 0 || !(p[4 + i].revents & (POLLIN | POLLHUP | POLLERR)))
				continue;
			len = recv(guests[i].fd, msg, sizeof(msg) - 1, MSG_DONTWAIT);
			if (len > 0) {
				msg[len] = 0;
				guest_command(&guests[i], msg);
			} else if (len == 0 || (errno != EAGAIN && errno != EINTR)) {
				guest_gone(&guests[i]);
			}
		}
		if (n > 0 && (p[3].revents & POLLIN)) {
			int c = accept4(gfd, NULL, NULL, SOCK_CLOEXEC), i = 0;

			while (i < GUESTS && guests[i].fd >= 0)
				i++;
			if (c >= 0 && (i == GUESTS || !from_root(c)))
				close(c);
			else if (c >= 0)
				guests[i].fd = c;
		}
	}
}

/* ------------------------------------------------------------------ test client */

static int client(const char *sock, const char *cmd)
{
	struct sockaddr_un addr = { .sun_family = AF_UNIX };
	char msg[MSG_MAX];
	int fd;

	if (strlen(sock) >= sizeof(addr.sun_path))
		return 2;
	strcpy(addr.sun_path, sock);
	fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
	if (fd < 0 || connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
		perror("connect");
		return 1;
	}
	if (send(fd, cmd, strlen(cmd), MSG_NOSIGNAL) < 0) {
		perror("send");
		return 1;
	}
	const char *env = getenv("CANCEL_AFTER");
	int wait_ms = (env ? atoi(env) : 30) * 1000;
	bool canceled = false;

	for (;;) {
		struct pollfd pfd = { .fd = fd, .events = POLLIN };
		ssize_t len;

		/* a running ENROLL/IDENTIFY waits for a finger: cancel it after CANCEL_AFTER seconds (30) */
		if (poll(&pfd, 1, canceled ? 10000 : wait_ms) == 0) {
			if (canceled) {
				fprintf(stderr, "no answer after CANCEL\n");
				return 1;
			}
			send(fd, "CANCEL", 6, MSG_NOSIGNAL);
			fprintf(stderr, "CANCEL sent\n");
			canceled = true;
		}
		len = recv(fd, msg, sizeof(msg) - 1, MSG_DONTWAIT);
		if (len < 0 && (errno == EAGAIN || errno == EINTR))
			continue;
		if (len <= 0) {
			fprintf(stderr, "connection closed\n");
			return 1;
		}
		msg[len] = 0;
		puts(msg);
		fflush(stdout);
		if (!strncmp(msg, "OK", 2))
			return 0;
		if (!strncmp(msg, "ERR", 3))
			return 1;
	}
}

int main(int argc, char **argv)
{
	setvbuf(stderr, NULL, _IOLBF, 0);
	if (argc >= 2 && !strcmp(argv[1], "serve") && argc <= 4)
		return serve(argc >= 3 ? argv[2] : SOCK_DEFAULT, argc == 4 ? argv[3] : GUEST_SOCK_DEFAULT);
	if (argc == 4 && !strcmp(argv[1], "client"))
		return client(argv[2], argv[3]);
	fprintf(stderr, "usage: %s serve [SOCKET [SOCKET-FOR-KEYHOLD]] | client SOCKET COMMAND\n", argv[0]);
	return 2;
}
