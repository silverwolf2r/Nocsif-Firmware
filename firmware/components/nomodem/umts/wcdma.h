/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* What the 3G receiver needs of the codes (3GPP TS 25.213), the channel coding (25.212) and the tables of 25.211. From NoModem's
 * file of that name, without all that a sender needs. Nothing is allocated. A code's chip as a bit: 1 = -1. */
#ifndef WCDMA_H_
#define WCDMA_H_
#include <stdint.h>

#define WCDMA_HOT ESP_SDR_HOT	/* (esp_sdr_rx.h) what runs for every sample: in flash, internal RAM is every boot's */

enum { WCDMA_SLOT = 2560, WCDMA_FRAME = 38400 /* chips */ };

extern const uint8_t wcdma_col30[30];			/* 25.212 Table 7: the second interleaver's columns in the order they are sent */
extern const uint8_t wcdma_ssc[64][15];			/* 25.213 Table 4: the secondary synchronisation code of each slot, by code group */
extern const int8_t wcdma_sch_a[16], wcdma_sch_sign[16], wcdma_sch_z[16];	/* 25.213 5.2.3.1: the sequence a, the P-SCH's signs, those of z */

static inline unsigned wcdma_parity(unsigned v) { v ^= v >> 8, v ^= v >> 4; return 0x6996U >> (v & 15U) & 1U; }	/* of 16 bits */
/* Chips from .. from + count of downlink scrambling code n (16 x the primary code) into a frame's code, chip c at bit c % 32 of word c / 32. */
void wcdma_scramble(uint32_t *zi, uint32_t *zq, unsigned n, unsigned from, unsigned count);
unsigned wcdma_crc(const uint8_t *bits, unsigned n, unsigned size);	/* 4.2.1: of 12 or 16 bits; a bit a byte */
int wcdma_crc_good(const uint8_t *bits, unsigned n, unsigned size);	/* the parity bits behind them, last one first */
/* The convolutional code of length 9 undone: soft: `rate` (2, 3) values a step, positive = 0; period: the sums are brought back every so many
 * steps (32 at most); bits: one a step; trace: 32 bytes a step. On the chip by its vector unit, 12 to 29 times faster than the C code. */
void wcdma_viterbi(const int8_t *soft, unsigned steps, unsigned rate, unsigned period, uint8_t *bits, uint8_t *trace);
#endif
