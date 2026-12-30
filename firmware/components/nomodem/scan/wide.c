/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* wide.h: one capture of 1 ms is 16 MHz of spectrum. A point's correlation needs its own 1 MHz (LTE) or 2 (NR; 4 with 30 kHz subcarriers) of it only:
 * cutting them out of one long FFT takes the place of a tuning, a capture and a filter for each point. */
#include <math.h>
#include <string.h>

#include "cell_search.h"
#include "lte_phy_internal.h"
#include "wide.h"

enum { row = 1024, peak = 11584 /* 16383 / sqrt(2): no complex value may be larger in the FFT */ };
static const float two_pi = 6.28318530718f;

static enum wide_kind g_kind;
static int g_n;		/* points of a piece: 1024 or 2048 */
static float g_up;	/* a reference of energy 1 is so much larger in refs */
static float g_len;	/* the PSS's useful part, in samples of a piece */

/* An FFT without its reordering, and where a bin is. */
static void fft(int16_t *x)
{
	if (g_n == row) fft1024_rev_sc16(x);
	else fft2048_rev_sc16(x);
}

static inline int32_t clip(float v) { return v > peak ? peak : v < -peak ? -peak : (int32_t)v; }

/* The matched filter's spectrum: root r's symbol (its useful part, starting at 0) seen through a window of its own length. As a sequence of g_n samples it
 * has energy 1 when the spectrum's is g_n. to NULL: only how large it may be made. */
static float reference(int r, float up, int16_t *to)
{
	const int count = g_kind == WIDE_NR ? 127 : 62;
	const float bin = CS_RAW_HZ / WIDE_WORDS, t = 1.0f / 15000.0f;
	float d[127][2], cycle[127], energy = 0, top = 0;
	for (int i = 0; i < count; i++) {
		d[i][1] = 0;
		if (g_kind == WIDE_NR) d[i][0] = (float)nr_pss_value(r, i), cycle[i] = (float)(i - 64);
		else cs_pss_value(r, i, &d[i][0], &d[i][1]), cycle[i] = cs_tone_hz(i) * t;
	}
	for (int k = 0; k < g_n; k++) {
		/* The integral of e^{j 2 pi (f - at) x} over 0 .. t, / t; f t is whole, so that sin and cos are the same for every tone. */
		const float at = (float)(k < g_n / 2 ? k : k - g_n) * bin * t, sn = sinf(-two_pi * at), cs = 1.0f - cosf(two_pi * at);
		float re = 0, im = 0;
		for (int i = 0; i < count; i++) {
			const float a = two_pi * (cycle[i] - at);
			const float s = fabsf(a) < 1e-3f ? 1.0f : sn / a, c = fabsf(a) < 1e-3f ? 0.0f : cs / a;
			re += d[i][0] * s - d[i][1] * c;
			im += d[i][0] * c + d[i][1] * s;
		}
		energy += re * re + im * im;
		top = fmaxf(top, fmaxf(fabsf(re), fabsf(im)));
		if (to) to[2 * k] = (int16_t)lroundf(re * up), to[2 * k + 1] = (int16_t)lroundf(im * up);
	}
	return to ? sqrtf(energy / (float)g_n) : peak / top * sqrtf(energy / (float)g_n);
}

void wide_refs(const struct wide_mem *m, enum wide_kind kind)
{
	g_kind = kind;
	g_n = kind == WIDE_NR ? 2048 : 1024;
	g_len = CS_RAW_HZ / WIDE_WORDS / 15000.0f * (float)g_n;
	g_up = 1e9f;
	for (int r = 0; r < 3; r++) g_up = fminf(g_up, reference(r, 0, NULL));
	for (int r = 0; r < 3; r++) {
		const float unit = reference(r, 1.0f, m->refs + 2 * g_n * r);
		(void)reference(r, g_up / unit, m->refs + 2 * g_n * r);
	}
}

/* The four sums of a butterfly over x[0], x[s], x[2 s], x[3 s] (re, im pairs), forward. */
static inline void four(float *x, int s)
{
	float *a = x, *b = x + 2 * s, *c = x + 4 * s, *d = x + 6 * s;
	const float pr = a[0] + c[0], pi = a[1] + c[1], mr = a[0] - c[0], mi = a[1] - c[1];
	const float qr = b[0] + d[0], qi = b[1] + d[1], nr = b[0] - d[0], ni = b[1] - d[1];
	a[0] = pr + qr, a[1] = pi + qi;
	b[0] = mr + ni, b[1] = mi - nr;
	c[0] = pr - qr, c[1] = pi - qi;
	d[0] = mr - ni, d[1] = mi + nr;
}

static inline void turn(float *x, float c, float s)
{
	const float re = x[0] * c - x[1] * s;
	x[1] = x[0] * s + x[1] * c;
	x[0] = re;
}

/* Rows of 1024: row r holds the bins r, r + rows, ... in fft_bin()'s order, all of them / (n / 4) or thereabouts: the size is made to fill int16. */
void wide_spectrum(uint32_t *x, int n)
{
	const int rows = n / row;
	int32_t si = 0, sq = 0;
	int64_t power = 0;
	for (int k = 0; k < n; k++) {
		const int32_t i = (int32_t)(x[k] << 12) >> 22, q = (int32_t)(x[k] << 22) >> 22;
		si += i, sq += q, power += i * i + q * q;
	}
	const float mi = (float)si / (float)n, mq = (float)sq / (float)n;
	const float rms = sqrtf((float)power / (2.0f * (float)n) - (mi * mi + mq * mq) / 2.0f + 1e-3f);
	const float up = 2500.0f / (rms * sqrtf((float)rows));	/* a carrier alone, the worst case, comes to 4 x as much */
	const float c8 = 0.70710678f, c16 = 0.92387953f, s16 = 0.38268343f;
	const float cw = cosf(two_pi / (float)n), sw = -sinf(two_pi / (float)n);
	float wr = up, wi = 0, cr = 1, ci = 0;	/* cr, ci: e^{-j 2 pi k / n} */
	for (int k = 0; k < row; k++) {
		float v[32];
		for (int r = 0; r < rows; r++) {
			const uint32_t w = x[k + row * r];
			v[2 * r] = (float)((int32_t)(w << 12) >> 22) - mi, v[2 * r + 1] = (float)((int32_t)(w << 22) >> 22) - mq;
		}
		if (rows == 16) {
			for (int j = 0; j < 4; j++) four(v + 2 * j, 4);
			turn(v + 2 * 5, c16, -s16), turn(v + 2 * 6, c8, -c8), turn(v + 2 * 7, s16, -c16);
			turn(v + 2 * 9, c8, -c8), turn(v + 2 * 10, 0, -1), turn(v + 2 * 11, -c8, -c8);
			turn(v + 2 * 13, s16, -c16), turn(v + 2 * 14, -c8, -c8), turn(v + 2 * 15, -c16, s16);
			for (int j = 0; j < 4; j++) four(v + 8 * j, 1);
		} else {
			for (int j = 0; j < 4; j++) {	/* 8: the halves, then fours */
				float *a = v + 2 * j, *b = a + 8;
				const float re = a[0] - b[0], im = a[1] - b[1];
				a[0] += b[0], a[1] += b[1], b[0] = re, b[1] = im;
			}
			turn(v + 2 * 5, c8, -c8), turn(v + 2 * 6, 0, -1), turn(v + 2 * 7, -c8, -c8);
			four(v, 1), four(v + 8, 1);
		}
		wr = up, wi = 0;
		for (int r = 0; r < rows; r++) {	/* bin r of the short transform lies at .. */
			const float *a = v + 2 * (rows == 16 ? (r & 3) * 4 + (r >> 2) : (r & 1) * 4 + (r >> 1));
			const int32_t re = clip(a[0] * wr - a[1] * wi), im = clip(a[0] * wi + a[1] * wr);
			x[k + row * r] = ((uint32_t)re & 0xffffU) | (uint32_t)im << 16;
			const float t = wr * cr - wi * ci;
			wi = wr * ci + wi * cr;
			wr = t;
		}
		const float t = cr * cw - ci * sw;
		ci = cr * sw + ci * cw;
		cr = t;
	}
	for (int r = 0; r < rows; r++) fft1024_rev_sc16((int16_t *)(x + row * r));
}

/* The bins centre - g_n / 2 .. + g_n / 2 of the spectrum, 0 Hz first, as large as int16 takes; false: nothing there. */
static bool piece(const uint32_t *x, int n, int centre, int16_t *to)
{
	uint32_t *out = (uint32_t *)to;
	const int rows = n / row, bits = rows == 16 ? 4 : 3;
	for (int j = 0; j < rows; j++) {	/* a row's bins lie `rows` apart in the piece */
		const uint32_t *from = x + row * ((centre + j) & (rows - 1));
		for (int i = j; i < g_n; i += rows) {
			const int b = ((centre + (i < g_n / 2 ? i : i - g_n)) & (n - 1)) >> bits;
			out[i] = from[fft_bin((unsigned)b)];
		}
	}
	int16_t ends[16] __attribute__((aligned(16)));
	int top = 0;
	fft_peak(to, g_n / 8, ends);
	for (int i = 0; i < 16; i++) top = ends[i] > top ? ends[i] : -ends[i] > top ? -ends[i] : top;
	if (top < 4) return false;
	int sar = 0;
	while (sar < 14 && (peak << (sar + 1)) / top < 32768) sar++;
	fft_scale(to, g_n / 4, (peak << sar) / top, sar);
	return true;
}

/* over[] at the place of each lag in fft()'s order: what |y|^2 has to reach there; out of reach but for the lags first .. last. y: the piece as a signal. scale: of the energy under the window. */
static void thresholds(uint32_t *over, int16_t *y, float scale, int first, int last)
{
	typedef uint32_t __attribute__((may_alias)) word;
	const int whole = (int)g_len, two = g_n > row, lags = last < g_n - whole - 2 ? last + 1 : g_n - whole - 1;
	const word *const even = (const word *)y, *const odd = even + row;
	fft_order(y, row, 10);
	if (two) fft_order(y + 2 * row, row, 10);
#define POWER(l) ({ const uint32_t v_ = two ? (l) & 1 ? odd[(l) >> 1] : even[(l) >> 1] : even[l]; \
	const int32_t re_ = (int16_t)v_, im_ = (int32_t)v_ >> 16; (uint32_t)(re_ * re_ + im_ * im_); })
	uint32_t energy = 0;
	for (int l = 0; l < whole; l++) energy += POWER(l);
	for (int l = 0; l < g_n; l++) {
		uint32_t *const at = over + fft_bin((unsigned)(two ? l >> 1 : l)) + (two && l & 1 ? row : 0);
		if (l < first || l >= lags) {
			*at = UINT32_MAX;	/* at the end: the symbol would run round it */
			if (l + whole < g_n) energy += POWER(l + whole) - POWER(l);
			continue;
		}
		const uint32_t need = (uint32_t)((float)energy * scale);
		*at = need < 100 ? 100 : need;	/* below, |y| is rounding only */
		energy += POWER(l + whole) - POWER(l);
	}
}

/* |y|^2 between the samples: a peak half a sample away from its lag has lost a third there, and a strong PSS's shadow at a point 200 kHz beside its own can then
 * be larger. from: how far p is moved, as below. */
static float between(const int16_t *x, const int16_t *p, int from, float lag)
{
	float best = 0;
	for (int q = -2; q <= 2; q++) {
		const float a = -two_pi * (lag + 0.25f * (float)q) / (float)g_n, c = cosf(a), s = sinf(a), start = a * (float)(-g_n / 2);
		float wr = cosf(start), wi = sinf(start), re = 0, im = 0;
		for (int k = -g_n / 2; k < g_n / 2; k++) {
			const int16_t *const u = x + 2 * (k & (g_n - 1)), *const v = p + 2 * ((k + from) & (g_n - 1));
			const float ur = u[0], ui = u[1], vr = v[0], vi = v[1];
			const float zr = ur * vr + ui * vi, zi = ur * vi - ui * vr;	/* conj(u) v */
			re += zr * wr - zi * wi;
			im += zr * wi + zi * wr;
			const float t = wr * c - wi * s;
			wi = wr * s + wi * c;
			wr = t;
		}
		best = fmaxf(best, re * re + im * im);
	}
	const float scale = 1.0f / (16384.0f * (float)g_n);	/* fft_product()'s shift and the transform's */
	return best * scale * scale;
}

int wide_point(const struct wide_mem *m, const uint32_t *spectrum, int n, float hz, int tries, float min, const int at[2], struct wide_hit hit[3])
{
	enum { one = 16383, step = 5 };
	const float bin = CS_RAW_HZ / (float)n, norm = (float)one * (float)one / (g_up * g_up);	/* metric = |y|^2 / energy x norm */
	const int centre = (int)lroundf(hz / bin), vectors = g_n / 4;
	int16_t *const x = m->work, *const y = m->work + 2 * g_n;
	int found = 0;
	memset(hit, 0, 3 * sizeof(*hit));
	if (!piece(spectrum, n, centre, x)) return 0;
	/* As if the reference were a single sample of the size `one`: the piece itself, as a signal. */
	for (int k = 0; k < 2 * g_n; k += 2) y[k] = one, y[k + 1] = 0;
	fft_product(y, x, vectors, 14);
	fft(y);
	thresholds(m->over, y, min / norm, at ? at[0] / (n / g_n) : 0, at ? at[1] / (n / g_n) : g_n);
	for (int r = 0; r < 3; r++) {
		const int16_t *const p = m->refs + 2 * g_n * r;
		uint32_t need = 0;
		int moved = 0;
		for (int t = 0; t < tries; t++) {
			/* The correlation: |IFFT(X conj(P))| = |FFT(conj(X) P)|, P moved by the offset. */
			const int off = step * t - step * (tries - 1) / 2, from = -off & (g_n - 1);
			memcpy(y, p + 2 * from, 4 * (size_t)(g_n - from));
			memcpy(y + 2 * (g_n - from), p, 4 * (size_t)from);
			fft_product(y, x, vectors, 14);
			fft(y);
			const int16_t *v = y;
			const uint32_t *over = m->over, *const end = over + g_n;
			for (; over < end; over++, v += 2) {
				const uint32_t power = (uint32_t)(v[0] * v[0] + v[1] * v[1]);
				if (__builtin_expect(power < *over, 1)) continue;
				const float metric = (float)power / (float)*over * min;
				if (metric <= hit[r].metric) continue;
				need = *over, moved = from;
				const int k = (int)(over - m->over), b = (int)fft_bin((unsigned)k & (row - 1)), lag = g_n == row ? b : 2 * b + (k >= row);
				hit[r] = (struct wide_hit){.metric = metric, .hz = (float)(centre + off) * bin - hz, .nid2 = r, .at = lag * (n / g_n)};
			}
		}
		if (!need) continue;
		hit[r].metric = fmaxf(hit[r].metric, between(x, p, moved, (float)hit[r].at * (float)g_n / (float)n) / (float)need * min);
		found++;
	}
	return found;
}
