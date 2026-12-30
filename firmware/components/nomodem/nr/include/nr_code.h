/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* 5G channel codes, receive side (38.212): the polar code of PBCH and PDCCH, LDPC base graph 2 of short data blocks. Plain C. */
#ifndef NR_CODE_H_
#define NR_CODE_H_
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* llr: 512 values (positive: 0; 100 on the mean), and room for 512 more; 16-byte aligned. The k (<= 80) payload and CRC bits, one a byte. */
/* The same for a code of n = 512 or 256 (then only for 216 sent bits, k <= 76), and the place of received bit e in it. */
void nr_polar_read(int16_t *llr, int n, int k, uint8_t *bits);
int nr_polar_place(int e, int n);
static inline void nr_polar_decode(int16_t *llr, int k, uint8_t *bits) { nr_polar_read(llr, 512, k, bits); }
/* The other way: k payload and CRC bits, one a byte, into 512 code bits; sent bit e is code[nr_polar_index(e)]. */
void nr_polar_encode(const uint8_t *bits, int k, uint8_t *code);
/* Received bit e of a block of at least 512 (rate matching by repetition): where its value is added in llr. The 16 from a
 * multiple of 16 on stay together. */
static inline int nr_polar_index(int e) { return nr_polar_place(e, 512); }

/* A data block of tbs <= 3808 bits with base graph 2, one code block. */
struct nr_ldpc {
	int tbs, k, z, set, info;	/* k: bits with the 16 bit CRC; z: lifting size, set: its table; info: columns with data */
	int n;				/* code bits kept: 50 z */
};
void nr_ldpc_plan(int tbs, struct nr_ldpc *p);
/* Bytes nr_ldpc_decode() works in, 16-byte aligned: the values (52 z) first; rows: 4 to 42 of the graph. */
size_t nr_ldpc_bytes(const struct nr_ldpc *p, int rows);
/* Code bit i (0 .. n - 1) after the redundancy version's start: its place in the values, or -1 for a filler bit. */
static inline int nr_ldpc_place(const struct nr_ldpc *p, int i)
{
	const int at = i + 2 * p->z;
	return at >= p->k && at < 10 * p->z ? -1 : at;
}
/* mem: the values set by the caller (int8, positive: 0; clear them first), rows of the graph to use. Decodes until the CRC
 * agrees or `rounds` are over; out: tbs / 8 + 2 bytes. The rounds used, 0: failed. */
int nr_ldpc_decode(const struct nr_ldpc *p, int8_t *mem, int rows, int rounds, uint8_t *out);
/* The block and its CRC as code: (10 + rows) z bits, one a byte, places as nr_ldpc_place(); rows: 4 to 42. */
void nr_ldpc_encode(const struct nr_ldpc *p, const uint8_t *block, int rows, uint8_t *code);
#endif
