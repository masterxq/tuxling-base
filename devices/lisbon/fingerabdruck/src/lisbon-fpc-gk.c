// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * lisbon-fpc-gk: gatekeeper helper of lisbon-fpc-bridge. Loaded with LD_PRELOAD into a vendor program under the
 * vendor linker; the constructor does the work and ends the process before the program's main() runs.
 * Built with the Debian cross gcc (-nostdlib) and linked against the bionic libc.so/libdl.so of the runtime, so that
 * the library has DT_NEEDED entries on them: the bionic linker runs the constructors of a library's dependencies
 * first, and libc sets up environ, malloc and stdio only in its own constructor. Without these entries the
 * constructor of a preloaded library runs before libc is initialised (getenv() returns NULL and the host program's
 * main() runs instead).
 *
 * LISBON_FPC_GK=token   read the 64-bit HAL challenge from stdin, create a one-time gatekeeper credential with a
 *                       random secret, verify it against the challenge and write the 69-byte hardware
 *                       authentication token to stdout. The credential stays until "delete".
 * LISBON_FPC_GK=delete  delete that credential.
 *
 * The structures are the public Android hardware module ABI (hardware/libhardware: hw_module_t, hw_device_t,
 * gatekeeper_device_t).
 *
 * Additional permission under section 7 of the GNU General Public License, version 3: this file is written to
 * be loaded together with libraries of the device manufacturer that are not free software (the gatekeeper library of the phone and its C library).
 * You may load, run and convey it in that combination; those libraries need not be covered by this license.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define GK_LIBRARY "/vendor/lib64/hw/libMcGatekeeper.so"
#define GK_UID 0x4c53424bu	/* user id of the one-time credential ("LSBK") */
#define AUTH_TOKEN_SIZE 69
#define HW_MODULE_TAG 0x48574d54u
#define HW_DEVICE_TAG 0x48574454u
#define RTLD_NOW 2
#define RTLD_LOCAL 0

/* bionic */
void *dlopen(const char *, int);
void *dlsym(void *, const char *);
const char *dlerror(void);
long read(int, void *, unsigned long);
long write(int, const void *, unsigned long);
long getrandom(void *, unsigned long, unsigned int);
int dprintf(int, const char *, ...);
int strcmp(const char *, const char *);
char *getenv(const char *);
void free(void *);
void _exit(int) __attribute__((noreturn));

struct hw_module;
struct hw_device;
struct hw_module_methods {
	int (*open)(const struct hw_module *, const char *, struct hw_device **);
};
struct hw_module {
	uint32_t tag;
	uint16_t module_version;
	uint16_t hal_version;
	const char *id;
	const char *name;
	const char *author;
	struct hw_module_methods *methods;
};
struct hw_device {
	uint32_t tag;
	uint32_t version;
	struct hw_module *module;
	uint64_t reserved[12];
	int (*close)(struct hw_device *);
};
struct gatekeeper {
	struct hw_device common;
	int (*enroll)(const struct gatekeeper *, uint32_t, const uint8_t *, uint32_t, const uint8_t *, uint32_t,
		      const uint8_t *, uint32_t, uint8_t **, uint32_t *);
	int (*verify)(const struct gatekeeper *, uint32_t, uint64_t, const uint8_t *, uint32_t, const uint8_t *,
		      uint32_t, uint8_t **, uint32_t *, bool *);
	int (*delete_user)(const struct gatekeeper *, uint32_t);
};

static void erase(void *data, size_t size)
{
	volatile uint8_t *p = data;

	while (size--)
		*p++ = 0;
}

static bool read_all(void *buf, size_t size)
{
	uint8_t *p = buf;

	while (size) {
		long n = read(0, p, size);

		if (n <= 0)
			return false;
		p += n;
		size -= n;
	}
	return true;
}

static int issue_token(const struct gatekeeper *gk)
{
	uint8_t secret[32], *handle = NULL, *token = NULL;
	uint32_t handle_size = 0, token_size = 0;
	uint64_t challenge = 0, echoed;
	bool reenroll = false;
	int ret = 1, r;

	if (!read_all(&challenge, sizeof(challenge)) || !challenge ||
	    getrandom(secret, sizeof(secret), 0) != sizeof(secret))
		return 1;
	gk->delete_user(gk, GK_UID);	/* leftover of an interrupted run */
	r = gk->enroll(gk, GK_UID, NULL, 0, NULL, 0, secret, sizeof(secret), &handle, &handle_size);
	if (r || !handle_size) {
		dprintf(2, "lisbon-fpc-gk: enroll %d\n", r);
		goto out;
	}
	r = gk->verify(gk, GK_UID, challenge, handle, handle_size, secret, sizeof(secret), &token, &token_size,
		       &reenroll);
	if (r || !token || token_size != AUTH_TOKEN_SIZE) {
		dprintf(2, "lisbon-fpc-gk: verify %d (size %u)\n", r, token_size);
		goto out;
	}
	__builtin_memcpy(&echoed, token + 1, sizeof(echoed));
	if (echoed != challenge) {
		dprintf(2, "lisbon-fpc-gk: challenge mismatch\n");
		goto out;
	}
	if (write(1, token, token_size) == (long)token_size)
		ret = 0;
out:
	erase(secret, sizeof(secret));
	if (token) {
		erase(token, token_size);
		free(token);
	}
	free(handle);
	return ret;
}

__attribute__((constructor))
static void lisbon_fpc_gk(void)
{
	const char *mode = getenv("LISBON_FPC_GK");
	struct hw_device *hw = NULL;
	struct hw_module *module;
	struct gatekeeper *gk;
	int status = 1;
	void *lib;

	if (!mode) {
		/* never fall through to the host program (it would reset the sensor) */
		dprintf(2, "lisbon-fpc-gk: LISBON_FPC_GK not set\n");
		_exit(2);
	}
	lib = dlopen(GK_LIBRARY, RTLD_NOW | RTLD_LOCAL);
	if (!lib) {
		dprintf(2, "lisbon-fpc-gk: %s\n", dlerror());
		_exit(1);
	}
	module = dlsym(lib, "HMI");
	if (!module || module->tag != HW_MODULE_TAG || strcmp(module->id, "gatekeeper") || !module->methods ||
	    !module->methods->open || module->methods->open(module, "gatekeeper", &hw) || !hw ||
	    (hw->tag != HW_DEVICE_TAG && hw->tag != module->tag)) {
		dprintf(2, "lisbon-fpc-gk: no gatekeeper device\n");
		_exit(1);
	}
	gk = (struct gatekeeper *)hw;
	if (gk->enroll && gk->verify && gk->delete_user) {
		if (!strcmp(mode, "token"))
			status = issue_token(gk);
		else if (!strcmp(mode, "delete"))
			status = gk->delete_user(gk, GK_UID) ? 1 : 0;
	}
	if (hw->close)
		hw->close(hw);
	_exit(status);
}
