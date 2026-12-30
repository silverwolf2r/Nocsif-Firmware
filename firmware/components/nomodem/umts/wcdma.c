/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* See wcdma.h. */
#include "wcdma.h"

#include <string.h>

const uint8_t wcdma_col30[30] = {0, 20, 10, 5, 15, 25, 3, 13, 23, 8, 18, 28, 1, 11, 21, 6, 16, 26, 4, 14, 24, 19, 9, 29, 12, 2, 7, 22, 27, 17};
const int8_t wcdma_sch_a[16] = {1, 1, 1, 1, 1, 1, -1, -1, 1, -1, 1, -1, 1, -1, -1, 1};
const int8_t wcdma_sch_sign[16] = {1, 1, 1, -1, -1, 1, -1, -1, 1, 1, 1, -1, 1, -1, 1, 1};
const int8_t wcdma_sch_z[16] = {1, 1, 1, -1, 1, 1, -1, -1, 1, -1, 1, -1, -1, -1, -1, -1};
const uint8_t wcdma_ssc[64][15] = {
	{1, 1, 2, 8, 9, 10, 15, 8, 10, 16, 2, 7, 15, 7, 16}, {1, 1, 5, 16, 7, 3, 14, 16, 3, 10, 5, 12, 14, 12, 10},
	{1, 2, 1, 15, 5, 5, 12, 16, 6, 11, 2, 16, 11, 15, 12}, {1, 2, 3, 1, 8, 6, 5, 2, 5, 8, 4, 4, 6, 3, 7},
	{1, 2, 16, 6, 6, 11, 15, 5, 12, 1, 15, 12, 16, 11, 2}, {1, 3, 4, 7, 4, 1, 5, 5, 3, 6, 2, 8, 7, 6, 8},
	{1, 4, 11, 3, 4, 10, 9, 2, 11, 2, 10, 12, 12, 9, 3}, {1, 5, 6, 6, 14, 9, 10, 2, 13, 9, 2, 5, 14, 1, 13},
	{1, 6, 10, 10, 4, 11, 7, 13, 16, 11, 13, 6, 4, 1, 16}, {1, 6, 13, 2, 14, 2, 6, 5, 5, 13, 10, 9, 1, 14, 10},
	{1, 7, 8, 5, 7, 2, 4, 3, 8, 3, 2, 6, 6, 4, 5}, {1, 7, 10, 9, 16, 7, 9, 15, 1, 8, 16, 8, 15, 2, 2},
	{1, 8, 12, 9, 9, 4, 13, 16, 5, 1, 13, 5, 12, 4, 8}, {1, 8, 14, 10, 14, 1, 15, 15, 8, 5, 11, 4, 10, 5, 4},
	{1, 9, 2, 15, 15, 16, 10, 7, 8, 1, 10, 8, 2, 16, 9}, {1, 9, 15, 6, 16, 2, 13, 14, 10, 11, 7, 4, 5, 12, 3},
	{1, 10, 9, 11, 15, 7, 6, 4, 16, 5, 2, 12, 13, 3, 14}, {1, 11, 14, 4, 13, 2, 9, 10, 12, 16, 8, 5, 3, 15, 6},
	{1, 12, 12, 13, 14, 7, 2, 8, 14, 2, 1, 13, 11, 8, 11}, {1, 12, 15, 5, 4, 14, 3, 16, 7, 8, 6, 2, 10, 11, 13},
	{1, 15, 4, 3, 7, 6, 10, 13, 12, 5, 14, 16, 8, 2, 11}, {1, 16, 3, 12, 11, 9, 13, 5, 8, 2, 14, 7, 4, 10, 15},
	{2, 2, 5, 10, 16, 11, 3, 10, 11, 8, 5, 13, 3, 13, 8}, {2, 2, 12, 3, 15, 5, 8, 3, 5, 14, 12, 9, 8, 9, 14},
	{2, 3, 6, 16, 12, 16, 3, 13, 13, 6, 7, 9, 2, 12, 7}, {2, 3, 8, 2, 9, 15, 14, 3, 14, 9, 5, 5, 15, 8, 12},
	{2, 4, 7, 9, 5, 4, 9, 11, 2, 14, 5, 14, 11, 16, 16}, {2, 4, 13, 12, 12, 7, 15, 10, 5, 2, 15, 5, 13, 7, 4},
	{2, 5, 9, 9, 3, 12, 8, 14, 15, 12, 14, 5, 3, 2, 15}, {2, 5, 11, 7, 2, 11, 9, 4, 16, 7, 16, 9, 14, 14, 4},
	{2, 6, 2, 13, 3, 3, 12, 9, 7, 16, 6, 9, 16, 13, 12}, {2, 6, 9, 7, 7, 16, 13, 3, 12, 2, 13, 12, 9, 16, 6},
	{2, 7, 12, 15, 2, 12, 4, 10, 13, 15, 13, 4, 5, 5, 10}, {2, 7, 14, 16, 5, 9, 2, 9, 16, 11, 11, 5, 7, 4, 14},
	{2, 8, 5, 12, 5, 2, 14, 14, 8, 15, 3, 9, 12, 15, 9}, {2, 9, 13, 4, 2, 13, 8, 11, 6, 4, 6, 8, 15, 15, 11},
	{2, 10, 3, 2, 13, 16, 8, 10, 8, 13, 11, 11, 16, 3, 5}, {2, 11, 15, 3, 11, 6, 14, 10, 15, 10, 6, 7, 7, 14, 3},
	{2, 16, 4, 5, 16, 14, 7, 11, 4, 11, 14, 9, 9, 7, 5}, {3, 3, 4, 6, 11, 12, 13, 6, 12, 14, 4, 5, 13, 5, 14},
	{3, 3, 6, 5, 16, 9, 15, 5, 9, 10, 6, 4, 15, 4, 10}, {3, 4, 5, 14, 4, 6, 12, 13, 5, 13, 6, 11, 11, 12, 14},
	{3, 4, 9, 16, 10, 4, 16, 15, 3, 5, 10, 5, 15, 6, 6}, {3, 4, 16, 10, 5, 10, 4, 9, 9, 16, 15, 6, 3, 5, 15},
	{3, 5, 12, 11, 14, 5, 11, 13, 3, 6, 14, 6, 13, 4, 4}, {3, 6, 4, 10, 6, 5, 9, 15, 4, 15, 5, 16, 16, 9, 10},
	{3, 7, 8, 8, 16, 11, 12, 4, 15, 11, 4, 7, 16, 3, 15}, {3, 7, 16, 11, 4, 15, 3, 15, 11, 12, 12, 4, 7, 8, 16},
	{3, 8, 7, 15, 4, 8, 15, 12, 3, 16, 4, 16, 12, 11, 11}, {3, 8, 15, 4, 16, 4, 8, 7, 7, 15, 12, 11, 3, 16, 12},
	{3, 10, 10, 15, 16, 5, 4, 6, 16, 4, 3, 15, 9, 6, 9}, {3, 13, 11, 5, 4, 12, 4, 11, 6, 6, 5, 3, 14, 13, 12},
	{3, 14, 7, 9, 14, 10, 13, 8, 7, 8, 10, 4, 4, 13, 9}, {5, 5, 8, 14, 16, 13, 6, 14, 13, 7, 8, 15, 6, 15, 7},
	{5, 6, 11, 7, 10, 8, 5, 8, 7, 12, 12, 10, 6, 9, 11}, {5, 6, 13, 8, 13, 5, 7, 7, 6, 16, 14, 15, 8, 16, 15},
	{5, 7, 9, 10, 7, 11, 6, 12, 9, 12, 11, 8, 8, 6, 10}, {5, 9, 6, 8, 10, 9, 8, 12, 5, 11, 10, 11, 12, 7, 7},
	{5, 10, 10, 12, 8, 11, 9, 7, 8, 9, 5, 12, 6, 7, 6}, {5, 10, 12, 6, 5, 12, 8, 9, 7, 6, 7, 8, 11, 11, 9},
	{5, 13, 15, 15, 14, 8, 6, 7, 16, 8, 7, 13, 14, 5, 16}, {9, 10, 13, 10, 11, 15, 15, 9, 16, 12, 14, 13, 16, 14, 11},
	{9, 11, 12, 15, 12, 9, 13, 13, 11, 14, 10, 16, 15, 14, 16}, {9, 12, 10, 15, 13, 14, 9, 14, 15, 11, 11, 13, 12, 16, 10},
};

/* 25.213 5.2.2. Bit j of a register is its sequence's value j steps ahead: x: X^18 + X^7 + 1, y: X^18 + X^10 + X^7 + X^5 + 1. The Q branch is the same
 * 131,072 chips on: these sums of values. */
void wcdma_scramble(uint32_t *zi, uint32_t *zq, unsigned n, unsigned from, unsigned count)
{
	uint32_t x = 1, y = 0x3ffff;
	for (unsigned i = 0; i < n + from; i++) x = x >> 1 | ((x ^ x >> 7) & 1U) << 17;
	for (unsigned i = 0; i < from; i++) y = y >> 1 | ((y ^ y >> 5 ^ y >> 7 ^ y >> 10) & 1U) << 17;
	for (unsigned c = from; c < from + count; c++) {
		const uint32_t at = c & 31U, bit = 1U << at;
		zi[c >> 5] = (zi[c >> 5] & ~bit) | ((x ^ y) & 1U) << at;
		zq[c >> 5] = (zq[c >> 5] & ~bit) | ((x >> 4 ^ x >> 6 ^ x >> 15 ^ y >> 5 ^ y >> 6 ^ wcdma_parity(y >> 8 & 0xffU)) & 1U) << at;
		x = x >> 1 | ((x ^ x >> 7) & 1U) << 17;
		y = y >> 1 | ((y ^ y >> 5 ^ y >> 7 ^ y >> 10) & 1U) << 17;
	}
}

unsigned wcdma_crc(const uint8_t *bits, unsigned n, unsigned size)
{
	const unsigned poly = size == 16 ? 0x1021 : 0x80f;	/* without the top term */
	unsigned r = 0;
	for (unsigned i = 0; i < n; i++) r = r << 1 ^ ((r >> (size - 1) ^ bits[i]) & 1U ? poly : 0);
	return r & ((1U << size) - 1U);
}

int wcdma_crc_good(const uint8_t *bits, unsigned n, unsigned size)
{
	const unsigned r = wcdma_crc(bits, n, size);
	for (unsigned k = 0; k < size; k++) if (bits[n + k] != (r >> k & 1U)) return 0;
	return 1;
}

/* The generators with the newest bit lowest: 561, 753 (rate 1/2) and 557, 663, 711 (rate 1/3), octal, read backwards. */
static const uint16_t gen[2][3] = {{0x11d, 0x1af, 0}, {0x1ed, 0x19b, 0x127}};

/* The states' sums after all steps' choices are in trace: 256 states, the last 8 bits, the newest lowest; 0 at the start and, after the tail, at the end. */
#ifdef ESP_PLATFORM
#include "k9_tab.h"	/* it and k9_pie.S were made by NoModem's gen_k9.py */

/* work, 16-aligned: 2 x 256 sums (the first 256 hold the start), then the vector code's own. */
struct k9_job { const int8_t *soft; uint32_t steps; uint8_t *trace; int16_t *work; const int16_t *tab; uint32_t period; };
void k9_acs2_pie(struct k9_job *job), k9_acs3_pie(struct k9_job *job);

static void steps_run(const int8_t *soft, unsigned steps, unsigned rate, unsigned period, uint8_t *trace)
{
	int16_t work[560] __attribute__((aligned(16)));
	struct k9_job job = {soft, steps, trace, work, rate == 3 ? k9_tab3 : k9_tab2, period};
	work[0] = 0;
	for (int s = 1; s < 256; s++) work[s] = -8000;
	(rate == 3 ? k9_acs3_pie : k9_acs2_pie)(&job);
}
#else
static void steps_run(const int8_t *soft, unsigned steps, unsigned rate, unsigned period, uint8_t *trace)
{
	int16_t ma[256] = {0}, mb[256], *old = ma, *new = mb;
	const uint16_t *const g = gen[rate - 2];
	for (int s = 1; s < 256; s++) old[s] = -8000;
	for (unsigned t = 0; t < steps; t++, trace += 32, soft += rate) {
		memset(trace, 0, 32);
		for (unsigned p = 0; p < 128; p++) {	/* from states p and p + 128 into 2p (a 0 came in) and 2p + 1 (a 1); all codes hold the newest and the oldest bit */
			int m = 0;
			for (unsigned i = 0; i < rate; i++) m += wcdma_parity(2 * p & g[i]) ? -soft[i] : soft[i];
			const int a = old[p] + m, b = old[p + 128] - m, c = old[p] - m, e = old[p + 128] + m;
			new[2 * p] = (int16_t)(a > b ? a : b), new[2 * p + 1] = (int16_t)(c > e ? c : e);
			trace[p >> 2] |= (uint8_t)(((b > a) | (e > c) << 1) << (2 * (p & 3U)));
		}
		int16_t *const swap = old;
		old = new, new = swap;
		if (t % period == period - 1) for (int s = 255; s >= 0; s--) old[s] = (int16_t)(old[s] - old[0]);
	}
}
#endif

void wcdma_viterbi(const int8_t *soft, unsigned steps, unsigned rate, unsigned period, uint8_t *bits, uint8_t *trace)
{
	steps_run(soft, steps, rate, period, trace);
	for (unsigned t = steps, s = 0; t--;) {
		bits[t] = s & 1U;
		s = s >> 1 | (trace[32 * t + (s >> 3)] >> (s & 7U) & 1U) << 7;
	}
}
