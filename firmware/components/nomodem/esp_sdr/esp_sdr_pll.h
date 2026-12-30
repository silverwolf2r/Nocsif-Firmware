/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * The LO plan as plain arithmetic: esp_sdr.c tunes with it, host/pll_test.c checks it against the vendor's code.
 */

#ifndef ESP_SDR_PLL_H_
#define ESP_SDR_PLL_H_

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>

/* LO plan: the VCO does not reach below ~2130-2180 MHz, so below 2210 MHz the 5/6 divider is always better. */
#define LO_DIVIDER_BELOW_MHZ 2210U

/* The vendor's PLL word for a request of khz (libphy rfpll_set_freq, 40 MHz crystal): (4 khz - 32 * 120000) /
 * 120000 as an integer byte and two fraction bytes, every division truncated. So the PLL does not stand on the
 * whole kHz asked for but on the next 30 MHz / 65536 = 457.76 Hz step BELOW it (381.5 Hz at the RF behind the
 * 5/6 divider). */
static inline uint32_t esp_sdr_pll_word(uint32_t khz)
{
	int32_t r = (int32_t)(4U * khz) - 32 * 120000;
	uint32_t word = 0;

	for (int i = 0; i < 3; i++) {
		const uint8_t byte = (uint8_t)(r / 120000);

		word = word << 8 | byte;
		r = (int32_t)(((uint32_t)r - byte * 120000U) << 8);
	}
	return word;
}

/* Where a word puts the PLL, Hz (on a perfect crystal). */
static inline int64_t esp_sdr_pll_word_hz(uint32_t word)
{
	return ((int64_t)(32 * 65536 + word) * 234375 + 256) / 512;
}

/* The request, in whole kHz above base_khz, that brings the PLL nearest to want_hz on a crystal ppb off (asking for
 * f / (1 + ppb) gives f), and *err_hz, the PLL minus want_hz with it. */
static inline int32_t esp_sdr_pll_khz(uint64_t want_hz, uint32_t base_khz, int32_t ppb, int64_t *err_hz)
{
	const int64_t want = (int64_t)want_hz, num = want * ppb, den = 1000000000LL + ppb;
	const int64_t exact = want - (num + (num < 0 ? -den / 2 : den / 2)) / den;
	const int64_t rest = exact - (int64_t)base_khz * 1000;
	const int32_t near = (int32_t)((rest + (rest < 0 ? -500 : 500)) / 1000);
	int32_t best = near;

	*err_hz = INT64_MAX;
	for (int32_t k = near - 1; k <= near + 1; k++) {   /* a word is < 458 Hz below its request: no other can win */
		const int64_t err = esp_sdr_pll_word_hz(esp_sdr_pll_word(base_khz + (uint32_t)k)) - exact;

		if (llabs(err) < llabs(*err_hz)) {
			*err_hz = err;
			best = k;
		}
	}
	return best;
}

/* A tune to mhz + fofs_khz: the request is *pll_khz + *khz at the PLL; returns what is left at the RF, Hz. */
static inline int32_t esp_sdr_pll_plan(uint32_t mhz, int32_t fofs_khz, int32_t ppb, uint32_t *pll_khz, int32_t *khz)
{
	const bool divided = mhz < LO_DIVIDER_BELOW_MHZ;
	int64_t err;

	*pll_khz = mhz * (divided ? 1200U : 1000U);
	*khz = esp_sdr_pll_khz((uint64_t)((int64_t)*pll_khz * 1000 + (int64_t)fofs_khz * (divided ? 1200 : 1000)), *pll_khz,
			       ppb, &err);
	return (int32_t)(divided ? err * 5 / 6 : err);
}

#endif /* ESP_SDR_PLL_H_ */
