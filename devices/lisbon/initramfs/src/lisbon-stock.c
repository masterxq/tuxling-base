// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * lisbon-stock - checks and unpacks the stock data from the partition vendor_boot_<slot> (initramfs,
 * docs/stock-daten.md).
 * The partition is only read. It holds data, never instructions: only files, folders and relative links
 * inside the tree are unpacked, owner root, modes 0644/0755/0755.
 *
 *   lisbon-stock kopf <device>       check the head (format 1) and the sha256 of the payload, print the head lines.
 *                                    Returns 0 valid, 1 empty/invalid (reason on stderr), 2 usage/read error
 *   lisbon-stock nutzlast <device>   payload (nutzlast_bytes from byte 4096) to stdout; checks the sha256 again
 *                                    on the way, returns 1 if it differs (then discard everything unpacked)
 *   lisbon-stock auspacken <target>  tar (ustar/pax, uncompressed) from stdin to <target> (existing, empty
 *                                    folder); returns 1 if an entry was refused or the archive is broken
 *
 * Format 1: bytes 0..4095 head, ASCII lines "key=value", rest NUL; first line exactly "LISBON-STOCK 1";
 * required: format=1, kompression=none|xz, nutzlast_bytes, nutzlast_sha256 (64 hex digits, lower case). Unknown
 * keys are ignored. The payload starts at byte 4096.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include "lisbon-sha256.h"

#define KOPF 4096
#define PFAD_MAX 1024

static const char *prog = "lisbon-stock";

static void meldung(const char *fmt, const char *a)
{
	fprintf(stderr, "%s: ", prog);
	fprintf(stderr, fmt, a);
	fputc('\n', stderr);
}

/* ---------------------------------------------------------------------------------------------- header */

struct kopf {
	char kompression[8];
	unsigned long long bytes;
	char sha[65];
	char text[KOPF + 1];
};

static int lies_voll(int fd, void *buf, size_t n)
{
	size_t got = 0;

	while (got < n) {
		ssize_t r = read(fd, (char *)buf + got, n - got);
		if (r < 0 && errno == EINTR)
			continue;
		if (r <= 0)
			return -1;
		got += (size_t)r;
	}
	return 0;
}

static int schreib_voll(int fd, const void *buf, size_t n)
{
	size_t done = 0;

	while (done < n) {
		ssize_t r = write(fd, (const char *)buf + done, n - done);
		if (r < 0 && errno == EINTR)
			continue;
		if (r <= 0)
			return -1;
		done += (size_t)r;
	}
	return 0;
}

static int ist_hex64(const char *s)
{
	int i;

	for (i = 0; i < 64; i++)
		if (!((s[i] >= '0' && s[i] <= '9') || (s[i] >= 'a' && s[i] <= 'f')))
			return 0;
	return s[64] == 0;
}

/* read the head and check its form (without the checksum). 0 good, 1 invalid, 2 read error. */
static int kopf_lesen(int fd, struct kopf *k)
{
	static char t[KOPF + 1];
	char *zeile, *rest, *ende;
	int f_format = 0, f_komp = 0, f_bytes = 0, f_sha = 0, erste = 1;
	off_t groesse;

	memset(k, 0, sizeof(*k));
	if (lseek(fd, 0, SEEK_SET) != 0 || lies_voll(fd, k->text, KOPF)) {
		meldung("Kopf nicht lesbar (%s)", strerror(errno));
		return 2;
	}
	k->text[KOPF] = 0;
	groesse = lseek(fd, 0, SEEK_END);
	if (groesse < KOPF) {
		meldung("Geraet kleiner als der Kopf%s", "");
		return 1;
	}
	if (strncmp(k->text, "LISBON-STOCK 1\n", 15)) {
		meldung("erste Zeile ist nicht \"LISBON-STOCK 1\"%s", "");
		return 1;
	}
	memcpy(t, k->text, sizeof(t));
	for (rest = t; (zeile = strsep(&rest, "\n")) && *zeile;) {
		char *wert;

		if (erste) {
			erste = 0;
			continue;
		}
		wert = strchr(zeile, '=');
		if (!wert) {
			meldung("Kopfzeile ohne '=': %.60s", zeile);
			return 1;
		}
		*wert++ = 0;
		if (!strcmp(zeile, "format")) {
			if (strcmp(wert, "1")) {
				meldung("format=%s unbekannt", wert);
				return 1;
			}
			f_format = 1;
		} else if (!strcmp(zeile, "kompression")) {
			if (strcmp(wert, "none") && strcmp(wert, "xz")) {
				meldung("kompression=%s unbekannt", wert);
				return 1;
			}
			strcpy(k->kompression, wert);
			f_komp = 1;
		} else if (!strcmp(zeile, "nutzlast_bytes")) {
			errno = 0;
			k->bytes = strtoull(wert, &ende, 10);
			if (errno || ende == wert || *ende || *wert == '-' || !k->bytes) {
				meldung("nutzlast_bytes=%s ungueltig", wert);
				return 1;
			}
			f_bytes = 1;
		} else if (!strcmp(zeile, "nutzlast_sha256")) {
			if (!ist_hex64(wert)) {
				meldung("nutzlast_sha256 ungueltig%s", "");
				return 1;
			}
			memcpy(k->sha, wert, 65);
			f_sha = 1;
		}
	}
	if (!f_format || !f_komp || !f_bytes || !f_sha) {
		meldung("Pflichtschluessel fehlt (format, kompression, nutzlast_bytes, nutzlast_sha256)%s", "");
		return 1;
	}
	if (k->bytes > (unsigned long long)(groesse - KOPF)) {
		meldung("nutzlast_bytes groesser als die Partition%s", "");
		return 1;
	}
	return 0;
}

/* read the payload, optionally write it to out, compare the sha256. 0 equal, 1 different, 2 read/write error. */
static int nutzlast(int fd, const struct kopf *k, int out)
{
	static unsigned char buf[1 << 16];
	unsigned long long rest = k->bytes;
	struct sha256 s;
	char hex[65];

	if (lseek(fd, KOPF, SEEK_SET) != KOPF)
		return 2;
	sha256_init(&s);
	while (rest) {
		size_t n = rest < sizeof(buf) ? (size_t)rest : sizeof(buf);
		if (lies_voll(fd, buf, n)) {
			meldung("Nutzlast nicht lesbar (%s)", strerror(errno));
			return 2;
		}
		sha256_update(&s, buf, n);
		if (out >= 0 && schreib_voll(out, buf, n)) {
			meldung("Ausgabe gescheitert (%s)", strerror(errno));
			return 2;
		}
		rest -= n;
	}
	sha256_hex(&s, hex);
	if (strcmp(hex, k->sha)) {
		meldung("sha256 der Nutzlast weicht ab (%s)", hex);
		return 1;
	}
	return 0;
}

static int cmd_kopf(const char *geraet, int ausgeben)
{
	struct kopf k;
	int fd, rc;
	char *z, *rest;

	fd = open(geraet, O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		meldung("%s nicht lesbar", geraet);
		return 2;
	}
	rc = kopf_lesen(fd, &k);
	if (!rc)
		rc = nutzlast(fd, &k, ausgeben ? -1 : STDOUT_FILENO);
	close(fd);
	if (rc || !ausgeben)
		return rc;
	/* print the head lines (without the first), printable characters only */
	for (rest = k.text; (z = strsep(&rest, "\n")) && *z;) {
		if (z == k.text)
			continue;
		for (char *c = z; *c; c++)
			if (*c < 0x20 || *c > 0x7e)
				*c = '?';
		printf("%s\n", z);
	}
	return 0;
}

/* ------------------------------------------------------------------------------------------------ tar */

static int wurzel = -1;		/* target folder */
static int fehler;

/* split a path: only relative paths of normal components. Result without "./", without "//", without a final "/". */
static int pfad_ok(const char *ein, char *aus)
{
	char tmp[PFAD_MAX], *teil, *rest;
	size_t n = 0;

	if (!*ein || *ein == '/' || strlen(ein) >= PFAD_MAX)
		return 0;
	strcpy(tmp, ein);
	aus[0] = 0;
	for (rest = tmp; (teil = strsep(&rest, "/"));) {
		if (!*teil || !strcmp(teil, "."))
			continue;
		if (!strcmp(teil, ".."))
			return 0;
		n += strlen(teil) + 1;
		if (n >= PFAD_MAX)
			return 0;
		if (*aus)
			strcat(aus, "/");
		strcat(aus, teil);
	}
	return *aus != 0;
}

/* create or open folders below the root without following links. Returns the fd or -1. */
static int ordner(const char *pfad, int anlegen_letzter)
{
	char tmp[PFAD_MAX], *teil, *rest;
	int fd = dup(wurzel);

	strcpy(tmp, pfad);
	for (rest = tmp; fd >= 0 && (teil = strsep(&rest, "/"));) {
		int neu;

		if (!rest && !anlegen_letzter)
			break;
		if (mkdirat(fd, teil, 0755) && errno != EEXIST) {
			close(fd);
			return -1;
		}
		neu = openat(fd, teil, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
		close(fd);
		fd = neu;
	}
	return fd;
}

static const char *basis(const char *pfad)
{
	const char *s = strrchr(pfad, '/');
	return s ? s + 1 : pfad;
}

static unsigned long long oktal(const char *f, size_t n)
{
	unsigned long long v = 0;
	size_t i = 0;

	while (i < n && (f[i] == ' ' || f[i] == 0))
		i++;
	for (; i < n && f[i] >= '0' && f[i] <= '7'; i++)
		v = v * 8 + (unsigned long long)(f[i] - '0');
	return v;
}

static int lies_block(unsigned char *b)
{
	return lies_voll(STDIN_FILENO, b, 512);
}

/* read n bytes of data (rounded up to 512); write to fd (fd < 0: discard), collect in buf (buf != NULL) */
static int daten(unsigned long long n, int fd, char *buf, size_t bufmax)
{
	unsigned char b[512];
	unsigned long long pos = 0;

	while (pos < n) {
		size_t k = n - pos < 512 ? (size_t)(n - pos) : 512;
		if (lies_block(b))
			return -1;
		if (fd >= 0 && schreib_voll(fd, b, k))
			return -1;
		if (buf && pos + k <= bufmax)
			memcpy(buf + pos, b, k);
		pos += k;
	}
	return 0;
}

/* evaluate a pax record "length key=value\n": path, linkpath, size */
static void pax(char *p, size_t n, char *pfad, char *ziel, unsigned long long *groesse)
{
	size_t pos = 0;

	while (pos < n) {
		char *e, *gl, *z = p + pos;
		unsigned long len = strtoul(z, &e, 10);

		if (e == z || *e != ' ' || !len || pos + len > n)
			return;
		z[len - 1] = 0;
		gl = strchr(e + 1, '=');
		if (gl) {
			*gl = 0;
			if (!strcmp(e + 1, "path") && strlen(gl + 1) < PFAD_MAX)
				strcpy(pfad, gl + 1);
			else if (!strcmp(e + 1, "linkpath") && strlen(gl + 1) < PFAD_MAX)
				strcpy(ziel, gl + 1);
			else if (!strcmp(e + 1, "size"))
				*groesse = strtoull(gl + 1, NULL, 10);
		}
		pos += len;
	}
}

static int cmd_auspacken(const char *ziel)
{
	unsigned char h[512];
	char lang_pfad[PFAD_MAX] = "", lang_ziel[PFAD_MAX] = "";
	unsigned long long pax_groesse = 0;
	int nullbloecke = 0, dateien = 0;

	umask(022);
	wurzel = open(ziel, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (wurzel < 0) {
		meldung("Ziel %s fehlt", ziel);
		return 2;
	}
	for (;;) {
		char name[PFAD_MAX], pfad[PFAD_MAX], verweis[PFAD_MAX];
		unsigned long long groesse, summe = 0, soll;
		unsigned int mode;
		char typ;
		int i, fd, d;

		if (lies_block(h)) {
			if (nullbloecke)
				break;	/* one zero block and end of file: accept */
			meldung("Archiv endet mitten im Eintrag%s", "");
			return 1;
		}
		for (i = 0; i < 512 && !h[i]; i++)
			;
		if (i == 512) {
			if (++nullbloecke == 2)
				break;
			continue;
		}
		nullbloecke = 0;
		for (i = 0; i < 512; i++)
			summe += (i >= 148 && i < 156) ? ' ' : h[i];
		soll = oktal((char *)h + 148, 8);
		if (summe != soll || memcmp(h + 257, "ustar", 5)) {
			meldung("kein ustar-Kopf oder Kopfpruefsumme falsch%s", "");
			return 1;
		}
		typ = (char)h[156];
		groesse = oktal((char *)h + 124, 12);
		if (h[124] & 0x80) {
			meldung("Groessenangabe im Binaerformat nicht unterstuetzt%s", "");
			return 1;
		}
		mode = (unsigned int)oktal((char *)h + 100, 8);
		/* name: prefix/name, replaced by the pax or GNU long name of the previous entry */
		if (h[345]) {
			snprintf(name, sizeof(name), "%.155s/%.100s", (char *)h + 345, (char *)h);
		} else {
			snprintf(name, sizeof(name), "%.100s", (char *)h);
		}
		snprintf(verweis, sizeof(verweis), "%.100s", (char *)h + 157);
		if (*lang_pfad) {
			strcpy(name, lang_pfad);
			*lang_pfad = 0;
		}
		if (*lang_ziel) {
			strcpy(verweis, lang_ziel);
			*lang_ziel = 0;
		}
		if (pax_groesse) {
			groesse = pax_groesse;
			pax_groesse = 0;
		}
		if (typ == 'x' || typ == 'g' || typ == 'L' || typ == 'K') {
			char *buf;

			if (groesse > 65536) {
				meldung("Zusatzkopf zu gross%s", "");
				return 1;
			}
			buf = calloc(1, (size_t)groesse + 1);
			if (!buf || daten(groesse, -1, buf, (size_t)groesse)) {
				free(buf);
				meldung("Zusatzkopf nicht lesbar%s", "");
				return 1;
			}
			if (typ == 'x')
				pax(buf, (size_t)groesse, lang_pfad, lang_ziel, &pax_groesse);
			else if (typ == 'L' && groesse < PFAD_MAX)
				strcpy(lang_pfad, buf);
			else if (typ == 'K' && groesse < PFAD_MAX)
				strcpy(lang_ziel, buf);
			free(buf);
			continue;
		}
		if (!strcmp(name, ".") || !strcmp(name, "./")) {
			if (daten(groesse, -1, NULL, 0))
				return 1;
			continue;	/* the root itself */
		}
		if (!pfad_ok(name, pfad)) {
			meldung("abgelehnt (Pfad): %s", name);
			fehler = 1;
			if (daten(groesse, -1, NULL, 0))
				return 1;
			continue;
		}
		switch (typ) {
		case '0':
		case '\0':
		case '7':
			d = ordner(pfad, 0);
			fd = d < 0 ? -1 : openat(d, basis(pfad), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC,
						 (mode & 0111) ? 0755 : 0644);
			if (d >= 0)
				close(d);
			if (fd < 0) {
				meldung("abgelehnt (nicht anlegbar oder doppelt): %s", pfad);
				fehler = 1;
			}
			if (daten(groesse, fd, NULL, 0)) {
				meldung("Archiv endet mitten in %s", pfad);
				if (fd >= 0)
					close(fd);
				return 1;
			}
			if (fd >= 0) {
				fchmod(fd, (mode & 0111) ? 0755 : 0644);
				close(fd);
				dateien++;
			}
			break;
		case '5':
			d = ordner(pfad, 1);
			if (d < 0) {
				meldung("abgelehnt (Ordner nicht anlegbar): %s", pfad);
				fehler = 1;
			} else {
				fchmod(d, 0755);
				close(d);
			}
			if (daten(groesse, -1, NULL, 0))
				return 1;
			break;
		case '2': {
			char ziel_ok[PFAD_MAX];

			/* only relative links without ".." (they stay in the tree; the kernel follows links when loading firmware) */
			if (!pfad_ok(verweis, ziel_ok) || strstr(verweis, "..")) {
				meldung("abgelehnt (Verweis nach ausserhalb): %s", pfad);
				fehler = 1;
			} else {
				d = ordner(pfad, 0);
				if (d < 0 || symlinkat(verweis, d, basis(pfad))) {
					meldung("abgelehnt (Verweis nicht anlegbar): %s", pfad);
					fehler = 1;
				}
				if (d >= 0)
					close(d);
			}
			if (daten(groesse, -1, NULL, 0))
				return 1;
			break;
		}
		default:
			meldung("abgelehnt (Art des Eintrags): %s", pfad);
			fehler = 1;
			if (daten(groesse, -1, NULL, 0))
				return 1;
		}
	}
	fprintf(stderr, "%s: %d Dateien ausgepackt%s\n", prog, dateien, fehler ? ", Eintraege abgelehnt" : "");
	return fehler;
}

int main(int argc, char **argv)
{
	if (argc == 3 && !strcmp(argv[1], "kopf"))
		return cmd_kopf(argv[2], 1);
	if (argc == 3 && !strcmp(argv[1], "nutzlast"))
		return cmd_kopf(argv[2], 0);
	if (argc == 3 && !strcmp(argv[1], "auspacken"))
		return cmd_auspacken(argv[2]);
	fprintf(stderr, "Aufruf: %s kopf <geraet> | nutzlast <geraet> | auspacken <ziel>\n", prog);
	return 2;
}
