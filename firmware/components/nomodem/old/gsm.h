/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* 2G (GSM, 45.002 to 45.005, 44.018): who runs a cell. A recording of one 200 kHz channel is searched for the cell's tone (FCCH), then
 * its sync burst (SCH: the colour code and the frame number) and its broadcast blocks (BCCH: system information 3 and 4) are read.
 * Receive only, and only what the cell tells everybody: of the 51 frames just the tone, the sync and the four broadcast ones are looked
 * at. The frames behind them (paging and answers to phones) are not demodulated at all. Plain C, also built on the PC. */
#ifndef GSM_H_
#define GSM_H_

#include <stdbool.h>
#include <stdint.h>

enum { GSM_RATE = 500000 /* samples/s of a recording: 24 in 13 symbols */, GSM_LOOK = 33000 /* 66 ms: it holds a whole tone */,
       GSM_READ = 610000 /* 1.22 s: it holds a system information 3 */ };
enum { GSM_GRID = 4 /* points a symbol */, GSM_TAPS = 16, GSM_PHASES = 32, GSM_CHAN = 5 /* symbols the echoes may last */,
       GSM_BURST = 148, GSM_EDGE = 40 /* symbols around a burst */ };

struct gsm_cell {
	float cfo_hz, snr_db;	/* the cell less what the radio was asked for */
	int bsic;		/* network and base station colour code, 0 .. 63; -1: no sync burst read */
	uint32_t fn;		/* frame number of that sync burst */
	bool known;		/* the following: from system information 3 or 4 */
	bool has_ci, barred;
	uint16_t mcc, mnc, lac, ci;
	uint8_t mnc_digits;
	int blocks, bad;	/* broadcast blocks read, and not readable */
};

struct gsm_work {	/* about 90 KB, may be slow memory */
	float taps[GSM_PHASES + 1][GSM_TAPS];
	float y[(GSM_BURST + 2 * GSM_EDGE + GSM_CHAN) * GSM_GRID][2];
	float fwd[GSM_BURST + 1][16], soft[4][GSM_BURST];
	float tone[GSM_LOOK / 4][2];
	uint16_t from[256];
	bool ready;
};

/* The first tone in x[0 .. n): the sample where it begins (about), or -1. *cfo_hz: the cell's offset; *clear: 0 .. 1, how much of the
 * power is in the tone. The radio may be off by +-40 kHz. */
int gsm_tone(struct gsm_work *w, const int16_t (*x)[2], int n, float *cfo_hz, float *clear);

/* All of it. khz: the channel; ppb: the crystal value the radio is set to (it corrects the tuning, not the sample clock).
 * 0: a cell (at least its sync burst was read); -1: none. */
int gsm_read(struct gsm_work *w, const int16_t (*x)[2], int n, int32_t khz, int32_t ppb, struct gsm_cell *c);

/* Its parts, for the tests. */
int gsm_si(const uint8_t b[23], struct gsm_cell *c);	/* a broadcast block; 3 or 4: which system information, 0: another one */
bool gsm_block(const float soft[4][GSM_BURST], struct gsm_work *w, uint8_t out[23]);
extern const uint8_t gsm_sync[64], gsm_train[8][26];
#endif
