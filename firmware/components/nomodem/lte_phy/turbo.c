// SPDX-FileCopyrightText: Copyright (C) 2013-2026 Software Radio Systems Limited
// SPDX-License-Identifier: AGPL-3.0-or-later
/* The turbo decoder of the phones and the tower (36.212 5.1.3), after srsRAN 4G's turbodecoder. */
#include <errno.h>
#include <string.h>

#include "srsran.h"
#include "lte_phy_internal.h"
#include "turbo.h"

extern const uint32_t f1_list[], f2_list[];
/* The hard decisions of l and their CRC24A (over the block and its CRC: 0): 1 when valid and not all zero. */
static int check(const int16_t *l, uint8_t *out, int K)
{
	uint32_t r = 0, byte = 0, any = 0;
	for (int i = 0; i < K; i++) {
		const uint32_t bit = l[i] > 0;
		byte = byte << 1 | bit;
		r = r << 1 ^ (((r >> 23) ^ bit) & 1U ? 0x864cfbU : 0U);
		if (i % 8 == 7) out[i / 8] = (uint8_t)byte;
		if (i < K - 24) any |= bit;
	}
	return any && (r & 0xffffffU) == 0;
}

/* The max-log-MAP decoder of srsRAN's trellis over windows of TW bits, the backward metrics of each trained from TR bits beyond it (32 cost 0.35 dB at code
 * rate 0.9) or from the terminated tail. x: systematic plus a priori soft bits, y: parity, K + 3 each (the tail). |x| <= XMAX, and all metrics start less
 * their first at a window: 2 x TW steps of XMAX + 127 stay below 2^15. The K output LLRs go to out[QPP(k)] (f1, f2; 1, 0: in order). */
#define TW   40
#define TR   64
#define XMAX 255
static const int16_t map_sign[5][8] = {{-256, 256, 256, -256, -256, 256, 256, -256}, {-1, 1, -1, 1, 1, -1, 1, -1},
				       {-256, 256, -256, 256, 256, -256, 256, -256}, {-1, -1, 1, 1, 1, 1, -1, -1},
				       {-1, 0, -1, 0, 0, -1, 0, -1}};
/* From w->end the metrics of steps from - 1 down to `to`, the last one's at bw. */
static void beta(struct lte_turbo_map *w, const int16_t *x, const int8_t *y, int16_t *bw, int from, int to)
{
	w->n = from - to;
	w->bw = bw + 8 * (w->n - 1);
	w->x = x + from - 1;
	w->y = y + from - 1;
	turbo_beta_core(w);
}

static void map_dec(const int16_t *x, const int8_t *y, int K, int16_t *bw, int16_t *out, unsigned f1, unsigned f2)
{
	struct lte_turbo_map w = {.out = out, .step = (f1 + f2) % (unsigned)K, .delta = 2U * f2 % (unsigned)K, .K = (uint32_t)K};
	memcpy(w.sign, map_sign, sizeof(w.sign));
	for (int i = 1; i < 8; i++) w.al[i] = -10000;   /* both ends of the block in state 0 */
	for (int a = 0; a < K; a += TW) {
		const int m = a + TW, s = m + TR < K ? m + TR : K + 3;
		int top = s;	/* the window's beta_k from k = top - 1 down to a + 1 */
		for (int i = 1; i < 8; i++) w.end[i] = s > K ? -10000 : 0;
		w.end[0] = 0;
		if (m < K) {	/* the training: beta_k from k = s - 1 down to m */
			beta(&w, x, y, bw, s, m);
			for (int i = 7; i >= 0; i--) w.end[i] = (int16_t)(bw[i] - bw[0]);
			memcpy(bw + 8 * (TW - 1), w.end, sizeof(w.end));
			top = m;
		}
		beta(&w, x, y, bw, top, a + 1);
		w.n = m < K ? TW : K - a;
		w.bw = bw;
		w.x = x + a;
		w.y = y + a;
		turbo_alpha_core(&w);
	}
}

static inline int16_t clip(int v, int lim)
{
	return (int16_t)(v > lim ? lim : v < -lim ? -lim : v);
}

/* The iterations: decoder 1 on the systematic bits, decoder 2 on the interleaved ones, each with the other's extrinsic. work: a1,
 * e1 and the backward metrics bw (8 x (TR + 3), 16-byte aligned). */
int lte_turbo(int8_t *d, int16_t *x, void *work, int K, int halves, uint8_t *out)
{
	int16_t *const a1 = work, *const e1 = a1 + K, *const bw = (int16_t *)work + 2 * K; /* K: a multiple of 8 */
	const int ci = srsran_cbsegm_cbindex((uint32_t)K), n = K + 4;
	const unsigned f1 = f1_list[ci], f2 = f2_list[ci];
	int8_t tail[12];   /* x z x z x z of encoder 1, then of encoder 2 */
	for (int i = 0; i < 12; i++) tail[i] = d[i % 3 * n + K + i / 3];
	for (int i = 0; i < 6; i++) d[(1 + i / 3) * n + K + i % 3] = tail[2 * i + 1];
	memset(a1, 0, sizeof(int16_t) * (size_t)K);
	memset(e1, 0, sizeof(int16_t) * (size_t)K);
	for (int it = 0; it < halves; it++) {
		for (int t = 0; t < 3; t++) x[K + t] = tail[6 * (it & 1) + 2 * t];
		if (!(it & 1)) {   /* decoder 1: systematic + decoder 2's extrinsic */
			for (int k = 0; k < K; k++) {
				x[k] = clip(d[k] + a1[k] - e1[k], XMAX);
				a1[k] = (int16_t)(x[k] - d[k]);
			}
			map_dec(x, d + n, K, bw, e1, 1, 0);
		} else {   /* decoder 2 on the interleaved systematic + decoder 1's extrinsic */
			for (int k = 0; k < K; k++) e1[k] = clip(e1[k] - a1[k], XMAX);
			for (unsigned i = 0; i < (unsigned)K; i++) x[i] = e1[(f1 + f2 * i) % (unsigned)K * i % (unsigned)K];
			map_dec(x, d + 2 * n, K, bw, a1, f1, f2);
		}
		if (check(it & 1 ? a1 : e1, out, K)) return 1;
	}
	return 0;
}

int lte_turbo_arena(int8_t *d, int K, int halves, uint8_t *out)
{
	int16_t *x = pusch_arena_alloc(2U * ((unsigned)K + 3U));
	void *work = pusch_arena_alloc(LTE_TURBO_WORK((unsigned)K));

	return x && work ? lte_turbo(d, x, work, K, halves, out) : -ENOMEM;
}
