/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* SIB1's cell fields (36.331 SystemInformationBlockType1, UPER): every PLMN, TAC, cell identity, barred, band. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "scan.h"

static unsigned bits(const uint8_t *b, int size, int *pos, int count, bool *bad)
{
	unsigned v = 0;
	for (; count > 0; count--, (*pos)++) {
		if (*pos >= 8 * size) {
			*bad = true;
			return 0;
		}
		v = (v << 1) | ((b[*pos / 8] >> (7 - *pos % 8)) & 1U);
	}
	return v;
}

static int digits(const uint8_t *b, int size, int *pos, int n, bool *bad)
{
	int v = 0;
	for (int i = 0; i < n; i++) v = 10 * v + (int)bits(b, size, pos, 4, bad);
	return v;
}

int sib1_cell(const uint8_t *b, int size, struct sib1_info *out)
{
	int pos = 0;
	bool bad = false;
	*out = (struct sib1_info){0};
	if (bits(b, size, &pos, 2, &bad) != 1) return -1; /* BCCH-DL-SCH: c1, systemInformationBlockType1 */
	const unsigned optional = bits(b, size, &pos, 3, &bad); /* p-Max, tdd-Config, nonCriticalExtension */
	const bool csg = bits(b, size, &pos, 1, &bad);
	out->nplmn = (int)bits(b, size, &pos, 3, &bad) + 1;
	if (out->nplmn > 6) return -1; /* PLMN-IdentityList: 1..6 */
	for (int i = 0, mcc = -1; i < out->nplmn; i++) {
		if (bits(b, size, &pos, 1, &bad)) mcc = digits(b, size, &pos, 3, &bad); /* absent: the previous one */
		const int n = (int)bits(b, size, &pos, 1, &bad) + 2;
		out->plmn[i].mcc = mcc;
		out->plmn[i].mnc = digits(b, size, &pos, n, &bad);
		out->plmn[i].mnc_digits = n;
		(void)bits(b, size, &pos, 1, &bad); /* cellReservedForOperatorUse */
	}
	out->tac = bits(b, size, &pos, 16, &bad);
	out->cell_id = bits(b, size, &pos, 28, &bad);
	out->barred = bits(b, size, &pos, 1, &bad) == 0;
	(void)bits(b, size, &pos, 2, &bad); /* intraFreqReselection, csg-Indication */
	if (csg) (void)bits(b, size, &pos, 27, &bad);
	const bool level_offset = bits(b, size, &pos, 1, &bad);
	(void)bits(b, size, &pos, 6, &bad); /* q-RxLevMin */
	if (level_offset) (void)bits(b, size, &pos, 3, &bad);
	if (optional & 4) (void)bits(b, size, &pos, 6, &bad); /* p-Max */
	out->band = (int)bits(b, size, &pos, 6, &bad) + 1; /* 64: a band above 64, in an extension (not read) */
	out->tdd = (optional & 2) != 0;
	out->tdd_config = out->tdd_ssp = -1;
	if (bad) return -1;
	/* schedulingInfoList (1..32) of si-Periodicity (7 values), sib-MappingInfo (0..31) of SIB-Type (16 values and an
	 * extension marker), then tdd-Config: subframeAssignment (7 values), specialSubframePatterns (9). */
	const int nsi = (int)bits(b, size, &pos, 5, &bad) + 1;
	for (int i = 0; i < nsi && !bad; i++) {
		(void)bits(b, size, &pos, 3, &bad);
		const int nmap = (int)bits(b, size, &pos, 5, &bad);
		for (int j = 0; j < nmap && !bad; j++) {
			if (bits(b, size, &pos, 1, &bad)) { /* an extension value: a normally small number */
				if (bits(b, size, &pos, 1, &bad)) bad = true;
				else (void)bits(b, size, &pos, 6, &bad);
			} else {
				(void)bits(b, size, &pos, 4, &bad);
			}
		}
	}
	if (out->tdd && !bad) {
		const int sa = (int)bits(b, size, &pos, 3, &bad), ssp = (int)bits(b, size, &pos, 4, &bad);
		if (!bad && sa <= 6 && ssp <= 8) out->tdd_config = sa, out->tdd_ssp = ssp;
	}
	return 0; /* the cell fields above are good even when the rest could not be read */
}
