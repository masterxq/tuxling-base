// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * lisbon-lpdm - Linux rootfs in the area of a slot of the Android partition super or in the area behind userdata
 * (lisbon, Moto G60s).
 *
 *   lisbon-lpdm pruefen <super> <a|b>           read and check the LP metadata, print the targets (read-only)
 *   lisbon-lpdm abbilden <super> <a|b> [--ro]   check, then create dm-linear "lisbon-super" over exactly the extents of
 *                                               product_<s>, system_<s>, system_ext_<s>, vendor_<s> and
 *                                               read the table back from the kernel (cross-check)
 *   lisbon-lpdm hinter-userdata pruefen         determine the area between the end of userdata and the following
 *                                               partition from the partition table of the kernel (read-only)
 *   lisbon-lpdm hinter-userdata abbilden [--ro] check, create the area as a kernel partition (number 129, in
 *                                               memory only) and dm-linear "lisbon-super" on top of it
 *   lisbon-lpdm tabelle                         read the table of the device from the kernel
 *   lisbon-lpdm entfernen                       remove the device
 *
 * <super> is the partition super (block device) or, for pruefen, also an image file. <s> is the slot Linux
 * lives on (in the initramfs from androidboot.slot_suffix of lk).
 * Returns: 0 fine, 1 the metadata differ (nothing mapped), 2 read or usage error, 3 device-mapper missing
 * or the creation failed (nothing mapped), 4 no space: one of the four partitions is empty (nothing
 * mapped).
 *
 * The metadata slot of the other slot decides: the Android that stays there reads and writes it (liblp
 * assigns metadata slot 0 to slot a and metadata slot 1 to slot b). The place of the four partitions comes from it,
 * there is no fixed expectation. Mapping happens only if
 *   - the geometry (primary and backup copy equal, checksum) and the metadata slots 0 and 1 (primary and
 *     backup copy equal each, header and table checksum) are valid,
 *   - both slots describe exactly one block device "super" of the size of the partition that begins behind the
 *     metadata area,
 *   - the deciding slot describes each of the four partitions exactly once, in a group with the suffix _<s>,
 *     with at least one extent; every extent linear on super, aligned to 4 KiB, inside super, and
 *     no two extents overlap. If one of the four is empty (0 bytes, as after freshly flashing the stock package for
 *     slot b), this slot has no space in super,
 *   - in the slots 0 and 1 no extent of another partition touches one of the areas and the four names appear
 *     there only in groups with the suffix _<s>.
 * liblp assigns the metadata slots from 2 on to no slot suffix; they are only reported.
 * Format of the metadata after the description in AOSP system/core/fs_mgr/liblp/include/liblp/metadata_format.h
 * (Apache-2.0); own implementation.
 * The device maps only these areas (dm-linear, targets in the order product, system, system_ext, vendor
 * and inside them in the order of the metadata): there is no read or write access behind or between them, the
 * kernel refuses accesses beyond the size of the device. The partition super itself stays read-only
 * (BLKROSET from the initramfs); dm passes its accesses on all the same (block/blk-core.c bio_check_ro only warns
 * once).
 *
 * Area behind userdata: the partition table ends userdata before the following partition (flashinfo); the area
 * in between belongs to no partition. It counts only if
 *   - there is exactly one partition userdata and the next partition behind it on its LUN is called flashinfo,
 *   - no partition of the LUN reaches into the area,
 *   - start and length are aligned to 4 KiB and to the logical block size of the LUN,
 *   - it is at least 4 GiB large (else, also with 0 bytes as in the stock table: return 4, no space).
 * A dm device directly on the whole LUN would not work: dm claims its device exclusively, and on an exclusively
 * claimed LUN none of its partitions can be opened exclusively any more (block/bdev.c bd_may_claim). Therefore
 * abbilden creates the area with BLKPG_ADD_PARTITION as partition 129 of the LUN (only in the partition table of the
 * kernel, nothing is written to the storage; the kernel refuses overlaps with other partitions) and maps this
 * partition as dm-linear. A partition 129 that exists already has to describe exactly the area.
 * On the PC (tests): LISBON_SYS and LISBON_DEV instead of /sys and /dev.
 */
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <stdarg.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#include <linux/blkpg.h>
#include <linux/dm-ioctl.h>
#include <linux/fs.h>

#define SEKTOR 512ULL
#define GEO_OFF 4096U		/* LP_PARTITION_RESERVED_BYTES */
#define GEO_SIZE 4096U		/* LP_METADATA_GEOMETRY_SIZE */
#define GEO_MAGIC 0x616c4467U
#define META_MAGIC 0x414c5030U
#define DMNAME "lisbon-super"
#define MAXZ 64			/* extents of the four partitions together */

static const char *const BASIS[] = { "product", "system", "system_ext", "vendor" };
#define NBASIS (sizeof(BASIS) / sizeof(BASIS[0]))

static char SLOT;			/* 'a' or 'b' */
static char DMUUID[48];		/* uuid of the dm device: LISBON-SUPER-<S> or LISBON-HINTER-USERDATA */
static char ZNAME[NBASIS][40];		/* product_<s>, ... */
static struct ziel {
	unsigned basis;
	uint64_t start, len;
} Z[MAXZ];
static unsigned NZ;

/* ---------------- SHA-256 (FIPS 180-4) ---------------- */
static const uint32_t K256[64] = {
	0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
	0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
	0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
	0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
	0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
	0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
	0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
	0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
};
#define ROR(x, n) (((x) >> (n)) | ((x) << (32 - (n))))

static void sha256_block(uint32_t h[8], const uint8_t *p)
{
	uint32_t w[64], a, b, c, d, e, f, g, k, t1, t2;
	int i;

	for (i = 0; i < 16; i++)
		w[i] = (uint32_t)p[4 * i] << 24 | (uint32_t)p[4 * i + 1] << 16 | (uint32_t)p[4 * i + 2] << 8 | p[4 * i + 3];
	for (i = 16; i < 64; i++)
		w[i] = (ROR(w[i - 2], 17) ^ ROR(w[i - 2], 19) ^ (w[i - 2] >> 10)) + w[i - 7] +
		       (ROR(w[i - 15], 7) ^ ROR(w[i - 15], 18) ^ (w[i - 15] >> 3)) + w[i - 16];
	a = h[0]; b = h[1]; c = h[2]; d = h[3]; e = h[4]; f = h[5]; g = h[6]; k = h[7];
	for (i = 0; i < 64; i++) {
		t1 = k + (ROR(e, 6) ^ ROR(e, 11) ^ ROR(e, 25)) + ((e & f) ^ (~e & g)) + K256[i] + w[i];
		t2 = (ROR(a, 2) ^ ROR(a, 13) ^ ROR(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
		k = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
	}
	h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e; h[5] += f; h[6] += g; h[7] += k;
}

static void sha256(const uint8_t *p, size_t n, uint8_t out[32])
{
	uint32_t h[8] = { 0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19 };
	uint8_t blk[128];
	uint64_t bits = (uint64_t)n * 8;
	size_t rest, i;

	for (; n >= 64; n -= 64, p += 64)
		sha256_block(h, p);
	rest = n;
	memset(blk, 0, sizeof(blk));
	memcpy(blk, p, rest);
	blk[rest] = 0x80;
	n = rest < 56 ? 64 : 128;
	for (i = 0; i < 8; i++)
		blk[n - 1 - i] = (uint8_t)(bits >> (8 * i));
	sha256_block(h, blk);
	if (n == 128)
		sha256_block(h, blk + 64);
	for (i = 0; i < 32; i++)
		out[i] = (uint8_t)(h[i / 4] >> (24 - 8 * (i % 4)));
}

/* ---------------- LP-Metadaten ---------------- */
static uint16_t le16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t le32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t le64(const uint8_t *p) { return le32(p) | (uint64_t)le32(p + 4) << 32; }

struct part { char name[37]; char gruppe[37]; uint32_t first, num; };
struct ext { uint64_t nsec, data; uint32_t typ, src; };
struct meta {
	unsigned npart, next, ngrp, nbdev;
	struct part part[64];
	struct ext ext[256];
	char bdev_name[37];
	uint64_t bdev_first, bdev_size;
};

static char fehler[512];

/* write the message to fehler (the arguments may contain fehler itself), return rc */
static int fehl(int rc, const char *fmt, ...)
{
	char f[sizeof(fehler)];
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(f, sizeof(f), fmt, ap);
	va_end(ap);
	memcpy(fehler, f, sizeof(fehler));
	return rc;
}

static void name36(char out[37], const uint8_t *p)
{
	memcpy(out, p, 36);
	out[36] = 0;
}

static int lies(int fd, void *buf, size_t n, uint64_t off)
{
	size_t got = 0;

	while (got < n) {
		ssize_t r = pread(fd, (uint8_t *)buf + got, n - got, (off_t)(off + got));

		if (r <= 0)
			return fehl(-1, "Lesefehler bei Byte %llu: %s", (unsigned long long)(off + got), r ? strerror(errno) : "Dateiende");
		got += (size_t)r;
	}
	return 0;
}

/* check and split header and tables of a metadata slot; buf has max bytes */
static int zerlege(const uint8_t *buf, uint32_t max, struct meta *m, uint32_t *laenge)
{
	uint8_t kopf[256], ck[32];
	uint32_t hs, ts, d[12], mindest[4] = { 52, 24, 48, 64 };
	const uint8_t *t;
	unsigned i;

	if (le32(buf) != META_MAGIC)
		return fehl(-1, "kein Metadaten-Kopf (Magic %08x)", le32(buf));
	if (le16(buf + 4) != 10 || le16(buf + 6) > 2)
		return fehl(-1, "Fassung %u.%u unbekannt", le16(buf + 4), le16(buf + 6));
	hs = le32(buf + 8);
	if ((hs != 128 && hs != 256) || hs > max)
		return fehl(-1, "Kopfgroesse %u", hs);
	memcpy(kopf, buf, hs);
	memset(kopf + 12, 0, 32);
	sha256(kopf, hs, ck);
	if (memcmp(ck, buf + 12, 32))
		return fehl(-1, "Pruefsumme des Kopfs falsch");
	ts = le32(buf + 44);
	if (ts > max - hs)
		return fehl(-1, "Tabellengroesse %u", ts);
	t = buf + hs;
	sha256(t, ts, ck);
	if (memcmp(ck, buf + 48, 32))
		return fehl(-1, "Pruefsumme der Tabellen falsch");
	for (i = 0; i < 12; i++)
		d[i] = le32(buf + 80 + 4 * i);
	for (i = 0; i < 4; i++)
		if (d[3 * i + 2] < mindest[i] || (uint64_t)d[3 * i] + (uint64_t)d[3 * i + 1] * d[3 * i + 2] > ts)
			return fehl(-1, "Tabelle %u ausserhalb (Versatz %u, %u x %u)", i, d[3 * i], d[3 * i + 1], d[3 * i + 2]);
	m->npart = d[1]; m->next = d[4]; m->ngrp = d[7]; m->nbdev = d[10];
	if (m->npart > 64 || m->next > 256 || m->ngrp > 64 || m->nbdev != 1)
		return fehl(-1, "Anzahlen unerwartet (Partitionen %u, Extents %u, Gruppen %u, Blockgeraete %u)",
			      m->npart, m->next, m->ngrp, m->nbdev);
	for (i = 0; i < m->next; i++) {
		const uint8_t *e = t + d[3] + i * d[5];

		m->ext[i].nsec = le64(e);
		m->ext[i].typ = le32(e + 8);
		m->ext[i].data = le64(e + 12);
		m->ext[i].src = le32(e + 20);
	}
	for (i = 0; i < m->npart; i++) {
		const uint8_t *e = t + d[0] + i * d[2];
		uint32_t g = le32(e + 48);

		name36(m->part[i].name, e);
		m->part[i].first = le32(e + 40);
		m->part[i].num = le32(e + 44);
		if ((uint64_t)m->part[i].first + m->part[i].num > m->next)
			return fehl(-1, "Partition %s: Extents ausserhalb der Tabelle", m->part[i].name);
		if (g >= m->ngrp)
			return fehl(-1, "Partition %s: Gruppe %u fehlt", m->part[i].name, g);
		name36(m->part[i].gruppe, t + d[6] + g * d[8]);
	}
	{
		const uint8_t *b = t + d[9];

		m->bdev_first = le64(b);
		m->bdev_size = le64(b + 16);
		name36(m->bdev_name, b + 24);
	}
	*laenge = hs + ts;
	return 0;
}

/* index in BASIS if name is one of the four partitions of the slot, else -1 */
static int ziel_basis(const char *name)
{
	unsigned i;

	for (i = 0; i < NBASIS; i++)
		if (!strcmp(name, ZNAME[i]))
			return (int)i;
	return -1;
}

/* the group belongs to the slot (suffix _<s>, on lisbon main_a or main_b) */
static int gruppe_passt(const char *g)
{
	size_t n = strlen(g);

	return n >= 2 && g[n - 2] == '_' && g[n - 1] == SLOT;
}

static int ueberlappt(uint64_t a, uint64_t n, uint64_t b, uint64_t m)
{
	return a < b + m && b < a + n;
}

static int ausgabe = 1;
#define MELDE(...) do { if (ausgabe) printf(__VA_ARGS__); } while (0)

/* returns 0 ok (targets in Z), 1 difference, 2 read error, 4 no space; message in fehler */
static int pruefe(int fd)
{
	static uint8_t geo[2][GEO_SIZE], buf[2][1 << 20];
	static struct meta m[2][2];
	const unsigned ref = SLOT == 'a' ? 1 : 0;	/* metadata slot of the other slot (Android) */
	uint32_t max, slots, l0, l1;
	uint64_t groesse, ende, erster, summe = 0, pos = 0;
	uint8_t ck[32], tmp[52];
	struct stat st;
	unsigned s, k, i, j, x;

	NZ = 0;
	if (fstat(fd, &st))
		return fehl(2, "fstat: %s", strerror(errno));
	if (S_ISBLK(st.st_mode)) {
		if (ioctl(fd, BLKGETSIZE64, &groesse))
			return fehl(2, "BLKGETSIZE64: %s", strerror(errno));
	} else {
		groesse = (uint64_t)st.st_size;
	}
	if (lies(fd, geo[0], GEO_SIZE, GEO_OFF) || lies(fd, geo[1], GEO_SIZE, GEO_OFF + GEO_SIZE))
		return 2;
	if (le32(geo[0]) != GEO_MAGIC || le32(geo[0] + 4) != 52)
		return fehl(1, "keine LP-Geometrie");
	memcpy(tmp, geo[0], 52);
	memset(tmp + 8, 0, 32);
	sha256(tmp, 52, ck);
	if (memcmp(ck, geo[0] + 8, 32))
		return fehl(1, "Pruefsumme der Geometrie falsch");
	if (memcmp(geo[0], geo[1], GEO_SIZE))
		return fehl(1, "Sicherungskopie der Geometrie weicht ab");
	max = le32(geo[0] + 40);
	slots = le32(geo[0] + 44);
	if (le32(geo[0] + 48) != 4096 || max < 512 || max > (1 << 20) || max % 512 || slots < 2 || slots > 3)
		return fehl(1, "Geometrie unerwartet (Metadaten %u Byte, %u Slots, Block %u)", max, slots, le32(geo[0] + 48));
	ende = 2ULL * GEO_SIZE + GEO_OFF + 2ULL * slots * max;
	MELDE("geometrie ok: %u Slots zu %u Byte, Block 4096\n", slots, max);

	/* slots 0 (a) and 1 (b): primary and backup copy valid and equal, one block device super */
	for (s = 0; s < 2; s++) {
		for (k = 0; k < 2; k++) {
			uint64_t off = GEO_OFF + 2ULL * GEO_SIZE + (uint64_t)k * slots * max + (uint64_t)s * max;

			if (lies(fd, buf[k], max, off))
				return 2;
			if (zerlege(buf[k], max, &m[s][k], k ? &l1 : &l0))
				return fehl(1, "Metadaten-Slot %u (%s): %s", s, k ? "Sicherung" : "primaer", fehler);
		}
		if (l0 != l1 || memcmp(buf[0], buf[1], l0))
			return fehl(1, "Metadaten-Slot %u: Sicherungskopie weicht von der primaeren ab", s);
		if (strcmp(m[s][0].bdev_name, "super") || m[s][0].bdev_size != groesse ||
		    m[s][0].bdev_first * SEKTOR < ende || m[s][0].bdev_first != m[0][0].bdev_first)
			return fehl(1, "Metadaten-Slot %u: Blockgeraet '%s' ab Sektor %llu, %llu Byte (super hat %llu Byte, "
				      "Metadaten bis Byte %llu)", s, m[s][0].bdev_name, (unsigned long long)m[s][0].bdev_first,
				      (unsigned long long)m[s][0].bdev_size, (unsigned long long)groesse,
				      (unsigned long long)ende);
		MELDE("metadaten-slot %u ok: %u Partitionen, %u Extents, Primaer- und Sicherungskopie gleich\n",
		      s, m[s][0].npart, m[s][0].next);
	}
	erster = m[0][0].bdev_first;
	MELDE("slot %c: massgeblich ist metadaten-slot %u (Slot %c, Android)\n", SLOT, ref, SLOT == 'a' ? 'b' : 'a');

	/* deciding slot: each of the four partitions exactly once, group _<s>, extents linear and valid */
	for (i = 0; i < NBASIS; i++) {
		const struct meta *mm = &m[ref][0];
		int gefunden = 0;

		for (j = 0; j < mm->npart; j++) {
			const struct part *p = &mm->part[j];

			if (strcmp(p->name, ZNAME[i]))
				continue;
			if (gefunden++)
				return fehl(1, "%s kommt in Metadaten-Slot %u mehrfach vor", ZNAME[i], ref);
			if (!gruppe_passt(p->gruppe))
				return fehl(1, "%s liegt in Gruppe %s, erwartet eine Gruppe mit der Endung _%c", p->name, p->gruppe, SLOT);
			if (p->num == 0)
				return fehl(4, "%s ist leer (0 Byte): in super ist kein Platz fuer Slot %c (Slot %c nie von Android "
					      "benutzt, z. B. Stock-Paket frisch geflasht)", p->name, SLOT, SLOT);
			for (x = p->first; x < p->first + p->num; x++) {
				const struct ext *e = &mm->ext[x];

				if (e->typ != 0 || e->src != 0)
					return fehl(1, "%s: Extent nicht linear auf super (Typ %u, Quelle %u)", p->name, e->typ, e->src);
				if (!e->nsec || e->data % 8 || e->nsec % 8 || e->data < erster ||
				    e->data >= groesse / SEKTOR || e->nsec > groesse / SEKTOR - e->data)
					return fehl(1, "%s: Extent %llu+%llu ungueltig (ausgerichtet auf 8 Sektoren, ab %llu, "
						      "innerhalb von super)", p->name, (unsigned long long)e->data,
						      (unsigned long long)e->nsec, (unsigned long long)erster);
				if (NZ == MAXZ)
					return fehl(1, "mehr als %u Extents", MAXZ);
				Z[NZ].basis = i;
				Z[NZ].start = e->data;
				Z[NZ].len = e->nsec;
				NZ++;
			}
		}
		if (!gefunden)
			return fehl(1, "%s fehlt in Metadaten-Slot %u", ZNAME[i], ref);
	}
	for (i = 0; i < NZ; i++)
		for (j = 0; j < i; j++)
			if (ueberlappt(Z[i].start, Z[i].len, Z[j].start, Z[j].len))
				return fehl(1, "Extents von %s und %s ueberlappen", ZNAME[Z[i].basis], ZNAME[Z[j].basis]);

	/* slots 0 and 1: no extent of another partition touches the areas; the four names only in groups _<s> */
	for (s = 0; s < 2; s++) {
		const struct meta *mm = &m[s][0];

		for (j = 0; j < mm->npart; j++) {
			const struct part *p = &mm->part[j];

			if (ziel_basis(p->name) >= 0) {
				if (!gruppe_passt(p->gruppe))
					return fehl(1, "Slot %u: %s liegt in Gruppe %s", s, p->name, p->gruppe);
				continue;
			}
			for (x = p->first; x < p->first + p->num; x++) {
				const struct ext *e = &mm->ext[x];

				if (e->typ != 0)
					continue;	/* zero extent: no place on the storage */
				for (i = 0; i < NZ; i++)
					if (ueberlappt(e->data, e->nsec, Z[i].start, Z[i].len))
						return fehl(1, "Slot %u: %s (Gruppe %s, %llu+%llu) ueberlappt %s",
							      s, p->name, p->gruppe, (unsigned long long)e->data,
							      (unsigned long long)e->nsec, ZNAME[Z[i].basis]);
			}
		}
	}

	/* further metadata slots (assigned to no slot suffix): only report */
	for (s = 2; s < slots; s++) {
		struct meta *mm = &m[0][1];
		unsigned n = 0;

		if (lies(fd, buf[0], max, GEO_OFF + 2ULL * GEO_SIZE + (uint64_t)s * max))
			return 2;
		if (zerlege(buf[0], max, mm, &l0)) {
			MELDE("metadaten-slot %u: nicht ausgewertet (%s)\n", s, fehler);
			continue;
		}
		for (j = 0; j < mm->npart; j++)
			for (x = mm->part[j].first; x < mm->part[j].first + mm->part[j].num; x++)
				for (i = 0; i < NZ; i++)
					if (ziel_basis(mm->part[j].name) < 0 && mm->ext[x].typ == 0 &&
					    ueberlappt(mm->ext[x].data, mm->ext[x].nsec, Z[i].start, Z[i].len))
						n++;
		MELDE("metadaten-slot %u: keiner Slot-Endung zugeordnet, nicht ausgewertet (%u Partitionen, %u Ueberschneidungen mit dem Bereich)\n",
		      s, mm->npart, n);
	}
	for (i = 0; i < NZ; i++) {
		MELDE("ziel %llu %llu %s %llu\n", (unsigned long long)pos, (unsigned long long)Z[i].len, ZNAME[Z[i].basis],
		      (unsigned long long)Z[i].start);
		pos += Z[i].len;
	}
	summe = pos;
	MELDE("bereich slot %c: %llu Sektoren (%llu MiB) in %u Extents\n", SLOT, (unsigned long long)summe,
	      (unsigned long long)(summe * SEKTOR >> 20), NZ);
	return 0;
}

/* ---------------- device-mapper ---------------- */
#define DMBUF 16384
static union { struct dm_ioctl io; uint8_t b[DMBUF]; } dmb;

static struct dm_ioctl *dm_kopf(uint32_t flags)
{
	memset(&dmb, 0, sizeof(dmb));
	dmb.io.version[0] = DM_VERSION_MAJOR;
	dmb.io.data_size = DMBUF;
	dmb.io.data_start = sizeof(struct dm_ioctl);
	dmb.io.flags = flags;
	snprintf(dmb.io.name, sizeof(dmb.io.name), "%s", DMNAME);
	return &dmb.io;
}

static int dm(unsigned long cmd, struct dm_ioctl *io)
{
	int fd = open("/dev/mapper/control", O_RDWR | O_CLOEXEC), r;

	if (fd < 0)
		return fehl(-2, "/dev/mapper/control: %s (device-mapper geladen?)", strerror(errno));
	r = ioctl(fd, cmd, io);
	if (r)
		r = errno;
	close(fd);
	if (r)
		return fehl(-1, "dm-ioctl %#lx: %s", cmd, strerror(r));
	return 0;
}

static int entfernen(void)
{
	return dm(DM_DEV_REMOVE, dm_kopf(0));
}

/* read the table back; with maj/min != 0 compare with the expectation. Returns 0 equal, 1 different */
static int tabelle(unsigned maj, unsigned min, int zeigen)
{
	struct dm_ioctl *io = dm_kopf(DM_STATUS_TABLE_FLAG);
	const uint8_t *out;
	unsigned i;
	uint32_t naechst = 0;

	if (dm(DM_TABLE_STATUS, io))
		return 2;
	if (io->flags & DM_BUFFER_FULL_FLAG)
		return fehl(1, "Tabelle zu gross");
	out = dmb.b + io->data_start;
	if (zeigen)
		printf("dm %s: %u Ziele, %s, Geraet %u:%u\n", DMNAME, io->target_count,
		       io->flags & DM_READONLY_FLAG ? "nur lesend" : "schreibbar",
		       major(io->dev), minor(io->dev));
	if (maj && io->target_count != NZ)
		return fehl(1, "%u Ziele statt %u", io->target_count, NZ);
	for (i = 0; i < io->target_count; i++) {
		const struct dm_target_spec *sp = (const void *)(out + naechst);
		const char *par = (const char *)(sp + 1);
		char soll[64];
		uint64_t start = 0;
		unsigned k;

		if (zeigen)
			printf("%llu %llu %s %s\n", (unsigned long long)sp->sector_start, (unsigned long long)sp->length,
			       sp->target_type, par);
		if (maj) {
			for (k = 0; k < i; k++)
				start += Z[k].len;
			snprintf(soll, sizeof(soll), "%u:%u %llu", maj, min, (unsigned long long)Z[i].start);
			if (sp->sector_start != start || sp->length != Z[i].len || strcmp(sp->target_type, "linear") ||
			    strcmp(par, soll))
				return fehl(1, "Ziel %u ist '%llu %llu %s %s', erwartet '%llu %llu linear %s'", i,
					      (unsigned long long)sp->sector_start, (unsigned long long)sp->length,
					      sp->target_type, par, (unsigned long long)start,
					      (unsigned long long)Z[i].len, soll);
		}
		naechst = sp->next;
	}
	return 0;
}

static int abbilden(int fd, int nurlesen)
{
	struct dm_ioctl *io;
	struct stat st;
	unsigned maj, min, i, dmaj, dmin;
	uint64_t start = 0, groesse = 0;
	uint8_t *p;
	char pfad[160], sysro[64], ro = '?';
	int r, dfd;

	if (fstat(fd, &st) || !S_ISBLK(st.st_mode))
		return fehl(2, "kein Blockgeraet");
	maj = major(st.st_rdev);
	min = minor(st.st_rdev);
	io = dm_kopf(0);
	snprintf(io->uuid, sizeof(io->uuid), "%s", DMUUID);
	r = dm(DM_DEV_CREATE, io);
	if (r)
		return 3;
	/* table: one linear target per extent, each dm_target_spec + parameters, aligned to 8 bytes */
	io = dm_kopf(nurlesen ? DM_READONLY_FLAG : 0);
	io->target_count = NZ;
	p = dmb.b + sizeof(struct dm_ioctl);
	for (i = 0; i < NZ; i++) {
		struct dm_target_spec *sp = (void *)p;
		char *par = (char *)(sp + 1);
		size_t n;

		sp->sector_start = start;
		sp->length = Z[i].len;
		snprintf(sp->target_type, sizeof(sp->target_type), "linear");
		n = (size_t)snprintf(par, 64, "%u:%u %llu", maj, min, (unsigned long long)Z[i].start) + 1;
		n = (sizeof(*sp) + n + 7) & ~(size_t)7;
		sp->next = (uint32_t)n;
		p += n;
		start += Z[i].len;
	}
	io->data_size = (uint32_t)(p - dmb.b);
	if (dm(DM_TABLE_LOAD, io) || dm(DM_DEV_SUSPEND, dm_kopf(0))) {
		char f[sizeof(fehler)];

		memcpy(f, fehler, sizeof(f));
		entfernen();
		return fehl(3, "Anlegen gescheitert: %s", f);
	}
	/* cross-check: table from the kernel, size and write protection of the new device */
	r = tabelle(maj, min, 0);
	io = dm_kopf(0);
	if (!r && dm(DM_DEV_STATUS, io))
		r = 1;
	dmaj = major(io->dev);
	dmin = minor(io->dev);
	snprintf(pfad, sizeof(pfad), "/sys/dev/block/%u:%u/ro", dmaj, dmin);
	dfd = open(pfad, O_RDONLY);
	if (dfd >= 0) {
		if (read(dfd, &ro, 1) != 1)
			ro = '?';
		close(dfd);
	}
	snprintf(sysro, sizeof(sysro), "/sys/dev/block/%u:%u", dmaj, dmin);
	if (!r) {
		char ziel[128];
		ssize_t n = readlink(sysro, ziel, sizeof(ziel) - 1);
		const char *name;

		ziel[n > 0 ? n : 0] = 0;
		name = strrchr(ziel, '/');
		name = name ? name + 1 : ziel;
		snprintf(pfad, sizeof(pfad), "/dev/%s", name);
		dfd = open(pfad, O_RDONLY | O_CLOEXEC);
		if (dfd < 0 || ioctl(dfd, BLKGETSIZE64, &groesse))
			r = fehl(1, "%s: %s", pfad, strerror(errno));
		if (dfd >= 0)
			close(dfd);
		if (!r && groesse != start * SEKTOR)
			r = fehl(1, "%s hat %llu Byte, erwartet %llu", pfad, (unsigned long long)groesse,
				   (unsigned long long)(start * SEKTOR));
		if (!r && ro != (nurlesen ? '1' : '0'))
			r = fehl(1, "%s: ro=%c, erwartet %c", pfad, ro, nurlesen ? '1' : '0');
		if (!r) {
			printf("geraet %s %u:%u %llu %s\n", name, dmaj, dmin, (unsigned long long)groesse,
			       nurlesen ? "ro" : "rw");
			return 0;
		}
	}
	{
		char f[sizeof(fehler)];

		memcpy(f, fehler, sizeof(f));
		entfernen();
		return fehl(1, "Gegenprobe: %s (Geraet entfernt)", f);
	}
}

/* ---------------- area behind userdata ---------------- */
#define HU_PNO 129			/* kernel partition of the area: behind the 128 entries of the GPT */
#define HU_MIN (4ULL << 30)		/* smallest usable area in bytes */
#define HU_NACHFOLGER "flashinfo"
#define MAXP 256

static const char *SYS = "/sys", *DEVD = "/dev";
static struct bpart {
	char name[32], lun[32], partname[40];
	unsigned pno;
	uint64_t start, size;		/* sectors of 512 bytes on the LUN */
} BP[MAXP];
static unsigned NBP;
static struct {
	char lun[32], eigen[32];	/* LUN; name of the kernel partition HU_PNO if present */
	uint64_t start, len;		/* sectors on the LUN */
} HU;

/* copy a string; returns -1 if it does not fit */
static int kopie(char *d, size_t n, const char *q)
{
	size_t l = strlen(q);

	if (l >= n)
		return -1;
	memcpy(d, q, l + 1);
	return 0;
}

/* first line of a file without the line end; returns 0 or -1 */
static int zeile(const char *pfad, char *buf, size_t n)
{
	FILE *f = fopen(pfad, "r");
	size_t l;

	if (!f)
		return -1;
	if (!fgets(buf, (int)n, f)) {
		fclose(f);
		return -1;
	}
	fclose(f);
	l = strcspn(buf, "\n");
	buf[l] = 0;
	return 0;
}

static int zahl(const char *pfad, uint64_t *v)
{
	char b[32], *e;

	if (zeile(pfad, b, sizeof(b)))
		return -1;
	*v = strtoull(b, &e, 10);
	return e == b || *e ? -1 : 0;
}

/* all partitions from <SYS>/class/block: name, LUN (parent folder), PARTNAME, number, start, size */
static int partitionen_lesen(void)
{
	char pfad[PATH_MAX], echt[PATH_MAX], z[128];
	struct dirent *e;
	DIR *d;

	NBP = 0;
	snprintf(pfad, sizeof(pfad), "%s/class/block", SYS);
	d = opendir(pfad);
	if (!d)
		return fehl(2, "%s: %s", pfad, strerror(errno));
	while ((e = readdir(d))) {
		struct bpart *b = &BP[NBP];
		uint64_t pno;
		char *t;
		FILE *f;

		if (e->d_name[0] == '.')
			continue;
		snprintf(pfad, sizeof(pfad), "%s/class/block/%s/partition", SYS, e->d_name);
		if (zahl(pfad, &pno))
			continue;		/* not a partition */
		if (NBP == MAXP) {
			closedir(d);
			return fehl(2, "mehr als %u Partitionen", MAXP);
		}
		memset(b, 0, sizeof(*b));
		if (kopie(b->name, sizeof(b->name), e->d_name)) {
			closedir(d);
			return fehl(2, "Name %.40s zu lang", e->d_name);
		}
		b->pno = (unsigned)pno;
		snprintf(pfad, sizeof(pfad), "%s/class/block/%s/start", SYS, e->d_name);
		if (zahl(pfad, &b->start)) {
			closedir(d);
			return fehl(2, "%s nicht lesbar", pfad);
		}
		snprintf(pfad, sizeof(pfad), "%s/class/block/%s/size", SYS, e->d_name);
		if (zahl(pfad, &b->size)) {
			closedir(d);
			return fehl(2, "%s nicht lesbar", pfad);
		}
		snprintf(pfad, sizeof(pfad), "%s/class/block/%s", SYS, e->d_name);
		if (!realpath(pfad, echt) || !(t = strrchr(echt, '/')) || t == echt) {
			closedir(d);
			return fehl(2, "%s: LUN nicht bestimmbar", pfad);
		}
		*t = 0;
		if (kopie(b->lun, sizeof(b->lun), strrchr(echt, '/') + 1)) {
			closedir(d);
			return fehl(2, "%s: LUN-Name zu lang", pfad);
		}
		snprintf(pfad, sizeof(pfad), "%s/class/block/%s/uevent", SYS, e->d_name);
		f = fopen(pfad, "r");
		if (f) {
			while (fgets(z, sizeof(z), f))
				if (!strncmp(z, "PARTNAME=", 9)) {
					z[strcspn(z, "\n")] = 0;
					if (kopie(b->partname, sizeof(b->partname), z + 9))
						b->partname[0] = '?';	/* too long: not a name we look for */
				}
			fclose(f);
		}
		NBP++;
	}
	closedir(d);
	return 0;
}

static int ist_eigen(const struct bpart *b)
{
	return b->pno == HU_PNO && !b->partname[0] && !strcmp(b->lun, HU.lun);
}

/* determine and check the area behind userdata (head of this file); sets HU */
static int hu_pruefen(void)
{
	const struct bpart *ud = NULL, *nf = NULL;
	char pfad[PATH_MAX];
	uint64_t ende, lbs, kap;
	unsigned i, n = 0;
	int r = partitionen_lesen();

	if (r)
		return r;
	for (i = 0; i < NBP; i++)
		if (!strcmp(BP[i].partname, "userdata")) {
			ud = &BP[i];
			n++;
		}
	if (n != 1)
		return fehl(1, "%u Partitionen userdata (erwartet genau eine)", n);
	memset(&HU, 0, sizeof(HU));
	memcpy(HU.lun, ud->lun, sizeof(HU.lun));
	ende = ud->start + ud->size;
	for (i = 0; i < NBP; i++) {
		const struct bpart *b = &BP[i];

		if (strcmp(b->lun, HU.lun) || ist_eigen(b) || b->start < ende)
			continue;
		if (!nf || b->start < nf->start)
			nf = b;
	}
	if (!nf)
		return fehl(1, "keine Partition hinter userdata (%s) auf %s", ud->name, HU.lun);
	if (strcmp(nf->partname, HU_NACHFOLGER))
		return fehl(1, "hinter userdata liegt %s (%s), erwartet %s", nf->partname[0] ? nf->partname : "(ohne Namen)",
			    nf->name, HU_NACHFOLGER);
	HU.start = ende;
	HU.len = nf->start - ende;
	MELDE("userdata %s: Sektor %llu, %llu Sektoren (%llu MiB); danach %s %s ab Sektor %llu\n", ud->name,
	      (unsigned long long)ud->start, (unsigned long long)ud->size, (unsigned long long)(ud->size * SEKTOR >> 20),
	      nf->partname, nf->name, (unsigned long long)nf->start);
	for (i = 0; i < NBP; i++) {
		const struct bpart *b = &BP[i];

		if (strcmp(b->lun, HU.lun) || ist_eigen(b))
			continue;
		if (ueberlappt(b->start, b->size, HU.start, HU.len))
			return fehl(1, "%s (%s) reicht in den Bereich hinter userdata", b->partname[0] ? b->partname : "?", b->name);
	}
	if (!HU.len)
		return fehl(4, "userdata reicht bis %s, die Partitionstabelle hat keinen Bereich hinter userdata", HU_NACHFOLGER);
	snprintf(pfad, sizeof(pfad), "%s/class/block/%s/queue/logical_block_size", SYS, HU.lun);
	if (zahl(pfad, &lbs) || !lbs || lbs % SEKTOR)
		return fehl(2, "%s nicht lesbar", pfad);
	if ((HU.start * SEKTOR) % 4096 || (HU.len * SEKTOR) % 4096 || (HU.start * SEKTOR) % lbs || (HU.len * SEKTOR) % lbs)
		return fehl(1, "Bereich hinter userdata (Sektor %llu, %llu Sektoren) nicht auf 4 KiB / %llu Byte ausgerichtet",
			    (unsigned long long)HU.start, (unsigned long long)HU.len, (unsigned long long)lbs);
	snprintf(pfad, sizeof(pfad), "%s/class/block/%s/size", SYS, HU.lun);
	if (zahl(pfad, &kap))
		return fehl(2, "%s nicht lesbar", pfad);
	if (HU.start + HU.len > kap)
		return fehl(1, "Bereich hinter userdata endet hinter %s (%llu Sektoren)", HU.lun, (unsigned long long)kap);
	if (HU.len * SEKTOR < HU_MIN)
		return fehl(4, "Bereich hinter userdata hat nur %llu MiB (mindestens %llu MiB)",
			    (unsigned long long)(HU.len * SEKTOR >> 20), (unsigned long long)(HU_MIN >> 20));
	for (i = 0; i < NBP; i++) {
		const struct bpart *b = &BP[i];

		if (!ist_eigen(b))
			continue;
		if (b->start != HU.start || b->size != HU.len)
			return fehl(1, "Kernel-Partition %s (Nummer %u) beschreibt Sektor %llu, %llu Sektoren statt des Bereichs",
				    b->name, HU_PNO, (unsigned long long)b->start, (unsigned long long)b->size);
		memcpy(HU.eigen, b->name, sizeof(HU.eigen));
	}
	MELDE("bereich hinter-userdata: %s Sektor %llu, %llu Sektoren (%llu MiB)%s%s\n", HU.lun,
	      (unsigned long long)HU.start, (unsigned long long)HU.len, (unsigned long long)(HU.len * SEKTOR >> 20),
	      HU.eigen[0] ? ", Kernel-Partition " : "", HU.eigen);
	return 0;
}

/* create the area as kernel partition HU_PNO (if not there yet) and map it as dm-linear */
static int hu_abbilden(int nurlesen)
{
	struct blkpg_partition bp;
	struct blkpg_ioctl_arg arg;
	char pfad[PATH_MAX];
	int fd, r;

	if (!HU.eigen[0]) {
		snprintf(pfad, sizeof(pfad), "%s/%s", DEVD, HU.lun);
		fd = open(pfad, O_RDONLY | O_CLOEXEC);
		if (fd < 0)
			return fehl(3, "%s: %s", pfad, strerror(errno));
		memset(&bp, 0, sizeof(bp));
		bp.start = (long long)(HU.start * SEKTOR);
		bp.length = (long long)(HU.len * SEKTOR);
		bp.pno = HU_PNO;
		memset(&arg, 0, sizeof(arg));
		arg.op = BLKPG_ADD_PARTITION;
		arg.datalen = sizeof(bp);
		arg.data = &bp;
		r = ioctl(fd, BLKPG, &arg);
		if (r)
			r = errno;
		close(fd);
		if (r)
			return fehl(3, "Partition %u auf %s nicht angelegt: %s", HU_PNO, HU.lun, strerror(r));
		r = hu_pruefen();	/* reads the table of the kernel anew, the new partition has to fit exactly */
		if (r)
			return r;
		if (!HU.eigen[0])
			return fehl(3, "Partition %u auf %s nach dem Anlegen nicht sichtbar", HU_PNO, HU.lun);
	}
	snprintf(pfad, sizeof(pfad), "%s/%s", DEVD, HU.eigen);
	fd = open(pfad, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return fehl(3, "%s: %s", pfad, strerror(errno));
	/*
	 * A partition created with BLKPG has no ro flag of its own; it is read-only only through its LUN.
	 * If somebody lifts the protection of the LUN (vendor_boot lies on the same LUN), it would be writable. Like all
	 * partitions it therefore gets its own flag; dm keeps writing all the same (see above).
	 */
	r = 1;
	if (ioctl(fd, BLKROSET, &r)) {
		r = errno;
		close(fd);
		return fehl(3, "%s nicht schreibschuetzbar: %s", pfad, strerror(r));
	}
	Z[0].basis = 0;
	Z[0].start = 0;
	Z[0].len = HU.len;
	NZ = 1;
	r = abbilden(fd, nurlesen);
	close(fd);
	if (!r)
		printf("partition %s %llu %llu\n", HU.eigen, (unsigned long long)HU.start, (unsigned long long)HU.len);
	return r;
}

int main(int argc, char **argv)
{
	const char *cmd = argc > 1 ? argv[1] : "";
	int fd, r, ro = 0;
	unsigned i;

	setvbuf(stdout, NULL, _IOLBF, 0);
	if (getenv("LISBON_SYS"))
		SYS = getenv("LISBON_SYS");
	if (getenv("LISBON_DEV"))
		DEVD = getenv("LISBON_DEV");
	if (!strcmp(cmd, "hinter-userdata") && argc >= 3) {
		int ab = !strcmp(argv[2], "abbilden");

		if ((strcmp(argv[2], "pruefen") || argc != 3) &&
		    (!ab || (argc != 3 && (argc != 4 || strcmp(argv[3], "--ro"))))) {
			fprintf(stderr, "Aufruf: %s hinter-userdata pruefen | hinter-userdata abbilden [--ro]\n", argv[0]);
			return 2;
		}
		snprintf(DMUUID, sizeof(DMUUID), "LISBON-HINTER-USERDATA");
		if (ab)
			ausgabe = 0;
		r = hu_pruefen();
		if (r) {
			printf("%s: %s\n", r == 4 ? "KEIN-PLATZ" : "ABWEICHUNG", fehler);
			return r;
		}
		if (ab) {
			r = hu_abbilden(argc == 4);
			if (r)
				printf("FEHLER: %s\n", fehler);
		}
		return r;
	}
	if (!strcmp(cmd, "tabelle") && argc == 2) {
		r = tabelle(0, 0, 1);
		if (r)
			fprintf(stderr, "lisbon-lpdm: %s\n", fehler);
		return r;
	}
	if (!strcmp(cmd, "entfernen") && argc == 2) {
		if (entfernen()) {
			fprintf(stderr, "lisbon-lpdm: %s\n", fehler);
			return 2;
		}
		return 0;
	}
	if (!strcmp(cmd, "abbilden") && argc == 5 && !strcmp(argv[4], "--ro"))
		ro = 1;
	if ((strcmp(cmd, "pruefen") || argc != 4) && (strcmp(cmd, "abbilden") || (argc != 4 && !ro)) ) {
		fprintf(stderr, "Aufruf: %s pruefen <super> <a|b> | abbilden <super> <a|b> [--ro] | hinter-userdata pruefen |"
			" hinter-userdata abbilden [--ro] | tabelle | entfernen\n", argv[0]);
		return 2;
	}
	if (strcmp(argv[3], "a") && strcmp(argv[3], "b")) {
		fprintf(stderr, "lisbon-lpdm: Slot '%s': a oder b angeben\n", argv[3]);
		return 2;
	}
	SLOT = argv[3][0];
	snprintf(DMUUID, sizeof(DMUUID), "LISBON-SUPER-%c", SLOT == 'a' ? 'A' : 'B');
	for (i = 0; i < NBASIS; i++)
		snprintf(ZNAME[i], sizeof(ZNAME[i]), "%s_%c", BASIS[i], SLOT);
	fd = open(argv[2], O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		fprintf(stderr, "lisbon-lpdm: %s: %s\n", argv[2], strerror(errno));
		return 2;
	}
	if (!strcmp(cmd, "abbilden"))
		ausgabe = 0;
	r = pruefe(fd);
	if (r) {
		printf("%s: %s\n", r == 4 ? "KEIN-PLATZ" : "ABWEICHUNG", fehler);
		close(fd);
		return r;
	}
	if (!strcmp(cmd, "abbilden")) {
		r = abbilden(fd, ro);
		if (r)
			printf("FEHLER: %s\n", fehler);
	}
	close(fd);
	return r;
}
