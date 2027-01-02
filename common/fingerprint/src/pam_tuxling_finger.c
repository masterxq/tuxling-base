// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * pam_tuxling_finger: rules for the fingerprint of the phone, stacked around pam_fprintd (docs/fingerabdruck.md).
 * The module never talks to fprintd; pam_fprintd does that in the same stack.
 *
 * Settings (static, root only): defaults in /usr/share/tuxling/default/tuxling-fingerprint, then
 * /etc/tuxling/fingerprint.conf (a key there overrides the default), KEY=VALUE lines, '#' starts a comment.
 *   ADMIN=yes|no            fingerprint also for administrator commands (sudo); default no
 *   PIN_AFTER_HOURS=<n>     the fingerprint needs a PIN entry within the last n hours; 0 = off (default)
 * Questions of polkit take the finger beside the PIN (keyhold-finger), with the rules of the lock screen.
 * The fingerprint works only after the PIN was entered once since the start of the session.
 *
 * Module arguments (one per line):
 *   rules      the fingerprint is allowed (PAM_SUCCESS); otherwise an info message says why and the module returns
 *              PAM_AUTHINFO_UNAVAIL, which makes the screen locker leave the fingerprint off until it is unlocked.
 *   exhausted  reached after pam_fprintd used up its tries: info message, PAM_AUTHINFO_UNAVAIL.
 *   not-ready
 *              reached when pam_fprintd reported itself unavailable: info message (no fingerprint enrolled, or the
 *              reader is not ready), PAM_AUTHINFO_UNAVAIL.
 *   admin      in common-auth before pam_fprintd: PAM_SUCCESS for the services sudo and sudo-i when ADMIN=yes
 *              and the rules allow the fingerprint, otherwise PAM_IGNORE (the stack skips pam_fprintd).
 *   pin        in common-auth after pam_unix (reached only on success): for the screen locker's service "kde" it
 *              records the PIN entry (/run/user/<uid>/tuxling-fingerprint-pin, its mtime).
 *
 * The info message before PAM_AUTHINFO_UNAVAIL is the last message of the stack; the lock screen shows it as the
 * reason why the fingerprint does not unlock.
 *
 * The record of the PIN entry lives in the runtime directory of the user, which the screen locker (running as that
 * user) writes. Whoever can write there runs code in the session already; the record only lifts the rule "PIN after
 * the start", a finger is still needed.
 */
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pwd.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <syslog.h>
#include <time.h>
#include <unistd.h>

#include <security/pam_ext.h>
#include <security/pam_modules.h>
#include <systemd/sd-bus.h>

static const char *const conf_files[] = {
	"/usr/share/tuxling/default/tuxling-fingerprint",
	"/etc/tuxling/fingerprint.conf",
};
#define PIN_RECORD "tuxling-fingerprint-pin"

struct conf {
	bool admin;
	int pin_hours;
};

enum text { T_TOO_MANY, T_PIN_AFTER_START, T_PIN_AFTER_HOUR, T_PIN_AFTER_HOURS, T_NO_PRINTS, T_NOT_READY };

static bool german(void)
{
	static const char *const vars[] = { "LANGUAGE", "LC_ALL", "LC_MESSAGES", "LANG" };

	for (size_t i = 0; i < sizeof(vars) / sizeof(vars[0]); i++) {
		const char *v = getenv(vars[i]);

		if (v && *v)
			return !strncmp(v, "de", 2);
	}
	return false;
}

static const char *text(enum text t)
{
	/* T_PIN_AFTER_HOURS takes one number */
	static const char *const de[] = {
		[T_TOO_MANY] = "Finger zu oft nicht erkannt, jetzt ist die PIN nötig.",
		[T_PIN_AFTER_START] = "Nach einem Neustart ist zuerst die PIN nötig.",
		[T_PIN_AFTER_HOUR] = "Nach einer Stunde ohne PIN ist die PIN wieder nötig.",
		[T_PIN_AFTER_HOURS] = "Nach %d Stunden ohne PIN ist die PIN wieder nötig.",
		[T_NO_PRINTS] = "Kein Fingerabdruck registriert.",
		[T_NOT_READY] = "Der Fingerabdrucksensor ist nicht bereit.",
	};
	static const char *const en[] = {
		[T_TOO_MANY] = "Finger not recognized too many times, the PIN is needed now.",
		[T_PIN_AFTER_START] = "After a restart the PIN is needed first.",
		[T_PIN_AFTER_HOUR] = "After an hour without the PIN the PIN is needed again.",
		[T_PIN_AFTER_HOURS] = "After %d hours without the PIN the PIN is needed again.",
		[T_NO_PRINTS] = "No fingerprint enrolled.",
		[T_NOT_READY] = "The fingerprint reader is not ready.",
	};

	return german() ? de[t] : en[t];
}

static void read_conf_file(pam_handle_t *pamh, const char *name, struct conf *c)
{
	char line[256];
	FILE *f;

	f = fopen(name, "re");
	if (!f) {
		if (errno != ENOENT)
			pam_syslog(pamh, LOG_WARNING, "%s: %m", name);
		return;
	}
	while (fgets(line, sizeof(line), f)) {
		char *k = line, *v, *end;

		k += strspn(k, " \t");
		v = strchr(k, '=');
		if (*k == '#' || !v)
			continue;
		*v++ = 0;
		v[strcspn(v, " \t\r\n#")] = 0;
		if (!strcmp(k, "ADMIN")) {
			c->admin = !strcmp(v, "yes");
		} else if (!strcmp(k, "PIN_AFTER_HOURS")) {
			long n = strtol(v, &end, 10);

			if (*end || end == v || n < 0 || n > 24 * 365)
				pam_syslog(pamh, LOG_WARNING, "%s: PIN_AFTER_HOURS=%s ignored", name, v);
			else
				c->pin_hours = (int)n;
		}
	}
	fclose(f);
}

static void read_conf(pam_handle_t *pamh, struct conf *c)
{
	c->admin = false;
	c->pin_hours = 0;
	for (size_t i = 0; i < sizeof(conf_files) / sizeof(conf_files[0]); i++)
		read_conf_file(pamh, conf_files[i], c);
}

static int record_path(pam_handle_t *pamh, char *buf, size_t size, uid_t *uid)
{
	const char *user = NULL;
	struct passwd *pw;

	if (pam_get_user(pamh, &user, NULL) != PAM_SUCCESS || !user)
		return -1;
	pw = getpwnam(user);
	if (!pw)
		return -1;
	if (uid)
		*uid = pw->pw_uid;
	if ((size_t)snprintf(buf, size, "/run/user/%u/" PIN_RECORD, (unsigned int)pw->pw_uid) >= size)
		return -1;
	return 0;
}

/*
 * Why pam_fprintd is unavailable: no fingerprint of the user on any reader of fprintd, or anything else (no reader,
 * reader busy or failing, fprintd not answering). Asks fprintd the same way pam_fprintd does.
 */
static enum text not_ready_reason(pam_handle_t *pamh)
{
	static const char *const service = "net.reactivated.Fprint";
	sd_bus *bus = NULL;
	sd_bus_message *devices = NULL;
	enum text why = T_NOT_READY;
	const char *user = NULL, *path;
	int found = 0, without_prints = 0, r;

	if (pam_get_user(pamh, &user, NULL) != PAM_SUCCESS || !user)
		return T_NOT_READY;
	if (sd_bus_open_system(&bus) < 0)
		return T_NOT_READY;
	sd_bus_set_method_call_timeout(bus, 3 * 1000 * 1000);
	r = sd_bus_call_method(bus, service, "/net/reactivated/Fprint/Manager", "net.reactivated.Fprint.Manager",
			       "GetDevices", NULL, &devices, "");
	if (r < 0 || sd_bus_message_enter_container(devices, 'a', "o") < 0)
		goto out;
	while (sd_bus_message_read(devices, "o", &path) > 0) {
		sd_bus_error error = SD_BUS_ERROR_NULL;
		sd_bus_message *fingers = NULL;

		found++;
		r = sd_bus_call_method(bus, service, path, "net.reactivated.Fprint.Device", "ListEnrolledFingers",
				       &error, &fingers, "s", user);
		if (r < 0 && sd_bus_error_has_name(&error, "net.reactivated.Fprint.Error.NoEnrolledPrints"))
			without_prints++;
		sd_bus_error_free(&error);
		sd_bus_message_unref(fingers);
	}
	if (found > 0 && without_prints == found)
		why = T_NO_PRINTS;
out:
	sd_bus_message_unref(devices);
	sd_bus_flush_close_unref(bus);
	return why;
}

/* 0: fingerprint allowed; otherwise -1 and the text that says why not */
static int allowed(pam_handle_t *pamh, const struct conf *c, enum text *why)
{
	char path[PATH_MAX];
	struct stat st;
	struct timespec now;

	if (record_path(pamh, path, sizeof(path), NULL) < 0 || lstat(path, &st) < 0 || !S_ISREG(st.st_mode)) {
		*why = T_PIN_AFTER_START;
		return -1;
	}
	if (c->pin_hours > 0) {
		clock_gettime(CLOCK_REALTIME, &now);
		if (now.tv_sec - st.st_mtime > (time_t)c->pin_hours * 3600) {
			*why = T_PIN_AFTER_HOURS;
			return -1;
		}
	}
	return 0;
}

static void record_pin(pam_handle_t *pamh)
{
	char path[PATH_MAX];
	uid_t uid;
	int fd;

	if (record_path(pamh, path, sizeof(path), &uid) < 0)
		return;
	/* only the user itself writes its record (the screen locker runs as the user) */
	if (geteuid() != uid)
		return;
	fd = open(path, O_WRONLY | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
	if (fd < 0) {
		if (errno != ENOENT)
			pam_syslog(pamh, LOG_WARNING, "%s: %m", path);
		return;
	}
	if (futimens(fd, NULL) < 0)
		pam_syslog(pamh, LOG_WARNING, "%s: %m", path);
	close(fd);
}

static bool service_is(pam_handle_t *pamh, const char *const *names)
{
	const char *service = NULL;

	if (pam_get_item(pamh, PAM_SERVICE, (const void **)&service) != PAM_SUCCESS || !service)
		return false;
	for (; *names; names++)
		if (!strcmp(service, *names))
			return true;
	return false;
}

PAM_EXTERN int pam_sm_authenticate(pam_handle_t *pamh, int flags, int argc, const char **argv)
{
	static const char *const admin_services[] = { "sudo", "sudo-i", NULL };
	static const char *const lock_screen[] = { "kde", NULL };
	struct conf c;
	enum text why;

	(void)flags;
	if (argc != 1) {
		pam_syslog(pamh, LOG_ERR, "one argument expected: rules, exhausted, not-ready, admin or pin");
		return PAM_SERVICE_ERR;
	}
	read_conf(pamh, &c);

	if (!strcmp(argv[0], "rules")) {
		if (allowed(pamh, &c, &why) < 0) {
			if (why == T_PIN_AFTER_HOURS && c.pin_hours == 1)
				pam_info(pamh, "%s", text(T_PIN_AFTER_HOUR));
			else if (why == T_PIN_AFTER_HOURS)
				pam_info(pamh, text(why), c.pin_hours);
			else
				pam_info(pamh, "%s", text(why));
			return PAM_AUTHINFO_UNAVAIL;
		}
		return PAM_SUCCESS;
	}
	if (!strcmp(argv[0], "exhausted")) {
		pam_syslog(pamh, LOG_NOTICE, "fingerprint tries used up, only the PIN unlocks now");
		pam_info(pamh, "%s", text(T_TOO_MANY));
		return PAM_AUTHINFO_UNAVAIL;
	}
	if (!strcmp(argv[0], "not-ready")) {
		pam_info(pamh, "%s", text(not_ready_reason(pamh)));
		return PAM_AUTHINFO_UNAVAIL;
	}
	if (!strcmp(argv[0], "admin")) {
		if (c.admin && service_is(pamh, admin_services) && allowed(pamh, &c, &why) == 0)
			return PAM_SUCCESS;
		return PAM_IGNORE;
	}
	if (!strcmp(argv[0], "pin")) {
		if (service_is(pamh, lock_screen))
			record_pin(pamh);
		return PAM_IGNORE;
	}
	pam_syslog(pamh, LOG_ERR, "unknown argument %s", argv[0]);
	return PAM_SERVICE_ERR;
}

PAM_EXTERN int pam_sm_setcred(pam_handle_t *pamh, int flags, int argc, const char **argv)
{
	(void)pamh;
	(void)flags;
	(void)argc;
	(void)argv;
	return PAM_IGNORE;
}
