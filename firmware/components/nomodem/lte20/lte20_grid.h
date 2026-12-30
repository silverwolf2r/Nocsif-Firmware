/* SPDX-License-Identifier: AGPL-3.0-or-later */
#ifndef LTE20_GRID_H_
#define LTE20_GRID_H_

#include <stdbool.h>

/* Data REs in one PRB for the two- or four-port FDD receiver. The central
 * 72 subcarriers can occupy half a PRB at either edge on odd bandwidths.
 */
static inline unsigned lte20_pdsch_re_mask(int nsc, int prb, bool centre, bool crs, int vs3)
{
	unsigned mask = 0xfffU;
	if (centre) {
		const int low = nsc / 2 - 36 - 12 * prb;
		const int high = low + 72;

		if (low < 12 && high > 0) {
			const int start = low > 0 ? low : 0;
			const int stop = high < 12 ? high : 12;

			mask &= ~((1U << stop) - (1U << start));
		}
	}
	if (crs) mask &= ~(0x249U << vs3);
	return mask;
}

#endif
