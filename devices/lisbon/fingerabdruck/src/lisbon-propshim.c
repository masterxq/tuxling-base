// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * lisbon-propshim: stand-in for Android system properties, the Android log and the wake lock API, so that
 * vendor programs run under bionic in a chroot without Android init, property service and logd.
 *
 * Built from this file:
 *   liblisbon-propshim.so   LD_PRELOAD: property_get/property_set (libcutils), __system_property_get/set/find/
 *                           read_callback/foreach (libc), __android_log_print/__android_log_buf_print/
 *                           __android_log_write (liblog) -> stderr
 *   libhardware_legacy.so   (-DLISBON_WAKELOCK) acquire_wake_lock/release_wake_lock: no-ops (return 0)
 *
 * Properties are files /run/lisbon-props/<name> (one value, at most 91 characters).
 * No libc: only arm64 system calls (openat 56, close 57, getdents64 61, read 63, write 64, mkdirat 34).
 *
 * Additional permission under section 7 of the GNU General Public License, version 3: this file is written to
 * be loaded together with libraries of the device manufacturer that are not free software (the fingerprint and trusted execution programs and libraries of the phone and their C library).
 * You may load, run and convey it in that combination; those libraries need not be covered by this license.
 */
#define AT_FDCWD (-100)
#define PROPDIR "/run/lisbon-props/"
#define PROP_VALUE_MAX 92
#define PROP_NAME_MAX 128

typedef __builtin_va_list va_list;
#define va_start(v, l) __builtin_va_start(v, l)
#define va_end(v) __builtin_va_end(v)
#define va_arg(v, l) __builtin_va_arg(v, l)
#define EXPORT __attribute__((visibility("default")))

static __attribute__((unused)) long sc(long n, long a, long b, long c, long d)
{
	register long x8 __asm__("x8") = n;
	register long x0 __asm__("x0") = a;
	register long x1 __asm__("x1") = b;
	register long x2 __asm__("x2") = c;
	register long x3 __asm__("x3") = d;
	__asm__ volatile("svc 0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2), "r"(x3) : "memory");
	return x0;
}

static __attribute__((unused)) int slen(const char *s)
{
	int n = 0;

	while (s && s[n])
		n++;
	return n;
}

#ifdef LISBON_WAKELOCK
EXPORT int acquire_wake_lock(int lock, const char *id)
{
	(void)lock; (void)id;
	return 0;
}

EXPORT int release_wake_lock(const char *id)
{
	(void)id;
	return 0;
}
#else

static void mkpath(char *p, const char *key)
{
	const char *d = PROPDIR;
	int i = 0, j = 0;

	while (d[i]) {
		p[i] = d[i];
		i++;
	}
	/* no path separators in names */
	while (key && key[j] && i < 250) {
		p[i++] = key[j] == '/' ? '_' : key[j];
		j++;
	}
	p[i] = 0;
}

/* value of <key> into value (PROP_VALUE_MAX), length or -1 if not set */
static int prop_read(const char *key, char *value)
{
	char p[256];
	long fd, n = -1;

	value[0] = 0;
	mkpath(p, key);
	fd = sc(56, AT_FDCWD, (long)p, 0, 0);
	if (fd < 0)
		return -1;
	n = sc(63, fd, (long)value, PROP_VALUE_MAX - 1, 0);
	sc(57, fd, 0, 0, 0);
	if (n < 0)
		n = 0;
	while (n > 0 && (value[n - 1] == '\n' || value[n - 1] == '\r'))
		n--;
	value[n] = 0;
	return (int)n;
}

static int prop_write(const char *key, const char *value)
{
	char p[256];
	long fd;
	int n = slen(value);

	if (n > PROP_VALUE_MAX - 1)
		n = PROP_VALUE_MAX - 1;
	sc(34, AT_FDCWD, (long)PROPDIR, 0755, 0);
	mkpath(p, key);
	fd = sc(56, AT_FDCWD, (long)p, 01101 /* O_WRONLY|O_CREAT|O_TRUNC */, 0644);
	if (fd < 0)
		return -1;
	sc(64, fd, (long)value, n, 0);
	sc(57, fd, 0, 0, 0);
	return 0;
}

/* ---- libcutils ---- */
EXPORT int property_get(const char *key, char *value, const char *def)
{
	int n = prop_read(key, value), i;

	if (n > 0)
		return n;
	n = slen(def);
	if (n > PROP_VALUE_MAX - 1)
		n = PROP_VALUE_MAX - 1;
	for (i = 0; i < n; i++)
		value[i] = def[i];
	value[n] = 0;
	return n;
}

EXPORT int property_set(const char *key, const char *value)
{
	return prop_write(key, value ? value : "");
}

/* ---- bionic system properties ---- */
struct prop_info {
	char name[PROP_NAME_MAX];
};
static struct prop_info slots[64];
static int nslots;

EXPORT int __system_property_get(const char *name, char *value)
{
	int n = prop_read(name, value);

	return n < 0 ? 0 : n;
}

EXPORT int __system_property_set(const char *name, const char *value)
{
	return prop_write(name, value ? value : "");
}

EXPORT const struct prop_info *__system_property_find(const char *name)
{
	char v[PROP_VALUE_MAX];
	int i, j, n = slen(name);

	if (n >= PROP_NAME_MAX || prop_read(name, v) < 0)
		return 0;
	for (i = 0; i < nslots; i++) {
		for (j = 0; j <= n && slots[i].name[j] == name[j]; j++)
			;
		if (j > n)
			return &slots[i];
	}
	i = nslots < 64 ? nslots++ : 63;	/* full: reuse the last slot */
	for (j = 0; j <= n; j++)
		slots[i].name[j] = name[j];
	return &slots[i];
}

EXPORT void __system_property_read_callback(const struct prop_info *pi,
	void (*cb)(void *cookie, const char *name, const char *value, unsigned int serial), void *cookie)
{
	char v[PROP_VALUE_MAX];

	if (!pi || !cb)
		return;
	prop_read(pi->name, v);
	cb(cookie, pi->name, v, 0);
}

EXPORT int __system_property_foreach(void (*fn)(const struct prop_info *pi, void *cookie), void *cookie)
{
	char buf[2048];
	long fd, n, off;

	if (!fn)
		return -1;
	fd = sc(56, AT_FDCWD, (long)PROPDIR, 0200000 /* O_DIRECTORY */, 0);
	if (fd < 0)
		return 0;
	while ((n = sc(61, fd, (long)buf, sizeof(buf), 0)) > 0) {
		for (off = 0; off < n;) {
			unsigned short reclen = *(unsigned short *)(buf + off + 16);
			const char *nm = buf + off + 19;
			const struct prop_info *pi;

			off += reclen;
			if (nm[0] == '.')
				continue;
			pi = __system_property_find(nm);
			if (pi)
				fn(pi, cookie);
		}
	}
	sc(57, fd, 0, 0, 0);
	return 0;
}

/* ---- liblog -> stderr (minimal printf: %s %d %i %u %x %X %p %c %%, flags/width/l/z/h skipped) ---- */
static void outc(char *b, int *n, char c)
{
	if (*n < 1000)
		b[(*n)++] = c;
}

static void outnum(char *b, int *n, unsigned long v, int base, int neg)
{
	char t[24];
	int i = 0;

	if (neg)
		outc(b, n, '-');
	do {
		int d = v % base;

		t[i++] = d < 10 ? '0' + d : 'a' + d - 10;
		v /= base;
	} while (v && i < 24);
	while (i)
		outc(b, n, t[--i]);
}

static int vlog(int prio, const char *tag, const char *fmt, va_list ap)
{
	static const char lv[] = "??VDIWEFS";
	char b[1024];
	int n = 0, lng;
	const char *s;

	outc(b, &n, prio >= 0 && prio < 9 ? lv[prio] : '?');
	outc(b, &n, ' ');
	for (s = tag; s && *s; s++)
		outc(b, &n, *s);
	outc(b, &n, ':');
	outc(b, &n, ' ');
	for (; fmt && *fmt; fmt++) {
		if (*fmt != '%') {
			outc(b, &n, *fmt);
			continue;
		}
		fmt++;
		lng = 0;
		while (*fmt == '-' || *fmt == '+' || *fmt == ' ' || *fmt == '.' || *fmt == '#' ||
		       (*fmt >= '0' && *fmt <= '9'))
			fmt++;
		while (*fmt == 'l' || *fmt == 'z' || *fmt == 'h' || *fmt == 'j' || *fmt == 't') {
			if (*fmt != 'h')
				lng = 1;
			fmt++;
		}
		switch (*fmt) {
		case 's': {
			const char *a = va_arg(ap, const char *);

			if (!a)
				a = "(null)";
			while (*a)
				outc(b, &n, *a++);
			break;
		}
		case 'd': case 'i': {
			long v = lng ? va_arg(ap, long) : va_arg(ap, int);

			outnum(b, &n, v < 0 ? -(unsigned long)v : (unsigned long)v, 10, v < 0);
			break;
		}
		case 'u':
			outnum(b, &n, lng ? va_arg(ap, unsigned long) : va_arg(ap, unsigned int), 10, 0);
			break;
		case 'x': case 'X':
			outnum(b, &n, lng ? va_arg(ap, unsigned long) : va_arg(ap, unsigned int), 16, 0);
			break;
		case 'p':
			outc(b, &n, '0');
			outc(b, &n, 'x');
			outnum(b, &n, (unsigned long)va_arg(ap, void *), 16, 0);
			break;
		case 'c':
			outc(b, &n, (char)va_arg(ap, int));
			break;
		case 'f': case 'g': case 'e':
			(void)va_arg(ap, double);
			outc(b, &n, '?');
			break;
		case '%':
			outc(b, &n, '%');
			break;
		case 0:
			fmt--;
			break;
		default:
			outc(b, &n, '?');
			break;
		}
	}
	if (n == 0 || b[n - 1] != '\n')
		outc(b, &n, '\n');
	sc(64, 2, (long)b, n, 0);
	return n;
}

EXPORT int __android_log_print(int prio, const char *tag, const char *fmt, ...)
{
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vlog(prio, tag, fmt, ap);
	va_end(ap);
	return n;
}

EXPORT int __android_log_buf_print(int bufid, int prio, const char *tag, const char *fmt, ...)
{
	va_list ap;
	int n;

	(void)bufid;
	va_start(ap, fmt);
	n = vlog(prio, tag, fmt, ap);
	va_end(ap);
	return n;
}

EXPORT int __android_log_vprint(int prio, const char *tag, const char *fmt, va_list ap)
{
	return vlog(prio, tag, fmt, ap);
}

EXPORT int __android_log_write(int prio, const char *tag, const char *msg)
{
	return __android_log_print(prio, tag, "%s", msg);
}
#endif
