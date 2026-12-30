/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Where 2G and 3G could be: the power of each 200 kHz channel of a piece of the band, from short captures at 40 MS/s, and the channels in
 * it that look like a carrier of theirs. Plain C, also built on the PC. */
#ifndef SPEC_H_
#define SPEC_H_

#include <stdbool.h>
#include <stdint.h>

enum { SPEC_N = 1024, SPEC_WORK = 4 * SPEC_N /* floats of fast memory */, SPEC_STEP = 200 /* kHz */, SPEC_CHANNELS = 320,
       SPEC_TUNE_KHZ = 16000 /* what one tuning covers */ };
struct spec {	/* PSRAM will do */
	int32_t from;			/* the first channel's middle, kHz */
	int n;				/* channels */
	float db[SPEC_CHANNELS];	/* of a full-scale signal; < -200: not measured */
	float floor;			/* what is there when nothing is */
};

void spec_begin(float *work);
/* The spectra of a capture (raw words) added to sum[SPEC_N]; their number. */
int spec_add(float *work, float *sum, const uint32_t *words, int count);
/* From `spectra` of them: dB in +-half_khz around the tuning + khz. */
float spec_db(const float *sum, int spectra, int32_t khz, int32_t half_khz);
/* A piece from .. to (kHz): its tunings, and what one of them saw. */
int spec_tunings(const struct spec *s);
int32_t spec_tuning(const struct spec *s, int i);
void spec_take(struct spec *s, int i, const float *sum, int spectra);
void spec_done(struct spec *s);		/* all tunings are in: the floor */

/* 2G: channels that stand out from those beside them, the loudest first. 3G: channels in the middle of something 3.8 MHz wide, the likeliest first (max <= SPEC_CHANNELS). */
int spec_gsm(const struct spec *s, int32_t *khz, int max);
int spec_umts(const struct spec *s, int32_t *khz, int max);
float spec_at(const struct spec *s, int32_t khz, int32_t half_khz);	/* dB, all channels within half_khz added */
#endif
