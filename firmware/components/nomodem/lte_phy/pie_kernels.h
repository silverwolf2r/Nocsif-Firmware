/* SPDX-License-Identifier: AGPL-3.0-or-later */
/*
 * ESP32-S3 PIE kernel (core in pie_rotate.S). The kernels for sending were left out.
 * They clobber q0..q7, QACC, SAR; FreeRTOS saves the vector unit per task. No global state: both CPUs may run
 * them at once on disjoint buffers.
 */
#ifndef ESP_SDR_PIE_KERNELS_H
#define ESP_SDR_PIE_KERNELS_H

#include "lte_phy_internal.h"

/* Rotate-scale in place: x[t] = (x[t] * P_t) >> sar, P_t = (coarse[t / 16] * fine[t % 16]) >> 15 (Q15, gain
 * folded into coarse). */
struct pie_rotate_job {
  int16_t *x;
  uint32_t nblk;   /* blocks of 16 samples */
  uint32_t tail;   /* then 0..3 vectors of 4 samples */
  const uint32_t *coarse;
  const int16_t *fine;
  uint32_t sar;
};
void pie_rotate_core(const struct pie_rotate_job *job);
#define PIE_ROTATE_MAX 1104U

#endif
