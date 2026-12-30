/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* umts_bits.h */
#include <math.h>
#include <string.h>

#include "umts_bits.h"

enum { N = UMTSB_FRAME, LOG = 13, CHIPS = 38400, FAR = 131072 };

static void put(uint32_t *w, int i, int b) { w[i >> 5] |= (uint32_t)b << (i & 31); }
static inline uint32_t from(const uint32_t *w, int i) { const int s = i & 31; return s ? w[i >> 5] >> s | w[(i >> 5) + 1] << (32 - s) : w[i >> 5]; }	/* 32 bits from bit i on */

static void prepare(struct umtsb_work *w)
{
	memset(w->x, 0, sizeof(w->x)), memset(w->y, 0, sizeof(w->y));
	uint32_t x = 1, y = 0x3FFFF;	/* 25.213 5.2.2: x begins with 1, 0, 0 ..; y with ones */
	for (int i = 0; i < 262143 + CHIPS; i++) put(w->x, i, x & 1), x = x >> 1 | ((x >> 7 ^ x) & 1) << 17;
	for (int i = 0; i < FAR + CHIPS; i++) put(w->y, i, y & 1), y = y >> 1 | ((y >> 10 ^ y >> 7 ^ y >> 5 ^ y) & 1) << 17;
	for (int p = 0; p < 4; p++) {
		float h[32];
		for (int i = 0; i < 32; i++) {	/* +-233 kHz of 3.84 Mchip/s */
			const float t = (float)i - 15.5f - ((float)p + 0.375f) / 4, a = 2 * (float)M_PI * 233.5f / 3840 * t, u = t / 17;
			h[i] = (fabsf(a) < 1e-4f ? 1 : sinf(a) / a) * (0.54f + 0.46f * cosf((float)M_PI * u));
		}
		for (int q = 0; q < 4; q++) for (int b = 0; b < 256; b++) {
			float s = 0;
			for (int i = 0; i < 8; i++) s += b >> i & 1 ? -h[8 * q + i] : h[8 * q + i];
			w->taps[p][q][b] = (int16_t)lrintf(1000 * s);
		}
	}
	for (int i = 0; i < N / 4; i++) w->turn[i][0] = (int16_t)lrintf(32767 * cosf(2 * (float)M_PI * (float)i / N)), w->turn[i][1] = (int16_t)lrintf(-32767 * sinf(2 * (float)M_PI * (float)i / N));
}

/* 8192 points in place, / 8192, the result in bit-reversed order: three stages here, the other ten are fft()'s. Noise-like values of up to some 10000
 * (rms) fit. */
static void dft(const struct umtsb_work *w, int16_t (*const x)[2])
{
	enum { E = N / 8, HALF = 23170 /* sqrt(1/2) */ };
	for (int i = 0; i < E; i++) {
		int32_t r[8], m[8];
		#define TWO(a, b) { const int32_t p = r[a], q = m[a]; r[a] = p + r[b], m[a] = q + m[b], r[b] = p - r[b], m[b] = q - m[b]; }
		#define DOWN(a) { const int32_t p = r[a]; r[a] = m[a], m[a] = -p; }	/* x -j */
		for (int k = 0; k < 8; k++) r[k] = x[i + k * E][0], m[k] = x[i + k * E][1];
		TWO(0, 4) TWO(1, 5) TWO(2, 6) TWO(3, 7)
		{	/* x e^(-j pi / 4), x -j, x e^(-j 3 pi / 4) */
			const int32_t a = (r[5] + m[5]) >> 3, b = (m[5] - r[5]) >> 3, d = (m[7] - r[7]) >> 3, e = (r[7] + m[7]) >> 3;
			r[5] = a * HALF >> 12, m[5] = b * HALF >> 12, r[7] = d * HALF >> 12, m[7] = -(e * HALF >> 12);
		}
		DOWN(6)
		TWO(0, 2) TWO(1, 3) DOWN(3) TWO(4, 6) TWO(5, 7) DOWN(7)
		TWO(0, 1) TWO(2, 3) TWO(4, 5) TWO(6, 7)
		/* now value k is that of the frequencies 8 n + the three bits of k reversed, but for a turn */
		static const uint8_t back[8] = {0, 4, 2, 6, 1, 5, 3, 7};
		x[i][0] = (int16_t)((r[0] + 4) >> 3), x[i][1] = (int16_t)((m[0] + 4) >> 3);
		for (int k = 1; k < 8; k++) {
			const int at = i * back[k], quarter = at >> (LOG - 2);
			const int16_t *const q = w->turn[at & (N / 4 - 1)];
			const int32_t a = (r[k] + 4) >> 3, b = (m[k] + 4) >> 3, u = a * q[0] - b * q[1], v = a * q[1] + b * q[0];	/* q: cos, -sin */
			int16_t *const to = x[i + k * E];
			switch (quarter) {	/* each more: x -j */
			case 0: to[0] = (int16_t)(u >> 15), to[1] = (int16_t)(v >> 15); break;
			case 1: to[0] = (int16_t)(v >> 15), to[1] = (int16_t)(-u >> 15); break;
			case 2: to[0] = (int16_t)(-u >> 15), to[1] = (int16_t)(-v >> 15); break;
			default: to[0] = (int16_t)(-v >> 15), to[1] = (int16_t)(u >> 15); break;
			}
		}
	}
	for (int k = 0; k < 8; k++) w->fft(x[k * E]);
}

static int reversed(int i) { int r = 0; for (int k = 0; k < LOG; k++) r = r << 1 | (i >> k & 1); return r; }

/* What the chip would say of the code's pilot alone: 1: up. */
static void pilot(struct umtsb_work *w, int code)
{
	const int n = 16 * code;
	int32_t r0 = 0, m0 = 0;
	uint32_t eight = 0;
	for (int k = -1; k < N; k++) {
		const int at16 = k * 75, i = (at16 >> 4) - 15, p = (at16 & 15) >> 2;	/* 75/16 chips a bit */
		const int j = i < 0 ? i + CHIPS : i, over = j + 32 - CHIPS;	/* the frame goes round */
		uint32_t a = from(w->x, j + n) ^ from(w->y, j), b = from(w->x, (j + n + FAR) % 262143) ^ from(w->y, j + FAR);
		if (over > 0) {
			const uint32_t low = 0xFFFFFFFFU >> over;
			a = (a & low) | (from(w->x, n) ^ from(w->y, 0)) << (32 - over), b = (b & low) | (from(w->x, n + FAR) ^ from(w->y, FAR)) << (32 - over);
		}
		int32_t r = 0, m = 0;
		for (int q = 0; q < 4; q++) r += w->taps[p][q][a >> (8 * q) & 255], m += w->taps[p][q][b >> (8 * q) & 255];
		eight = eight << 1 | ((int64_t)m * r0 - (int64_t)r * m0 > 0);
		if (k >= 0 && (k & 7) == 7) w->says[code][k >> 3] = (uint8_t)eight;
		r0 = r, m0 = m;
	}
}

static int16_t fit(float v) { return (int16_t)(v > 32767 ? 32767 : v < -32767 ? -32767 : lrintf(v)); }
static inline int16_t clip(int32_t v) { return (int16_t)(v > 32767 ? 32767 : v < -32767 ? -32767 : v); }

int umtsb_search(struct umtsb_work *w, const uint8_t *v, int nbits, float rate, struct umtsb_cell *c, int max, bool (*alive)(void))
{
	int n = 0;
	if (!w->ready) {
		prepare(w);
		for (int code = 0; code < UMTSB_CODES; code++) {
			if (alive && alive()) return 0;
			pilot(w, code);
		}
		w->ready = true;
	}
	memset(w->sum, 0, sizeof(w->sum));
	/* Every bit to its place in the frame: 13 bits of a number that goes round once a frame. */
	const uint32_t step = (uint32_t)llrint(4294967296.0 * 100 / (double)rate);
	uint32_t at = 0;
	for (int i = 0; i < nbits; i++, at += step) w->sum[at >> (32 - LOG)] += v[i >> 3] >> (7 - (i & 7)) & 1 ? 1 : -1;
	float mean = 0, all = 1;
	for (int k = 0; k < N; k++) mean += w->sum[k];
	mean /= N;
	for (int k = 0; k < N; k++) all += (w->sum[k] - mean) * (w->sum[k] - mean);
	const float up = 8000 / sqrtf(all / N);
	for (int k = 0; k < N; k++) w->t[k][0] = fit(up * (w->sum[k] - mean)), w->t[k][1] = 0;
	dft(w, w->t);
	memcpy(w->z, w->t, N * sizeof(*w->z));
	for (int code = 0; code < UMTSB_CODES; code += 2) {	/* two at a time, as the two halves of a complex number */
		enum { ONE = 11000 };
		if (alive && alive()) break;
		for (int k = 0; k < N / 8; k++) {
			const int a = w->says[code][k], b = w->says[code + 1][k];
			for (int i = 0; i < 8; i++) w->t[8 * k + i][0] = a << i & 128 ? ONE : -ONE, w->t[8 * k + i][1] = b << i & 128 ? ONE : -ONE;
		}
		dft(w, w->t);
		/* conj(z) t, forward again: the same as z conj(t) back, but for the sign of the second */
		for (int k = 0; k < N; k++) {
			const int32_t a = w->z[k][0], b = w->z[k][1], r = w->t[k][0], m = w->t[k][1];
			w->t[k][0] = clip((a * r + b * m) >> 2), w->t[k][1] = clip((a * m - b * r) >> 2);
		}
		for (int i = 1, j = 0; i < N; i++) {	/* in order */
			int bit = N / 2;
			for (; j & bit; bit >>= 1) j ^= bit;
			j ^= bit;
			if (i < j) { int32_t p, q; memcpy(&p, w->t[i], 4), memcpy(&q, w->t[j], 4), memcpy(w->t[i], &q, 4), memcpy(w->t[j], &p, 4); }
		}
		dft(w, w->t);
		for (int part = 0; part < 2; part++) {
			int64_t square = 1;
			int top = 0, at_ = 0;
			for (int k = 0; k < N; k++) { const int v_ = w->t[k][part]; square += v_ * v_; if (v_ > top) top = v_, at_ = k; }
			const struct umtsb_cell x = {.code = code + part, .sigma = (float)top / sqrtf((float)square / N), .at = reversed(at_)};
			int i = n;
			if (n == max && c[n - 1].sigma >= x.sigma) continue;
			if (n < max) n++; else i--;
			for (; i > 0 && c[i - 1].sigma < x.sigma; i--) c[i] = c[i - 1];
			c[i] = x;
		}
	}
	return n;
}
