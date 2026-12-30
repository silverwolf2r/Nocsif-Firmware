/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* The FFTs of fft_sc16.S with their tables: int16, the output is the DFT / its points. */
#include <math.h>

#include "pie_kernels.h"
#include "fft_table.h"

const uint16_t fft_rev5[32] __attribute__((aligned(16))) = {
  0, 512, 256, 768, 128, 640, 384, 896, 64, 576, 320, 832, 192, 704, 448, 960,
  32, 544, 288, 800, 160, 672, 416, 928, 96, 608, 352, 864, 224, 736, 480, 992,
};

/* A loud symbol halved once or twice, so that no complex value passes 16383, where the transform wraps; returns how often. */
static int fit(int16_t *d, int vectors)
{
  int16_t ends[16] __attribute__((aligned(16)));
  int peak = 0;
  fft_peak(d, vectors / 2, ends);
  for (int i = 0; i < 16; i++) {
    const int v = ends[i] < 0 ? -ends[i] : ends[i];
    if (v > peak) peak = v;
  }
  const int down = peak > 23170 ? 2 : peak > 11585;	/* 16383 x sqrt(2), / sqrt(2) */
  if (down) fft_scale(d, vectors, 1 << (15 - down), 15);
  return down;
}

void fft1024_rev_sc16(int16_t *d)
{
  const int down = fit(d, 256);
  fft_sc16(d, 1024, fft_table);
  if (down) fft_scale(d, 256, 1 << down, 0);
}

/* One stage by hand, then the even bins and the odd ones: in bit-reversed order as well. */
void fft2048_rev_sc16(int16_t *d)
{
  const int down = fit(d, 512);
  fft_halves(d, 256);
  const struct pie_rotate_job job = {d + 2048, 64, 0, (const uint32_t *)fft_coarse, fft_fine, 16};
  pie_rotate_core(&job);
  fft_sc16(d, 1024, fft_table);
  fft_sc16(d + 2048, 1024, fft_table);
  if (down) fft_scale(d, 512, 1 << down, 0);
}

void fft1024_fwd_sc16(int16_t *d)
{
  fft1024_rev_sc16(d);
  fft_order(d, 1024, 10);
}

void fft256_fwd_sc16(int16_t *d)
{
  fft_sc16(d, 256, fft_table);
  fft_order(d, 256, 8);
}

/* 1024 points of floats, 16-byte aligned, in natural order and not divided: through the int16 transform at the size that fills it (43 dB). */
void fft1024_fwd(float *d)
{
  typedef int16_t alias_sc16 __attribute__((may_alias));
  alias_sc16 *x = (alias_sc16 *)d;
  float peak = 1e-30f;
  for (int i = 0; i < 2048; i++) {	/* fmaxf() is a call: 80 cycles a value */
    const float v = fabsf(d[i]);
    if (v > peak) peak = v;
  }
  const float up = 11584.0f / peak;	/* 16383 / sqrt(2) */
  for (int i = 0; i < 2048; i++) x[i] = (int16_t)(d[i] * up);
  fft1024_fwd_sc16((int16_t *)x);
  for (int i = 2047; i >= 0; i--) d[i] = (float)x[i] * (1024.0f / up);
}
