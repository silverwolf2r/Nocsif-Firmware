/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Rate dematching of the turbo code (36.212 5.1.4.1; one code block, no filler), for dl_rar.c, dl_crnti.c and lte20_pdsch.c.
 * The circular buffer has 3 * K_p places, K_p = 32 * nrows; ndummy = K_p - (K + 4). */
#ifndef RM_DEMATCH_H
#define RM_DEMATCH_H

#include <stdint.h>

#define NCOLS_RM 32
static const uint8_t RMPERM[NCOLS_RM] = {0, 16, 8, 24, 4, 20, 12, 28, 2, 18, 10, 26, 6, 22, 14, 30,
					 1, 17, 9, 25, 5, 21, 13, 29, 3, 19, 11, 27, 7, 23, 15, 31};

/* Is place jp a dummy (follows srsRAN 4G's srsran_rm_turbo_rx, rm_turbo.c)? */
static inline int rm_isdummy(int jp, int K_p, int nrows, int ndummy)
{
	if (jp < K_p || !(jp % 2)) {
		const int j = jp >= K_p ? (jp - K_p) / 2 : jp;

		return j % nrows * NCOLS_RM + RMPERM[j / nrows] < ndummy;
	}
	const int j = (jp - K_p - 1) / 2;

	return (RMPERM[j / nrows] + NCOLS_RM * (j % nrows) + 1) % K_p < ndummy;
}

/* The turbo decoder's input from the circular buffer: the three streams of count soft bits, one after the other, the largest
 * scaled down to 127; a place never written (none) gives 0. */
static inline void rm_collect(int8_t *d, const int16_t *wb, int count, int nrows, int ndummy, int16_t none)
{
	const int K_p = nrows * NCOLS_RM;
	int peak = 127;

	for (int i = 0; i < 3 * K_p; i++) {
		const int v = wb[i] < 0 ? -wb[i] : wb[i];

		if (wb[i] != none && v > peak) peak = v;
	}
	const int scale = 127 * 65536 / peak;

	for (int i = 0; i < count; i++) {
		const int at = i + ndummy, k = RMPERM[at % NCOLS_RM] * nrows + at / NCOLS_RM, last = at ? at - 1 : K_p - 1;
		const int p2 = (last / NCOLS_RM + nrows * RMPERM[last % NCOLS_RM]) % K_p;
		const int place[3] = {k, K_p + 2 * k, 2 * p2 + K_p + 1};

		for (int j = 0; j < 3; j++) d[j * count + i] = (int8_t)(wb[place[j]] != none ? (wb[place[j]] * scale + 32768) >> 16 : 0);
	}
}

#endif
