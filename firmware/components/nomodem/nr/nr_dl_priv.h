/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Shared inside this folder. */
#ifndef NR_DL_PRIV_H_
#define NR_DL_PRIV_H_
#include <stdint.h>
#include <stdlib.h>
#include "pie_kernels.h"
struct cf { float re, im; };
struct ch { float re, im, sure; };	/* a pilot's channel, and 1 / the noise power around it */
/* count (<= 288) pilots, step tones apart from y on, v: their sequence: sliding means over +-reach: of the channel, and of what is left of it
 * (other cells are strong on some blocks only). */
void nr_pilots(const int16_t *y, const float *v, int step, int count, int reach, struct ch *h);
/* The 6 soft bits of the 3 tones around a pilot at y[2], [3]: x the channel's conjugate (re, -im), at most +-4096. */
static inline int nr_clamp13(float v)
{
	int i = (int)v;
#if defined(__XTENSA__)
	__asm__("clamps	%0, %0, 12" : "+a"(i));
#else
	i = i > 4095 ? 4095 : i < -4096 ? -4096 : i;
#endif
	return i;
}
static inline int16_t *nr_soft6(const int16_t *y, float re, float im, int16_t *o)
{
	static const int8_t at[3] = {0, 4, 6};
	for (int k = 0; k < 3; k++) {
		const float a = y[at[k]], b = y[at[k] + 1];
		*o++ = (int16_t)nr_clamp13(a * re + b * im), *o++ = (int16_t)nr_clamp13(b * re - a * im);
	}
	return o;
}
/* 1024 samples x gain / 32768, turned: by `turn` at the first, `step` more at each (in turns). */
void nr_turn(int16_t *x, float turn, float step, float gain);
#if defined(__XTENSA__)
/* The vector kernels of the 20 MHz LTE receiver (lte20_pie.S), and nr_pie.S. */
void l20_unpack_pie(uint32_t *words, int quads);
const int16_t *l20_resamp_pie(const int16_t *x, int16_t *out, const int16_t *coef, const int32_t *step, int n, int shift);
void nr_dc_pie(int16_t *x, int vectors, uint32_t iq);
/* n x 8 values, 16-byte aligned. */
void nr_polar_f(const int16_t *l, int16_t *out, int n);			/* out: sign and smaller size of l[i], l[8 n + i] */
void nr_polar_g(const int16_t *l, int16_t *out, int n, const int16_t *x);	/* l[8 n + i] +- l[i] */
void nr_polar_x(int16_t *x, int n);					/* x[i] ^= x[8 n + i] */
/* One row: v: the values of its columns, turned so that check i takes place i of each; o: its messages. Both n x 16 a column, stride apart. Min-sum, x 3/4. */
void nr_ldpc_row(int8_t *v, int8_t *o, int columns, int n, int stride);
void nr_xor_pie(uint8_t *sum, const uint8_t *from, int vectors);	/* sum: 16-byte aligned; from: anywhere, reads 16 past its end */
/* 4 DAC words from each of n samples (I, Q x 64): x fine[0..3] (Q15). words: 16-byte aligned. */
void nr_carrier_pie(const uint32_t *x, uint32_t *words, int n, const int16_t fine[8]);
#else
#include "host/pie_model.h"
#endif
#endif
