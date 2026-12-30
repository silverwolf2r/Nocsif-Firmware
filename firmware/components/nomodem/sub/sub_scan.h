/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* 2G and 3G below 1 GHz, where the watch's own radio does not reach and where much of what is left of both is sent: with the LoRa chip (sub_rx.h). */
#ifndef SUB_SCAN_H_
#define SUB_SCAN_H_

#include <stdbool.h>
#include <stdint.h>

#include "old_scan.h"
#include "sub_rx.h"

static inline bool sub_is(int32_t khz) { return khz > 0 && khz < 1000000; }	/* a frequency for that chip */

void sub_scan_board(const struct sub_board *b);		/* once; NULL: this watch has none */
bool sub_scan_there(void);		/* there is such a chip */
int sub_scan_ranges(const int32_t (**r)[2]);	/* what the two searches below cover, in kHz; how many */
/* The watch's crystal against the LoRa chip's (sub_xtal()), a second and a half; by itself, without begin and end. 0 or -errno. */
int sub_scan_xtal(int32_t *ppb);
bool sub_scan_begin(void);				/* false: no such chip, or it does not answer */
void sub_scan_end(void);

/* The towers in all its bands, or at khz +-1 MHz. part(): how far, per mille. true: stop. Of a 3G tower there is only its scrambling code. */
bool sub_scan_gsm(int32_t khz, void (*keep)(const struct old_found *), void (*part)(int));
bool sub_scan_umts(int32_t khz, void (*keep)(const struct old_found *), void (*part)(int));
/* The tower of a recording (play.h) at khz. */
void sub_scan_play(int32_t khz, bool umts, void (*keep)(const struct old_found *));
/* Does the chip answer, is the crystal's error a likely one, and does the watch keep up with a stream as long as the longest? How many of the 2 are
 * wrong; without such a chip: 0. */
int sub_scan_test(void);
/* The meter: the strength at khz until watch_level() says stop. */
void sub_lock(int32_t khz, bool umts);
extern volatile bool sub_streaming;	/* a stream runs: a flash write (50 ms without this core) would break it */
#endif
