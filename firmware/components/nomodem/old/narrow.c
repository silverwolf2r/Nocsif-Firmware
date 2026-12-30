/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* narrow.h */
#include <math.h>
#include <string.h>

#include <esp_sdr/esp_sdr_rx.h>
#include "narrow.h"

#if __XTENSA__
#define unpack4 narrow_unpack_pie
#define rows narrow_rows_pie
#else
#define unpack4 narrow_unpack_c
#define rows narrow_rows_c
#endif

void narrow_unpack_c(const uint32_t *w, int16_t *iq, int quads)
{
	for (int i = 0; i < 4 * quads; i++) {
		iq[2 * i] = (int16_t)((int32_t)(w[i] << 12) >> 22);
		iq[2 * i + 1] = (int16_t)((int32_t)(w[i] << 22) >> 22);
	}
}

void narrow_rows_c(const int16_t *iq, const int16_t *taps, int pairs, int shift, int16_t *lanes, int n, int step)
{
	for (; n; n--, iq += step / 2, lanes += 8)
		for (int k = 0; k < 8; k++) {
			int64_t a = 0;
			for (int j = 0; j < 2 * pairs; j++) a += (int32_t)iq[8 * j + k] * taps[8 * j + k];
			a >>= shift;
			lanes[k] = (int16_t)(a > 32767 ? 32767 : a < -32768 ? -32768 : a);
		}
}

/* A low-pass of n taps, cut at `cut` of the sample rate, sum 2^bits; each tap twice (I and Q). */
static void design(int16_t *t, int n, float cut, int bits)
{
	float sum = 0;
	for (int pass = 0; pass < 2; pass++) {
		float total = 0;
		for (int i = 0; i < n; i++) {
			const float x = (float)i - (float)(n - 1) / 2, p = 6.2831853f * ((float)i + 0.5f) / (float)n;
			const float w = 0.42f - 0.5f * cosf(p) + 0.08f * cosf(2 * p);
			const float h = w * sinf(6.2831853f * cut * x) / x;	/* n is even: x is never 0 */
			total += h;
			if (pass) t[2 * i] = t[2 * i + 1] = (int16_t)lroundf(h / sum * (float)(1 << bits));
		}
		sum = total;
	}
}

void narrow_init(struct narrow *s, int side)
{
	memset(s, 0, sizeof(*s));
	s->side = side;
	design(s->taps, narrow_taps, 0.0135f, 18);	/* 216 kHz */
}

static void unpack(uint32_t n, const uint32_t *w, int16_t *iq, uint32_t count)
{
	uint32_t i = 0;
	while (i < count && (n + i) % 4) i++;	/* to an aligned sample */
	for (uint32_t k = 0; k < i; k++) iq[2 * k] = (int16_t)((int32_t)(w[k] << 12) >> 22), iq[2 * k + 1] = (int16_t)((int32_t)(w[k] << 22) >> 22);
	const uint32_t quads = (count - i) / 4;
	if (quads) unpack4(w + i, iq + 2 * i, (int)quads);
	for (uint32_t k = i + 4 * quads; k < count; k++) iq[2 * k] = (int16_t)((int32_t)(w[k] << 12) >> 22), iq[2 * k + 1] = (int16_t)((int32_t)(w[k] << 22) >> 22);
}

ESP_SDR_HOT int narrow_feed(struct narrow *s, const uint32_t *words, uint32_t count, int32_t (*out)[2])
{
	const int turn = s->side > 0 ? 0 : -1;
	int done = 0;
	while (count) {
		const uint32_t room = (uint32_t)(narrow_taps + narrow_block - s->have), k = count < room ? count : room;
		unpack(s->n, words, s->in + 2 * s->have, k);
		words += k, count -= k, s->n += k, s->have += (int)k;
		if (s->have < narrow_taps) break;
		const int n = (s->have - narrow_taps) / narrow_step + 1, at = n * narrow_step;
		rows(s->in, s->taps, narrow_taps / 8, 11, s->lanes, n, 4 * narrow_step);
		/* Turned by a quarter each sample: the lanes hold every fourth sample's I and Q. A sum is 128 x the radio's units. */
		const int16_t *a = s->lanes;
		for (int i = 0; i < n; i++, a += 8) {
			const int32_t x = a[0] - a[4] + (((a[3] - a[7]) ^ turn) - turn), y = a[1] - a[5] + (((a[6] - a[2]) ^ turn) - turn);
			out[done][0] = x >> 1, out[done++][1] = y >> 1;
		}
		s->have -= at;
		/* at is divisible by 4. The chip's memmove() goes byte by byte: more work than all the rest of this. */
		if (at >= s->have) memcpy(s->in, s->in + 2 * at, (size_t)s->have * 4);
		else memmove(s->in, s->in + 2 * at, (size_t)s->have * 4);
	}
	return done;
}

int narrow_test(void *mem, uint32_t *words)
{
	int16_t *a = mem, *b = a + 512, *t = b + 512;
	uint32_t seed = 11;
	int bad = 0;
	for (int k = 0; k < 256; k++) words[k] = seed = seed * 1664525U + 1013904223U;
	unpack4(words, a, 63), narrow_unpack_c(words, b, 63);
	bad += memcmp(a, b, 63 * 16) != 0;
	for (int k = 0; k < 8; k++) {
		int16_t x[24] __attribute__((aligned(16))), y[24];
		for (int i = 0; i < 512; i++) t[i] = (int16_t)((seed = seed * 1664525U + 1013904223U) >> (16 + k));
		rows(a, t, 3 + 3 * k, 11 + k % 4, x, 3, 64), narrow_rows_c(b, t, 3 + 3 * k, 11 + k % 4, y, 3, 64);
		bad += memcmp(x, y, sizeof(x)) != 0;
	}
	return bad;
}
