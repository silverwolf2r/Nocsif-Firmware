/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* 3G (WCDMA, 25.331): who runs a cell, from the blocks of its broadcast channel: the network (master block), the location area (block
 * type 1) and the cell's number (type 3). Receive only; no other channel is read. Plain C, also built on the PC. */
#ifndef UMTS_SI_H_
#define UMTS_SI_H_

#include <stdbool.h>
#include <stdint.h>

enum { UMTS_SI_BITS = 246 /* a broadcast block */, UMTS_SI_ROOM = 16 * 222 };
struct umts_si {
	bool plmn, area, cell;	/* known: */
	uint16_t mcc, mnc, lac;
	uint8_t mnc_digits;
	uint32_t cell_id;	/* 28 bits: the controller's number (12), the cell's (16) */
	int blocks;
	struct umts_part {	/* a block in several segments: types 0 (master), 1, 3 */
		uint8_t n;	/* segments, 0: not known */
		uint16_t have;	/* bit i: segment i is here */
		uint16_t last;	/* the last one's bits */
		uint8_t bit[UMTS_SI_ROOM / 8];
	} part[3];
};

void umts_si_reset(struct umts_si *s);
/* A block with a good checksum, a bit a byte. true: all three are known now. */
bool umts_si_block(struct umts_si *s, const uint8_t bits[UMTS_SI_BITS]);
#endif
