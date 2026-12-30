/* SPDX-License-Identifier: AGPL-3.0-or-later */
/*
 * Radio side of the 20 MHz receiver: tune (LO, +-9 MHz low-pass, fixed gain); sync (frame and SFN from the
 * carrier centre with the 10 MHz code at 16 MS/s); capture (control or gapless subframe at 40 MS/s, timed by the
 * cycle counter, start refined by the CPs, which steers the cell clock).
 */
#include <errno.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "sdr_os.h"

#include <esp_sdr/dl_decode.h>

#include "lte20_priv.h"

/* Analog low-pass codes (0 widest): 40 MS/s captures, and 16 MS/s sync captures (centre 10 MHz). */
enum { lpf_wide = 16, lpf_sync = 48 };

int lte20_rx_tune(void)
{
	const int ret = esp_sdr_set_freq(LTE20_DL_MHZ);

	if (ret != 0 && ret != -ERANGE) return ret;
	return esp_sdr_rx_set_lpf(lpf_wide);
}

uint64_t lte20_rx_cycle(const struct lte20_cell *cell, uint32_t sf_abs)
{
	const int64_t n = (int64_t)sf_abs - (int64_t)cell->ref_sf;

	return cell->ref_cycle + (uint64_t)(n * (int64_t)LTE20_SF_CYCLES + ((n * cell->rate_q16) >> 16));
}

uint32_t lte20_rx_next(const struct lte20_cell *cell, unsigned period, unsigned phase, uint32_t lead_us)
{
	const uint64_t earliest = sdr_cycles64() + (uint64_t)lead_us * 240U;
	uint32_t n = cell->ref_sf;

	if (earliest > cell->ref_cycle) n += (uint32_t)((earliest - cell->ref_cycle) / LTE20_SF_CYCLES) + 2U;
	return n + (period + phase - n % period) % period;
}

int lte20_rx_sync(struct lte20_cell *cell)
{
	const double cycles_per_sample = 240.0 / 15.36; /* the 10 MHz decoder's 15.36 MS/s grid */
	struct esp_sdr_rx_burst burst;
	uint64_t observed, anchor = 0;
	int ret;

	memset(cell, 0, sizeof(*cell));
	esp_sdr_dl_set_pci(LTE20_PCI);
	esp_sdr_dl_set_cfo(0.0f);
	(void)esp_sdr_rx_set_lpf(lpf_sync);
	for (unsigned attempt = 0; attempt < 6 && anchor == 0U; attempt++) {
		int start, sf;
		float coherence;

		ret = esp_sdr_rx_capture_at(ESP_SDR_RATE_16MSPS, ESP_SDR_SAMPLES_MAX, &burst, 0, 0, &observed);
		if (ret != 0) goto out;
		if (esp_sdr_dl_sync(burst.words, (int)burst.count, &start, &sf, &coherence, NULL) == 0 &&
		    coherence >= 0.6f && fabsf(esp_sdr_dl_get_cfo()) <= 2500.0f) {
			anchor = observed + (uint64_t)llround(start * cycles_per_sample) - (uint64_t)sf * LTE20_SF_CYCLES;
		}
	}
	ret = -ENOMSG;
	if (anchor == 0U) goto out;
	cell->cfo_hz = esp_sdr_dl_get_cfo();
	for (unsigned attempt = 0; attempt < 8; attempt++) {
		const uint64_t earliest = sdr_cycles64() + 2U * LTE20_SF_CYCLES;
		const uint64_t frames = (earliest - anchor + 10U * LTE20_SF_CYCLES - 1U) / (10U * LTE20_SF_CYCLES);
		const uint64_t expected = anchor + frames * 10U * LTE20_SF_CYCLES;
		const uint64_t at = expected - 20U * 240U;
		const int64_t wait_us = ((int64_t)at - (int64_t)sdr_cycles64()) / 240;
		struct esp_sdr_mib mib;

		if (wait_us > 1800) sdr_sleep_us((uint32_t)(wait_us - 1200));
		if (sdr_cycles64() >= at ||
		    esp_sdr_rx_capture_at(ESP_SDR_RATE_16MSPS, ESP_SDR_SAMPLES_MAX, &burst, at, 5000, &observed) != 0) {
			continue;
		}
		const int nominal = (int)lround(((int64_t)expected - (int64_t)observed - 2100) / cycles_per_sample);
		const int start = esp_sdr_dl_refine_cp(burst.words, (int)burst.count, nominal);

		if (esp_sdr_mib_decode(burst.words, (int)burst.count, start, &mib) != 1) continue;
		cell->nprb = (uint8_t)mib.nprb;
		/* Extended PHICH duration: lte20_control() reads the PHICH from symbol 0 only. */
		if (mib.nprb != LTE20_NPRB || mib.ports != 2 || mib.phich_ext ||
		    lte_regs_make(LTE20_PCI, LTE20_NPRB, mib.phich_res, false, &l20_regs) != 0) {
			ret = -ENOTSUP;
			goto out;
		}
		cell->ref_cycle = expected + (uint64_t)(int64_t)llround((start - nominal) * cycles_per_sample);
		cell->ref_sf = 0;
		cell->sfn0 = (uint16_t)mib.sfn;
		/* The cycle counter against the cell: the crystal's error. */
		cell->rate_q16 = (int32_t)(((int64_t)esp_sdr_get_freq_corr_ppb() * (int64_t)LTE20_SF_CYCLES * 65536) /
					   1000000000);
		cell->synced = true;
		ret = 0;
		break;
	}
out:
	(void)esp_sdr_rx_set_lpf(lpf_wide);
	return ret;
}

int lte20_rx_capture(struct lte20_cell *cell, uint32_t sf_abs, unsigned samples,
		       struct esp_sdr_rx_span *span, int *start)
{
	const bool full = samples > ESP_SDR_SAMPLES_MAX;

	l20_harq_age(sf_abs);
	/* The engine's first sample vs the cycle count at its start, learned at the first lock per capture kind;
	 * until then the capture starts acq samples earlier and the refine searches all of it. */
	const unsigned kind = full ? 1U : samples < LTE20_CTRL_SAMPLES ? 2U : 0U;
	enum { acq = 1000 };
	const uint64_t expected = lte20_rx_cycle(cell, sf_abs);
	/* The short kind uses the control capture's offset (same engine), never searched wide. */
	int16_t *cal = &cell->cal[kind == 2U ? 0U : kind];
	const bool tracked = cell->cal_known[kind == 2U ? 0U : kind];
	/* The control offset is learned near the subframe one when that is known (both engines run from IRAM: within
	 * +-15 samples): a full-length capture searched +-100 on symbols 0 and 4, CRS in every subframe. The wide search
	 * fits symbols 1 and 2 only, empty in an idle subframe: false locks 175-1673 samples off. */
	const bool seeded = !tracked && kind == 0U && cell->cal_known[1];
	const bool wide = !tracked && !seeded;

	if (kind == 2U && !tracked) return -EAGAIN;
	if (seeded) *cal = cell->cal[1];
	const int lead = (int)LTE20_LEAD_SAMPLES + (wide ? acq : 0);
	const uint64_t at = expected - (uint64_t)(lead - *cal) * LTE20_CYCLES_PER_SAMPLE;
	/* A subframe capture first makes room for itself (esp_sdr_rx_span.c). */
	const int64_t lead_us = full ? ESP_SDR_RX_SPAN_LEAD_US : 150;
	const int64_t wait_us = ((int64_t)at - (int64_t)sdr_cycles64()) / 240;
	uint64_t t0;
	int ret;

	if (!cell->synced) return -EAGAIN;
	if (wait_us < lead_us) return -ETIME;
	if (wait_us > lead_us + 1500) sdr_sleep_us((uint32_t)(wait_us - lead_us - 1000));
	if (full) {
		ret = esp_sdr_rx_capture_span_at(LTE20_RATE, samples + (wide ? acq : 0U), at, 25000, span);
		t0 = span->t0;
	} else {
		struct esp_sdr_rx_burst burst;

		ret = esp_sdr_rx_capture_at(LTE20_RATE, tracked ? samples : ESP_SDR_SAMPLES_MAX,
					    &burst, at, 6000, &t0);
		if (ret == 0) {
			memset(span, 0, sizeof(*span));
			span->segs = 1;
			span->seg[0].words = burst.words;
			span->seg[0].count = (uint32_t)burst.count;
			span->count = (uint32_t)burst.count;
			span->t0 = t0;
		}
	}
	if (ret != 0) return ret;
	const int nominal = (int)(((int64_t)expected - (int64_t)t0) / (int64_t)LTE20_CYCLES_PER_SAMPLE) + *cal;
	bool locked = false;
	float cfo = 0;

	*start = nominal;
	/* Control looks feed neither clock nor frequency: on the empty symbols of an idle subframe the crystal's harmonic at
	 * 2680 MHz passes for a lock at -5 kHz. */
	if (tracked && !full) return 0;
	int refined = wide ? lte20_refine(span, lead, lead - 8, &locked, &cfo) :
			     lte20_refine(span, nominal, tracked ? 300 : 100, &locked, &cfo);

	if (tracked) { /* symbols 0 and 4 of each slot carry CRS in every subframe: two measures, 20,000 samples apart */
		bool second = false;
		const int other = lte20_refine(span, nominal + 20000, 300, &second, NULL) - 20000;

		locked = locked && second && abs(other - refined) <= 6;
		refined = (refined + other) / 2;
	}
	if (!locked) return tracked ? 0 : -ENOLCK;
	const int err = refined - nominal;

	*start = refined;
	cell->cfo_hz = tracked || cell->cal_known[0] || cell->cal_known[1] ? cell->cfo_hz + 0.25f * (cfo - cell->cfo_hz) : cfo;
	l20_cfo_hz = cell->cfo_hz;
	if (!tracked) {
		*cal = (int16_t)(*cal + err);
		cell->cal_known[kind] = true;
		return 0;
	}

	/* Steer the cell clock: the offset at once, the rate once captures are far enough apart. */
	const int64_t err_cycles = (int64_t)err * LTE20_CYCLES_PER_SAMPLE;
	const int64_t n = (int64_t)sf_abs - (int64_t)cell->ref_sf;

	cell->steered_sf = sf_abs;
	if (n >= 500) {
		cell->rate_q16 += (int32_t)(err_cycles * 65536 / n / 2);
		cell->rate_q16 = CLAMP(cell->rate_q16, -8 * 65536, 8 * 65536);
	}
	if (n > 0) {
		cell->ref_cycle = (uint64_t)((int64_t)expected + err_cycles);
		cell->ref_sf = sf_abs;
	}
	return 0;
}

int lte20_rx_block(struct lte20_cell *cell, uint32_t sf_abs, uint16_t rnti, uint8_t *out, size_t cap,
		   struct lte20_control *control)
{
	const struct lte20_request req = {.rnti = rnti, .want = LTE20_WANT_DL};
	struct esp_sdr_rx_span span;
	int start;
	int ret = lte20_rx_capture(cell, sf_abs, LTE20_SF_CAPTURE, &span, &start);

	if (ret != 0) return ret;
	ret = lte20_control(&span, start, sf_abs % 10U, &req, control);
	if (ret != 0) return ret;
	if (!control->dl_found) return -ENOMSG;
	return lte20_pdsch(&span, start, sf_abs % 10U, control, &control->dl, out, cap);
}
