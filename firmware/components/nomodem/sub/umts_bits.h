/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* A 3G cell (WCDMA, 25.213) from the hard bits of an FSK chip in the middle of its carrier (sub_rx.h): the chip hears a tenth of the carrier's
 * width and says once a bit whether the frequency goes up or down. The pilot (CPICH) repeats with each frame of 10 ms, so frames are laid on
 * top of each other, and what that looks like is compared with what the pilot of each of the 512 scrambling codes would look like there.
 * It tells that there is a cell and which code it has; the broadcast (its name) is far too fast for such a chip. Receive only. Plain C. */
#ifndef UMTS_BITS_H_
#define UMTS_BITS_H_

#include <stdbool.h>
#include <stdint.h>

enum { UMTSB_RATE = 819200 /* bits/s, asked for */, UMTSB_FRAME = 8192 /* places in a frame, about a bit each */, UMTSB_CODES = 512 };

struct umtsb_work {
	/* The caller's. Fast memory: */
	int16_t (*t)[2], (*z)[2];	/* UMTSB_FRAME of each (32 KB); t: 16-byte aligned, and 48 bytes behind it are read */
	int16_t (*turn)[2];		/* UMTSB_FRAME / 4 (8 KB) */
	void (*fft)(int16_t *x);	/* 1024 complex values in place: forward, / 1024, the result in bit-reversed order */
	/* The rest may be slow memory. */
	uint8_t says[UMTSB_CODES][UMTSB_FRAME / 8];	/* what the chip would say of each code's pilot alone */
	int16_t taps[4][4][256];	/* the chip's filter over 32 chips, eight at a time, at 4 places between two of them (more do not help, and must fit the cache) */
	uint32_t x[(262143 + 38400) / 32 + 4], y[(131072 + 38400) / 32 + 4];
	int16_t sum[UMTSB_FRAME];
	bool ready;
};

struct umtsb_cell { int code; float sigma /* its peak over the noise: above UMTSB_SURE it is one */; int at /* where its frame begins, bits */; };
#define UMTSB_SURE 6.5f

/* v: nbits, really so many a second (sub_rate()): the clock must be steady. The best `max` codes, the strongest first; their number. alive(): now and then; true: stop. */
int umtsb_search(struct umtsb_work *w, const uint8_t *v, int nbits, float rate, struct umtsb_cell *c, int max, bool (*alive)(void));
#endif
