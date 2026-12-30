/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Is a phone sending close by? Phones and towers use different frequencies on most bands, so what comes and goes where only phones
 * send is a phone. How loud it is says roughly how close. That is all: what it sends is encrypted and is not looked at, nor whose it is.
 * On top of live_dsp.h's sweeps. Plain C, also built on the PC. */
#ifndef PHONE_DSP_H_
#define PHONE_DSP_H_

#include "live_dsp.h"

enum { PHONE_PIECES = 2, PHONE_LEARN = 10 /* sweeps */, PHONE_SEEN = 16, PHONE_CARRIERS = 24, PHONE_KEEP_MS = 90000 };
/* Where phones send, by where one is. */
struct phone_where { const char *name; struct { int32_t from, to; } piece[PHONE_PIECES]; };
extern const struct phone_where phone_where[];
extern const int phone_nwhere;
int phone_guess(int mcc);	/* the country of a tower -> phone_where[] */

struct phone_span { int32_t from, to; };	/* kHz */
/* One place that something sends from, as far as that can be told from the outside. On the carrier of a known tower a phone's place moves
 * about within it many times a second, and the tower's phones take turns on it: they are one entry. */
struct phone_seen {
	int32_t khz;		/* where it was last: its middle */
	struct phone_span at;	/* all its places so far; a carrier: its edges */
	bool carrier;
	uint8_t score;		/* 1 .. 100: the loudest of the last moments */
	uint16_t times;		/* the sweeps it was in */
	uint32_t ms;		/* the last of them */
};
/* The frequencies on which the phones of a tower send: the band's fixed distance below it. False: none in reach. khz: the tower's middle,
 * width: of its carrier, 0: not known. */
bool phone_uplink(int band, int32_t khz, int32_t width, struct phone_span *to);

struct phone {	/* PSRAM will do */
	/* dB: what is always there (towers next door, the watch itself). Every other sweep is tuned a little to the side (live_tuning()), so that
	 * a narrow thing falls into another column: each kind of sweep has its own. */
	float base[2][PHONE_PIECES][LIVE_W];
	float v[PHONE_PIECES][LIVE_W];		/* dB: this sweep; `none`: not measured */
	int32_t from[PHONE_PIECES], to[PHONE_PIECES];
	int sweeps;		/* for live.sweeps: which kind the next one is */
	int learnt;
	uint32_t learn_ms;
	bool near;		/* less gain: it is so close that it overdrives the radio */
	uint32_t near_ms;	/* the last time that was needed */
	uint32_t last_ms;	/* the last sweep */
	/* this sweep's result */
	int score;		/* 0: nothing; 1 .. 100 */
	int32_t khz;		/* where */
	struct phone_span only;	/* to 0: everything counts */
	struct phone_span carrier[PHONE_CARRIERS];	/* phone_uplink()s, filled in before phone_begin() */
	int ncarriers;
	/* Heard within PHONE_KEEP_MS. Stays over phone_begin(), unless the place is another one. */
	int where, nseen;
	struct phone_seen seen[PHONE_SEEN];
};

/* only: one of seen[], to hear nothing else and that more often; NULL: all of them. */
void phone_begin(struct phone *p, int where, const struct phone_seen *only);
void phone_piece(struct phone *p, int i, const struct live *l);	/* a piece's captures are all in (live_add), instead of live_done() */
void phone_sweep(struct phone *p, int clipped, uint32_t ms);	/* all pieces are; then p->near says which gain is next */
#endif
