// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * lisbon-gatekeeper: Gatekeeper of the TEE behind a socket, for the backend android-tee of keyhold (its
 * docs/android-tee.md has the messages). A program for the bionic linker of the runtime root: the library of the
 * manufacturer is one for the C library of Android. lisbon-gatekeeper@.service starts it with the connection as
 * standard input and output.
 *
 * Enrolments and failure counts are in the secure store of the TEE (Store_0.tf, written by its daemon in place, so a full
 * disk does no harm). The library also writes a file with sealed records at every check, and calls a right PIN wrong when
 * it cannot. Nothing depends on what is in it, so the unit puts it in memory.
 *
 * Built with -nostdlib and linked against placeholders of libc.so and libdl.so, see device_build in package.sh.
 *
 * Additional permission under section 7 of the GNU General Public License, version 3: this file is written to
 * be loaded together with libraries of the device manufacturer that are not free software (the gatekeeper library of the phone and its C library).
 * You may load, run and convey it in that combination; those libraries need not be covered by this license.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define GK_LIBRARY "/vendor/lib64/hw/libMcGatekeeper.so"
#define FAULT (-3)		/* as the library says it; -1 is a refusal */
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
int dprintf(int, const char *, ...);
int strcmp(const char *, const char *);
void *memcpy(void *, const void *, unsigned long);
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

enum { ENROLL = 1, VERIFY, DELETE };

static struct {
	uint32_t command, user;
	uint64_t challenge;
	uint32_t password_size, handle_size;
	uint8_t data[1024];	/* password, handle */
} request;

static void erase(void *data, size_t size)
{
	volatile uint8_t *p = data;

	while (size--)
		*p++ = 0;
}

static bool answer(int32_t code, const uint8_t *data, uint32_t size)
{
	uint8_t out[1024];
	bool good;

	if (size > sizeof(out) - sizeof(code)) {
		code = FAULT;
		size = 0;
	}
	memcpy(out, &code, sizeof(code));
	if (size)
		memcpy(out + sizeof(code), data, size);
	good = write(1, out, sizeof(code) + size) == (long)(sizeof(code) + size);
	erase(out, sizeof(out));
	return good;
}

static int serve(const struct gatekeeper *gk)
{
	const size_t head = offsetof(__typeof__(request), data);
	long got;

	/* one request is one packet */
	while ((got = read(0, &request, sizeof(request))) > 0) {
		uint8_t *result = NULL;
		const uint8_t *handle;
		uint32_t size = 0;
		bool again = false, good;
		int code;

		if ((size_t)got < head || request.password_size > 512 || request.handle_size > 512 ||
		    (size_t)got != head + request.password_size + request.handle_size)
			return 1;
		handle = request.data + request.password_size;
		switch (request.command) {
		case ENROLL:
			code = gk->enroll(gk, request.user, NULL, 0, NULL, 0, request.data, request.password_size,
					  &result, &size);
			break;
		case VERIFY:
			code = gk->verify(gk, request.user, request.challenge, handle, request.handle_size, request.data,
					  request.password_size, &result, &size, &again);
			break;
		case DELETE:
			code = gk->delete_user(gk, request.user);
			break;
		default:
			return 1;
		}
		erase(&request, sizeof(request));
		good = answer(code, result, code == 0 && result ? size : 0);
		if (result) {
			erase(result, size);
			free(result);
		}
		if (!good)
			return 1;
	}
	return 0;
}

void _start(void) __attribute__((noreturn));
void _start(void)
{
	struct hw_device *hw = NULL;
	struct hw_module *module;
	struct gatekeeper *gk;
	int status = 1;
	void *lib;

	lib = dlopen(GK_LIBRARY, RTLD_NOW | RTLD_LOCAL);
	if (!lib) {
		dprintf(2, "<3>%s\n", dlerror());
		_exit(1);
	}
	module = dlsym(lib, "HMI");
	if (!module || module->tag != HW_MODULE_TAG || strcmp(module->id, "gatekeeper") || !module->methods ||
	    !module->methods->open || module->methods->open(module, "gatekeeper", &hw) || !hw ||
	    (hw->tag != HW_DEVICE_TAG && hw->tag != module->tag)) {
		dprintf(2, "<3>no gatekeeper device\n");
		_exit(1);
	}
	gk = (struct gatekeeper *)hw;
	if (gk->enroll && gk->verify && gk->delete_user)
		status = serve(gk);
	if (hw->close)
		hw->close(hw);
	_exit(status);
}
