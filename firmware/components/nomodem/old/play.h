/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* A test of the 2G and 3G readers without a tower: a recording made on a PC (from the signals of NoModem's tests/old_scan_test.c) takes the
 * radio's place, sample by sample as the radio delivers them, over and over. Nothing is sent, the radio is not even used. */
#ifndef PLAY_H_
#define PLAY_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <esp_sdr/esp_sdr_rx.h>

struct play_head {	/* the recording; n pairs of int8 I, Q follow, or n bits as the LoRa chip gives them (sub/) */
	char magic[4];		/* "NSpl", "NSpb": bits */
	uint32_t umts;		/* 0: 2G, one channel; 1: 3G */
	int32_t khz;		/* where the tower is said to be */
	uint32_t n;
	uint64_t step;		/* not with bits: what 1/16 us of the radio's is in the recording, x 2^32: at n it starts again */
};

/* from here on; NULL: the radio again. false: it is none. It must stay until then. */
bool play_begin(const void *recording, size_t bytes);
bool play_on(void);
void play_side(int side);	/* 2G: the channel lies 4 MHz above (1) or below (-1) the tuning */
int play_span(uint32_t n, struct esp_sdr_rx_span *s);
int play_stream(uint64_t *t0, esp_sdr_rx_stream_fn_t fn, void *user);
bool play_bits(uint8_t *to, uint32_t nbytes);	/* from its beginning; false: no such recording is on */
#endif
