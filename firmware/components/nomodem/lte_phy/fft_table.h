/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* The FFTs' twiddles; the compiler works them out. */
#include <math.h>
#include <stdint.h>

#define COS_SIN(one, k, h) (int16_t)__builtin_lround((one) * __builtin_cos(M_PI * (k) / (h))), \
			   (int16_t)__builtin_lround((one) * __builtin_sin(M_PI * (k) / (h)))
/* cos, sin (Q14) of pi k / h, that many of them from k on, in steps of d. */
#define TURNS_2(k, d, h) COS_SIN(16384, k, h), COS_SIN(16384, (k) + (d), h)
#define TURNS_4(k, d, h) TURNS_2(k, d, h), TURNS_2((k) + 2 * (d), d, h)
#define TURNS_8(k, d, h) TURNS_4(k, d, h), TURNS_4((k) + 4 * (d), d, h)
#define TURNS_16(k, d, h) TURNS_8(k, d, h), TURNS_8((k) + 8 * (d), d, h)
#define TURNS_32(k, d, h) TURNS_16(k, d, h), TURNS_16((k) + 16 * (d), d, h)
#define TURNS_64(k, d, h) TURNS_32(k, d, h), TURNS_32((k) + 32 * (d), d, h)
#define TURNS_128(k, d, h) TURNS_64(k, d, h), TURNS_64((k) + 64 * (d), d, h)
#define TURNS_256(k, d, h) TURNS_128(k, d, h), TURNS_128((k) + 128 * (d), d, h)

/* fft_sc16()'s: of 2 pi (2 k + 1) / 1024, k < 256; then of pi k / h, k < h, for h = 256, 128 ... 1. In internal RAM for both cores. */
static const int16_t fft_table[1536] __attribute__((aligned(16))) = {
	TURNS_256(1, 2, 512), TURNS_256(0, 1, 256), TURNS_128(0, 1, 128), TURNS_64(0, 1, 64), TURNS_32(0, 1, 32),
	TURNS_16(0, 1, 16), TURNS_8(0, 1, 8), TURNS_4(0, 1, 4), TURNS_2(0, 1, 2), COS_SIN(16384, 0, 1),
};

/* The turns of 2048 points' first stage: e^(-j 2 pi k / 2048), k = 16 i, then k = i. */
#define BACK_4(k, h) COS_SIN(32767, -(k), h), COS_SIN(32767, -(k) - 1, h), COS_SIN(32767, -(k) - 2, h), COS_SIN(32767, -(k) - 3, h)
#define BACK_16(k, h) BACK_4(k, h), BACK_4((k) + 4, h), BACK_4((k) + 8, h), BACK_4((k) + 12, h)
static const int16_t fft_coarse[128] __attribute__((aligned(16))) = {BACK_16(0, 64), BACK_16(16, 64), BACK_16(32, 64), BACK_16(48, 64)};
static const int16_t fft_fine[32] __attribute__((aligned(16))) = {BACK_16(0, 1024)};
