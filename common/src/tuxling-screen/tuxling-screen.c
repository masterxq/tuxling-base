// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * tuxling-screen - the charging screen of the switched-off phone, drawn straight into the frame buffer.
 *
 *   tuxling-screen charge [-l de] [-b seconds] [-w file]
 *       Speedometer of the charging power, like the application wattling. The display goes dark after -b seconds
 *       (default 20) or with a short press of the power key; another short press shows it again. Touches do nothing,
 *       in a pocket or a hand they come by themselves. Prints one word on standard output and ends:
 *         power      the power key was held for 2 s; a bar shows the time while it is held
 *         unplugged  the charger has gone
 *         continue   the file given with -w exists
 *       A line about the charge goes to standard error when the state changes and every 60 s, another one for the power key.
 *   tuxling-screen splash
 *       The start picture; it stays on the display after the program has ended.
 *
 *   For tests on a PC: -r dir reads sysfs below dir, -o file.ppm writes the picture instead of using the display.
 *
 * Exit status: 0 done, 1 error (no frame buffer), 2 wrong usage.
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/fb.h>
#include <linux/input.h>
#include <linux/kd.h>
#include <linux/vt.h>
#include <math.h>
#include <poll.h>
#include <stdint.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#define STB_TRUETYPE_IMPLEMENTATION
#define STBTT_STATIC
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#include "stb_truetype.h"
#pragma GCC diagnostic pop

#define EMBED(name, file) \
	__asm__(".section .rodata\n.balign 16\n" #name ":\n.incbin \"" file "\"\n.previous\n"); \
	extern const unsigned char name[]
EMBED(font_regular, "screen-regular.ttf");
EMBED(font_semibold, "screen-semibold.ttf");

#define PI 3.14159265f

/* The design is 412 x 860 units, centred on the display */
#define DESIGN_W 412.0f
#define DESIGN_H 860.0f
#define GAUGE_MAX 35.0f		/* W */
#define GAUGE_X 206.0f		/* centre of the gauge */
#define GAUGE_Y 280.0f
#define GAUGE_S (412.0f / 444.0f)

#define NIGHT 0x0E1118
#define ANTHRACITE 0x2B313A
#define ICE 0xDDE6EE
#define EMBER 0xE8833A
#define ICEBLUE 0x9CC9E0
#define QUIET 0x8A95A3

static int W, H;		/* pixels */
static float S, OY;		/* pixels per unit, top of the design */
static uint32_t *base;		/* everything that does not move */
static uint32_t *pic;		/* the picture on the display */
static const char *root = "";
static int german;

static double now(void)
{
	struct timespec t;

	clock_gettime(CLOCK_BOOTTIME, &t);
	return t.tv_sec + t.tv_nsec / 1e9;
}

static float clampf(float v, float lo, float hi)
{
	return v < lo ? lo : v > hi ? hi : v;
}

static const char *tr(const char *en, const char *de)
{
	return german ? de : en;
}

/* ---- pixels ---------------------------------------------------------------------------------------------------- */

static inline uint32_t mix(uint32_t a, uint32_t b, int t)	/* t 0..256 */
{
	uint32_t rb = ((a & 0xFF00FF) * (256 - t) + (b & 0xFF00FF) * t) >> 8;
	uint32_t g = ((a & 0x00FF00) * (256 - t) + (b & 0x00FF00) * t) >> 8;

	return (rb & 0xFF00FF) | (g & 0x00FF00);
}

static inline void blend(uint32_t *buf, int x, int y, uint32_t c, float a)
{
	if (x < 0 || y < 0 || x >= W || y >= H || a <= 0)
		return;
	buf[y * W + x] = mix(buf[y * W + x], c, a >= 1 ? 256 : (int)(a * 256));
}

/* Copies units x0..x1, y0..y1 from the still picture */
static void restore(float x0, float y0, float x1, float y1)
{
	int ax = clampf(x0 * S, 0, W), bx = clampf(ceilf(x1 * S), 0, W);
	int ay = clampf(OY + y0 * S, 0, H), by = clampf(ceilf(OY + y1 * S), 0, H);

	for (int y = ay; y < by; y++)
		memcpy(pic + y * W + ax, base + y * W + ax, (bx - ax) * 4);
}

static float glow(float x, float y, float cx, float cy, float rx, float ry)
{
	float a = (x - cx) / rx, b = (y - cy) / ry, f = 1 - a * a - b * b;

	return f > 0 ? f * f : 0;
}

static void sky(uint32_t *buf, float level)
{
	float l = 0.35f + 0.65f * level;

	for (int y = 0; y < H; y++) {
		float v = (y - H / 2) / S;

		for (int x = 0; x < W; x++) {
			float u = (x - W / 2) / S;
			float g = l * 0.55f * glow(u, v, -107, -150, 270, 270);
			float p = l * 0.50f * glow(u, v, 124, -169, 260, 280);
			float o = l * 0.55f * glow(u, v, 8, 0, 320, 270);
			float n = 52.9829189f * fmodf(x * 0.06711056f + y * 0.00583715f, 1);

			n -= (int)n;	/* noise of one step against banding */
			int R = 255 * (0.055f + 0.12f * g + 0.29f * p + 0.54f * o) + n;
			int G = 255 * (0.067f + 0.42f * g + 0.22f * p + 0.29f * o) + n;
			int B = 255 * (0.094f + 0.35f * g + 0.53f * p + 0.14f * o) + n;

			buf[y * W + x] = (R > 255 ? 255 : R) << 16 | (G > 255 ? 255 : G) << 8 | (B > 255 ? 255 : B);
		}
	}
}

/* A straight stroke between two points in units, with soft edges */
static void stroke(uint32_t *buf, float x0, float y0, float x1, float y1, float width, uint32_t c, float alpha)
{
	x0 *= S; x1 *= S; y0 = y0 * S + OY; y1 = y1 * S + OY;
	float r = width * S / 2, dx = x1 - x0, dy = y1 - y0, len = dx * dx + dy * dy;

	for (int y = fminf(y0, y1) - r - 1; y <= fmaxf(y0, y1) + r + 1; y++)
		for (int x = fminf(x0, x1) - r - 1; x <= fmaxf(x0, x1) + r + 1; x++) {
			float px = x + 0.5f - x0, py = y + 0.5f - y0;
			float t = len > 0 ? clampf((px * dx + py * dy) / len, 0, 1) : 0;

			blend(buf, x, y, c, alpha * clampf(r + 0.5f - hypotf(px - t * dx, py - t * dy), 0, 1));
		}
}

/* ---- text ------------------------------------------------------------------------------------------------------ */

static stbtt_fontinfo regular, semibold;

struct glyph {
	const stbtt_fontinfo *font;
	int cp, w, h, x0, y0;
	float size, adv;
	unsigned char *px;
};
static struct glyph cache[512];
static int ncache;

static const struct glyph *glyph(const stbtt_fontinfo *f, float size, int cp)
{
	for (int i = 0; i < ncache; i++)
		if (cache[i].font == f && cache[i].cp == cp && cache[i].size == size)
			return &cache[i];
	if (ncache == (int)(sizeof(cache) / sizeof(*cache)))
		return &cache[0];

	struct glyph *g = &cache[ncache++];
	float sc = stbtt_ScaleForMappingEmToPixels(f, size * S);
	int adv;

	g->font = f;
	g->cp = cp;
	g->size = size;
	stbtt_GetCodepointHMetrics(f, cp, &adv, NULL);
	g->adv = adv * sc;
	g->px = stbtt_GetCodepointBitmap(f, 0, sc, cp, &g->w, &g->h, &g->x0, &g->y0);
	return g;
}

static int utf8(const char **s)
{
	const unsigned char *p = (const unsigned char *)*s;
	int c = *p++;

	if (c >= 0xE0 && p[0] && p[1]) {
		c = (c & 15) << 12 | (p[0] & 63) << 6 | (p[1] & 63);
		p += 2;
	} else if (c >= 0xC0 && p[0]) {
		c = (c & 31) << 6 | (*p++ & 63);
	}
	*s = (const char *)p;
	return c;
}

static float text_width(const stbtt_fontinfo *f, float size, float spacing, const char *s)
{
	float w = 0;

	while (*s)
		w += glyph(f, size, utf8(&s))->adv / S + spacing;
	return w - spacing;
}

/* x, baseline y in units; align 0 left, 0.5 centre, 1 right */
static void text(uint32_t *buf, const stbtt_fontinfo *f, float size, float spacing, float x, float y, float align,
		 uint32_t c, const char *s)
{
	float px = (x - align * text_width(f, size, spacing, s)) * S;
	int py = lroundf(OY + y * S);

	while (*s) {
		const struct glyph *g = glyph(f, size, utf8(&s));
		int ox = lroundf(px) + g->x0;

		for (int j = 0; g->px && j < g->h; j++)
			for (int i = 0; i < g->w; i++)
				if (g->px[j * g->w + i])
					blend(buf, ox + i, py + g->y0 + j, c, g->px[j * g->w + i] / 255.0f);
		px += g->adv + spacing * S;
	}
}

/* ---- gauge ----------------------------------------------------------------------------------------------------- */

#define ARC_R 155.0f
#define ARC_HALF 6.5f
#define HALO 42.0f
#define SWEEP (1.5f * PI)
#define START (0.75f * PI)

struct arcpx {			/* a pixel near the arc, once computed */
	uint32_t pos, warm;
	float t, d, x, y;	/* angle from the start, distance to the full circle, place in units */
};
static struct arcpx *arcs;	/* sorted by angle: slice i starts at slice[i] */
#define SLICES 720
static int slice[SLICES + 1];
static float halo_lut[(int)HALO * 8 + 2];

static float turn(float w)	/* radians, clockwise from the right */
{
	return START + SWEEP * clampf(w / GAUGE_MAX, 0, 1);
}

static void gauge_point(float a, float r, float *x, float *y)
{
	*x = GAUGE_X + GAUGE_S * r * cosf(a);
	*y = GAUGE_Y + GAUGE_S * r * sinf(a);
}

static void gauge_line(uint32_t *buf, float a, float r0, float r1, float width, uint32_t c, float alpha)
{
	float x0, y0, x1, y1;

	gauge_point(a, r0, &x0, &y0);
	gauge_point(a, r1, &x1, &y1);
	stroke(buf, x0, y0, x1, y1, width * GAUGE_S, c, alpha);
}

static float cap(float x, float y, float a)
{
	return hypotf(x - ARC_R * cosf(a), y - ARC_R * sinf(a));
}

static int slice_of(float t)
{
	int i = t * SLICES / (2 * PI);

	return i < 0 ? 0 : i >= SLICES ? SLICES - 1 : i;
}

static int gauge_init(void)
{
	float out = ARC_R + ARC_HALF + HALO, in = ARC_R - ARC_HALF - HALO, k = S * GAUGE_S;
	float cx = GAUGE_X * S, cy = OY + GAUGE_Y * S;
	struct arcpx *all;
	int n = 0;

	for (unsigned i = 0; i < sizeof(halo_lut) / sizeof(*halo_lut); i++) {
		float d = i / 8.0f;

		halo_lut[i] = 0.6f * expf(-d / 10) * clampf((HALO - d) / 20, 0, 1);
	}
	n = PI * (out * out - in * in) * k * k * 1.02f + 10000;
	all = malloc(sizeof(*all) * n);
	arcs = malloc(sizeof(*arcs) * n);
	if (!all || !arcs)
		return -1;
	n = 0;
	for (int y = fmaxf(0, cy - out * k); y < fminf(H, cy + out * k); y++)
		for (int x = fmaxf(0, cx - out * k); x < fminf(W, cx + out * k); x++) {
			float u = (x + 0.5f - cx) / k, v = (y + 0.5f - cy) / k, r = hypotf(u, v);

			if (r < in || r > out)
				continue;
			struct arcpx *p = &all[n++];
			float f = clampf((u + ARC_R) / (2 * ARC_R), 0, 1);

			p->pos = y * W + x;
			p->x = u;
			p->y = v;
			p->d = fabsf(r - ARC_R);
			p->t = atan2f(v, u) - START;
			if (p->t < 0)
				p->t += 2 * PI;
			p->warm = f < 0.55f ? mix(ICEBLUE, 0xE8C38A, 256 * f / 0.55f)
					    : mix(0xE8C38A, EMBER, 256 * (f - 0.55f) / 0.45f);

			float d = (p->t <= SWEEP ? p->d : fminf(cap(u, v, START), cap(u, v, START + SWEEP))) - ARC_HALF;

			base[p->pos] = mix(base[p->pos], ANTHRACITE, 256 * clampf(0.5f - d * k, 0, 1));
		}
	for (int i = 0; i < n; i++)
		slice[slice_of(all[i].t) + 1]++;
	for (int i = 0; i < SLICES; i++)
		slice[i + 1] += slice[i];
	for (int i = n - 1, at[SLICES], init = 0; i >= 0; i--) {
		if (!init++)
			memcpy(at, slice + 1, sizeof(at));
		arcs[--at[slice_of(all[i].t)]] = all[i];
	}
	free(all);
	for (int i = 0; i <= 2 * GAUGE_MAX; i++) {
		int big = i % 10 == 0;
		float a = turn(i / 2.0f);

		gauge_line(base, a, 172, big ? 184 : 177, big ? 2 : 1.2f, big ? ICE : 0x5B6672, 1);
		if (big) {
			char s[16];
			float x, y;

			gauge_point(a, 197, &x, &y);
			snprintf(s, sizeof(s), "%d", i / 2);
			text(base, &regular, 13, 0, x, y + 4.6f, 0.5f, QUIET, s);
		}
	}
	return 0;
}

/* Draws the part of the gauge between the last needle and the new one, or all of it (all = 1) */
static void gauge_draw(float watt, float mark, int all)
{
	static float was_a, was_mark;
	float a = SWEEP * clampf(watt / GAUGE_MAX, 0, 1), k = S * GAUGE_S, on = clampf(watt / 0.35f, 0, 1);
	float ex = ARC_R * cosf(START + a), ey = ARC_R * sinf(START + a);
	float sx = ARC_R * cosf(START), sy = ARC_R * sinf(START);
	float reach = 0.45f;	/* angle that the glow of an end covers */
	float in = (ARC_R - ARC_HALF - HALO) * GAUGE_S, m = mark > 0 ? turn(mark) - START : -1;
	float lo = fminf(a, was_a) - reach, hi = fmaxf(a, was_a) + reach;
	char s[16];

	if (all || !(fabsf(mark - was_mark) < 0.01f || (isnan(mark) && isnan(was_mark))) || a < 0.1f || was_a < 0.1f) {
		lo = 0;		/* the glow of the start reaches around */
		hi = 2 * PI;
	}
	if (m >= 0 && m > lo - 0.1f && m < lo)
		lo = m - 0.1f;	/* the mark is drawn as a whole or not at all */
	if (m >= 0 && m > hi && m < hi + 0.1f)
		hi = m + 0.1f;
	was_a = a;
	was_mark = mark;

	for (int y = (GAUGE_Y - in) * S; y <= (GAUGE_Y + in) * S; y++) {	/* the disk inside */
		float v = y - GAUGE_Y * S, w = in * in * S * S - v * v;
		int h = w > 0 ? sqrtf(w) : 0, at = (y + (int)OY) * W + (int)(GAUGE_X * S) - h;

		memcpy(pic + at, base + at, 2 * h * 4);
	}
	for (int i = slice[slice_of(lo)]; i < slice[slice_of(hi) + 1]; i++) {
		const struct arcpx *p = &arcs[i];
		uint32_t c = base[p->pos];
		float d = p->d;

		if (p->t > a) {	/* beyond the needle or before the start: the round ends */
			float e = (p->x - ex) * (p->x - ex) + (p->y - ey) * (p->y - ey);
			float b = (p->x - sx) * (p->x - sx) + (p->y - sy) * (p->y - sy);

			d = b < e ? b : e;
			d = d > (HALO + ARC_HALF) * (HALO + ARC_HALF) ? 2 * HALO : sqrtf(d);
		}
		d -= ARC_HALF;
		if (d < HALO) {
			float full = clampf(0.5f - d * k, 0, 1), h = halo_lut[d > 0 ? (int)(d * 8) : 0];

			c = mix(c, p->warm, 256 * on * (full + (1 - full) * h));
		}
		pic[p->pos] = c;
	}
	if (m >= 0 && m >= lo && m <= hi)
		gauge_line(pic, turn(mark), 146, 188, 2.5f, ICE, 0.55f);
	/* needle: rows of a triangle from r 139 (16 wide) to r 119 */
	for (float r = 119; r <= 139; r += 0.5f / k) {
		float w = 8 * (r - 119) / 20, c = cosf(START + a), n = sinf(START + a);

		for (float q = -w; q <= w; q += 0.5f / k) {
			int x = (GAUGE_X + GAUGE_S * (r * c - q * n)) * S, y = OY + (GAUGE_Y + GAUGE_S * (r * n + q * c)) * S;

			blend(pic, x, y, EMBER, 1);
		}
	}
	snprintf(s, sizeof(s), "%.1f", watt < 0.05f ? 0 : watt);
	for (char *p = s; german && *p; p++)
		if (*p == '.')
			*p = ',';
	float w = text_width(&semibold, 84, -3, s), unit = text_width(&regular, 30, 0, "W");
	float x = DESIGN_W / 2 - (w + 7 + unit) / 2;

	text(pic, &semibold, 84, -3, x, 296, 0, ICE, s);
	text(pic, &regular, 30, 0, x + w + 7, 296, 0, EMBER, "W");
}

/* ---- penguin --------------------------------------------------------------------------------------------------- */

/* The mark in its own units (120 x 120), sampled 4 x 4 */
static struct {
	int w, h, x, y;
	float k;		/* pixels per unit of the mark */
	unsigned char *body, *belly, *dark, *ember;
} peng;

static float bez(float a, float b, float c, float d, float t)
{
	float u = 1 - t;

	return u * u * u * a + 3 * u * u * t * b + 3 * u * t * t * c + t * t * t * d;
}

static int in_round(float x, float y, float rx, float ry, float w, float h, float r)
{
	float dx = fmaxf(fmaxf(rx + r - x, x - (rx + w - r)), 0), dy = fmaxf(fmaxf(ry + r - y, y - (ry + h - r)), 0);

	return x >= rx && x <= rx + w && y >= ry && y <= ry + h && dx * dx + dy * dy <= r * r;
}

static int in_belly(float x, float y)
{
	static float top[45];	/* upper edge at x = 38 .. 82 */

	if (!top[22]) {
		for (int i = 0; i < 45; i++)
			top[i] = 48;
		for (float t = 0; t <= 1; t += 0.002f) {
			int l = lroundf(bez(38, 38, 52, 60, t) - 38);
			float v = bez(48, 32, 28, 40, t);

			if (v < top[l])
				top[l] = top[44 - l] = v;
		}
		top[22] = 40;
	}
	if (x < 38 || x > 82 || y > 98)
		return 0;
	if (y >= 48)
		return in_round(x, y, 38, 40, 44, 58, 10);
	float f = x - 38;
	int i = f;

	return i >= 44 ? y >= top[44] : y >= top[i] + (top[i + 1] - top[i]) * (f - i);
}

static int penguin_init(float ux, float uy, float scale)
{
	peng.k = S * scale;
	peng.w = 66 * peng.k;	/* x 27..93, y 7..113 */
	peng.h = 106 * peng.k;
	peng.x = ux * S;
	peng.y = OY + uy * S;
	size_t n = (size_t)peng.w * peng.h;

	peng.body = calloc(4, n);
	if (!peng.body)
		return -1;
	peng.belly = peng.body + n;
	peng.dark = peng.belly + n;
	peng.ember = peng.dark + n;
	for (int j = 0; j < peng.h; j++)
		for (int i = 0; i < peng.w; i++) {
			int b = 0, w = 0, d = 0, e = 0;

			for (int q = 0; q < 16; q++) {
				float x = 27 + (i + (q % 4 + 0.5f) / 4) / peng.k, y = 7 + (j + (q / 4 + 0.5f) / 4) / peng.k;
				float l = hypotf(x - 51, y - 45), r = hypotf(x - 69, y - 45);

				b += in_round(x, y, 28, 8, 64, 100, 18);
				w += in_belly(x, y);
				d += l < 3.2f || r < 3.2f || in_round(x, y, 52, 15, 16, 4, 2);
				e += (y >= 53 && y <= 62 && fabsf(x - 60) <= 7 * (62 - y) / 9) ||
				     (y > 107 && (in_round(x, y, 34, 104, 18, 8, 4) || in_round(x, y, 68, 104, 18, 8, 4)) &&
				      !in_round(x, y, 28, 8, 64, 100, 18));
			}
			size_t p = (size_t)j * peng.w + i;

			peng.body[p] = b * 255 / 16;
			peng.belly[p] = w * 255 / 16;
			peng.dark[p] = d * 255 / 16;
			peng.ember[p] = e * 255 / 16;
		}
	return 0;
}

static void penguin_draw(float level, float phase, float alpha)
{
	float top = 98 - level * 66, wave = level > 0.02f && level < 0.98f ? 1.4f : 0;

	for (int i = 0; i < peng.w; i++) {
		float edge = (top + wave * sinf((27 + i / peng.k) / 6 + phase) - 7) * peng.k;

		for (int j = 0; j < peng.h; j++) {
			size_t p = (size_t)j * peng.w + i;
			int x = peng.x + i, y = peng.y + j;

			if (!(peng.body[p] | peng.ember[p]) || x < 0 || y < 0 || x >= W || y >= H)
				continue;
			uint32_t c = base[y * W + x], b = c;

			c = mix(c, ANTHRACITE, peng.body[p] * 256 / 255);
			c = mix(c, mix(0x56616E, ICE, 256 * clampf(j - edge + 0.5f, 0, 1)), peng.belly[p] * 256 / 255);
			c = mix(c, 0x0F1216, peng.dark[p] * 256 / 255);
			c = mix(c, EMBER, peng.ember[p] * 256 / 255);
			pic[y * W + x] = alpha < 1 ? mix(b, c, 256 * alpha) : c;
		}
	}
}

/* ---- power supplies -------------------------------------------------------------------------------------------- */

enum state { CONNECTING, SLOW, NORMAL, PD, DIRECT, WARM, FULL, LIMIT, TOO_COLD, TOO_HOT, PAUSED, UNPLUGGED };

static const char *const state_name[] = {
	"connecting", "slow", "normal", "pd", "direct", "warm", "full", "limit", "too-cold", "too-hot", "paused", "unplugged"
};

struct reading {
	enum state state;
	int plugged, percent, limit;
	float cv, ca, cmax;	/* charger: V, A, W; NAN unknown */
	float bv, ba, temp, full, charge;
};

static int slurp(char *buf, size_t n, const char *dir, const char *name)
{
	char p[1024];
	int fd, r;

	snprintf(p, sizeof(p), "%s/%s", dir, name);
	fd = open(p, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return buf[0] = 0, -1;
	r = read(fd, buf, n - 1);
	close(fd);
	buf[r > 0 ? r : 0] = 0;
	buf[strcspn(buf, "\n")] = 0;
	return r > 0 ? 0 : -1;
}

static float value(const char *dir, const char *name, float scale)
{
	char b[64], *e;
	double v;

	if (slurp(b, sizeof(b), dir, name))
		return NAN;
	v = strtod(b, &e);
	return e == b ? NAN : v * scale;
}

static float better(float a, float b)
{
	return isnan(a) ? b : isnan(b) ? a : a > b ? a : b;
}

static int starts(const char *s, const char *p)
{
	return !strncmp(s, p, strlen(p));
}

static int throttled(void)
{
	char path[512], d[800], b[64];
	struct dirent *e;
	int hit = 0;
	DIR *dir;

	snprintf(path, sizeof(path), "%.400s/sys/class/thermal", root);
	dir = opendir(path);
	while (dir && (e = readdir(dir))) {
		if (!starts(e->d_name, "cooling_device"))
			continue;
		snprintf(d, sizeof(d), "%s/%.60s", path, e->d_name);
		slurp(b, sizeof(b), d, "type");
		if ((starts(b, "mt6360-chg") || starts(b, "sc8551") || starts(b, "pmi8998-charger")) && value(d, "cur_state", 1) > 0)
			hit = 1;
	}
	if (dir)
		closedir(dir);
	return hit;
}

/* The most a USB Power Delivery charger offers */
static float offered(const char *partner)
{
	char path[512], d[800];
	struct dirent *e;
	float w = NAN;
	DIR *dir;

	snprintf(path, sizeof(path), "%.400s/usb_power_delivery/source-capabilities", partner);
	dir = opendir(path);
	while (dir && (e = readdir(dir))) {
		if (!strchr(e->d_name, ':'))
			continue;
		snprintf(d, sizeof(d), "%s/%.40s", path, e->d_name);
		float a = value(d, "maximum_current", 1e-3f);

		w = better(w, value(d, "voltage", 1e-3f) * a);
		w = better(w, value(d, "maximum_voltage", 1e-3f) * a);
	}
	if (dir)
		closedir(dir);
	return w;
}

static void look(struct reading *r)
{
	char path[512], d[800], b[160], status[32] = "";
	int online = 0, contract = 0, pd = 0, direct = 0, charging;
	struct dirent *e;
	DIR *dir;

	*r = (struct reading){ .percent = -1, .limit = 100, .cv = NAN, .ca = NAN, .cmax = NAN, .bv = NAN, .ba = NAN,
			       .temp = NAN, .full = NAN, .charge = NAN };
	snprintf(path, sizeof(path), "%.400s/sys/class/power_supply", root);
	dir = opendir(path);
	while (dir && (e = readdir(dir))) {
		if (e->d_name[0] == '.')
			continue;
		snprintf(d, sizeof(d), "%s/%.90s", path, e->d_name);
		slurp(b, sizeof(b), d, "type");
		if (!strcmp(b, "Battery")) {
			slurp(status, sizeof(status), d, "status");
			r->percent = value(d, "capacity", 1);
			r->bv = value(d, "voltage_now", 1e-6f);
			r->ba = value(d, "current_now", 1e-6f);
			r->temp = value(d, "temp", 0.1f);
			r->full = value(d, "charge_full", 1e-6f);
			r->charge = value(d, "charge_now", 1e-6f);
			float l = value(d, "charge_control_end_threshold", 1);

			if (l > 0 && l < 100)
				r->limit = l;
			continue;
		}
		if (!(value(d, "online", 1) > 0))
			continue;
		online = 1;
		float v = value(d, "voltage_now", 1e-6f), a = value(d, "current_now", 1e-6f);

		if (starts(e->d_name, "tcpm-source-psy")) {	/* what was agreed, not what flows */
			float w = better(v, value(d, "voltage_max", 1e-6f)) * value(d, "current_max", 1e-6f);

			if (!(w > 0))	/* nothing: the charger is not known to the port, as behind a USB-A cable */
				continue;
			contract = 1;
			slurp(b, sizeof(b), d, "usb_type");
			pd = strstr(b, "[PD") != NULL;
			r->cmax = better(r->cmax, w);
			continue;
		}
		if (starts(e->d_name, "pmi8998-charger"))	/* the input limit for the type of charger, at 5 V */
			r->cmax = better(r->cmax, 5 * value(d, "current_max", 1e-6f));
		if (starts(e->d_name, "sc8551"))
			direct = 1;
		if (!isnan(v) && !isnan(a)) {	/* in parallel on the same input */
			r->cv = better(r->cv, v);
			r->ca = (isnan(r->ca) ? 0 : r->ca) + fmaxf(a, 0);
		}
	}
	if (dir)
		closedir(dir);

	r->plugged = online;
	snprintf(d, sizeof(d), "%.400s/sys/class/typec/port0", root);
	slurp(b, sizeof(b), d, "power_role");
	if (strstr(b, "[sink]")) {
		snprintf(d, sizeof(d), "%.400s/sys/class/typec/port0-partner", root);
		if (!access(d, F_OK)) {
			r->plugged = 1;		/* stays while the charger resets its contract */
			r->cmax = better(r->cmax, offered(d));
		}
	}

	charging = !strcmp(status, "Charging");
	if (!r->plugged)
		r->state = UNPLUGGED;
	else if (!strcmp(status, "Full"))
		r->state = FULL;
	else if (r->limit < 100 && r->percent >= r->limit)
		r->state = LIMIT;
	else if (!online)
		r->state = CONNECTING;
	else if (!charging)
		r->state = r->temp <= 1 ? TOO_COLD : r->temp >= 50 ? TOO_HOT : PAUSED;
	else if (throttled())
		r->state = WARM;
	else if (direct)
		r->state = DIRECT;
	else if (pd && r->cv > 6)
		r->state = PD;
	else if (contract && r->cmax < 4)
		r->state = SLOW;
	else
		r->state = NORMAL;
}

static const char *state_text(enum state s)
{
	switch (s) {
	case CONNECTING: return tr("Connecting…", "Verbinden …");
	case SLOW: return tr("Slow charging, USB", "Langsames Laden, USB");
	case NORMAL: return tr("Charging", "Laden");
	case PD: return tr("Fast charging, USB PD", "Schnellladen, USB-PD");
	case DIRECT: return tr("Direct charging", "Direktladen");
	case WARM: return tr("Reduced, too warm", "Gedrosselt, zu warm");
	case FULL: return tr("Battery full", "Akku voll");
	case LIMIT: return tr("Charge limit reached", "Ladelimit erreicht");
	case TOO_COLD: return tr("Paused, battery cold", "Pause, Akku zu kalt");
	case TOO_HOT: return tr("Paused, battery hot", "Pause, Akku zu heiß");
	case PAUSED: return tr("Not charging", "Lädt nicht");
	default: return tr("Switching off…", "Schaltet aus …");
	}
}

/* Seconds until the limit; the current falls exponentially above 85 % */
static int seconds_left(const struct reading *r, float amp)
{
	float knee = 0.85f * r->full, end = r->full * r->limit / 100, h = 0;

	if (isnan(r->charge) || !(r->full > 0) || !(amp > 0.05f) || r->charge >= end)
		return -1;
	if (r->charge < knee)
		h = (fminf(knee, end) - r->charge) / amp;
	if (end > knee)
		h += (end - fmaxf(knee, r->charge)) / (amp > 0.27f ? (amp - 0.25f) / logf(amp / 0.25f) : amp);
	return h * 3600;
}

/* ---- the screen as a whole ------------------------------------------------------------------------------------- */

static float watts(const struct reading *r)
{
	float w = r->cv * r->ca;

	if (!r->plugged)
		return 0;
	return isnan(w) ? fmaxf(0, isnan(r->bv * r->ba) ? 0 : r->bv * r->ba) : w;
}

static void number(char *s, size_t n, float v, int digits, const char *unit)
{
	if (isnan(v)) {
		snprintf(s, n, "–");
		return;
	}
	snprintf(s, n, "%.*f %s", digits, v, unit);
	for (; german && *s; s++)
		if (*s == '.')
			*s = ',';
}

#define PENG_X 118.0f
#define PENG_Y 473.0f

static void info_draw(const struct reading *r, int left)
{
	char s[64], t[32];
	const float col[2] = { 30, 220 };

	/* kind of charging, inside the gauge: gauge_draw() has cleared the place */
	text(pic, &regular, 16, 0, DESIGN_W / 2, 330, 0.5f, ICEBLUE, state_text(r->state));

	restore(200, 470, DESIGN_W, 590);
	if (r->percent >= 0)
		snprintf(s, sizeof(s), tr("%d%%", "%d %%"), r->percent);
	else
		snprintf(s, sizeof(s), "–");
	text(pic, &semibold, 46, 0, 210, 530, 0, ICE, s);
	if (left > 0 && left < 48 * 3600) {
		int m = left < 3600 ? (left + 59) / 60 : (left + 150) / 300 * 5;

		if (m < 60)
			snprintf(t, sizeof(t), "%d min", m);
		else
			snprintf(t, sizeof(t), "%d h %02d", m / 60, m % 60);
		if (r->limit < 100)
			snprintf(s, sizeof(s), tr("%d%% in %s", "%d %% in %s"), r->limit, t);
		else
			snprintf(s, sizeof(s), tr("full in %s", "voll in %s"), t);
		text(pic, &regular, 16, 0, 210, 560, 0, QUIET, s);
	}

	restore(0, 664, DESIGN_W, 800);
	for (int c = 0; c < 2; c++)
		for (int i = 0; i < 3; i++) {
			if (!c)
				number(s, sizeof(s), i == 0 ? r->cv : i == 1 ? r->ca : r->cmax, i == 0 ? 1 : i == 1 ? 2 : 0,
				       i == 0 ? "V" : i == 1 ? "A" : "W");
			else
				number(s, sizeof(s), i == 0 ? r->bv : i == 1 ? r->ba : r->temp, i == 2 ? 0 : 2,
				       i == 0 ? "V" : i == 1 ? "A" : "°C");
			text(pic, &regular, 16, 0, col[c] + 162, 690 + 40 * i, 1, ICE, s);
		}
}

/* The power key is held: how far it is (0..1), or nothing (negative) */
#define HOLD_Y 806.0f

static void hold_draw(float part)
{
	restore(0, HOLD_Y, DESIGN_W, DESIGN_H);
	if (part < 0)
		return;
	text(pic, &regular, 16, 0, DESIGN_W / 2, HOLD_Y + 18, 0.5f, ICE,
	     part < 1 ? tr("Keep holding to start", "Zum Starten weiter halten") : tr("Starting, release the key", "Startet, Taste loslassen"));
	stroke(pic, 106, HOLD_Y + 36, 306, HOLD_Y + 36, 6, ANTHRACITE, 1);
	if (part > 0)
		stroke(pic, 106, HOLD_Y + 36, 106 + 200 * fminf(part, 1), HOLD_Y + 36, 6, EMBER, 1);
}

static void still_labels(void)
{
	const char *l[2][4] = {
		{ tr("Charger", "Ladegerät"), tr("Voltage", "Spannung"), tr("Current", "Strom"), tr("Up to", "Kann bis") },
		{ tr("Battery", "Akku"), tr("Voltage", "Spannung"), tr("Current", "Strom"), tr("Temperature", "Temperatur") },
	};

	for (int c = 0; c < 2; c++) {
		float x = c ? 220 : 30;

		text(base, &regular, 16, 0, x, 653, 0, ICE, l[c][0]);
		for (int i = 0; i < 3; i++) {
			stroke(base, x, 665 + 40 * i, x + 162, 665 + 40 * i, 1, 0xFFFFFF, 0.09f);
			text(base, &regular, 16, 0, x, 690 + 40 * i, 0, QUIET, l[c][i + 1]);
		}
	}
}

/* ---- display and input ----------------------------------------------------------------------------------------- */

static int fb = -1, tty = -1;
static struct fb_fix_screeninfo fix;
static char light[280];
static int light_max = 255;

static int display_open(void)
{
	struct fb_var_screeninfo v;

	fb = open("/dev/fb0", O_RDWR | O_CLOEXEC);
	if (fb < 0 || ioctl(fb, FBIOGET_VSCREENINFO, &v) || ioctl(fb, FBIOGET_FSCREENINFO, &fix) || v.bits_per_pixel != 32) {
		fprintf(stderr, "no usable /dev/fb0\n");
		return -1;
	}
	W = v.xres;
	H = v.yres;
	/* the text console must not write over the picture */
	tty = open("/dev/tty0", O_RDWR | O_CLOEXEC | O_NOCTTY);
	if (tty >= 0)
		ioctl(tty, KDSETMODE, KD_GRAPHICS);
	return 0;
}

static void show(float y0, float y1)	/* rows in units */
{
	int a = clampf(OY + y0 * S, 0, H), b = clampf(ceilf(OY + y1 * S), 0, H);

	if (fb < 0)
		return;
	if (fix.line_length == (unsigned)W * 4) {
		if (pwrite(fb, pic + a * W, (size_t)(b - a) * W * 4, (off_t)a * W * 4) < 0)
			return;
	} else {
		for (int y = a; y < b; y++)
			if (pwrite(fb, pic + y * W, W * 4, (off_t)y * fix.line_length) < 0)
				return;
	}
}

static void light_find(void)
{
	struct dirent *e;
	DIR *dir = opendir("/sys/class/backlight");

	while (dir && (e = readdir(dir)))
		if (e->d_name[0] != '.') {
			snprintf(light, sizeof(light), "/sys/class/backlight/%.200s", e->d_name);
			float m = value(light, "max_brightness", 1);

			if (m > 0)
				light_max = m;
			break;
		}
	if (dir)
		closedir(dir);
}

static void light_set(int percent)
{
	char p[300], b[16];
	int fd, n;

	if (!light[0])
		return;
	snprintf(p, sizeof(p), "%s/brightness", light);
	n = snprintf(b, sizeof(b), "%d", (percent * light_max + 50) / 100);
	fd = open(p, O_WRONLY | O_CLOEXEC);
	if (fd < 0 || write(fd, b, n) != n)
		fprintf(stderr, "brightness %d %%: %s\n", percent, strerror(errno));
	if (fd >= 0)
		close(fd);
}

static struct pollfd in[12];
static int nin;

static void input_find(void)
{
	char p[32];

	for (int i = 0; i < 32 && nin < (int)(sizeof(in) / sizeof(*in)); i++) {
		unsigned long key[(KEY_MAX + 1 + 63) / 64] = { 0 };

		snprintf(p, sizeof(p), "/dev/input/event%d", i);
		int fd = open(p, O_RDONLY | O_NONBLOCK | O_CLOEXEC);

		if (fd < 0)
			continue;
		ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(key)), key);
		if (key[KEY_POWER / 64] >> KEY_POWER % 64 & 1)
			in[nin++] = (struct pollfd){ .fd = fd, .events = POLLIN };
		else
			close(fd);
	}
}

/* ---- charge ---------------------------------------------------------------------------------------------------- */

#define HOLD_S 2.0
#define SHORT_S 0.8
#define UNPLUG_S 3.0
#define FIRST_S 20.0	/* until the charger has to be there at first: the port driver starts together with this program */
#define FRAME_MS 33

static void report(const struct reading *r)
{
	fprintf(stderr, "state=%s percent=%d charger=%.2fV/%.2fA/%.0fW battery=%.3fV/%.2fA temp=%.1f limit=%d\n",
		state_name[r->state], r->percent, r->cv, r->ca, r->cmax, r->bv, r->ba, r->temp, r->limit);
}

static const char *charge(double lit_s, const char *weiter)
{
	struct reading r;
	double t0 = now(), lit_until = t0 + lit_s, next_look = 0, next_report = 0, down = 0, gone = 0, steady = 0, last = t0;
	float shown = 0, drawn = -1, amp = 0, phase = 0;
	int dark = 0, left = -1, frame = 0, seen = 0, fresh = 1, woke = 0, hint = 0;
	enum state was = UNPLUGGED;

	light_find();
	input_find();
	look(&r);
	memcpy(pic, base, (size_t)W * H * 4);
	penguin_draw(fmaxf(r.percent, 0) / 100, 0, 1);
	gauge_draw(0, r.cmax, 1);
	info_draw(&r, -1);
	show(-OY / S, DESIGN_H + OY / S + 1);
	light_set(40);

	for (;;) {
		double t = now();

		if (weiter && !access(weiter, F_OK))
			return "continue";
		if (down && t - down >= HOLD_S) {
			fprintf(stderr, "power key held\n");
			hold_draw(1);
			show(HOLD_Y, DESIGN_H);
			return "power";
		}
		if (!nin && fmod(t, 5) < 0.1)
			input_find();

		if (t >= next_look) {
			look(&r);
			next_look = t + (dark ? 2 : 0.5);
			fresh = 1;
			if (r.plugged) {
				seen = 1;
				gone = 0;
			} else if (!gone) {
				gone = t;
			}
			if (gone && t - gone >= (seen ? UNPLUG_S : FIRST_S))
				return "unplugged";
			if (!seen)
				r.state = CONNECTING;
			if (r.state != was || t >= next_report) {
				report(&r);
				next_report = t + 60;
			}
			if (r.state != was && (r.state == UNPLUGGED || was == UNPLUGGED))
				lit_until = fmax(lit_until, t + (r.state == UNPLUGGED ? UNPLUG_S + 1 : lit_s));
			if (r.state != was || fabsf(r.ba - amp) > 0.3f + 0.3f * fabsf(amp)) {
				amp = r.ba;	/* ramps up after plugging in */
				steady = t;
			} else {
				amp += (r.ba - amp) * 0.15f;
			}
			was = r.state;
			left = t - steady > 2.5 && r.plugged && r.state != FULL && r.state != LIMIT ? seconds_left(&r, amp) : -1;
		}

		if (dark && t < lit_until) {
			dark = 0;
			next_look = 0;
			last = t;
			drawn = -1;
			/* the picture is current before the light goes on */
			look(&r);
			if (!seen)
				r.state = CONNECTING;
			shown = 0;
			gauge_draw(0, r.cmax, 1);
			info_draw(&r, left);
			hold_draw(-1);
			show(0, DESIGN_H);
			light_set(40);
		} else if (!dark && t >= lit_until) {
			dark = 1;
			light_set(0);
		}

		if (!dark) {
			float dt = fminf(t - last, 0.1f), w = watts(&r);

			last = t;
			shown += (w - shown) * (1 - expf(-dt / 0.35f));
			if (fabsf(w - shown) < 0.02f)
				shown = w;
			if (fresh || fabsf(shown - drawn) > 0.01f) {
				gauge_draw(shown, r.cmax, 0);
				info_draw(&r, left);
				drawn = shown;
				show(GAUGE_Y - 200, fresh ? 800 : GAUGE_Y + 200);
				fresh = 0;
			}
			if (r.ba > 0.05f && ++frame % 2 == 0) {
				phase = fmodf(phase + 4 * dt, 2 * PI);
				penguin_draw(fmaxf(r.percent, 0) / 100, phase, 1);
				show(PENG_Y, PENG_Y + 112);
			}
		}

		if (!dark && (down || hint)) {
			hint = down > 0;
			hold_draw(hint ? (t - down) / HOLD_S : -1);
			show(HOLD_Y, DESIGN_H);
		}

		int wait = dark ? (next_look - now()) * 1000 : FRAME_MS - (now() - t) * 1000;

		if (down)
			wait = fmin(wait, 100);
		if (poll(in, nin, wait < 1 ? 1 : wait) > 0)
			for (int i = 0; i < nin; i++) {
				struct input_event e;

				if (in[i].revents & (POLLERR | POLLHUP | POLLNVAL)) {
					close(in[i].fd);
					in[i--] = in[--nin];
					continue;
				}
				while (in[i].revents && read(in[i].fd, &e, sizeof(e)) == sizeof(e)) {
					if (e.type == EV_KEY && e.code == KEY_POWER) {
						if (e.value && !down) {
							down = now();
							woke = dark;
							fprintf(stderr, "power key pressed\n");
							lit_until = down + lit_s;
						} else if (!e.value) {
							/* the press that lit the display does not put it out again */
							if (down && !woke && now() - down < SHORT_S)
								lit_until = 0;
							if (down)
								fprintf(stderr, "power key released after %.1f s\n", now() - down);
							down = 0;
						}
					}
				}
			}
	}
}

/* ---- main ------------------------------------------------------------------------------------------------------ */

static int prepare(void)
{
	S = fminf(W / DESIGN_W, H / DESIGN_H);
	if (S * DESIGN_W < W - 1)
		return fprintf(stderr, "landscape displays are not supported\n"), -1;
	OY = (H - DESIGN_H * S) / 2;
	base = malloc((size_t)W * H * 4);
	pic = malloc((size_t)W * H * 4);
	if (!base || !pic || !stbtt_InitFont(&regular, font_regular, 0) || !stbtt_InitFont(&semibold, font_semibold, 0))
		return -1;
	return 0;
}

static int ppm(const char *file)
{
	FILE *f = fopen(file, "wb");

	if (!f)
		return perror(file), 1;
	fprintf(f, "P6 %d %d 255\n", W, H);
	for (int i = 0; i < W * H; i++) {
		fputc(pic[i] >> 16, f);
		fputc(pic[i] >> 8, f);
		fputc(pic[i], f);
	}
	return fclose(f) ? 1 : 0;
}

/* ---- splash ---------------------------------------------------------------------------------------------------- */

#define TAKEOVER_S 60.0	/* wait at most that long for the display driver, then for the session */

static volatile sig_atomic_t stop;

static void on_term(int sig)
{
	(void)sig;
	stop = 1;
}

/* first line of /proc/fb: changes when the display driver replaces the framebuffer of the bootloader */
static void fb_name(int proc, char *s, size_t n)
{
	int fd = openat(proc, "fb", O_RDONLY | O_CLOEXEC);
	ssize_t len = fd < 0 ? 0 : read(fd, s, n - 1);

	s[len > 0 ? len : 0] = 0;
	s[strcspn(s, "\n")] = 0;
	if (fd >= 0)
		close(fd);
}

/*
 * The picture stands in the framebuffer of the bootloader and is gone when the display driver takes over. A process in
 * the background draws it again then. It outlives switch_root: /proc and /dev move, so they are used through open
 * directories. It ends when a session has taken the terminal; without one, or on SIGTERM, the text console is back.
 * Where the display driver is built in, it is there before this program: nothing to draw again then.
 */
static int splash_stay(void)
{
	int proc = open("/proc", O_RDONLY | O_DIRECTORY | O_CLOEXEC), dev = open("/dev", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	struct sigaction sa = { .sa_handler = on_term };
	char first[64], name[64];
	int again = 0, null;
	pid_t pid;

	fb_name(proc, first, sizeof(first));
	/* simpledrm ("simpledrmdrmfb") is the framebuffer of the bootloader, not yet the display driver */
	if (strstr(first, "drmfb") && !strstr(first, "simpledrm"))
		again = 2;	/* the display driver was there first, only the session is still to come */
	pid = fork();
	if (pid)
		return pid < 0;
	setsid();
	sigaction(SIGTERM, &sa, NULL);
	null = open("/dev/null", O_RDWR | O_CLOEXEC);
	for (int i = 0; null >= 0 && i < 3; i++)
		dup2(null, i);
	close(fb);	/* the old framebuffer can go */
	fb = -1;

	for (double end = now() + TAKEOVER_S; !stop && now() < end; usleep(again == 1 ? 200000 : 50000)) {
		struct vt_mode vt = { .mode = VT_AUTO };

		if (again < 2) {
			fb_name(proc, name, sizeof(name));
			if (!name[0] || !strcmp(name, first))
				continue;
			fb = openat(dev, "fb0", O_RDWR | O_CLOEXEC);
			if (fb < 0)
				continue;
			if (!ioctl(fb, FBIOGET_FSCREENINFO, &fix) && fix.line_length >= (unsigned)W * 4)
				show(-OY / S, DESIGN_H + OY / S + 1);
			close(fb);
			fb = -1;
			if (!again++)	/* once more, in case the console was just being set up */
				end = now() + TAKEOVER_S;
		}
		if (tty >= 0 && ioctl(tty, VT_GETMODE, &vt) && errno == EIO) {	/* hung up by the system, for the session */
			close(tty);
			tty = openat(dev, "tty0", O_RDWR | O_CLOEXEC | O_NOCTTY);
			continue;
		}
		if (tty >= 0 && vt.mode == VT_PROCESS)
			return 0;
	}
	if (tty >= 0)
		ioctl(tty, KDSETMODE, KD_TEXT);
	return 0;
}

int main(int argc, char **argv)
{
	const char *cmd = argc > 1 ? argv[1] : "", *out = NULL, *weiter = NULL, *why;
	int splash = !strcmp(cmd, "splash"), o;
	double lit = 20;

	if (!splash && strcmp(cmd, "charge")) {
		fprintf(stderr, "usage: tuxling-screen charge [-l de] [-b seconds] [-w file] | splash\n");
		return 2;
	}
	optind = 2;
	while ((o = getopt(argc, argv, "l:b:w:r:o:")) != -1)
		switch (o) {
		case 'l': german = starts(optarg, "de"); break;
		case 'b': lit = atof(optarg); break;
		case 'w': weiter = optarg; break;
		case 'r': root = optarg; break;
		case 'o': out = optarg; break;
		default: return 2;
		}
	if (out) {
		W = 1080;
		H = 2460;
	} else if (display_open()) {
		return 1;
	}
	if (prepare())
		return 1;
	sky(base, splash ? 0.35f : 0.5f);

	if (splash) {
		memcpy(pic, base, (size_t)W * H * 4);
		if (penguin_init((DESIGN_W - 66 * 1.6f) / 2, 300, 1.6f))
			return 1;
		penguin_draw(1, 0, 1);
		text(pic, &semibold, 30, 0.5f, DESIGN_W / 2, 530, 0.5f, ICE, "tuxling");
		show(-OY / S, DESIGN_H + OY / S + 1);
		return out ? ppm(out) : splash_stay();
	}

	still_labels();
	if (gauge_init() || penguin_init(PENG_X, PENG_Y, 1))
		return 1;
	if (out) {
		struct reading r;
		double t;

		look(&r);
		report(&r);
		memcpy(pic, base, (size_t)W * H * 4);
		penguin_draw(fmaxf(r.percent, 0) / 100, 1, 1);
		gauge_draw(0, r.cmax, 1);
		info_draw(&r, seconds_left(&r, r.ba));
		t = now();
		for (int i = 40; i >= 0; i--) {	/* as on the display: in steps, to and fro */
			gauge_draw(watts(&r) * (1 - 0.02f * i) + (i % 7) * 0.1f, r.cmax, 0);
			info_draw(&r, seconds_left(&r, r.ba));
		}
		fprintf(stderr, "a step takes %.1f ms\n", (now() - t) * 1000 / 41);
		if (getenv("TUXLING_SCREEN_WHOLE"))
			gauge_draw(watts(&r), r.cmax, 1), info_draw(&r, seconds_left(&r, r.ba));
		return ppm(out);
	}
	why = charge(lit, weiter);
	light_set(40);
	puts(why);	/* the console stays in graphics mode, the splash follows */
	return 0;
}
