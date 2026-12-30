/* SPDX-License-Identifier: AGPL-3.0-or-later */
#ifndef SCAN_BANDS_H_
#define SCAN_BANDS_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* FDD downlink bands the S3 tunes (1840-2780 MHz): band, first and last MHz x 10. */
struct scan_band_mhz { uint8_t band; uint16_t lo, hi; };
static const struct scan_band_mhz fdd_bands[] = {
	{3, 18050, 18800}, {2, 19300, 19900}, {25, 19300, 19950}, {70, 19950, 20200}, {1, 21100, 21700},
	{4, 21100, 21550}, {66, 21100, 22000}, {23, 21800, 22000}, {30, 23500, 23600}, {7, 26200, 26900},
};

/* TDD bands the S3 tunes, first match wins: 38 (2570-2620) lies inside 41 and is named when it fits. A TDD cell
 * at 2625 MHz is band 41, not the FDD band 7 that shares the frequency. */
static const struct scan_band_mhz tdd_bands[] = {
	{34, 20100, 20250}, {39, 18800, 19200}, {40, 23000, 24000}, {38, 25700, 26200}, {41, 24960, 26900},
};

static inline int scan_band(int32_t khz)
{
	for (size_t i = 0; i < sizeof(fdd_bands) / sizeof(fdd_bands[0]); i++)
		if (khz >= fdd_bands[i].lo * 100 && khz <= fdd_bands[i].hi * 100) return fdd_bands[i].band;
	return 0;
}

static inline int scan_band_tdd(int32_t khz)
{
	for (size_t i = 0; i < sizeof(tdd_bands) / sizeof(tdd_bands[0]); i++)
		if (khz >= tdd_bands[i].lo * 100 && khz <= tdd_bands[i].hi * 100) return tdd_bands[i].band;
	return 0;
}

/* A requested band can be completely hidden by another in scan_band(). */
static inline bool scan_band_range(long band, int32_t range[2])
{
	const size_t nfdd = sizeof(fdd_bands) / sizeof(fdd_bands[0]), ntdd = sizeof(tdd_bands) / sizeof(tdd_bands[0]);
	for (size_t i = 0; i < nfdd + ntdd; i++) {
		const struct scan_band_mhz *b = i < nfdd ? &fdd_bands[i] : &tdd_bands[i - nfdd];
		if (b->band != band) continue;
		const int32_t lo = b->lo * 100, hi = b->hi * 100;
		range[0] = lo < 1840000 ? 1840000 : lo;
		range[1] = hi > 2780000 ? 2780000 : hi;
		return range[0] <= range[1];
	}
	return false;
}

#endif
