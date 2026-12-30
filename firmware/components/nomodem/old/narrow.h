/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* One 2G channel out of what the radio hears: 16 MS/s raw words -> 500 kS/s around 4 MHz beside the LO (where the radio's own carrier is far
 * away). From NoModem's bridge_dsp.c, its narrow filter alone. Plain C with two vector kernels (narrow_pie.S; C models on the PC). */
#ifndef NARROW_H_
#define NARROW_H_

#include <stdint.h>

enum { NARROW_OFFSET_KHZ = 4000 };	/* the LO lies so far below (side 1) or above (side -1) the wanted middle */
enum { narrow_step = 32 /* samples in to one out */, narrow_taps = 6 * narrow_step, narrow_block = 768 };
struct narrow {	/* 5.6 KB of fast memory, 16-byte aligned */
	int16_t taps[2 * narrow_taps + 8] __attribute__((aligned(16)));
	int16_t in[2 * (narrow_taps + narrow_block) + 8] __attribute__((aligned(16)));	/* unpacked, [0]: a sample number divisible by 4 */
	int16_t lanes[8 * (narrow_block / narrow_step + 2)] __attribute__((aligned(16)));
	int side, have;
	uint32_t n;		/* raw samples so far (mod 2^32) */
};
enum { NARROW_OUT = narrow_block / narrow_step + 2 };	/* what a narrow_feed() of at most narrow_block samples gives, at most */

/* It passes +-100 kHz (the edges lose 0.6 dB); what folds onto them (400 to 600 kHz beside) loses 47 dB and more. */
void narrow_init(struct narrow *s, int side);
/* The next sample's number: a stream's first pieces may be left out, because the code is not in the cache yet and takes longer. Divisible by 4. */
static inline void narrow_skip_to(struct narrow *s, uint32_t n) { s->n = n; }
/* count raw words in time order; the first ever has a 16-byte aligned address, and a sample's address follows its number (modulo the ring).
 * Output samples go to out (I, Q as 64 x the radio's units); returns their number, at most count / 32 + 1. */
int narrow_feed(struct narrow *s, const uint32_t *words, uint32_t count, int32_t (*out)[2]);

/* The kernels, and their C models. */
void narrow_unpack_pie(const uint32_t *words, int16_t *iq, int quads);
void narrow_rows_pie(const int16_t *iq, const int16_t *taps, int pairs, int shift, int16_t *lanes, int rows, int step);
void narrow_unpack_c(const uint32_t *words, int16_t *iq, int quads);
void narrow_rows_c(const int16_t *iq, const int16_t *taps, int pairs, int shift, int16_t *lanes, int rows, int step);
int narrow_test(void *mem, uint32_t *words);	/* kernels against models; mem: 4 KB, words: 1 KB, both aligned. The wrong ones */
#endif
