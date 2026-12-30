/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* A WCDMA FDD downlink receiver for the ESP32-S3's 16 MS/s capture: finds a cell (P-SCH, S-SCH, pilot) and reads its
 * BCH, which is for everybody; no other channel (NoModem's also reads the one with the paging, which is left out here). Written from 3GPP TS 25.211, 25.212, 25.213. All state is in struct wcdma_rx, nothing is allocated.
 * A stored capture finds the slot (wcdma_rx_feed); then a live stream is read in two halves:
 *   the sample side (one core, inside the capture) only adds: each slot's chips times the code into 160 sums of 16 chips, and it keeps the raw words
 *   around the slot's first 256 chips (wcdma_lean_feed);
 *   the slot side (the other core, wcdma_rx_slot) does the rest: timing, frame and code group, code, carrier, the channels' bits. It may lag some slots
 *   behind: what it finds goes back to the sample side in turn, rate, dc and slot0.
 *
 * Time: 16 MS/s is 25 samples per 6 chips. The unit is 1/12 sample = 1/50 chip, so a half-chip is 25 units and a
 * slot 128,000. */
#ifndef WCDMA_RX_H_
#define WCDMA_RX_H_
#include <stdint.h>

enum {
	WCDMA_HC = 5120,                    /* half-chips in a slot of 2560 chips */
	WCDMA_SLOT_UNITS = 25 * WCDMA_HC,
	WCDMA_WIN = 32,                     /* half-chips kept before and after a slot's first 256 chips */
	WCDMA_FRAME_BITS = 270,             /* P-CCPCH: 9 symbols a slot, the first 256 chips are the SCH's */
	WCDMA_BCH_BITS = 246,
};
enum wcdma_stage { WCDMA_SEARCH, WCDMA_FRAMES, WCDMA_CODE, WCDMA_TRACK };   /* slot; frame and code group; code; reading */

struct wcdma_rx {
	/* The caller's, kept over wcdma_rx_reset(), which clears all from `stage` on. */
	float carrier_hz;                   /* carrier and sample clock come from one crystal: timing drifts by offset / carrier. 0: not used */
	float rate0;                        /* units a slot is longer than 128,000 by what is known of the sample clock (a crystal value) */
	void (*block)(struct wcdma_rx *rx, const uint8_t bits[WCDMA_BCH_BITS]);   /* a BCH block with a good CRC, a bit a byte */
	void (*later)(struct wcdma_rx *rx, const int8_t *f0, const int8_t *f1, int odd);   /* not NULL: two frames' bits are ready, the caller decodes them in its own time with wcdma_rx_bch() */

	/* What was found. */
	enum wcdma_stage stage;
	int group, code;                    /* code group 0..63, primary scrambling code 0..511 */
	float freq_hz;                      /* carrier offset: the sender's carrier minus ours */
	float rate;                         /* units a slot is longer than 128,000 */
	float search_ratio, group_ratio, code_ratio;   /* each step's best against the mean or the second best */
	uint32_t blocks_ok, blocks_bad, searches;      /* BCH blocks; searches given up */

	/* Front end: where the grid of half-chips lies in the sample stream. */
	int64_t n;                          /* samples taken so far */
	int64_t t_slot;                     /* start of the slot being received, in units */
	float frac;                         /* and what t_slot leaves out, 0..1 unit */
	int64_t e0, e1;                     /* first sample of the half-chip being summed, and the first after it */
	int m, a;                           /* its number in the slot; 12 e0 minus its start in units, 0..11 */
	uint32_t cum[2], ps[8][2];          /* running sum of I and Q, and its last 8 values */
	int8_t up;                          /* left shift that brings a weak capture to a working level; -1: not measured yet */
	uint8_t part, regrid;               /* this slot is not whole; t_slot has jumped */
	int slot, frame;                    /* slot number in the frame, frames counted (even or odd is all that matters) */

	/* Slot search: 16-chip correlations against the P-SCH's sequence a, each times the conjugate of the one before. */
	uint32_t k, slots;                  /* half-chips and slots searched */
	int16_t sh[32][2];
	int32_t sc[64][2], sp[512][2];

	/* From the frame search on. */
	float ssc[15][16];                  /* per slot of a frame: each S-SCH code against the P-SCH */
	float racc[2 * WCDMA_WIN + 1];      /* P-SCH energy per timing, after a gap in the stream */
	int nsl, reacq;

	/* Pilot and P-CCPCH. */
	float phase;                        /* of the carrier offset at the slot's start */
	float cand_e[8], cand_x[8][2];      /* the 8 codes of the group: pilot energy, and its turn from symbol to symbol */
	uint8_t cand_seen, have_prev, locked, tti;
	int8_t fill, miss, fails;
	int8_t soft[2][WCDMA_FRAME_BITS];   /* P-CCPCH bits of this frame and the one before; positive: 0 */
	volatile uint32_t codes;            /* counts the changes of the code below; odd: being made */
	uint32_t seq;                       /* the lean way: the last slot taken */
	float dc[2];                        /* the receiver's DC */
	union {                             /* never needed together */
		int32_t d[WCDMA_HC][2];         /* slot search: the sum for every half-chip of a slot */
		struct {
			uint32_t zi[1200], zq[1200];        /* the scrambling code of a frame, a bit a chip; 0: +1 */
			uint8_t trace[270 * 32];            /* the decoder's choices */
		};
	};
};

/* Before the first sample and to start again (the level is measured anew). */
void wcdma_rx_reset(struct wcdma_rx *rx);

/* The next count samples as the driver delivers them (Q in bits 9:0, I in 19:10), in pieces of 2,048 to 1,000,000 (a piece's mean is taken as the DC
 * offset), until the stage is not WCDMA_SEARCH any more: t_slot, freq_hz. */
void wcdma_rx_feed(struct wcdma_rx *rx, const uint32_t *words, int count);

enum {
	WCDMA_LEAN_BACK = 72, WCDMA_LEAN_WORDS = 1216,     /* a slot's raw words: from so many before its first sample; enough for the window of WCDMA_WIN */
	WCDMA_LEAN_SLACK = 4,               /* samples a slot may begin earlier than the one before it ended */
	WCDMA_LEAN_PIECE = 76,              /* words that 16 chips may take (67) and the vector loads may read beyond them */
	WCDMA_LEAN_JOIN = WCDMA_LEAN_BACK + WCDMA_LEAN_SLACK + WCDMA_LEAN_PIECE,
};

struct wcdma_lean_slot {                /* one slot, from the sample side to the slot side */
	int64_t t_slot;                     /* where it was taken: the slot's start in units, */
	float frac, turned;                 /* what that leaves out, the slot side's `turn` it has followed, */
	int32_t dc[2];                      /* the DC taken off the sums, */
	uint32_t seq, codes;                /* slots since the stream began, the code's count, */
	int32_t slot;                       /* the slot's number in the frame; -1: no sums */
	int32_t sum16[160][2];              /* the slot's chips times the conjugate code, summed over 16 chips each */
	uint32_t *words;                    /* [WCDMA_LEAN_WORDS], the caller's (a piece of its own: fast memory comes in small pieces). The stream from
	                                     * WCDMA_LEAN_BACK samples before the slot's first one; the slot side works in them */
};

struct wcdma_lean {
	/* The caller's. next(): takes a finished slot (NULL: none) and gives room for the next one (NULL: none free, that slot
	 * is left out). */
	struct wcdma_lean_slot *(*next)(struct wcdma_lean *l, struct wcdma_lean_slot *done);
	/* Written by the slot side, read by the sample side. */
	const struct wcdma_rx *rx;          /* its code and the code's count */
	volatile int32_t slot0;             /* the number in the frame of slot seq 0; -1: not known yet */
	volatile float turn, rate;          /* units all slots are to begin later, summed up; units a slot is longer than 128,000 */
	volatile int32_t dc[2];             /* the receiver's DC in ADC steps */
	/* The sample side's own. */
	struct wcdma_lean_slot *out;
	int64_t n, t_slot;                  /* samples taken; the slot being taken, as in struct wcdma_rx */
	float frac, turned;
	uint32_t seq;
	int32_t e, w0;                      /* counted from sample n: the next 16 chips' first sample; the slot's first raw word */
	int16_t g, a, kept, got, run;       /* 16-chip piece of the slot (160: none begun), the grid's phase, words kept, raw words stored, a slot was begun */
	uint32_t keep[2 * WCDMA_LEAN_JOIN + 16];   /* the end of the last piece and the beginning of this one */
};

/* The stream's first sample is sample n of what rx was fed before (later than all of it, and some samples unsure: the
 * slot start is looked for again). rx: has found the slot at least. */
void wcdma_lean_start(struct wcdma_lean *l, struct wcdma_rx *rx, int64_t n);

/* Sample side: the stream's next count words. */
void wcdma_lean_feed(struct wcdma_lean *l, const uint32_t *words, int count);

/* The sample side's inner loop: in C for the PC (wcdma_rx.c), for the ESP32-S3's vector unit in wcdma_lean16.S. */
const uint32_t *wcdma_lean16(const uint32_t *w, uint32_t zi, uint32_t zx, int *phase, const int32_t dc[2], int32_t u[2]);

/* Slot side: one slot of the sample side, in their order (slots may be missing). */
void wcdma_rx_slot(struct wcdma_rx *rx, struct wcdma_lean *l, struct wcdma_lean_slot *s);

/* The P-CCPCH bits of two frames (odd: the second one's count is odd) decoded and counted, the block handed to block(). */
void wcdma_rx_bch(struct wcdma_rx *rx, const int8_t *f0, const int8_t *f1, int odd);

#endif
