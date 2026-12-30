/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* spec.h */
#include <math.h>
#include <string.h>

#include "live_dsp.h"
#include "spec.h"

#define BIN_KHZ 39.0625f	/* 40 MS/s / 1024 */
enum { middle_khz = 60 /* the radio's own carrier */, ours_khz = 80 /* of a channel's +-100 */ };

/* work: 1024 complex, 512 complex turns, 1024 of window. */
void spec_begin(float *work)
{
	float *turn = work + 2 * SPEC_N, *window = turn + SPEC_N;
	for (int i = 0; i < SPEC_N / 2; i++) turn[2 * i] = cosf(6.2831853f * (float)i / SPEC_N), turn[2 * i + 1] = -sinf(6.2831853f * (float)i / SPEC_N);
	for (int i = 0; i < SPEC_N; i++) window[i] = 0.5f - 0.5f * cosf(6.2831853f * ((float)i + 0.5f) / SPEC_N);
}

int spec_add(float *work, float *sum, const uint32_t *words, int count)
{
	float *x = work, *turn = work + 2 * SPEC_N, *window = turn + SPEC_N;
	int n = 0;
	for (; count >= SPEC_N; count -= SPEC_N, words += SPEC_N, n++) {
		for (int i = 0; i < SPEC_N; i++) {
			const int32_t a = (int32_t)(words[i] << 12) >> 22, b = (int32_t)(words[i] << 22) >> 22;
			x[2 * i] = (float)a * window[i], x[2 * i + 1] = (float)b * window[i];
		}
		live_fft(x, turn, SPEC_N);
		for (int i = 0; i < SPEC_N; i++) sum[i] += x[2 * i] * x[2 * i] + x[2 * i + 1] * x[2 * i + 1];
	}
	return n;
}

float spec_db(const float *sum, int spectra, int32_t khz, int32_t half_khz)
{
	const int a = (int)ceilf((float)(khz - half_khz) / BIN_KHZ), b = (int)floorf((float)(khz + half_khz) / BIN_KHZ), hide = (int)((float)middle_khz / BIN_KHZ);
	float p = 0;
	int n = 0;
	for (int i = a; i <= b; i++) if (i < -hide || i > hide) p += sum[i & (SPEC_N - 1)], n++;
	if (!n || spectra <= 0) return -999;
	/* the mean of a bin, times the bins that the width holds; the window passes 3/8 of the power; full scale: 512 */
	p *= 2.0f * (float)half_khz / BIN_KHZ / (float)n / ((float)spectra * (float)SPEC_N * (float)SPEC_N * 0.375f);
	return 10.0f * log10f(p / 262144.0f + 1e-15f);
}

int spec_tunings(const struct spec *s) { return ((s->n - 1) * SPEC_STEP + SPEC_TUNE_KHZ) / SPEC_TUNE_KHZ; }
/* Between two channels, so that the radio's own carrier lies on none. */
int32_t spec_tuning(const struct spec *s, int i) { return s->from - SPEC_STEP / 2 + SPEC_TUNE_KHZ * i + SPEC_TUNE_KHZ / 2; }

void spec_take(struct spec *s, int i, const float *sum, int spectra)
{
	const int32_t lo = spec_tuning(s, i);
	for (int k = SPEC_TUNE_KHZ / SPEC_STEP * i; k < SPEC_TUNE_KHZ / SPEC_STEP * (i + 1) && k < s->n; k++)
		s->db[k] = spec_db(sum, spectra, s->from + k * SPEC_STEP - lo, ours_khz);
}

void spec_done(struct spec *s)
{
	int below = 0, n = 0;
	for (int k = 0; k < s->n; k++) n += s->db[k] > -200;
	s->floor = -999;
	if (!n) return;
	/* what a tenth of the channels lie below */
	for (float lo = -160, hi = 40; hi - lo > 0.1f;) {
		const float at = (lo + hi) / 2;
		below = 0;
		for (int k = 0; k < s->n; k++) below += s->db[k] > -200 && s->db[k] < at;
		if (below * 10 > n) hi = at; else lo = at;
		s->floor = at;
	}
}

float spec_at(const struct spec *s, int32_t khz, int32_t half_khz)
{
	float p = 0;
	for (int k = 0; k < s->n; k++) {
		const int32_t f = s->from + k * SPEC_STEP;
		if (f >= khz - half_khz && f <= khz + half_khz && s->db[k] > -200) p += powf(10, s->db[k] / 10);
	}
	return p > 0 ? 10 * log10f(p) : -999;
}

int spec_gsm(const struct spec *s, int32_t *khz, int max)
{
	enum { over_floor = 5, over_next = 3 };
	int n = 0;
	#define DB(k) ((k) < 0 || (k) >= s->n || s->db[k] < s->floor ? s->floor : s->db[k])
	#define AT(k) DB((khz[k] - s->from) / SPEC_STEP)
	for (int k = 0; k < s->n; k++) {
		const float p = DB(k), a = DB(k - 2), b = DB(k + 2);
		if (p < s->floor + over_floor || p < DB(k - 1) || p < DB(k + 1) || p < (a < b ? a : b) + over_next) continue;
		int i = n;
		if (n == max && AT(n - 1) >= p) continue;
		if (n < max) n++; else i--;
		for (; i > 0 && AT(i - 1) < p; i--) khz[i] = khz[i - 1];
		khz[i] = s->from + k * SPEC_STEP;
	}
	#undef AT
	return n;
}

int spec_umts(const struct spec *s, int32_t *khz, int max)
{
	enum { half = 8 /* channels to either side: 3.4 MHz */, edge = 10, gap = 11, gaps = 4 };
	static const float over_floor = 2, hole = 14, deep = 12;	/* dB; an echo may take away a piece of it */
	float fits[SPEC_CHANNELS];
	int n = 0;
	for (int k = half; k < s->n - half; k++) {
		float p = 0, least = 1000, left = 1000, right = 1000;
		for (int i = k - half; i <= k + half; i++) {
			const float d = DB(i);
			p += powf(10, d / 10);
			if (d < least) least = d;
		}
		p = 10 * log10f(p / (2 * half + 1));
		if (p < s->floor + over_floor || least < p - hole || least < s->floor + 0.3f * (p - s->floor)) continue;
		/* carriers stand 5 MHz apart: less between them, and as much at one edge as at the other */
		for (int i = gap; i < gap + gaps; i++) left = fminf(left, DB(k - i)), right = fminf(right, DB(k + i));
		const float fit = fminf(deep, p - fmaxf(left, right)) - 0.3f * fabsf(DB(k - edge) - DB(k + edge));
		int i = n;
		if (n == max && fits[n - 1] >= fit) continue;
		if (n < max) n++; else i--;
		for (; i > 0 && fits[i - 1] < fit; i--) khz[i] = khz[i - 1], fits[i] = fits[i - 1];
		khz[i] = s->from + k * SPEC_STEP, fits[i] = fit;
	}
	#undef DB
	return n;
}
