/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Turbo decoder (turbo.c), its vector kernels (turbo_pie.S; in C elsewhere: turbo_ref.c). Task context only: q0..q7, SAR. */
#ifndef LTE_TURBO_H
#define LTE_TURBO_H

#include <stdint.h>

/* The three streams d of K + 4 soft bits (> 0: bit 1; spoilt) to K bits in out, CRC24A at their end. x: K + 3; work: 16-byte
 * aligned. Up to `halves` half iterations; 1 at the first block with a good CRC that is not all zero, else 0. */
#define LTE_TURBO_WORK(K) (4U * (K) + 16U * 68U)
int lte_turbo(int8_t *d, int16_t *x, void *work, int K, int halves, uint8_t *out);
/* The same with x and work from the PUSCH arena; -ENOMEM when they do not fit. */
int lte_turbo_arena(int8_t *d, int K, int halves, uint8_t *out);

/* One window of the max-log-MAP decoder of the 8-state LTE turbo code. A branch with systematic bit u and parity p
 * weighs +-x[k] +-y[k] (+: bit 1), so the metrics are twice srsRAN's; all sums saturate at int16.
 * beta: n steps down from x[0], y[0], from the metrics end[]; each step's 8 metrics to bw, bw - 8, ...
 * alpha: n steps up from x[0], y[0], from al[] less al[0]; with the 8 metrics at bw, bw + 8, ... the bits' LLRs
 * (halved: srsRAN's scale) to out[j], j stepped by the QPP recursion mod K. Updates al, j, step. */
struct lte_turbo_map {
	int16_t al[8];              /* +0   */
	int16_t sign[5][8];         /* +16  turbo.c's map_sign: beta x (256), y; alpha x (256), y; the mask */
	int16_t end[8];             /* +96  */
	int16_t *bw;                /* +112 16-byte aligned */
	const int16_t *x;           /* +116 */
	const int8_t *y;            /* +120 */
	int32_t n;                  /* +124 */
	int16_t *out;               /* +128 */
	uint32_t j, step, delta, K; /* +132 */
} __attribute__((aligned(16)));
void turbo_beta_core(const struct lte_turbo_map *m);
void turbo_alpha_core(struct lte_turbo_map *m);

#endif
