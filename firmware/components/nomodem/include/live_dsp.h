/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* The live picture of a piece of the band: many tunings' captures (40 MS/s) become a row of levels, a waterfall, the loudest place and what
 * is usually there. Plain C, also built on the PC. */
#ifndef LIVE_DSP_H_
#define LIVE_DSP_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum { LIVE_W = 358, LIVE_H = 90, LIVE_ROWS = 50, LIVE_WORK = 2560 /* floats of fast memory */, LIVE_STEP_KHZ = 20000 };
struct live {	/* PSRAM will do */
	int32_t from, to;	/* the picture's edges, kHz */
	float now[LIVE_W];	/* this sweep's power, < 0: not measured */
	float level[LIVE_W];	/* shown, dB: rises at once, falls slowly */
	float floor;		/* dB: what is there when nothing is */
	bool any;
	int sweeps, clipped, samples;
	uint8_t bar[LIVE_W];			/* heights, 0 .. LIVE_H */
	uint8_t fall[LIVE_ROWS * LIVE_W];	/* 0 .. 15; row `top` is the newest */
	int top;
	int32_t peak_khz;	/* the loudest place, 0: nothing stands out */
	int peak_db;		/* over the floor */
};

void live_begin(struct live *l, int32_t from, int32_t to, float *work);
int live_tunings(const struct live *l);
int32_t live_tuning(const struct live *l, int i);	/* kHz, whole MHz */
/* One tuning's raw words: groups x 4 transforms of 512 spread over them. */
void live_add(struct live *l, float *work, const uint32_t *words, int count, int32_t lo_khz, int groups);
void live_done(struct live *l);				/* the sweep is complete */
int32_t live_khz(const struct live *l, int column);
void live_fft(float *x, const float *turn, int n);	/* n complex, in place; turn: n / 2 of e^(-2 pi i k / n) */
/* "Wi-Fi channel 6, Bluetooth": what usually sends there. */
void live_what(int32_t khz, char *s, size_t n);

/* The pieces to look at. */
struct live_view { const char *name; int32_t from, to; };
extern const struct live_view live_views[];
extern const int live_nviews;
#endif
