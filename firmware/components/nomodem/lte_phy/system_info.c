/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include <errno.h>
#include <esp_sdr/dl_decode.h>
#include "lte_phy_internal.h"

static unsigned read_digits(struct rrc_bits *in, unsigned count)
{
	unsigned value = 0;
	for (unsigned i = 0; i < count; i++) value = 10 * value + rrc_read(in, 4);
	return value;
}

int esp_sdr_sib1_parse(const uint8_t *sib1, int size, struct esp_sdr_sib1_cell *out)
{
	static const uint8_t windows[] = {1, 2, 5, 10, 15, 20, 40};
	if (!sib1 || !out || size <= 0 || (size_t)size > SIZE_MAX / 8) return -EINVAL;
	*out = (struct esp_sdr_sib1_cell){0};
	struct rrc_bits in = {.bytes = sib1, .bits = (size_t)size * 8};
	if (rrc_read(&in, 2) != 1) return -ENOMSG;
	unsigned fields = rrc_read(&in, 3);
	bool csg = rrc_read(&in, 1);
	struct esp_sdr_sib1_cell cell = {.nplmn = rrc_read(&in, 3) + 1, .tdd = (fields & 2) != 0};
	if (cell.nplmn > 6) return -EBADMSG;
	for (int i = 0; i < cell.nplmn; i++) {
		int mcc = -1;
		if (rrc_read(&in, 1)) mcc = read_digits(&in, 3);
		int digits = rrc_read(&in, 1) + 2;
		int mnc = read_digits(&in, digits);
		rrc_read(&in, 1); /* cellReservedForOperatorUse */
		if (i == 0) {
			cell.mcc = mcc;
			cell.mnc = mnc;
			cell.mnc_digits = digits;
		}
	}
	rrc_read(&in, 16 + 28); /* trackingAreaCode, cellIdentity */
	cell.barred = rrc_read(&in, 1) == 0;
	rrc_read(&in, 2); /* intraFreqReselection and csg-Indication */
	if (csg) rrc_read(&in, 27);
	bool level_offset = rrc_read(&in, 1);
	rrc_read(&in, 6); /* q-RxLevMin */
	if (level_offset) rrc_read(&in, 3);
	if (fields & 4) rrc_read(&in, 6); /* p-Max */
	cell.band = rrc_read(&in, 6) + 1; /* freqBandIndicator */
	unsigned schedules = rrc_read(&in, 5) + 1;
	for (unsigned i = 0; i < schedules; i++) {
		unsigned period = rrc_read(&in, 3);
		if (period > 6) return -EBADMSG;
		if (i == 0) cell.si_period_frames = 8U << period;
		unsigned sibs = rrc_read(&in, 5);
		for (unsigned j = 0; j < sibs; j++) {
			bool extension = rrc_read(&in, 1);
			if (extension && rrc_read(&in, 1)) return -ENOTSUP;
			rrc_read(&in, extension ? 6 : 4);
		}
	}
	if (cell.tdd) rrc_read(&in, 7);
	unsigned window = rrc_read(&in, 3);
	cell.si_value_tag = rrc_read(&in, 5);
	if (in.truncated || window >= sizeof(windows)) return -EBADMSG;
	cell.si_window_ms = windows[window];
	*out = cell;
	return 0;
}

int esp_sdr_sib2_parse(const uint8_t *si, size_t size, struct esp_sdr_sib2_rach *out)
{
	if (!si || !out || size == 0 || size > SIZE_MAX / 8) return -EINVAL;
	struct rrc_bits in = {.bytes = si, .bits = size * 8};
	if (rrc_read(&in, 3) != 0) return -ENOMSG; /* SystemInformation-r8. */
	rrc_read(&in, 6); /* nonCriticalExtension and sib-TypeAndInfo list length. */
	if (rrc_read(&in, 5) != 0) return -ENOMSG; /* SIB2 is the first entry on this cell. */
	rrc_read(&in, 1); /* SIB2 extension flag. Its additions follow the base fields. */
	unsigned fields = rrc_read(&in, 2);
	if (fields & 2) {
		unsigned barring = rrc_read(&in, 2);
		rrc_read(&in, 1); /* ac-BarringForEmergency */
		if (barring & 2) rrc_read(&in, 12);
		if (barring & 1) rrc_read(&in, 12);
	}
	const bool extended = rrc_read(&in, 1); /* RadioResourceConfigCommonSIB. */
	if (rrc_read(&in, 1)) return -ENOTSUP; /* RACH-ConfigCommon extensions. */
	bool group_a = rrc_read(&in, 1);
	unsigned preambles = 4 * (rrc_read(&in, 4) + 1);
	struct esp_sdr_sib2_rach rach = {.group_a_preambles = preambles};
	if (group_a) {
		if (rrc_read(&in, 1)) return -ENOTSUP;
		rach.group_a_preambles = 4 * (rrc_read(&in, 4) + 1);
		rrc_read(&in, 5); /* messageSizeGroupA and messagePowerOffsetGroupB. */
	}
	rrc_read(&in, 10); /* Power ramping parameters, preambleTransMax. */
	const unsigned window = rrc_read(&in, 3);
	rach.rar_window = window < 7 ? window + 2 : 10; /* ra-ResponseWindowSize: 2..8, 10 subframes. */
	rach.contention_timer = 8 * (rrc_read(&in, 3) + 1);
	rach.max_msg3_tx = rrc_read(&in, 3) + 1;
	rrc_read(&in, 7); /* BCCH modification period and paging configuration. */
	rach.root = rrc_read(&in, 10);
	rach.prach_index = rrc_read(&in, 6);
	rach.high_speed = rrc_read(&in, 1);
	rach.zcz = rrc_read(&in, 4);
	rach.prach_rb = rrc_read(&in, 7);
	rrc_read(&in, 20); /* PDSCH and basic PUSCH configuration. */
	rach.pusch_ref_nondefault = rrc_read(&in, 10) != 0;
	rach.pucch_delta_shift = rrc_read(&in, 2) + 1;
	rach.pucch_cqi_prbs = rrc_read(&in, 7);
	rach.pucch_cs = rrc_read(&in, 3);
	rach.n1pucch = rrc_read(&in, 11);
	if (rrc_read(&in, 1)) return -ENOTSUP; /* SRS setup. */
	rrc_read(&in, 29); /* Common uplink power control. */
	rach.extended_ul_cp = rrc_read(&in, 1);
	if (in.truncated || rach.root > 837 || rach.group_a_preambles > preambles ||
	    rach.prach_rb > 94 || rach.pucch_delta_shift > 3 || rach.pucch_cqi_prbs > 98) {
		return -EBADMSG;
	}
	if ((fields & 1) && !extended) {
		rrc_read(&in, 19); /* ue-TimersAndConstants */
		const unsigned freq = rrc_read(&in, 2); /* ul-CarrierFreq, ul-Bandwidth, additionalSpectrumEmission */
		rrc_read(&in, (freq & 2 ? 16 : 0) + (freq & 1 ? 3 : 0) + 5);
		/* mbsfn-SubframeConfigList: one entry for every frame, a bit for each of subframes 1 2 3 6 7 8. */
		const unsigned entry = rrc_read(&in, 10), map = rrc_read(&in, 6);
		if (!in.truncated && entry == 0) rach.mbsfn = (uint16_t)((map & 1) << 8 | (map & 2) << 6 | (map & 4) << 4 |
									(map & 8) | (map & 16) >> 2 | (map & 32) >> 4);
	}
	*out = rach;
	return 0;
}

bool esp_sdr_prach_format0_opportunity(unsigned index, unsigned sfn, unsigned subframe)
{
	/* FDD format 0, TS 36.211 table 5.7.1-2; bits 0-9 are subframes. */
	static const uint16_t subframes[] = {
		0x002, 0x010, 0x080, 0x002, 0x010, 0x080, 0x042, 0x084,
		0x108, 0x092, 0x124, 0x248, 0x155, 0x2aa, 0x3ff, 0x200,
	};
	if (index >= sizeof(subframes) / sizeof(subframes[0]) || subframe >= 10 ||
	    ((index < 3 || index == 15) && (sfn & 1))) return false;
	return (subframes[index] >> subframe) & 1;
}
