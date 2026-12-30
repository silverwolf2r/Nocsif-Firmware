/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* gsm.h */
#include <math.h>
#include <string.h>

#include "gsm.h"

#define PI 3.14159265f
#define SPS (24.0 / 13.0)	/* samples a symbol */
#define TONE_HZ 67708.33f	/* a quarter of the symbol rate */

const uint8_t gsm_sync[64] = {	/* 45.002 5.2.5 */
	1, 0, 1, 1, 1, 0, 0, 1, 0, 1, 1, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1,
	0, 0, 1, 0, 1, 1, 0, 1, 0, 1, 0, 0, 0, 1, 0, 1, 0, 1, 1, 1, 0, 1, 1, 0, 0, 0, 0, 1, 1, 0, 1, 1,
};
const uint8_t gsm_train[8][26] = {	/* 45.002 5.2.3 */
	{0, 0, 1, 0, 0, 1, 0, 1, 1, 1, 0, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 1, 0, 1, 1, 1},
	{0, 0, 1, 0, 1, 1, 0, 1, 1, 1, 0, 1, 1, 1, 1, 0, 0, 0, 1, 0, 1, 1, 0, 1, 1, 1},
	{0, 1, 0, 0, 0, 0, 1, 1, 1, 0, 1, 1, 1, 0, 1, 0, 0, 1, 0, 0, 0, 0, 1, 1, 1, 0},
	{0, 1, 0, 0, 0, 1, 1, 1, 1, 0, 1, 1, 0, 1, 0, 0, 0, 1, 0, 0, 0, 1, 1, 1, 1, 0},
	{0, 0, 0, 1, 1, 0, 1, 0, 1, 1, 1, 0, 0, 1, 0, 0, 0, 0, 0, 1, 1, 0, 1, 0, 1, 1},
	{0, 1, 0, 0, 1, 1, 1, 0, 1, 0, 1, 1, 0, 0, 0, 0, 0, 1, 0, 0, 1, 1, 1, 0, 1, 0},
	{1, 0, 1, 0, 0, 1, 1, 1, 1, 1, 0, 1, 1, 0, 0, 0, 1, 0, 1, 0, 0, 1, 1, 1, 1, 1},
	{1, 1, 1, 0, 1, 1, 1, 1, 0, 0, 0, 1, 0, 0, 1, 0, 1, 1, 1, 0, 1, 1, 1, 1, 0, 0},
};

/* ---- the tone ---- */

/* The channel turned so that the tone lies at 0, +-42 kHz of it, every fourth sample. */
static int tone_band(struct gsm_work *w, const int16_t (*x)[2], int n)
{
	enum { taps = 24, step = 4 };
	float h[taps], sum = 0;
	for (int i = 0; i < taps; i++) {
		const float t = (float)i - (taps - 1) / 2.0f, win = 0.54f - 0.46f * cosf(2 * PI * ((float)i + 0.5f) / taps);
		sum += h[i] = win * sinf(2 * PI * 0.084f * t) / t;
	}
	float hr[taps], hi[taps];	/* the turn of -TONE_HZ goes into the taps, what is left of it is one turn an output */
	for (int i = 0; i < taps; i++) {
		const float p = -2 * PI * TONE_HZ / GSM_RATE * (float)i;
		hr[i] = h[i] / sum * cosf(p), hi[i] = h[i] / sum * sinf(p);
	}
	const int max = (int)(sizeof(w->tone) / sizeof(w->tone[0]));
	const int out = (n - taps) / step + 1 < max ? (n - taps) / step + 1 : max;
	const float dr = cosf(-2 * PI * TONE_HZ / GSM_RATE * step), di = sinf(-2 * PI * TONE_HZ / GSM_RATE * step);
	float r = 1, q = 0;
	for (int k = 0; k < out; k++) {
		const int16_t (*s)[2] = x + step * k;
		float a = 0, b = 0;
		for (int i = 0; i < taps; i++) {
			a += (float)s[i][0] * hr[i] - (float)s[i][1] * hi[i];
			b += (float)s[i][0] * hi[i] + (float)s[i][1] * hr[i];
		}
		w->tone[k][0] = a * r - b * q, w->tone[k][1] = a * q + b * r;
		const float t = r * dr - q * di;
		q = r * di + q * dr, r = t;
		if (k % 64 == 63) { const float m = 1 / sqrtf(r * r + q * q); r *= m, q *= m; }
	}
	return out;
}

static float turn_of(const float (*z)[2], int n, int lag, float *power)	/* the mean turn over `lag` samples; *power: how sure, 0 .. 1 */
{
	float a = 0, b = 0, e = 1e-9f;
	for (int i = 0; i < n; i++) e += z[i][0] * z[i][0] + z[i][1] * z[i][1];
	for (int i = 0; i + lag < n; i++) {
		a += z[i + lag][0] * z[i][0] + z[i + lag][1] * z[i][1];
		b += z[i + lag][1] * z[i][0] - z[i + lag][0] * z[i][1];
	}
	if (power) *power = sqrtf(a * a + b * b) / e * (float)n / (float)(n - lag);
	return atan2f(b, a);
}

static float one_tone(const float (*z)[2], int n, float f)	/* how much of the power is in a tone of f a sample, 0 .. 1 */
{
	float r = 0, q = 0, e = 1e-9f;
	for (int k = 0; k < n; k++) {
		const float c = cosf(-f * (float)k), s = sinf(-f * (float)k);
		r += z[k][0] * c - z[k][1] * s, q += z[k][0] * s + z[k][1] * c;
		e += z[k][0] * z[k][0] + z[k][1] * z[k][1];
	}
	return (r * r + q * q) / (e * (float)n);
}

int gsm_tone(struct gsm_work *w, const int16_t (*x)[2], int n, float *cfo_hz, float *clear)
{
	enum { win = 64 };	/* 0.51 ms: the tone lasts 0.55 */
	const float rate = GSM_RATE / 4.0f;
	const int m = tone_band(w, x, n);
	const float (*z)[2] = (const float (*)[2])w->tone;
	float a = 0, b = 0, e = 1e-9f, best = 0;
	int at = -1;
	for (int i = 0; i < m; i++) {	/* a sliding sum of each sample against the one before */
		if (i) a += z[i][0] * z[i - 1][0] + z[i][1] * z[i - 1][1], b += z[i][1] * z[i - 1][0] - z[i][0] * z[i - 1][1];
		e += z[i][0] * z[i][0] + z[i][1] * z[i][1];
		if (i < win) continue;
		const int o = i - win;	/* the window is o + 1 .. i */
		a -= z[o + 1][0] * z[o][0] + z[o + 1][1] * z[o][1], b -= z[o + 1][1] * z[o][0] - z[o + 1][0] * z[o][1];
		e -= z[o][0] * z[o][0] + z[o][1] * z[o][1];
		if (e < 1e-6f) continue;
		const float v = sqrtf(a * a + b * b) / e;
		if (at >= 0 && i > at + 2 * win) break;	/* the best of this tone is known */
		if (v < 0.6f || v <= best) continue;
		/* Is it one tone, over the whole window? */
		float p, f = turn_of(z + o + 1, win, 1, NULL);
		f += remainderf(turn_of(z + o + 1, win, 6, NULL) - 6 * f, 2 * PI) / 6;
		f += remainderf(turn_of(z + o + 1, win, 24, &p) - 24 * f, 2 * PI) / 24;
		const float one = one_tone(z + o + 1, win, f);
		if (one < 0.5f) continue;
		/* A burst ends: what is still there a burst earlier or later is a bare carrier (the watch's own, mostly). */
		const int before = o + 1 - 3 * win / 2, after = o + 1 + 3 * win / 2;
		if ((before >= 0 && one_tone(z + before, win, f) > 0.5f) || (after + win <= m && one_tone(z + after, win, f) > 0.5f)) continue;
		best = v, at = i;
		*clear = one, *cfo_hz = f * rate / (2 * PI);
	}
	return at < 0 ? -1 : (at - win + 1) * 4 - 4;
}

/* ---- a burst ---- */

static void work_init(struct gsm_work *w)
{
	for (int p = 0; p <= GSM_PHASES; p++) {	/* a low-pass at +-95 kHz that is late by p / GSM_PHASES samples */
		float sum = 0;
		for (int i = 0; i < GSM_TAPS; i++) {
			const float t = (float)i - (GSM_TAPS / 2 - 1) - (float)p / GSM_PHASES, u = t / (GSM_TAPS / 2.0f);
			const float win = fabsf(u) < 1 ? 0.54f + 0.46f * cosf(PI * u) : 0, a = 2 * PI * 0.19f * t;
			sum += w->taps[p][i] = win * (fabsf(a) < 1e-4f ? 1 : sinf(a) / a);
		}
		for (int i = 0; i < GSM_TAPS; i++) w->taps[p][i] /= sum;
	}
	w->ready = true;
}

/* w->y: `symbols` symbols from sample `at` on (GSM_GRID points each), turned by the cell's offset and by a quarter a symbol: what
 * is left is a real +-1 a symbol through the channel. false: it is not all in x. */
static bool take(struct gsm_work *w, const int16_t (*x)[2], int n, double at, double sps, float cfo_hz, int symbols)
{
	const double step = sps / GSM_GRID;
	if (at < GSM_TAPS || at + sps * symbols + GSM_TAPS > n) return false;
	const float d = -2 * PI * cfo_hz / GSM_RATE * (float)step - PI / 2 / GSM_GRID, dr = cosf(d), di = sinf(d);
	float r = 1, q = 0;
	for (int k = 0; k < symbols * GSM_GRID; k++) {
		const double t = at + step * k;
		const int i0 = (int)t;
		const float *h = w->taps[(int)((t - i0) * GSM_PHASES + 0.5)];
		const int16_t (*s)[2] = x + i0 - (GSM_TAPS / 2 - 1);
		float a = 0, b = 0;
		for (int i = 0; i < GSM_TAPS; i++) a += h[i] * (float)s[i][0], b += h[i] * (float)s[i][1];
		w->y[k][0] = a * r - b * q, w->y[k][1] = a * q + b * r;
		const float u = r * dr - q * di;
		q = r * di + q * dr, r = u;
		if (k % 64 == 63) { const float m = 1 / sqrtf(r * r + q * q); r *= m, q *= m; }
	}
	return true;
}

/* Least squares: the channel h that makes y (a symbol apart) of the known bits. Returns the noise's part of the power, 0 .. 1. */
static float channel(const float (*y)[2], const uint8_t *bits, int n, float h[GSM_CHAN][2], float *noise)
{
	float m[GSM_CHAN][GSM_CHAN + 2] = {{0}}, e = 1e-9f, left = 0;
	for (int k = GSM_CHAN - 1; k < n; k++) {
		const float *v = y[k * GSM_GRID];
		e += v[0] * v[0] + v[1] * v[1];
		for (int i = 0; i < GSM_CHAN; i++) {
			const float a = bits[k - i] ? -1.0f : 1.0f;
			for (int j = 0; j < GSM_CHAN; j++) m[i][j] += a * (bits[k - j] ? -1.0f : 1.0f);
			m[i][GSM_CHAN] += a * v[0], m[i][GSM_CHAN + 1] += a * v[1];
		}
	}
	for (int i = 0; i < GSM_CHAN; i++) {
		m[i][i] += 0.01f;
		for (int j = i + 1; j < GSM_CHAN; j++) {
			const float f = m[j][i] / m[i][i];
			for (int k = i; k < GSM_CHAN + 2; k++) m[j][k] -= f * m[i][k];
		}
	}
	for (int i = GSM_CHAN - 1; i >= 0; i--)
		for (int c = 0; c < 2; c++) {
			float s = m[i][GSM_CHAN + c];
			for (int j = i + 1; j < GSM_CHAN; j++) s -= m[i][j] * h[j][c];
			h[i][c] = s / m[i][i];
		}
	for (int k = GSM_CHAN - 1; k < n; k++) {
		float a = y[k * GSM_GRID][0], b = y[k * GSM_GRID][1];
		for (int i = 0; i < GSM_CHAN; i++) {
			const float s = bits[k - i] ? 1.0f : -1.0f;
			a += s * h[i][0], b += s * h[i][1];
		}
		left += a * a + b * b;
	}
	*noise = left / (float)(n - 2 * GSM_CHAN + 1);	/* n - CHAN + 1 equations, CHAN unknowns */
	return left / e;
}

/* The burst's bits, as far as they are known: 0, 1, or 2: not known. */
static void layout(uint8_t *b, const uint8_t *train, int from, int n)
{
	memset(b, 2, GSM_BURST);
	memset(b, 0, 3), memset(b + GSM_BURST - 3, 0, 3);
	memcpy(b + from, train, (size_t)n);
}

/* How likely each bit is a 0 (> 0) or a 1, by the two best ways through all the echoes (max-log-MAP over 16 states). y: the burst's first symbol. */
static void bits_of(struct gsm_work *w, const float (*y)[2], const float h[GSM_CHAN][2], float noise, const uint8_t *known, float *soft)
{
	float ref[32][2], back[16], next[16];
	const float scale = 1 / (noise + 1e-9f);
	for (int s = 0; s < 32; s++) {	/* bit i of s: the symbol i ago */
		ref[s][0] = ref[s][1] = 0;
		for (int i = 0; i < GSM_CHAN; i++) {
			const float a = s >> i & 1 ? -1.0f : 1.0f;
			ref[s][0] += a * h[i][0], ref[s][1] += a * h[i][1];
		}
	}
	memset(w->fwd[0], 0, sizeof(w->fwd[0]));
	for (int pass = 0; pass < 2; pass++) {
		if (pass) memset(back, 0, sizeof(back));
		for (int j = 0; j < GSM_BURST; j++) {
			const int k = pass ? GSM_BURST - 1 - j : j;
			const float *v = y[k * GSM_GRID];
			float g[32], top = -1e30f, one[2] = {-1e30f, -1e30f};
			for (int s = 0; s < 32; s++) {
				const float a = v[0] - ref[s][0], b = v[1] - ref[s][1];
				g[s] = known[k] < 2 && known[k] != (s & 1) ? -1e9f : -(a * a + b * b) * scale;
			}
			for (int i = 0; i < 16; i++) next[i] = -1e30f;
			for (int s = 0; s < 32; s++) {
				const int was = s >> 1, is = s & 15;
				if (!pass) { const float m = w->fwd[k][was] + g[s]; if (m > next[is]) next[is] = m; continue; }
				const float m = back[is] + g[s], all = m + w->fwd[k][was];
				if (m > next[was]) next[was] = m;
				if (all > one[s & 1]) one[s & 1] = all;
			}
			for (int i = 0; i < 16; i++) if (next[i] > top) top = next[i];
			for (int i = 0; i < 16; i++) next[i] -= top;
			if (pass) memcpy(back, next, sizeof(back)), soft[k] = one[0] - one[1];
			else memcpy(w->fwd[k + 1], next, sizeof(next));
		}
	}
}

/* The code of rate 1/2, 16 states (45.003 4.1.3): n steps, the last 4 bits are 0. */
static void viterbi(struct gsm_work *w, const float *soft, int n, uint8_t *bits)
{
	float m[16], next[16];
	for (int s = 0; s < 16; s++) m[s] = s ? -1e30f : 0;
	for (int k = 0; k < n; k++) {
		w->from[k] = 0;
		for (int s = 0; s < 16; s++) {	/* s: the last 4 bits, the newest in bit 0 */
			float v[2];
			for (int o = 0; o < 2; o++) {	/* o: the bit that falls out, 4 ago */
				const int was = s >> 1 | o << 3, u = s & 1, d1 = was & 1, d3 = was >> 2 & 1, d4 = o;
				v[o] = m[was] + ((u ^ d3 ^ d4) ? -soft[2 * k] : soft[2 * k]) + ((u ^ d1 ^ d3 ^ d4) ? -soft[2 * k + 1] : soft[2 * k + 1]);
			}
			next[s] = v[1] > v[0] ? v[1] : v[0];
			if (v[1] > v[0]) w->from[k] |= (uint16_t)(1U << s);
		}
		memcpy(m, next, sizeof(m));
	}
	for (int k = n - 1, s = 0; k >= 0; k--) {
		bits[k] = (uint8_t)(s & 1);
		s = s >> 1 | (w->from[k] >> s & 1) << 3;
	}
}

static bool parity(const uint8_t *b, int n, uint64_t poly, int size)	/* `size` bits behind n: the remainder is all ones */
{
	const uint64_t top = 1ULL << (size - 1), all = (top << 1) - 1;
	uint64_t r = 0, have = 0;
	for (int i = 0; i < n; i++) {
		const uint64_t f = (r & top ? 1 : 0) ^ b[i];
		r = r << 1 & all;
		if (f) r ^= poly;
	}
	for (int i = 0; i < size; i++) have = have << 1 | b[n + i];
	return have == (r ^ all);
}

/* ---- the sync burst ---- */

/* The sync burst that should begin at sample `at`: where it does begin, or < 0; *h etc.: its channel. */
static double sync_burst(struct gsm_work *w, const int16_t (*x)[2], int n, double at, double sps, struct gsm_cell *c)
{
	const float (*y)[2] = (const float (*)[2])w->y;
	const int symbols = GSM_BURST + 2 * GSM_EDGE;
	uint8_t known[GSM_BURST], b[39];
	float h[GSM_CHAN][2], noise, best = 1, keep[GSM_CHAN][2], kept = 1, soft[78];
	int where = -1;
	if (!take(w, x, n, at - GSM_EDGE * sps, sps, c->cfo_hz, symbols)) return -1;
	/* The training bits lie 42 symbols into the burst. First by correlation over the whole margin, then the best fit near the peak. */
	float peak = 0;
	int near = 0;
	for (int o = 0; o < 2 * (GSM_EDGE - GSM_CHAN) * GSM_GRID; o++) {
		float a = 0, q = 0, e = 1e-9f;
		for (int k = 0; k < 64; k++) {
			const float *v = y[o + (42 + k) * GSM_GRID];
			e += v[0] * v[0] + v[1] * v[1];
			if (gsm_sync[k]) a -= v[0], q -= v[1]; else a += v[0], q += v[1];
		}
		const float v = (a * a + q * q) / (64 * e);
		if (v > peak) peak = v, near = o;
	}
	if (peak < 0.2f) return -1;
	for (int o = near - 4 * GSM_GRID; o <= near + GSM_GRID; o++) {
		if (o < 0) continue;
		const float left = channel(y + o + 42 * GSM_GRID, gsm_sync, 64, h, &noise);
		if (left < best) best = left, where = o, kept = noise, memcpy(keep, h, sizeof(h));
	}
	if (where < 0 || best > 0.7f) return -1;
	layout(known, gsm_sync, 42, 64);
	float *s = w->soft[0];
	bits_of(w, y + where, (const float (*)[2])keep, kept, known, s);
	memcpy(soft, s + 3, 39 * sizeof(float)), memcpy(soft + 39, s + 106, 39 * sizeof(float));
	viterbi(w, soft, 39, b);
	if (!parity(b, 25, 0x175, 10)) return -1;
	/* 44.018 9.1.30a: the bits of each octet are sent lowest first. */
	c->bsic = b[7] << 5 | b[6] << 4 | b[5] << 3 | b[4] << 2 | b[3] << 1 | b[2];
	const int t1 = b[1] << 10 | b[0] << 9 | b[15] << 8 | b[14] << 7 | b[13] << 6 | b[12] << 5 | b[11] << 4 | b[10] << 3 | b[9] << 2 | b[8] << 1 | b[23];
	const int t2 = b[22] << 4 | b[21] << 3 | b[20] << 2 | b[19] << 1 | b[18], t3 = 10 * (b[17] << 2 | b[16] << 1 | b[24]) + 1;
	if (t2 > 25 || t3 > 41) return -1;
	c->fn = (uint32_t)(51 * 26 * t1 + 51 * ((t3 + 26 - t2) % 26) + t3);
	c->snr_db = 10 * log10f((1 - best) / (best + 1e-6f));
	return at + ((double)where / GSM_GRID - GSM_EDGE) * sps;
}

/* ---- the broadcast blocks ---- */

/* A normal burst at sample `at` (+-2 symbols). */
static bool normal_burst(struct gsm_work *w, const int16_t (*x)[2], int n, double at, double sps, float cfo_hz, const uint8_t *train, float *soft)
{
	enum { edge = 4 };
	const float (*y)[2] = (const float (*)[2])w->y;
	uint8_t known[GSM_BURST];
	float h[GSM_CHAN][2], keep[GSM_CHAN][2], noise, best = 2, kept = 1;
	int where = 0;
	if (!take(w, x, n, at - edge * sps, sps, cfo_hz, GSM_BURST + 2 * edge)) return false;
	for (int o = (edge - 2) * GSM_GRID; o <= (edge + 2) * GSM_GRID; o++) {
		const float left = channel(y + o + 61 * GSM_GRID, train, 26, h, &noise);
		if (left < best) best = left, where = o, kept = noise, memcpy(keep, h, sizeof(h));
	}
	layout(known, train, 61, 26);
	bits_of(w, y + where, (const float (*)[2])keep, kept, known, soft);
	return true;
}

bool gsm_block(const float soft[4][GSM_BURST], struct gsm_work *w, uint8_t out[23])
{
	float c[456];
	uint8_t b[228];
	for (int k = 0; k < 456; k++) {	/* 45.003 4.1.4 */
		const int j = 2 * (49 * k % 57) + (k % 8 >> 2);
		c[k] = soft[k % 4][j < 57 ? 3 + j : 31 + j];	/* 57 bits, a flag, 26 of training, a flag, 57 bits */
	}
	viterbi(w, c, 228, b);
	if (!parity(b, 184, 0x4820009ULL, 40)) return false;
	memset(out, 0, 23);
	for (int i = 0; i < 184; i++) out[i / 8] |= (uint8_t)(b[i] << (i % 8));
	return true;
}

static bool area(const uint8_t *p, struct gsm_cell *c)	/* 24.008 10.5.1.3 */
{
	const int d[6] = {p[0] & 15, p[0] >> 4, p[1] & 15, p[2] & 15, p[2] >> 4, p[1] >> 4};
	for (int i = 0; i < 5; i++) if (d[i] > 9) return false;
	c->mcc = (uint16_t)(100 * d[0] + 10 * d[1] + d[2]);
	c->mnc_digits = d[5] > 9 ? 2 : 3;
	c->mnc = (uint16_t)(d[5] > 9 ? 10 * d[3] + d[4] : 100 * d[3] + 10 * d[4] + d[5]);
	c->lac = (uint16_t)(p[3] << 8 | p[4]);
	return true;
}

int gsm_si(const uint8_t b[23], struct gsm_cell *c)
{
	if ((b[1] & 15) != 6 || (b[0] & 3) != 1) return 0;	/* radio resources, a block without an address */
	if (b[2] == 0x1B && area(b + 5, c)) {	/* 44.018 9.1.35 */
		c->ci = (uint16_t)(b[3] << 8 | b[4]);
		c->known = c->has_ci = true, c->barred = b[16] >> 1 & 1;
		return 3;
	}
	if (b[2] == 0x1C && area(b + 3, c)) {	/* 9.1.36 */
		c->known = true, c->barred = b[10] >> 1 & 1;
		return 4;
	}
	return 0;
}

int gsm_read(struct gsm_work *w, const int16_t (*x)[2], int n, int32_t khz, int32_t ppb, struct gsm_cell *c)
{
	const double frame = 1250;	/* symbols */
	float clear;
	if (!w->ready) work_init(w);
	memset(c, 0, sizeof(*c)), c->bsic = -1;
	double at = -1, sps = SPS;
	for (int from = 0, tries = 0; tries < 6 && from + GSM_LOOK <= n; tries++) {	/* the sync burst comes a frame after the tone */
		const int t = gsm_tone(w, x + from, GSM_LOOK < n - from ? GSM_LOOK : n - from, &c->cfo_hz, &clear);
		if (t < 0) { from += GSM_LOOK / 2; continue; }
		/* The crystal's error is in both: the carrier (less what was corrected) and the sample clock (all of it). */
		sps = SPS * (1.0 + 1e-9 * ppb - (double)c->cfo_hz / (1e3 * khz));
		at = sync_burst(w, x, n, from + t + frame * sps, sps, c);
		if (at >= 0) break;
		from += t + 2000;
	}
	if (at < 0) return -1;
	/* The broadcast blocks: frames 2 to 5 of each 51; system information 3 is in the third and seventh of eight, 4 in the fourth and eighth. */
	const int t3 = (int)(c->fn % 51), tc = (int)(c->fn / 51 % 8);
	const uint8_t *train = gsm_train[c->bsic & 7];
	for (int pass = 0; pass < 2 && !c->has_ci; pass++)
		for (int m = -1; m < 8 && !c->has_ci; m++) {
			const int what = (tc + m + 8) % 4;
			if (what != (pass ? 3 : 2) || (pass && c->known)) continue;
			bool all = true;
			for (int f = 0; f < 4 && all; f++)
				all = normal_burst(w, x, n, at + frame * sps * (51 * m + 2 + f - t3), sps, c->cfo_hz, train, w->soft[f]);
			if (!all) continue;
			uint8_t b[23];
			if (gsm_block((const float (*)[GSM_BURST])w->soft, w, b)) c->blocks++, (void)gsm_si(b, c);
			else c->bad++;
		}
	return 0;
}
