/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* The scan: the PSS at 8 MHz of raster points at once (wide.h); where one stands out, the radio goes to that point: PSS and SSS for the cell id
 * (cell_search.h), then per new FDD cell the MIB (width, ports, SFN) and for 10, 15 and 20 MHz cells SIB1 (PLMNs, TAC, cell identity, band). Receive only. */
#include <errno.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_timer.h"

#include <esp_sdr/dl_decode.h>
#include <esp_sdr/esp_sdr.h>
#include <esp_sdr/esp_sdr_rx.h>

#include "lte_phy_internal.h"
#include "bands.h"
#include "scan.h"
#include "watch.h"
#include "candidates.h"
#include "lte20.h"
#include "sdr_os.h"
#include "nomodem_mem.h"
#include "wide.h"

#define P sdr_console_printf

extern int32_t esp_sdr_fofs_khz; /* esp_sdr_priv.h: kHz on top of the whole-MHz tune */

enum { burst_n = ESP_SDR_SAMPLES_MAX, bursts = 6, raw_per_cs = CS_DEC, cyc_per_raw = 15 };
static const uint32_t cyc_ms = 240000U;
static const double cyc_per_dl = 240.0 / 15.36;	/* cycles per 15.36 MS/s sample (the decoder's grid) */
static const uint32_t pss_in_sf = 104000U;	/* the PSS's useful part 433.3 us into its subframe (FDD, normal CP) */
/* TDD, normal CP: the PSS is symbol 2 of subframe 1 (or 6), its useful part 4544 Ts = 147.9 us into that subframe. */
static const uint32_t pss_in_sf_tdd = 35500U;
float *scan_work[2];
static float *g_x0, *g_x1;			/* a burst at 1 MS/s, both phases */
static const float raster_half_hz = 50000.0f;

int scan_init(float *mem)
{
	int rc = dl_rar_mem();
	if (rc != 0) return rc;
	/* The FFT's vector loads drop the low address bits. */
	float *w = mem ? mem : aligned_alloc(16, sizeof(float) * CS_PSS_FLOATS);	/* the largest first */
	g_x0 = mem ? mem + CS_PSS_FLOATS : malloc(sizeof(float) * 4 * 1024);
	float *p = mem ? g_x0 + 4 * 1024 : malloc(sizeof(float) * CS_PSS_REFS);
	if (!p || !w || !g_x0) return -ENOMEM;
	scan_work[0] = w;
	scan_work[1] = g_x0;
	g_x1 = g_x0 + 2 * 1024;
	pss_init((int16_t *)p, w);
	return sdr_phy_worker_start_on(1 - (int)esp_cpu_get_core_id()); /* the SIB1 decoder hands FFTs to the other core */
}

int scan_diag;

int scan_tune(int32_t khz)
{
	const int32_t mhz = (khz + 500) / 1000;
	esp_sdr_fofs_khz = khz - mhz * 1000;
	const int rc = esp_sdr_set_freq((uint32_t)mhz);
	sdr_sleep_ms(2);
	return rc;
}

int scan_capture(enum esp_sdr_rate rate, uint64_t at, uint32_t period_ms, int32_t ppb, struct esp_sdr_rx_burst *b,
		 uint64_t *t0)
{
	const uint32_t period = (uint32_t)((int64_t)(period_ms * cyc_ms) * (1000000000 + ppb) / 1000000000);
	while (at < sdr_cycles64() + 2U * cyc_ms) at += period;
	const int64_t lead_us = (int64_t)(at - sdr_cycles64()) / 240 - 1000;
	if (lead_us > 0) sdr_sleep_us((uint32_t)lead_us);
	return esp_sdr_rx_capture_at(rate, burst_n, b, at, 3000, t0);
}

static float hz_of(int32_t khz) { return (float)khz * 1000.0f; }

/* Offset (cell - LO, Hz) into the crystal value that nulls it. */
static int32_t ppb_for(int32_t ppb, float cfo_hz, int32_t khz)
{
	return ppb - (int32_t)lroundf(cfo_hz * 1e9f / hz_of(khz));
}

unsigned scan_missed;
static bool unclear;	/* a PSS stood out, but its SSS did not tell the cell */

/* The cells of one burst (each root over CS_PSS_MIN, identified by its SSS) into found (by PCI, the best kept). */
static int burst_cells(const struct esp_sdr_rx_burst *b, uint64_t t0, int shifts, struct cell *found, int n,
		       int max)
{
	struct pss_hit h;
	const int n0 = cs_decimate(b->words, (int)b->count, 0, g_x0);
	int n1 = 0;
	pss_search(g_x0, n0, shifts, &h);
	if (scan_diag) { /* power as the probe's (dBFS, DC removed), the best candidate of each root */
		float s = 0;
		for (int k = 0; k < n0; k++) s += g_x0[2 * k] * g_x0[2 * k] + g_x0[2 * k + 1] * g_x0[2 * k + 1];
		int64_t si = 0, sq = 0, ss = 0;
		for (size_t k = 0; k < b->count; k++) {
			const int i = esp_sdr_rx_i(b->words[k]), q = esp_sdr_rx_q(b->words[k]);
			si += i, sq += q, ss += i * i + q * q;
		}
		const float nn = (float)b->count, mi = (float)si / nn, mq = (float)sq / nn;
		P("diag burst: power %.1f dBFS (1 MHz part %.1f) floor %.3f", 10.0f * log10f(((float)ss / nn - mi * mi - mq * mq) / 262144.0f + 1e-12f),
		  10.0f * log10f(s / (float)n0 / 262144.0f + 1e-12f), h.floor);
		for (int r = 0; r < 3; r++) P(" | nid2 %d %.3f %+.0f Hz", r, h.cand[r][0].metric, h.cand[r][0].cfo_hz);
		P("\n");
	}
	for (int r = 0; r < 3; r++) {
		if (h.cand[r][0].metric < CS_PSS_MIN) continue;
		if (!n1) n1 = cs_decimate(b->words, (int)b->count, CS_DEC / 2, g_x1);
		struct cs_ident id;
		/* Beyond +-50 kHz the cell belongs to the next raster point (100 kHz away), where it is nearer 0. */
		const int sure = cs_identify(g_x0, n0, g_x1, n1, h.cand[r], &id);
		if (scan_diag)
			P("diag   nid2 %d: pss %.3f %+.0f Hz -> sss %.3f (second %.3f) PCI %d sf %d layout %d half %d: %s\n", r,
			  id.pss.metric, id.pss.cfo_hz, id.sss.metric, id.sss.second, id.pci, id.sss.sf, id.sss.layout,
			  id.half, !sure ? "rejected" : fabsf(id.pss.cfo_hz) > raster_half_hz ? "other raster point" :
			  sure == 2 ? "cell" : "weak (needs a MIB)");
		unclear |= !sure && fabsf(id.pss.cfo_hz) <= raster_half_hz / 4;
		if (!sure || fabsf(id.pss.cfo_hz) > raster_half_hz) continue;
		const float *x = id.half ? g_x1 : g_x0;
		float e = 0;
		for (int m = 0; m < CS_PSS_LEN; m++) e += x[2 * (id.pss.pos + m)] * x[2 * (id.pss.pos + m)] +
							 x[2 * (id.pss.pos + m) + 1] * x[2 * (id.pss.pos + m) + 1];
		const float pss_power = id.pss.metric * e / CS_PSS_LEN, m = fminf(id.pss.metric, 0.999f);
		const int raw = (id.half ? CS_DEC / 2 : 0) + raw_per_cs * id.pss.pos + raw_per_cs - 1;
		struct cell c = {.pci = id.pci, .sf = id.sss.sf, .layout = id.sss.layout, .sss = id.sss.metric,
				 .signal_db = 10.0f * log10f(pss_power / 262144.0f + 1e-12f),
				 .snr_db = 10.0f * log10f(m / (1.0f - m)), .cfo_hz = id.pss.cfo_hz,
				 .t_pss = t0 + (uint64_t)raw * cyc_per_raw, .weak = sure == 1};
		n = scan_keep(found, n, max, &c);
	}
	return n;
}

/* One round: 6 bursts (1.02 ms) 0.85 ms apart, modulo the PSS's 5 ms: every PSS lands with its SSS (138 us
 * together) whole in one burst. */
static int pss_round(int shifts, struct cell *found, int max)
{
	const uint64_t t_ref = sdr_cycles64();
	int n = 0, fails = 0;
	for (int k = 0; k < bursts; k++) {
		struct esp_sdr_rx_burst b;
		uint64_t t0;
		const int rc = scan_capture(ESP_SDR_RATE_16MSPS, t_ref + (uint64_t)k * 17U * cyc_ms / 20U, 5, 0, &b, &t0);
		if (rc != 0) {
			if (scan_diag) P("diag capture failed %d\n", rc);
			if (++fails > 3) return -EIO;
			k--; /* this phase again, 5 ms later */
			continue;
		}
		n = burst_cells(&b, t0, shifts, found, n, max);
	}
	return n;
}

/* Receive trigger bias, as phy10: 7.5 us trigger latency + 1.25 us into the CP. */
enum { rx_bias_cycles = 2100 };

/* A capture holding the subframe that starts at cycle `expected` (from 20 us before, as phy10's capture_si); *start:
 * its start on the decoder's grid. *observed (may be NULL) is the capture's cycle stamp. */
static int capture_sf(uint64_t expected, struct esp_sdr_rx_burst *b, int *start, uint64_t *observed_out)
{
	const uint64_t at = expected - 20U * 240U;
	const int64_t wait_us = ((int64_t)at - (int64_t)sdr_cycles64()) / 240;
	if (wait_us > 1800) sdr_sleep_us((uint32_t)(wait_us - 1200));
	if (sdr_cycles64() >= at) return -ETIME;
	uint64_t observed;
	const int rc = esp_sdr_rx_capture_at(ESP_SDR_RATE_16MSPS, burst_n, b, at, 5000, &observed);
	if (rc == 0) {
		const int nominal = (int)lround(((double)((int64_t)expected - (int64_t)observed) - (double)rx_bias_cycles) /
						cyc_per_dl);
		/* PSS timing on a weak cell can sit ~210 samples off: wider than the default +-224. */
		*start = esp_sdr_dl_refine_cp_status(b->words, (int)b->count, nominal, 400, false, NULL);
		if (observed_out) *observed_out = observed;
	}
	return rc;
}

/* Cycle of the subframe start that landed at sample `start` of a capture stamped `observed`. */
static uint64_t cycle_of_start(uint64_t observed, int start)
{
	return observed + (uint64_t)rx_bias_cycles + (uint64_t)llround((double)start * cyc_per_dl);
}

/* The next start of subframe `phase` of a `period` ms pattern from frame_start, at least 2 ms ahead. */
static uint64_t next_sf(uint64_t frame_start, unsigned period, unsigned phase)
{
	const uint64_t earliest = sdr_cycles64() + 2U * cyc_ms;
	uint64_t k = earliest > frame_start ? (earliest - frame_start + cyc_ms - 1) / cyc_ms : 0;
	k += (period + phase - k % period) % period;
	/* The cycle counter runs on the crystal: add its error over k ms, as rate_q16 does in read_sib1_20. */
	const int64_t cycles = (int64_t)(k * cyc_ms);
	return frame_start + (uint64_t)(cycles + cycles * esp_sdr_get_freq_corr_ppb() / 1000000000);
}

/* Subframe 0 of the cell: the MIB, and the offset left (*cfo) when the CRS sync is sure of it (*precise: 50 PRB of
 * CRS, coherence >= 0.8 as phy10's read_mib; else the PSS's estimate stands). Subframe 0 from the CRS sync is tried
 * at that start even below 0.8: a 4-port cell often lands near 0.5-0.7, and the PSS time can sit ~210 samples off.
 * 1, 0 (none), or -errno. */
static int read_mib(struct cell *c, uint64_t *frame_start, struct esp_sdr_rx_burst *b, float *cfo, bool *precise)
{
	for (int attempt = 0; attempt < 8; attempt++) {
		int start, fst, sf, start_cp;
		float coh;
		uint64_t observed = 0;
		const uint64_t at = next_sf(*frame_start, 10, 0);
		if (capture_sf(at, b, &start, &observed) != 0) continue;
		start_cp = start;
		esp_sdr_dl_set_cfo(0.0f);
		const bool synced = esp_sdr_dl_sync(b->words, (int)b->count, &fst, &sf, &coh, NULL) == 0;
		const bool crs_sf0 = synced && sf == 0 && coh >= 0.4f && fst >= 0 && fst + 160 < (int)b->count;
		*precise = crs_sf0 && coh >= 0.8f;
		if (crs_sf0) start = esp_sdr_dl_refine_cp_status(b->words, (int)b->count, fst, 400, false, NULL);
		else esp_sdr_dl_set_cfo(0.0f);
		struct esp_sdr_mib mib;
		int mrc = esp_sdr_mib_decode(b->words, (int)b->count, start, &mib);
		const float cfo_try = esp_sdr_dl_get_cfo();
		const bool used_crs = crs_sf0 && mrc == 1;
		if (mrc != 1 && crs_sf0 && start_cp != start) {
			esp_sdr_dl_set_cfo(0.0f);
			mrc = esp_sdr_mib_decode(b->words, (int)b->count, start_cp, &mib);
			if (mrc == 1) {
				start = start_cp;
				*precise = false; /* the CRS start lost */
			}
		}
		if (scan_diag)
			P("diag   MIB try %d: sync %s (sf %d coherence %.2f, start %d vs %d), cfo %+.0f Hz, decode %d\n", attempt,
			  used_crs || (crs_sf0 && mrc != 1) ? (*precise ? "precise" : "crs") : "not used", sf, coh, fst, start,
			  cfo_try, mrc);
		if (mrc != 1) continue;
		*frame_start = cycle_of_start(observed, start); /* SIB1 follows the MIB sample, also without CRS */
		*cfo = esp_sdr_dl_get_cfo();
		c->nprb = mib.nprb;
		c->ports = mib.ports;
		c->sfn = mib.sfn;
#if CONFIG_LTE_PHY_ANY_CELL
		esp_sdr_dl_set_ports(mib.ports);
		if (mib.nprb == 50 && mib.ports != 1 && esp_sdr_cell_regs_build(c->pci, mib.phich_res, mib.phich_ext) != 0)
			return -EINVAL;
		/* The 15/20 MHz decoder only with PSRAM: without it, its ~40 KB would come from internal RAM. */
		if ((mib.nprb == 75 || mib.nprb == 100) && mib.ports != 1 &&
		    (heap_caps_get_total_size(MALLOC_CAP_SPIRAM) == 0 ||
		     lte20_cell_set(c->pci, mib.ports, mib.phich_res, mib.phich_ext, mib.nprb) != 0))
			c->sib1_no_mem = true;
#endif
		return 1;
	}
	return 0;
}

#if CONFIG_LTE_PHY_ANY_CELL /* else (the 20 MHz phone's search) up to the MIB: the 10 MHz SIB1 decoder is built for one cell */
/* SIB1: subframe 5 of even frames. */
static void read_sib1(struct cell *c, uint64_t frame_start, struct esp_sdr_rx_burst *b)
{
	const unsigned phase = (unsigned)(c->sfn % 2) * 10U + 5U;
	for (int attempt = 0; attempt < 8 && !c->sib1; attempt++) {
		int start;
		if (capture_sf(next_sf(frame_start, 20, phase), b, &start, NULL) != 0) continue;
		const int start_cp = start;
		int fst = -1, sf = -1;
		float coh = 0;
		const float cfo_was = esp_sdr_dl_get_cfo();
		esp_sdr_dl_set_cfo(0.0f);
		const bool crs_sf5 = esp_sdr_dl_sync(b->words, (int)b->count, &fst, &sf, &coh, NULL) == 0 &&
				     sf == 5 && coh >= 0.4f && fst >= 0 && fst + 160 < (int)b->count;
		if (crs_sf5) start = esp_sdr_dl_refine_cp_status(b->words, (int)b->count, fst, 400, false, NULL);
		else esp_sdr_dl_set_cfo(cfo_was);
		uint8_t payload[128];
		int len = esp_sdr_si_from_capture(b->words, (int)b->count, start, 5, payload, sizeof(payload));
		if (len <= 0 && crs_sf5 && start != start_cp) {
			esp_sdr_dl_set_cfo(cfo_was);
			len = esp_sdr_si_from_capture(b->words, (int)b->count, start_cp, 5, payload, sizeof(payload));
		}
		const int parsed = len > 0 ? sib1_cell(payload, len, &c->si) : -1;
		if (scan_diag) {
			int cfi = 0;
			float pcfich = 0;
			(void)esp_sdr_pcfich(b->words, (int)b->count, start, 5, &cfi, &pcfich);
			P("diag   SIB1 10 MHz try %d: %d (start %d, CFI %d, PCFICH %.2f, sf %d coh %.2f)\n",
			  attempt, len, start, cfi, pcfich, sf, coh);
		}
		c->sib1 = parsed == 0;
	}
}

/* SIB1 of a 15 or 20 MHz cell: lte20's 40 MS/s subframe capture, timed from the MIB's frame (its first capture finds the
 * pipeline offset and the offset left), then its control region and PDSCH. TDD: subframe 5's PHICH size (36.211 table
 * 6.9-1's m_i: 2 in UL/DL configuration 0, 1 in 6, else 0) is in SIB1 itself, so the tries go through m_i 0, 2, 1. */
static void read_sib1_20(struct cell *c, uint64_t frame_start, float cfo, bool tdd)
{
	static const int8_t tdd_m[3] = {0, 2, 1};
	for (int attempt = 0; attempt < (tdd ? 9 : 8) && !c->sib1; attempt++) {
		const int m = tdd_m[attempt % 3];
		if (tdd && lte20_cell_set_tdd(true, m) != 0) break;
		if (!watch_quiet()) break;
		/* Fresh each time: lte20 keeps the offset of its first lock, and a wrong one spoiled all the tries. */
		struct lte20_cell cell = {
			.ref_cycle = frame_start, .sfn0 = (uint16_t)c->sfn, .cfo_hz = cfo, .synced = true,
			.rate_q16 = (int32_t)(((int64_t)esp_sdr_get_freq_corr_ppb() * (int64_t)LTE20_SF_CYCLES * 65536) /
					      1000000000),
		};
		const uint32_t sf = lte20_rx_next(&cell, 20, (unsigned)(c->sfn % 2) * 10U + 5U, ESP_SDR_RX_SPAN_LEAD_US + 3000U);
		struct lte20_control control = {0};
		uint8_t payload[256];
		const int len = lte20_rx_block(&cell, sf, 0xffff, payload, sizeof(payload), &control);
		watch_loud();
		if (scan_diag) {
			P("diag   SIB1 20 MHz try %d: %d (CFI %d, PCFICH %.2f, SNR %.1f dB)", attempt, len, control.cfi,
			  control.pcfich_quality, control.snr_db);
			if (tdd) P(" TDD m_i %d", m);
			P("\n");
		}
		c->sib1 = len > 0 && sib1_cell(payload, len, &c->si) == 0;
		if (c->sib1 && tdd && scan_diag && c->si.tdd_config >= 0) {
			static const int8_t m_sf5[7] = {2, 0, 0, 0, 0, 0, 1};
			P("diag   SIB1: TDD configuration %d (subframe 5 m_i %d%s), special subframes %d\n", c->si.tdd_config,
			  m_sf5[c->si.tdd_config], m_sf5[c->si.tdd_config] == m ? ", as decoded" : ", decoded with another",
			  c->si.tdd_ssp);
		}
		if (len == -ENOMEM) {
			c->sib1_no_mem = true;
			break;
		}
	}
	if (tdd) (void)lte20_cell_set_tdd(false, 1);
}

/* Diagnostic: decode the MIB in several consecutive frames and print the SFN sequence (does the tower's SFN
 * advance? a live-PBCH tower counts; a pinned one repeats 0). frame_start is subframe 0 of some frame. */
static void read_sfn_diag(struct cell *c, uint64_t frame_start, struct esp_sdr_rx_burst *b)
{
	P("diag   SFN seq:");
	for (int i = 0; i < 12; i++) {
		int start;
		if (capture_sf(next_sf(frame_start + (uint64_t)i * 10U * cyc_ms, 10, 0), b, &start, NULL) != 0) { P(" x"); continue; }
		esp_sdr_dl_set_cfo(0.0f);
		struct esp_sdr_mib mib;
		if (esp_sdr_mib_decode(b->words, (int)b->count, start, &mib) == 1) P(" %d", mib.sfn);
		else P(" -");
	}
	P("\n");
	(void)c;
}

/* Diagnostic: the NoModem tower's SIB2 (subframe 0 of every frame; a real cell's SI window differs). */
static void read_sib2_diag(struct cell *c, uint64_t frame_start, struct esp_sdr_rx_burst *b)
{
	for (int attempt = 0; attempt < 4; attempt++) {
		int start;
		if (capture_sf(next_sf(frame_start, 10, 0), b, &start, NULL) != 0) continue;
		uint8_t payload[128];
		const int len = esp_sdr_si_from_capture(b->words, (int)b->count, start, 0, payload, sizeof(payload));
		struct esp_sdr_sib2_rach r;
		const int prc = len > 0 ? esp_sdr_sib2_parse(payload, (size_t)len, &r) : -1;
		P("diag   SIB2 try %d (sf 0): si %d, parse %d", attempt, len, prc);
		if (prc == 0)
			P(": prach_index %u root %u zcz %u prach_rb %u n1pucch %u", r.prach_index, r.root, r.zcz, r.prach_rb,
			  r.n1pucch);
		P("\n");
		if (prc == 0) break;
	}
	(void)c;
}
#endif

/* The capture at 16 MS/s folds everything k * 16 MHz from the LO onto it: a strong cell 16, 32 or 48 MHz away shows
 * here with its own PCI (the front end's filter is wider). At 40 MS/s that cell folds to -16, -8 or +8 MHz instead:
 * a short 40 MS/s capture on the cell's PSS keeps the real cell and drops the image. */
static bool real_cell(const struct cell *c)
{
	for (int k = 0; k < 2; k++) {
		struct esp_sdr_rx_burst b;
		uint64_t t0;
		/* The PSS 150 us into the 409 us capture. */
		const int rc = scan_capture(ESP_SDR_RATE_40MSPS, c->t_pss - 150U * cyc_ms / 1000U, 5, 0, &b, &t0);
		const float m = rc ? 0.0f : cs_pss_peak(g_x0, cs_decimate_by(b.words, (int)b.count, 40, 0, g_x0),
							c->pci % 3, c->cfo_hz);
		if (scan_diag) P("diag   PCI %d at 40 MS/s: capture %d, pss %.3f\n", c->pci, rc, m);
		if (m >= 0.25f) return true;
		static bool warned;
		if (rc && !warned) warned = true, P("scan: no 40 MS/s capture (%d): images 16-48 MHz away are not removed\n", rc);
		if (rc) return true;
	}
	return false;
}

/* Subframe 0's start from the PSS: FDD's PSS ends slot 0 of subframe 0 (5); TDD's is symbol 2 of subframe 1 (6).
 * t_pss counts from the capture's cycle stamp; its samples start rx_bias_cycles later (as in cycle_of_start). */
static uint64_t frame_start_of(const struct cell *c)
{
	const uint64_t pss = c->t_pss + rx_bias_cycles;
	if (c->layout == CS_TDD_NORMAL) return pss - pss_in_sf_tdd - (uint64_t)(c->sf + 1) * cyc_ms;
	return pss - pss_in_sf - (uint64_t)c->sf * cyc_ms;
}

/* A new cell found at the tuned point: null its offset (crystal), MIB, then SIB1 (10, 15 or 20 MHz, 2 or 4 ports).
 * TDD (normal CP): its PBCH sits where FDD's does (subframe 0, slot 1, symbols 0-3) and subframe 0 is always downlink,
 * so the MIB needs only the frame timing. SIB1 (subframe 5, always downlink): 15 and 20 MHz cells, with lte20's TDD
 * rules (PHICH size, DCI 1A, PSS/SSS REs); 10 MHz TDD cells not yet. */
static void details(struct cell *c)
{
	if (c->layout != CS_FDD_NORMAL && c->layout != CS_TDD_NORMAL) return;
	const bool tdd = c->layout == CS_TDD_NORMAL;
	const int32_t ppb_was = esp_sdr_get_freq_corr_ppb(), ppb = ppb_for(ppb_was, c->cfo_hz, c->khz);
	if (esp_sdr_set_freq_corr_ppb(ppb) != 0) goto out;
	sdr_sleep_ms(2);
	esp_sdr_dl_set_pci(c->pci);
	uint64_t frame_start = frame_start_of(c);
	struct esp_sdr_rx_burst b;
	float cfo = 0;
	bool precise = false;
	const int rc = read_mib(c, &frame_start, &b, &cfo, &precise);
	if (scan_mib_result(c, rc, precise)) {
		c->ppb = ppb_for(ppb, cfo, c->khz);
		c->cfo_hz = (float)(ppb_was - c->ppb) * hz_of(c->khz) * 1e-9f; /* the precise offset at the scan's value */
		if (c->xtal_ok && esp_sdr_set_freq_corr_ppb(c->ppb) == 0) sdr_sleep_ms(2);
#if CONFIG_LTE_PHY_ANY_CELL
		if (c->nprb == 50 && c->ports != 1 && !tdd) {
			esp_sdr_dl_set_cfo(c->xtal_ok ? 0.0f : cfo);
			read_sib1(c, frame_start, &b);
			if (scan_diag && c->sib1) read_sib2_diag(c, frame_start, &b);
		} else if ((c->nprb == 75 || c->nprb == 100) && c->ports != 1 && !c->sib1_no_mem)
			read_sib1_20(c, frame_start, c->xtal_ok ? 0.0f : cfo, tdd);
		if (scan_diag) read_sfn_diag(c, frame_start, &b);
#endif
	}
out:
	(void)esp_sdr_set_freq_corr_ppb(ppb_was);
}

static int by_khz(const void *a, const void *b)
{
	const struct cell *x = a, *y = b;
	return x->khz != y->khz ? (x->khz > y->khz) - (x->khz < y->khz) : x->pci - y->pci;
}

/* Before each raster point: stop on a full table or on any key, and say so (the range header is already out). */
static bool scan_stop(int32_t khz, int n, int max)
{
	if (n >= max)
		scan_missed++, P("scan: the cell table is full (%d cells): stopped at %ld.%ld MHz\n", max, (long)(khz / 1000),
		  (long)(khz % 1000 / 100));
	else if (sdr_console_getc() >= 0)
		P("scan: stopped at %ld.%ld MHz (key pressed)\n", (long)(khz / 1000), (long)(khz % 1000 / 100));
	else
		return false;
	return true;
}

/* ---- 16 MHz at once ---- */

bool scan_xtal_fresh;
static int16_t *g_refs[2], *g_narrow;	/* PSRAM, for good: the wide search's references (LTE, NR), and the narrow one's while the wide one has their place */
static struct wide_mem g_wide;
static bool g_nr, g_is_wide;

bool scan_wide_begin(bool nr)
{
	_Static_assert(sizeof(float) * CS_PSS_FLOATS >= WIDE_REFS_BYTES && sizeof(float) * 4 * 1024 >= WIDE_WORK_BYTES && sizeof(float) * CS_PSS_REFS >= WIDE_OVER_BYTES, "the wide search's memory");
	scan_narrow();	/* or the wide one's would be kept as the narrow one's */
	g_wide = (struct wide_mem){.refs = (int16_t *)scan_work[0], .work = (int16_t *)scan_work[1], .over = (uint32_t *)(scan_work[1] + 4 * 1024)};
	if (!g_narrow) g_narrow = nomodem_big(sizeof(float) * CS_PSS_REFS);
	if (!g_narrow) return false;
	memcpy(g_narrow, g_wide.over, sizeof(float) * CS_PSS_REFS);
	g_nr = nr, g_is_wide = false;
	wide_refs(&g_wide, nr ? WIDE_NR : WIDE_LTE);
	if (g_refs[nr]) return true;
	if (!(g_refs[nr] = nomodem_big(WIDE_REFS_BYTES))) return false;
	memcpy(g_refs[nr], g_wide.refs, WIDE_REFS_BYTES);
	return true;
}

const struct wide_mem *scan_wide(void)
{
	if (!g_is_wide) memcpy(g_wide.refs, g_refs[g_nr], WIDE_REFS_BYTES);
	g_is_wide = true;
	return &g_wide;
}

void scan_narrow(void)
{
	if (g_is_wide) memcpy(g_wide.over, g_narrow, sizeof(float) * CS_PSS_REFS);
	g_is_wide = false;
}

uint64_t scan_next_phase(uint64_t t, uint32_t *done, int n, uint32_t apart, uint32_t period_ms)
{
	const uint64_t period = (uint64_t)period_ms * cyc_ms, now = sdr_cycles64() + 2U * cyc_ms;
	uint64_t best = UINT64_MAX;
	int which = 0;
	for (int k = 0; k < n; k++) {
		uint64_t at = t + (uint64_t)k * apart;
		if (*done >> k & 1U) continue;
		if (at < now) at += (now - at + period - 1U) / period * period;
		if (at < best) best = at, which = k;
	}
	*done |= 1U << which;
	return best;
}

uint32_t *scan_whole(const struct esp_sdr_rx_burst *b)
{
	for (size_t k = b->count; k < WIDE_WORDS; k++) b->words[k] = b->words[k - 64];	/* noise like the rest */
	return b->words;
}

/* A PSS that stood out: the point, its root, when (cycles) it begins. */
struct spot {
	int32_t khz;
	int nid2;
	float metric;
	uint64_t t;
};
enum { spots_max = 48 };

/* A strong PSS throws shadows on the points beside its own, some us early or late: weaker ones, of the same root. */
static bool one_cell(const struct spot *a, const struct spot *b, int32_t khz, uint32_t us)
{
	const uint64_t near = (uint64_t)us * (cyc_ms / 1000U), period = 5U * cyc_ms;
	return a->nid2 == b->nid2 && labs(a->khz - b->khz) <= khz && (a->t + period + near - b->t % period) % period <= 2U * near;
}

/* Into the list, once for all captures that show it. */
static int add_spot(struct spot *s, int n, struct spot x)
{
	int i = 0;
	while (i < n && !one_cell(&s[i], &x, 300, 20)) i++;
	if (i < n) {
		if (s[i].metric < x.metric) s[i] = x;
		return n;
	}
	if (n < spots_max) return s[n] = x, n + 1;
	for (int j = i = 0; j < n; j++) if (s[j].metric < s[i].metric) i = j;
	if (s[i].metric < x.metric) s[i] = x;
	return n;
}

static int by_metric(const void *a, const void *b) { return ((const struct spot *)b)->metric > ((const struct spot *)a)->metric ? 1 : -1; }

/* The spot again, 5 ms or a multiple later, with the radio still where it was? Noise does not come back: 1 time in 50. */
static bool comes_back(const struct spot *s, int32_t lo, int tries)
{
	enum { goes = 2, near = 160 /* raw: 10 us */ };
	bool yes = false;
	for (int i = 0; i < goes && !yes; i++) {
		struct esp_sdr_rx_burst b;
		struct wide_hit h[3];
		uint64_t t0;
		if (scan_capture(ESP_SDR_RATE_16MSPS, s->t - 500U * (cyc_ms / 1000U), 5, 0, &b, &t0) != 0) return true;	/* let the other search tell */
		const uint32_t period = 5U * cyc_ms;
		const int at = (int)((s->t % period + period - t0 % period) % period / cyc_per_raw), window[2] = {at - near, at + near};
		const struct wide_mem *m = scan_wide();
		uint32_t *const x = scan_whole(&b);
		wide_spectrum(x, WIDE_WORDS);
		(void)wide_point(m, x, WIDE_WORDS, hz_of(s->khz - lo), tries, 0.1f, window, h);
		yes = h[s->nid2].metric > 0;
	}
	return yes;
}

/* The PSS at the points from, from + 100 .. (n of them) around the tuned frequency lo: 6 captures cover its 5 ms. How many spots, or -EIO. */
static int look_wide(int32_t lo, int32_t from, int n, int tries, struct spot *s)
{
	/* At a sample, and between them: noise passes at 1 point in 70, over all captures, and then hardly in comes_back(). 0.02 less finds no more towers that count, and
	 * the search takes a third longer. */
	static const float look = 0.17f, stands_out = 0.21f;
	const uint64_t t = sdr_cycles64();
	uint32_t done = 0;
	int count = 0;
	for (int k = 0, fails = 0; k < bursts; k++) {
		struct esp_sdr_rx_burst b;
		uint64_t t0;
		const uint32_t was = done;
		if (scan_capture(ESP_SDR_RATE_16MSPS, scan_next_phase(t, &done, bursts, 17U * cyc_ms / 20U, 5), 5, 0, &b, &t0) != 0) {
			if (++fails > 3) return scan_narrow(), -EIO;
			k--, done = was;	/* this phase again */
			continue;
		}
		const struct wide_mem *m = scan_wide();
		uint32_t *const x = scan_whole(&b);
		wide_spectrum(x, WIDE_WORDS);
		for (int i = 0; i < n; i++) {
			struct wide_hit h[3];
			const int32_t khz = from + 100 * i;
			if (wide_point(m, x, WIDE_WORDS, hz_of(khz - lo), tries, look, NULL, h) == 0) continue;
			for (int r = 0; r < 3; r++) if (h[r].metric > stands_out) count = add_spot(s, count, (struct spot){khz, r, h[r].metric, t0 + (uint64_t)h[r].at * cyc_per_raw});
		}
		if (watch_alive()) break;
	}
	int left = 0;
	for (int i = 0; i < count && !watch_alive(); i++) if (comes_back(&s[i], lo, tries)) s[left++] = s[i];
	scan_narrow();
	qsort(s, (size_t)left, sizeof(*s), by_metric);
	return left;
}

/* The radio is on the spot's point: is there a cell? Looked at when its PSS comes, up to 4 times; then a whole round, for the others there. */
static int look_there(const struct spot *s, int shifts, struct cell *found, int max)
{
	int k = 0;
	unclear = false;
	for (int i = 0; i < (unclear ? 6 : 4) && !k; i++) {
		struct esp_sdr_rx_burst b;
		uint64_t t0;
		/* The SSS lies before the PSS, at the most 250 us (TDD, long prefix). */
		if (scan_capture(ESP_SDR_RATE_16MSPS, s->t - 500U * (cyc_ms / 1000U), 5, 0, &b, &t0) == 0) k = burst_cells(&b, t0, shifts, found, 0, max);
	}
	if (!k) return 0;
	struct cell more[6];
	const int n = pss_round(shifts, more, 6);
	for (int i = 0; i < n; i++) k = scan_keep(found, k, max, &more[i]);
	return k;
}

static int32_t range_done, range_from;
int32_t scan_lte_done(int32_t khz) { return range_done + khz - range_from; }

int scan_run(const int32_t (*ranges)[2], int nranges, int xtal, struct cell *out, int max)
{
	enum { step = 100, at_once = 80 };	/* +-4 MHz: further out, what lies 16 MHz away folds in */
	const int64_t t = esp_timer_get_time();
	int n = 0, points = 0, unreachable = 0, uncaptured = 0, looks = 0;
	int64_t looking = 0;
	bool stopped = false;
	range_done = 0;
	while (sdr_console_getc() >= 0) { /* what is left of the command line */
	}
	if (!scan_wide_begin(false)) return scan_missed++, P("scan: no memory\n"), 0;
	for (int r = 0; r < nranges && !stopped; r++) {
		P("scan: %ld.%ld - %ld.%ld MHz\n", (long)(ranges[r][0] / 1000), (long)(ranges[r][0] % 1000 / 100),
		  (long)(ranges[r][1] / 1000), (long)(ranges[r][1] % 1000 / 100));
		if (r) range_done += ranges[r - 1][1] - ranges[r - 1][0];
		range_from = ranges[r][0];
		for (int32_t from = ranges[r][0]; from <= ranges[r][1] && !stopped; from += at_once * step) {
			const int32_t left = (ranges[r][1] - from) / step + 1;
			const int count = left < at_once ? (int)left : at_once;
			const int32_t lo = from + count / 2 * step;
			struct spot spots[spots_max];
			if ((stopped = scan_stop(from, n, max) || watch_scan_point(from, out, n))) break;
			points += count;
			if (scan_tune(lo) != 0) {
				unreachable += count, scan_missed++;
				continue;
			}
			/* 4.9 kHz apart: 1.8 ppm at 2700 MHz. */
			const int tries = xtal == XTAL_UNKNOWN ? 2 * CS_SHIFTS_WIDE + 1 : scan_xtal_fresh ? 2 : 5;
			const int here = look_wide(lo, from, count, tries, spots);
			if (here < 0) uncaptured += count, scan_missed++; /* the radio gave no burst: these points were not searched */
			for (int q = 0; q < here && !stopped; q++) {
				const int32_t khz = spots[q].khz;
				if (!khz) continue;
				if ((stopped = scan_stop(khz, n, max) || watch_scan_point(khz, out, n))) break;
				struct cell found[6];
				if (scan_tune(khz) != 0) {
					scan_missed++;
					continue;
				}
				const int64_t from_us = esp_timer_get_time();
				const int shifts = xtal == XTAL_UNKNOWN ? CS_SHIFTS_WIDE : 3, k = look_there(&spots[q], shifts, found, 6);
				looks++, looking += esp_timer_get_time() - from_us;
				for (int i = q + 1; i < here && k; i++)	/* a round there has shown all of its cells, and these are its shadows */
					if (spots[i].khz == khz || one_cell(&spots[q], &spots[i], 700, 40)) spots[i].khz = 0;
				for (int i = 0; i < k && n < max; i++) {
					/* A cell far off the LO shows at two raster points: the one nearer its offset 0 stays. */
					int j = 0;
					while (j < n && !(out[j].pci == found[i].pci && labs(out[j].khz - khz) <= 300)) j++;
					if (j < n && fabsf(out[j].cfo_hz) <= fabsf(found[i].cfo_hz)) continue;
					found[i].khz = khz;
					found[i].band = scan_band(khz);
					if (!real_cell(&found[i])) continue; /* an image of a cell 16, 32 or 48 MHz away */
					details(&found[i]);
					if (found[i].weak && !found[i].nprb) continue; /* not confirmed by a MIB */
					const bool again = j < n;
					out[j] = found[i];
					P("scan: cell at %ld.%ld MHz PCI %d%s\n", (long)(khz / 1000), (long)(khz % 1000 / 100),
					  found[i].pci, found[i].nprb ? "" : " (no MIB)");
					if (found[i].xtal_ok && labs(found[i].ppb) <= SCAN_XTAL_MAX_PPB && xtal == XTAL_UNKNOWN) { /* the crystal is known now: a narrower search */
						(void)esp_sdr_set_freq_corr_ppb(found[i].ppb);
						xtal = XTAL_EXACT, scan_xtal_fresh = true;
						P("scan: crystal %ld ppb from this cell; offset search now +-15 kHz\n", (long)found[i].ppb);
					}
					n += !again;
				}
			}
		}
	}
	qsort(out, (size_t)n, sizeof(*out), by_khz);
	P("scan: %d points (%d not tunable), %d cells, %.0f s; %d closer looks: %.0f s\n", points, unreachable, n,
	  (double)(esp_timer_get_time() - t) / 1e6, looks, (double)looking / 1e6);
	if (uncaptured) P("scan: %d points not searched: the radio returned no capture there\n", uncaptured);
	return n;
}

int scan_xtal_measure(const struct cell *cells, int n, int32_t *ppb, int *which)
{
	int best = -1;
	for (int i = 0; i < n; i++)
		if (cells[i].xtal_ok && (best < 0 || cells[i].signal_db > cells[best].signal_db)) best = i;
	if (best < 0) return -1;
	*which = best;
	struct cell c = cells[best];
	if (scan_tune(c.khz) != 0) return -1;
	int32_t v[4];
	int got = 0;
	for (int k = 0; k < 6 && got < 4; k++) {
		struct cell f[6];
		const int m = pss_round(3, f, 6);
		for (int i = 0; i < m; i++) {
			if (f[i].pci != c.pci) continue;
			f[i].khz = c.khz;
			details(&f[i]);
			if (f[i].xtal_ok) v[got++] = f[i].ppb;
		}
	}
	if (got == 0) return -1;
	for (int i = 1; i < got; i++) /* the median */
		for (int j = i; j > 0 && v[j] < v[j - 1]; j--) {
			const int32_t s = v[j];
			v[j] = v[j - 1];
			v[j - 1] = s;
		}
	*ppb = v[got / 2];
	return 0;
}

void scan_lock(int32_t khz, int pci, int shifts)
{
	if (scan_tune(khz) != 0) {
		P("lock: %ld kHz is out of the radio's range\n", (long)khz);
		return;
	}
	P("lock: %ld.%ld MHz, a line about every second; any key stops\n", (long)(khz / 1000), (long)(khz % 1000 / 100));
	while (sdr_console_getc() >= 0) {
	}
	for (int s = 0; s < 600 && sdr_console_getc() < 0; s++) {
		const int64_t t = esp_timer_get_time();
		struct cell f[6];
		const int n = pss_round(shifts, f, 6);
		int b = -1;
		for (int i = 0; i < n; i++)
			if ((pci < 0 || f[i].pci == pci) && (b < 0 || f[i].signal_db > f[b].signal_db)) b = i;
		const bool here = b >= 0 && real_cell(&f[b]);
		if (here) f[b].khz = khz, f[b].band = scan_band(khz);
		if (b < 0) {
			P("lock: no cell%s\n", pci < 0 ? "" : " with this PCI");
		} else if (!here) {
			P("lock: PCI %3d here is an image of a cell 16, 32 or 48 MHz away\n", f[b].pci);
		} else {
			char bar[21];
			const int k = (int)fmaxf(0.0f, fminf(20.0f, f[b].snr_db));
			memset(bar, '#', (size_t)k);
			memset(bar + k, '.', (size_t)(20 - k));
			bar[20] = 0;
			P("lock: PCI %3d signal %6.1f dB (relative) SNR %5.1f dB [%s] offset %+6.0f Hz\n", f[b].pci,
			  f[b].signal_db, f[b].snr_db, bar, f[b].cfo_hz);
		}
		if (watch_meter(here ? &f[b] : NULL)) break;
		const int64_t left = 1000000 - (esp_timer_get_time() - t);
		if (left > 0) watch_rest((uint32_t)left);
	}
	P("lock: stopped\n");
}

/* SIB1's band, or the frequency's (no SIB1, or SIB1's 64: a band above 64). */
static int band_of(const struct cell *c)
{
	if (c->sib1 && c->si.band < 64) return c->si.band;		/* what the cell says */
	if (c->layout >= CS_TDD_NORMAL) return scan_band_tdd(c->khz);	/* the frequency's TDD band */
	return c->band;
}

int scan_cell_band(const struct cell *c) { return band_of(c); }

static void plmns(const struct cell *c, char *s, size_t size)
{
	size_t at = 0;
	s[0] = 0;
	for (int i = 0; i < c->si.nplmn && at + 12 < size; i++)
		at += (size_t)snprintf(s + at, size - at, "%s%03d/%0*d", i ? " " : "", c->si.plmn[i].mcc,
				       c->si.plmn[i].mnc_digits, c->si.plmn[i].mnc);
}

void scan_print(const struct cell *c, int n)
{
	const struct cell *const base = c;
	P("\n   MHz   band  PCI  type  width   ports  signal (dB, relative)  SNR (dB)  details\n");
	for (int i = 0; i < n; i++, c++) {
		char details[160] = ""; /* PLMNs (63), TAC, cell, barred, TDD config */
		if (c->layout == CS_TDD_EXT) snprintf(details, sizeof(details), "TDD extended CP: not supported");
		else if (c->layout == CS_FDD_EXT) snprintf(details, sizeof(details), "extended CP: not supported");
		else if (!c->nprb) snprintf(details, sizeof(details), "no MIB (weak?)");
		else if (c->layout == CS_TDD_NORMAL && !c->sib1 && c->nprb == 50)
			snprintf(details, sizeof(details), "TDD: SIB1 of 10 MHz TDD cells not yet");
		else if (c->sib1) {
			char p[64], tdd[40] = "";
			plmns(c, p, sizeof(p));
			if (c->si.tdd_config >= 0)
				snprintf(tdd, sizeof(tdd), " TDD config %d/%d", c->si.tdd_config, c->si.tdd_ssp);
			snprintf(details, sizeof(details), "PLMN %s TAC %u cell %u%s%s", p, c->si.tac, c->si.cell_id,
				 c->si.barred ? " barred" : "", tdd);
		} else if (c->nprb != 50 && c->nprb != 75 && c->nprb != 100) {
			snprintf(details, sizeof(details), "details: 10, 15 and 20 MHz cells only for now");
		} else if (c->sib1_no_mem) {
			snprintf(details, sizeof(details), "details: 15/20 MHz cells need a board with PSRAM");
		} else if (c->ports == 1) {
			snprintf(details, sizeof(details), "details: 2- and 4-port cells only for now");
		} else {
			snprintf(details, sizeof(details), "no SIB1 (weak?)");
		}
		char width[24] = "-";
		if (c->nprb) snprintf(width, sizeof(width), "%g MHz", c->nprb == 6 ? 1.4 : c->nprb / 5.0);
		P("%6ld.%ld %4d  %3d  %-4s  %-7s %5s  %21.1f  %8.1f  %s\n", (long)(c->khz / 1000),
		  (long)(c->khz % 1000 / 100), band_of(c), c->pci, c->layout >= CS_TDD_NORMAL ? "TDD" : "FDD",
		  width, c->nprb ? (char[2]){(char)('0' + c->ports), 0} : "-", c->signal_db, c->snr_db, details);
	}
	P("\n");
	for (int i = 0; i < n; i++) { /* one JSON line per cell */
		const struct cell *x = base + i;
		char p[96] = "";
		size_t at = 0;
		for (int j = 0; x->sib1 && j < x->si.nplmn; j++)
			at += (size_t)snprintf(p + at, sizeof(p) - at, "%s\"%03d-%0*d\"", j ? "," : "", x->si.plmn[j].mcc,
					       x->si.plmn[j].mnc_digits, x->si.plmn[j].mnc);
		P("JSON {\"mhz\":%ld.%ld,\"band\":%d,\"pci\":%d,\"duplex\":\"%s\",\"cp\":\"%s\",\"signal_db\":%.1f,"
		  "\"snr_db\":%.1f", (long)(x->khz / 1000), (long)(x->khz % 1000 / 100), band_of(x),
		  x->pci, x->layout >= CS_TDD_NORMAL ? "TDD" : "FDD", x->layout % 2 ? "extended" : "normal",
		  x->signal_db, x->snr_db);
		if (x->nprb) P(",\"prb\":%d,\"ports\":%d,\"offset_hz\":%.0f,\"xtal_ppb\":%ld", x->nprb, x->ports, x->cfo_hz,
			       (long)x->ppb);
		if (x->sib1) P(",\"plmn\":[%s],\"tac\":%u,\"cell_id\":%u,\"barred\":%s", p, x->si.tac, x->si.cell_id,
			       x->si.barred ? "true" : "false");
		if (x->sib1 && x->si.tdd_config >= 0)
			P(",\"tdd_config\":%d,\"tdd_ssp\":%d", x->si.tdd_config, x->si.tdd_ssp);
		P("}\n");
	}
}

/* A 5G PSS (15 kHz subcarriers) in noise: raw words as cs_synth_words() makes them. */
static void nr_words(uint32_t *w, int at, int root, float hz, float amp, float noise, uint32_t *seed)
{
	enum { len = 1067, tones = 127 };	/* 66.7 us at 16 MS/s */
	const float two_pi = 6.28318530718f, a = amp / sqrtf((float)tones);
	float *const x = g_x0;	/* len complex */
	memset(x, 0, 2 * len * sizeof(*x));
	for (int i = 0; i < tones; i++) {
		const float turn = two_pi * ((float)(i - 64) * 15000.0f + hz) / 16e6f, c = cosf(turn), s = sinf(turn), v = a * (float)nr_pss_value(root, i);
		float re = v, im = 0;
		for (int k = 0; k < len; k++) {
			x[2 * k] += re, x[2 * k + 1] += im;
			const float t = re * c - im * s;
			im = re * s + im * c;
			re = t;
		}
	}
	for (int k = 0; k < burst_n; k++) {
		const bool in = k >= at && k < at + len;
		const int i = (int)lroundf(noise * cs_gauss(seed) + (in ? x[2 * (k - at)] : 0)), q = (int)lroundf(noise * cs_gauss(seed) + (in ? x[2 * (k - at) + 1] : 0));
		w[k] = ((uint32_t)(i & 0x3ff) << 10) | (uint32_t)(q & 0x3ff);
	}
}

/* The wide search: a cell anywhere in the 16 MHz is found on its point, where and as what it is; times. */
static int wide_selftest(uint32_t *w, int done, int of, int bad)
{
	uint32_t seed = 11;
	int wrong = 0;
	for (int nr = 0; nr < 2; nr++) {
		int64_t all_us = 0, point_us = 0;
		if (!scan_wide_begin(nr)) return of - done;
		for (int i = 0; i < 5; i++) {
			const int root = i % 3, at = 1500 + 2700 * i, point = 1900 * (i - 2) + 100 * nr;	/* kHz from the radio's frequency */
			const float hz = hz_of(point) + (float)(i - 2) * 1500.0f, noise = 40.0f, amp = noise * sqrtf(2.0f) * 0.35f * (nr ? 1.4f : 1.0f);	/* 3 dB in the cell's width */
			scan_narrow();
			if (nr) nr_words(w, at, root, hz, amp, noise, &seed);
			else cs_synth_words(w, burst_n, at, 3 * 40 * i + root, 0, hz, amp, noise, &seed);
			const struct esp_sdr_rx_burst b = {.words = w, .count = burst_n};
			const struct wide_mem *m = scan_wide();
			struct wide_hit h[3], other[3];
			const int64_t t0 = esp_timer_get_time();
			wide_spectrum(scan_whole(&b), WIDE_WORDS);
			const int64_t t1 = esp_timer_get_time();
			(void)wide_point(m, w, WIDE_WORDS, hz_of(point), 2, 0.15f, NULL, h);
			point_us += esp_timer_get_time() - t1, all_us += t1 - t0;
			const int more = wide_point(m, w, WIDE_WORDS, hz_of(point + (i < 3 ? 2500 : -2500)), 2, 0.24f, NULL, other);	/* nothing there */
			const bool good = h[root].metric > 0.35f && abs(h[root].at - at) <= 24 && fabsf(h[root].hz - (float)(i - 2) * 1500.0f) < 4000.0f && !more;
			wrong += !good;
			if (!good) P("selftest: wide %s %d kHz root %d: %.2f at %d not %d, %+.0f Hz, %d elsewhere: BAD\n", nr ? "5G" : "4G", point, root, h[root].metric, h[root].at, at, h[root].hz, more);
			if (watch_test(done + 5 * nr + i + 1, of, bad + wrong)) break;
		}
		P("selftest: wide search %s: a capture %lld us, a point %lld us\n", nr ? "5G" : "4G", (long long)all_us / 5, (long long)point_us / 5);
	}
	scan_narrow();
	return wrong;
}

int scan_selftest(void)
{
	enum { tests = 50 };
	uint32_t *w = esp_sdr_rx_burst_words(); /* the capture bank: no 64 KB from the heap */
	static const float cfos[5] = {-45000, -12300, 0, 17400, 45000}, snrs[2] = {10, -3};
	uint32_t seed = 7;
	int bad = 0, cases = 0;
	int64_t search_us = 0, ident_us = 0;
	for (int s = 0; s < 2; s++) {
		for (int i = 0; i < 15; i++, cases++) {
			const int pci = (int)((seed = seed * 1664525U + 1013904223U) >> 8) % 504, sf = i % 2 ? 5 : 0;
			const int at = 2000 + (int)((seed = seed * 1664525U + 1013904223U) >> 8) % 13000;
			const float cfo = cfos[i % 5], noise = 150.0f / sqrtf(2.0f) * powf(10.0f, -snrs[s] / 20.0f);
			cs_synth_words(w, burst_n, at, pci, sf, cfo, 150.0f, noise, &seed);
			const int64_t t0 = esp_timer_get_time();
			struct pss_hit h;
			const int n0 = cs_decimate(w, burst_n, 0, g_x0);
			pss_search(g_x0, n0, CS_SHIFTS_WIDE, &h);
			const int64_t t1 = esp_timer_get_time();
			const int n1 = cs_decimate(w, burst_n, CS_DEC / 2, g_x1);
			struct cs_ident id;
			const int ok = cs_identify(g_x0, n0, g_x1, n1, h.cand[h.best], &id);
			search_us += t1 - t0;
			ident_us += esp_timer_get_time() - t1;
			const bool good = ok && id.pci == pci && id.sss.sf == sf && fabsf(id.pss.cfo_hz - cfo) < 1500.0f;
			bad += !good;
			if (!good)
				P("selftest: SNR %+.0f dB PCI %d sf %d offset %+.0f -> PCI %d sf %d offset %+.0f pss %.2f sss %.2f BAD\n",
				  snrs[s], pci, sf, cfo, id.pci, id.sss.sf, id.pss.cfo_hz, id.pss.metric, id.sss.metric);
			if (watch_test(cases + 1, tests, bad)) return bad;
		}
	}
	int phantoms = 0;
	for (int i = 0; i < 10; i++) {
		cs_synth_words(w, burst_n, 0, 0, 0, 0, 0, 80.0f, &seed);
		struct pss_hit h;
		struct cs_ident id;
		const int n0 = cs_decimate(w, burst_n, 0, g_x0), n1 = cs_decimate(w, burst_n, CS_DEC / 2, g_x1);
		pss_search(g_x0, n0, CS_SHIFTS_WIDE, &h);
		phantoms += cs_identify(g_x0, n0, g_x1, n1, h.cand[h.best], &id) != 0;
		if (watch_test(cases + i + 1, tests, bad + phantoms)) return bad + phantoms;
	}
	P("selftest: %d cells, %d wrong; noise only: %d phantoms of 10; per burst: search %lld ms, identify %lld ms\n",
	  cases, bad, phantoms, (long long)(search_us / cases / 1000), (long long)(ident_us / cases / 1000));
	return bad + phantoms + wide_selftest(w, cases + 10, tests, bad + phantoms);
}
