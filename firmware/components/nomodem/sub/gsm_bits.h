/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* A 2G cell (gsm.h) from hard bits: what an FSK chip's demodulator makes of its channel, asked GSMB_OVER times a symbol (sub_rx.h). Such a bit says
 * whether the frequency is above (1) or below the middle, that is, whether two neighbouring bits of the burst are the same. Echoes cannot be taken
 * out any more and every wrong bit turns all that follow it, so what the chip says of each symbol is weighed by what it said of known ones, the
 * bits are read together with the code they carry, in some rounds, and the same message heard again adds to what is known.
 *   Receive only, and only what the cell tells everybody, as gsm.h. Plain C. */
#ifndef GSM_BITS_H_
#define GSM_BITS_H_

#include <stdbool.h>
#include <stdint.h>

#include "../old/gsm.h"

enum { GSMB_OVER = 4, GSMB_RATE = 1083333 /* bits/s */, GSMB_FRAME = 1250 * GSMB_OVER /* bits: 4.615 ms */, GSMB_LOOK = 14 * GSMB_FRAME /* it holds a tone and the
       sync burst behind it */, GSMB_READ = 210 * GSMB_FRAME /* 0.97 s: it holds a system information 3 */ };

/* What a frame really is in bits: the chip makes 1083496 bits/s of GSMB_RATE (sub_rate()). */
#define GSMB_STEP 5000.7512f
enum { GSMB_SLIPS = 1 /* bits a burst's place may move while it is read */ };

struct gsmb_work {	/* may be slow memory */
	float soft[2][4][GSM_BURST];	/* the messages 3 and 4: what all their bursts say together */
	float code[456], prior[GSM_BURST], left[GSM_BURST][GSMB_SLIPS * 2 + 1][16], out[GSM_BURST];
	float fwd[229][16];
	float says[16][GSMB_OVER + 1];	/* what so many ones in a symbol say, by its neighbours in the air */
	uint16_t seen[16][GSMB_OVER + 1];
};

/* The first tone at or behind bit `from`: where its burst begins (+-3), or -1. */
int gsmb_tone(const uint8_t *v, int nbits, int from);

/* A tone with a sync burst's training bits one frame behind it: worth reading. (Other signals have the odd run of equal bits, too.) */
bool gsmb_look(struct gsmb_work *w, const uint8_t *v, int nbits);

/* 0: a cell (at least its sync burst was read), -1: none. *tone: a tone was there. */
int gsmb_read(struct gsmb_work *w, const uint8_t *v, int nbits, struct gsm_cell *c, bool *tone);
#endif
