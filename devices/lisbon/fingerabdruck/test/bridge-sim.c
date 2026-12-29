// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * bridge-sim: lisbon-fpc-bridge over a simulated HAL, for tests on a PC. The real program, only the binder calls and the
 * gatekeeper are replaced.
 *
 *   bridge-sim SOCKET SOCKET-FOR-KEYHOLD CONTROL-SOCKET
 *
 * Control: connect (stream), one line, one line back.
 *   touch | miss | match FINGER [TOKEN]    what the sensor sees; "error idle" while nobody waits for a finger
 *   stage                                  one step of an enrollment; the last one registers a finger
 *   die | register                         the HAL goes away, comes (it is there at the start)
 *   cancel MS                              how long the HAL takes to confirm a cancellation
 *   state                                  idle | auth CHALLENGE | enroll, then fingers=N faults=N. A fault is a call
 *                                          the real HAL could not serve: two operations at a time
 */
#define BRIDGE_TEST
#define main bridge_main
#include "../src/lisbon-fpc-bridge.c"
#undef main

enum mode { IDLE, AUTH, ENROLLING };
static struct {
	pthread_mutex_t lock;
	enum mode mode;
	uint64_t challenge, authenticator;
	uint32_t finger[FINGERS], fingers, last;
	int stages, faults, cancel_ms;
	bool cancelling, dead;
	uint32_t handle;
} sim = { .lock = PTHREAD_MUTEX_INITIALIZER, .authenticator = 4242, .handle = 1 };

static void callback(uint32_t code, uint32_t a, uint32_t b, uint32_t c, const uint8_t *token)
{
	struct event ev = { .kind = EV_CALLBACK, .code = code, .v = { a, b, c }, .has_token = token };

	if (token)
		memcpy(ev.token, token, sizeof(ev.token));
	post(&ev);
}

static void *cancelled(void *unused)
{
	(void)unused;
	usleep(sim.cancel_ms * 1000);
	pthread_mutex_lock(&sim.lock);
	sim.mode = IDLE;
	sim.cancelling = false;
	callback(CB_ERROR, FPE_CANCELED, 0, 0, NULL);
	pthread_mutex_unlock(&sim.lock);
	return NULL;
}

static int hal_call(uint32_t code, const void *args, size_t argsize, const binder_size_t *offs, size_t noffs,
		    binder_size_t buffers, void *result, size_t rsize)
{
	uint64_t value = 0;	/* status 0 */
	uint32_t a[3] = { 0 };
	pthread_t thread;

	(void)offs; (void)noffs; (void)buffers;
	if (!st.hal || sim.dead) {
		errno = ENODEV;
		return -1;
	}
	pthread_mutex_lock(&sim.lock);
	switch (code) {
	case FP_SET_NOTIFY:
	case FP_PRE_ENROLL:
		value = 99;
		break;
	case FP_AUTH_ID:
		value = sim.authenticator;
		break;
	case FP_AUTHENTICATE:
	case FP_ENROLL:
	case FP_ENUMERATE:
	case FP_REMOVE:
		if (sim.mode != IDLE) {
			logmsg("sim: method %u during %d", code, sim.mode);
			sim.faults++;
			value = 16;
			break;
		}
		if (argsize)
			memcpy(a, args, argsize < sizeof(a) ? argsize : sizeof(a));
		if (code == FP_AUTHENTICATE) {
			sim.mode = AUTH;
			memcpy(&sim.challenge, args, sizeof(sim.challenge));
		} else if (code == FP_ENROLL) {
			sim.mode = ENROLLING;
			sim.stages = 3;
		} else if (code == FP_ENUMERATE) {
			for (uint32_t i = 0; i < sim.fingers; i++)
				callback(CB_ENUMERATE, sim.finger[i], GROUP, sim.fingers - 1 - i, NULL);
			if (!sim.fingers)
				callback(CB_ENUMERATE, 0, GROUP, 0, NULL);
		} else {
			uint32_t left = 0;

			for (uint32_t i = 0; i < sim.fingers; i++) {
				if (a[1] && sim.finger[i] != a[1])
					sim.finger[left++] = sim.finger[i];
			}
			sim.fingers = left;
			callback(CB_REMOVED, a[1], GROUP, 0, NULL);
		}
		break;
	case FP_CANCEL:
		if (sim.mode != IDLE && !sim.cancelling) {
			sim.cancelling = true;
			pthread_create(&thread, NULL, cancelled, NULL);
			pthread_detach(thread);
		}
		break;
	default:
		break;
	}
	pthread_mutex_unlock(&sim.lock);
	if (rsize)
		memcpy(result, &value, rsize < sizeof(value) ? rsize : sizeof(value));
	return 0;
}

static int gatekeeper(const char *mode, uint64_t challenge, uint8_t token[AUTH_TOKEN_SIZE])
{
	(void)mode;
	(void)challenge;
	if (token)
		memset(token, 1, AUTH_TOKEN_SIZE);
	return 0;
}

static const char *command(char *line)
{
	static char out[128];
	uint8_t token[AUTH_TOKEN_SIZE] = { 0 };
	char *word = strtok(line, " \n"), *arg = strtok(NULL, " \n"), *hex = strtok(NULL, " \n");
	struct event ev = { 0 };
	bool open = sim.mode != IDLE && !sim.cancelling;

	if (!word)
		return "error";
	if (!strcmp(word, "touch") || !strcmp(word, "miss") || !strcmp(word, "match")) {
		if (!open || sim.mode != AUTH)
			return "error idle";
		callback(CB_ACQUIRED, 0, 0, 0, NULL);
		if (!strcmp(word, "miss"))
			callback(CB_AUTH, 0, GROUP, 0, NULL);
		if (!strcmp(word, "match")) {
			for (int i = 0; hex && i < AUTH_TOKEN_SIZE; i++)
				sscanf(hex + 2 * i, "%2hhx", &token[i]);
			sim.mode = IDLE;
			callback(CB_AUTH, arg ? strtoul(arg, NULL, 10) : 1, GROUP, 0, token);
		}
	} else if (!strcmp(word, "stage")) {
		if (!open || sim.mode != ENROLLING)
			return "error idle";
		callback(CB_ACQUIRED, 0, 0, 0, NULL);
		if (!--sim.stages) {
			sim.finger[sim.fingers++] = ++sim.last;
			sim.authenticator++;
			sim.mode = IDLE;
		}
		callback(CB_ENROLL, sim.last, GROUP, sim.stages, NULL);
	} else if (!strcmp(word, "die")) {
		sim.dead = true;
		sim.mode = IDLE;
		ev.kind = EV_DIED;
		ev.v[0] = sim.handle;
		post(&ev);
	} else if (!strcmp(word, "register")) {
		if (!sim.dead)
			return "ok";
		sim.dead = false;
		ev.kind = EV_REGISTERED;
		ev.v[0] = ++sim.handle;
		post(&ev);
	} else if (!strcmp(word, "cancel") && arg) {
		sim.cancel_ms = atoi(arg);
	} else if (!strcmp(word, "state")) {
		if (sim.mode == AUTH)
			snprintf(out, sizeof(out), "auth %llu ", (unsigned long long)sim.challenge);
		else
			strcpy(out, sim.mode ? "enroll " : "idle ");
		snprintf(out + strlen(out), 64, "fingers=%u faults=%d", sim.fingers, sim.faults);
		return out;
	} else {
		return "error unknown";
	}
	return "ok";
}

static void *control(void *path)
{
	struct sockaddr_un addr = { .sun_family = AF_UNIX };
	int lfd = socket(AF_UNIX, SOCK_STREAM, 0);

	strncpy(addr.sun_path, path, sizeof(addr.sun_path) - 1);
	unlink(path);
	if (bind(lfd, (struct sockaddr *)&addr, sizeof(addr)) || listen(lfd, 8))
		exit(1);
	for (;;) {
		int fd = accept(lfd, NULL, NULL);
		char line[512];
		ssize_t n = read(fd, line, sizeof(line) - 1);

		if (n > 0) {
			line[n] = 0;
			pthread_mutex_lock(&sim.lock);
			dprintf(fd, "%s\n", command(line));
			pthread_mutex_unlock(&sim.lock);
		}
		close(fd);
	}
	return NULL;
}

static char *control_path;

static int binder_start(void)
{
	struct event ev = { .kind = EV_REGISTERED, .v = { 1 } };
	pthread_t thread;

	/* only where the real one tries things that need the binder device */
	bfd = -1;
	if (pipe2(ev_pipe, O_CLOEXEC) < 0 || pthread_create(&thread, NULL, control, control_path))
		return 1;
	post(&ev);
	return 0;
}

int main(int argc, char **argv)
{
	setvbuf(stderr, NULL, _IOLBF, 0);
	if (argc != 4)
		return 2;
	control_path = argv[3];
	return serve(argv[1], argv[2]);
}
