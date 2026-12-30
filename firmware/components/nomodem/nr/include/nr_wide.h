/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* A control region wider than the 48 blocks nr_dl.c looks at: up to 17 CCEs (102 blocks) in the slot's first symbol, not interleaved, taken at
 * 40 MS/s. The rest of the slot stays nr_dl.c's, at 16 MS/s. */
#ifndef NR_WIDE_H_
#define NR_WIDE_H_
#include "nr_dl.h"

#define NR_WIDE_CCES 17
#define NR_WIDE_TONES (72 * NR_WIDE_CCES)
#define NR_WIDE_BITS 60		/* of an order, at most */
struct nr_wide {
	int cces;		/* the region: 6 blocks x 1 symbol each */
	int tone0, block0;	/* its lowest tone, from the LO; its lowest block, from point A */
	int32_t id;		/* of its pilots; also of its scrambling, then with the phone's number. -1: the cell's, without */
	int sizes[2];		/* bits of the orders to look for (0: none) */
	int32_t lo_khz;
	float cfo_hz, dc_i, dc_q;
};
/* Symbol 0 of the slot from words at 40 MS/s; the slot (its prefix) starts `start` samples of 30.72 MS/s, a multiple of 4, behind the first one.
 * dc_i, dc_q follow the mean. room: 2 x NR_ROOM int16 in a row, 16-byte aligned; tones: 2 x NR_WIDE_TONES. */
void nr_wide_tones(struct nr_wide *g, const uint32_t *words, int start, int16_t *room, int16_t *tones);
int nr_wide_words(int start);	/* how many words it reads */
struct nr_heard { int cce, cces, size; uint8_t bits[NR_WIDE_BITS]; };	/* bits: one a byte */
/* The candidates: at[k] of `cces` CCEs each, ending with cces 0. mem: NR_WIDE_MEM, 16-byte aligned. 1: an order for rnti; *late (if not NULL): how much later than `start` said the slot lies, in
 * samples at 15.36 MS/s, by the order's pilots; 0: none; tried: how many messages were decoded. */
struct nr_try { uint8_t at, cces; };
#define NR_WIDE_MEM (2 * 1024 + 2 * 108 * NR_WIDE_CCES + 8 * 18 * NR_WIDE_CCES)
int nr_wide_find(const struct nr_wide *g, const int16_t *tones, int pci, int slot, uint16_t rnti, const struct nr_try *tries, uint8_t *mem, struct nr_heard *f, float *late);
#endif
