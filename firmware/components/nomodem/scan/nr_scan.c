/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* The 5G NR scan: every SSB frequency of a band (38.101-1 table 5.4.3.3-1), 8 raster groups of 1.2 MHz per tuning. 22
 * captures shifted through the SSB's 20 ms look for the PSS at all of them (wide.h); each hit is captured whole and decoded (nr.c), then the cell's
 * SIB1 looked for: who runs it (nr_si.c). Receive only. */
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_timer.h"

#include <esp_sdr/esp_sdr.h>
#include <esp_sdr/esp_sdr_rx.h>

#include "nr_dl.h"
#include "scan.h"
#include "watch.h"
#include "sdr_os.h"
#include "wide.h"

#define P sdr_console_printf

enum { bursts = 22, groups = 8, hits_max = 16, block_n = 1024, cyc_per_raw = 15 };
static const uint64_t cyc_ms = 240000U;
static const float pss_min = 0.12f, pss_look = 0.09f;	/* between the samples, and at one: noise passes at 1 point in 1000 of a capture; a block whose MIB can be read has 0.2 and more */
static const float sss_only = 0.25f, sss_twice = 0.12f;	/* a cell without MIB: once, or twice the same one of 336; false ones <= 0.1 on the PC */

/* Bands (partly) in reach: SSB subcarriers / 15 kHz, first and last GSCN, step. n1, n65 and n2 lie in n66 and n25. */
static const struct { uint8_t band, u, step; uint16_t first, last; } bands[] = {
	{3, 1, 1, 4600, 4693}, {39, 2, 1, 4712, 4789}, {25, 1, 1, 4829, 4981}, {70, 1, 1, 4993, 5044},
	{34, 2, 1, 5036, 5050}, {1, 1, 1, 5279, 5419}, {66, 1, 1, 5279, 5494}, {40, 2, 1, 5762, 5989},
	{30, 1, 1, 5879, 5893}, {41, 1, 3, 6246, 6717}, {41, 2, 3, 6252, 6714}, {38, 2, 1, 6437, 6538},
	{7, 1, 1, 6554, 6718},
};

struct hit {
	int32_t khz;
	int nid2;
	float metric, hz;
	uint64_t t;	/* the PSS's start (cycles) */
};
enum { found_max = 32 };
static struct nr_found *g_found;	/* [found_max], for good; NULL: no memory */
static int g_n;
static bool g_quiet;	/* the meter: decode() again and again */
static int g_missed;	/* tunings of which a part could not be listened to */
static void *g_si_work;	/* NR_SI_WORK, during a scan; NULL: no memory (no PSRAM): no names */
unsigned nr_scan_news;
bool nr_scan_naming;
int nr_scan_part = -1;
int32_t nr_scan_near = 50;

static int32_t gscn_khz(int g)
{
	const int n = (g + 1) / 3;
	return 1200 * n + 50 * (3 + 2 * (g - 3 * n));
}

/* Into the list, best first; one entry per root, raster group and moment of the 20 ms (to 50 us). */
static int add_hit(struct hit *h, int n, struct hit x)
{
	int i = 0;
	while (i < n && !(h[i].nid2 == x.nid2 && labs(h[i].khz - x.khz) <= 300 &&
			  (x.t + 20U * cyc_ms + cyc_ms / 20U - h[i].t) % (20U * cyc_ms) < cyc_ms / 10U)) i++;
	if (i < n && h[i].metric >= x.metric) return n;
	if (i == n && n < hits_max) n++;
	else if (i == n && h[--i].metric >= x.metric) return n;
	for (; i > 0 && h[i - 1].metric < x.metric; i--) h[i] = h[i - 1];
	h[i] = x;
	return n;
}

/* The PSS on the points khz[0..n), within +-5 MHz of the LO, in one capture. tries: offsets, as nr_tries() says. */
static int search(const struct esp_sdr_rx_burst *b, uint64_t t0, int32_t lo, const int32_t *khz, int n, int u, int tries, struct hit *hits, int nhits)
{
	/* 30 kHz subcarriers: the piece of a point is twice as wide and its spectrum half as fine, so that the PSS looks the same in it. The capture's halves
	 * then overlap by a PSS; the second is moved to the end of the first, which is done with by then. */
	enum { half = WIDE_WORDS / 2, second = 7640 };
	const struct wide_mem *m = scan_wide();
	uint32_t *const x = scan_whole(b), kept[half - second];
	if (u == 2) memcpy(kept, x + second, sizeof(kept));
	for (int k = 0; k < u; k++) {
		uint32_t *part = x;
		if (k) {
			part = x + half - 16;	/* 16-byte aligned */
			memmove(part + half - second, x + half, (WIDE_WORDS - half - (half - second)) * sizeof(*x));
			memcpy(part, kept, sizeof(kept));
		}
		wide_spectrum(part, WIDE_WORDS / u);
		for (int i = 0; i < n; i++) {
			struct wide_hit h[3];
			if (wide_point(m, part, WIDE_WORDS / u, (float)(khz[i] - lo) * 1000.0f, tries, pss_look, NULL, h) == 0) continue;
			for (int r = 0; r < 3; r++)
				if (h[r].metric > pss_min) nhits = add_hit(hits, nhits, (struct hit){khz[i], r, h[r].metric, h[r].hz, t0 + (uint64_t)(h[r].at + k * second) * cyc_per_raw});
		}
	}
	return nhits;
}

/* Offsets to look at, 4.9 kHz apart (30 kHz subcarriers: 9.8): known just now to 2 ppm (5 kHz), known (two boards that warm up drift 4 ppm apart), unknown. */
static int nr_tries(int xtal, int u)
{
	return xtal == XTAL_UNKNOWN ? u == 1 ? 21 : 11 : scan_xtal_fresh ? u == 1 ? 2 : 1 : u == 1 ? 5 : 3;
}

/* All of the 20 ms from now on, at the tuned frequency lo. false: stop. */
static bool look(int32_t lo, const int32_t *khz, int n, int u, int tries, struct hit *hits, int *nhits)
{
	const uint64_t t = sdr_cycles64();
	uint32_t done = 0;
	*nhits = 0;
	for (int k = 0, fails = 0; k < bursts; k++) {
		struct esp_sdr_rx_burst b;
		uint64_t t0;
		const uint32_t was = done;
		if (watch_alive()) return scan_narrow(), false;
		if (scan_capture(ESP_SDR_RATE_16MSPS, scan_next_phase(t, &done, bursts, cyc_ms * 94U / 100U, 20), 20, 0, &b, &t0) != 0) {
			if (++fails <= 3) k--, done = was;	/* this phase again */
			else if (fails == 4) scan_missed++, g_missed++;
			continue;
		}
		*nhits = search(&b, t0, lo, khz, n, u, tries, hits, *nhits);
	}
	scan_narrow();
	return true;
}

static void *memory(size_t bytes)
{
	void *p = heap_caps_aligned_calloc(16, 1, bytes, MALLOC_CAP_SPIRAM);
	return p || bytes > 8192 ? p : calloc(1, bytes);
}

static bool found_ready(void)
{
	if (!g_found) g_found = memory(found_max * sizeof(*g_found));
	return g_found != NULL;
}

/* Who runs the cell: SIB1, sent anew every 20 ms by most (at least every 160), in one of two slots. Looks for up to some
 * seconds; the copies add up. The capture engine starts some microseconds late: learned at the first cell. */
static void read_name(struct nr_found *f)
{
	enum { looks = 24, looks_blind = 10, near_first = 800, near_later = 200 };
	static const float cyc_tick = 7.8125f;	/* 240 MHz / 30.72 MHz */
	static float late[2];
	static bool known[2];
	struct nr_si s = {.mem = {scan_work[0], scan_work[1]}, .work = g_si_work};
	if (!g_si_work || nr_si_plan(&s, f->khz, f->u, &f->c) != 0) return;
	f->tries++;
	if (scan_tune(s.lo_khz) != 0) return;
	const float cfo = f->hz * (float)s.lo_khz / (float)f->khz - (float)esp_sdr_get_lo_residual_hz();
	const bool wide = s.rate == ESP_SDR_RATE_40MSPS;
	const int both = !(wide && s.u == 1);	/* a capture holds both slots */
	const int lead = near_first + 200, slot_ticks = NR_SI_TICK / 1000 / s.u;
	const float fs = (float)esp_sdr_rx_rate_hz(s.rate) / NR_SI_TICK;
	const size_t count = (size_t)((float)((1 + both) * slot_ticks + 2 * lead) * fs);
	/* The even frame before the SSB, in this board's cycles; then every 20 ms of the cell's. */
	const uint64_t frame = f->t_pss - (uint64_t)((float)s.frame_ticks * cyc_tick) - (f->c.sfn % 2 ? 10U * cyc_ms : 0U);
	const uint64_t period = (uint64_t)((int64_t)(20U * cyc_ms) * (1000000000 + f->ppb) / 1000000000);
	uint8_t out[NR_BLOCK];
	int bytes = 0, good = 0;
	nr_scan_naming = true;
	for (int k = 0; k < looks && !good && (k < looks_blind || s.orders); k++) {
		const int first = s.slot + (both ? 0 : k % 2);
		struct esp_sdr_rx_span span;
		if (watch_scan_point(f->khz, NULL, g_n) || !watch_quiet()) break;
		uint64_t at = frame + (uint64_t)((float)(first * slot_ticks - lead) * cyc_tick);
		const uint64_t now = sdr_cycles64() + (ESP_SDR_RX_SPAN_LEAD_US / 1000U + 3U) * cyc_ms;
		if (at < now) at += (now - at + period - 1U) / period * period;
		const int64_t ahead = (int64_t)(at - sdr_cycles64()) / 240 - ESP_SDR_RX_SPAN_LEAD_US - 1000;
		if (ahead > 0) sdr_sleep_us((uint32_t)ahead);
		const int rc = esp_sdr_rx_capture_span_at(s.rate, count, at, 25000, &span);
		watch_loud();
		if (rc != 0) continue;
		const float start = (float)lead + (float)(int64_t)(at - span.t0) / cyc_tick + (known[wide] ? late[wide] : 0);
		for (int i = 0; i <= both && !good; i++) {
			float off = -1e9f;
			good = nr_si_slot(&s, &span, start + (float)(i * slot_ticks), known[wide] ? near_later : near_first, (first + i) % (10 * s.u), cfo, out, &bytes, &off);
			if (off > -1e8f && !known[wide]) late[wide] = off, known[wide] = true;
		}
	}
	nr_scan_naming = false;
	if (good && nr_si_read(out, bytes, &f->si) == 0) f->sib1 = true, nr_scan_news++;
	if (g_quiet) return;
	if (!f->sib1) P("nr: PCI %d: no SIB1 (%d slots with pilots, %d orders%s)\n", f->c.pci, s.seen, s.orders, good ? ", not understood" : "");
	else {
		P("nr: PCI %d: networks", f->c.pci);
		for (int i = 0; i < f->si.nplmn && i < NR_SI_PLMN; i++) P(" %03d-%0*d", f->si.plmn[i].mcc, f->si.plmn[i].mnc_digits, f->si.plmn[i].mnc);
		P(", TAC %lu, cell %llu%s\n", (unsigned long)f->si.tac, (unsigned long long)f->si.cell_id, f->si.reserved ? ", reserved" : "");
	}
}

/* The whole block of a hit, up to 4 periods: into g_found unless known. near_us: how far off h->t may be (0: some 100 us); h->hz is right to 1 to 2 ppm, so
 * that it grows with the time since then. */
static void decode(const struct hit *h, int band, int u, int near_us)
{
	struct nr_found f = {.khz = h->khz, .band = band, .u = u};
	bool twice = false;	/* f.c.pci was seen in two looks */
	/* The cell's clock against this board's: a search takes seconds, 20 ppm of them are 100 us. */
	const int32_t ppb = esp_sdr_get_freq_corr_ppb() - (int32_t)lroundf(h->hz * 1e6f / (float)h->khz);
	if (scan_tune(h->khz) != 0) return;
	for (int k = 0, away = 0; k < 4 && !f.c.mib && away < 2; k++) {	/* noise does not come back at the same moment: two looks for most hits */
		enum { lead = 5600 };	/* the PSS 350 us into the capture */
		struct esp_sdr_rx_burst b;
		struct nr_cell c;
		uint64_t t0;
		if (scan_capture(ESP_SDR_RATE_16MSPS, h->t - lead * cyc_per_raw, 20, ppb, &b, &t0) != 0) continue;
		const int near = near_us ? near_us + (int)((t0 - h->t) / cyc_ms * 3 / 1000) : 0;
		if (!nr_ssb(b.words, (int)b.count, lead - NR_DEC / u, h->nid2, h->hz, u, near, scan_work, &c)) {
			away += c.at < 0;
			continue;
		}
		const bool same = f.c.sss > 0 && c.pci == f.c.pci;
		twice |= same && fminf(c.sss, f.c.sss) > sss_twice;
		if (c.mib || (c.sss > f.c.sss && (same || !twice))) f.c = c, f.t_pss = t0 + (uint64_t)c.at * cyc_per_raw, f.ppb = ppb;
	}
	if (!f.c.mib && f.c.sss < sss_only && !twice) return;
	/* The PSS alone is some 100 Hz off. The SSS follows it by two symbols; each starts with phase 0 at the RF (38.211 5.4), so that
	 * their turn tells the frequency itself, modulo 7 (14) kHz. */
	const float apart = 2192.0f / (15.36e6f * (float)u);
	const float x = f.c.turn + (float)((int64_t)f.khz * 2192 % (15360 * u)) / (float)(15360 * u);
	f.c.cfo_hz += h->hz + (x - roundf(x)) / apart;
	f.hz = f.c.cfo_hz + (float)esp_sdr_get_lo_residual_hz();
	for (int i = 0; i < g_n; i++) {	/* again, or another beam: the strongest stays */
		if (g_found[i].c.pci != f.c.pci || g_found[i].u != u || labs(g_found[i].khz - f.khz) > 300) continue;
		f.sib1 = g_found[i].sib1, f.si = g_found[i].si, f.tries = g_found[i].tries;
		const bool more = f.c.mib && !g_found[i].c.mib;
		if (g_found[i].c.signal_db < f.c.signal_db || more) g_found[i] = f, nr_scan_news += more;
		if (!g_quiet && f.c.mib && !f.sib1 && f.tries < 2) read_name(&g_found[i]);
		return;
	}
	if (g_n == found_max) {
		scan_missed++;
		return;
	}
	g_found[g_n++] = f;
	nr_scan_news++;
	if (!g_quiet) P("nr: cell at %ld.%02ld MHz PCI %d%s\n", (long)(f.khz / 1000), (long)(f.khz % 1000 / 10), f.c.pci,
	  f.c.mib ? "" : " (no MIB)");
	if (!g_quiet && f.c.mib) read_name(&g_found[g_n - 1]);
}

static void print(void)
{
	P("\n    SSB MHz  band  PCI  SCS  beam  signal (dB, relative)  SNR (dB)  offset (Hz)  MIB\n");
	for (int i = 0; i < g_n; i++) {
		const struct nr_found *f = &g_found[i];
		const struct nr_cell *c = &f->c;
		P("%7ld.%03ld  %4d %4d  %3d  %4d  %21.1f  %8.1f  %11.0f  ", (long)(f->khz / 1000), (long)(f->khz % 1000),
		  f->band, c->pci, 15 * f->u, c->mib ? c->ssb : -1, c->signal_db, c->snr_db, c->cfo_hz);
		if (c->mib) P("SFN %d, SIB1 %s, k_SSB %d, CORESET0 %d, SS0 %d%s", c->sfn, c->kssb > 23 ? "none" :
			      c->scs == 30 ? "30 kHz" : "15 kHz", c->kssb, c->coreset0, c->ss0, c->barred ? ", barred" : "");
		if (f->sib1) P(", network %03d-%0*d, TAC %lu", f->si.plmn[0].mcc, f->si.plmn[0].mnc_digits, f->si.plmn[0].mnc, (unsigned long)f->si.tac);
		if (!c->mib) P("none (weak?)");
		for (int j = 0; j < g_n; j++)	/* the capture at 16 MS/s folds a strong cell 48 MHz away onto a raster point */
			if (labs(g_found[j].khz - f->khz) == 48000 && g_found[j].c.pci == c->pci && g_found[j].c.signal_db > c->signal_db)
				P("; a copy of %ld MHz?", (long)(g_found[j].khz / 1000));
		P("\n");
	}
}

const struct nr_found *nr_scan_found(int *n)
{
	*n = g_n;
	return g_found;
}

int nr_scan_ranges(int band, int32_t (*to)[2], int max)
{
	int n = 0;
	for (size_t i = 0; i < sizeof(bands) / sizeof(bands[0]) && n < max; i++)
		if (band ? bands[i].band == band : bands[i].band != 1) to[n][0] = gscn_khz(bands[i].first), to[n++][1] = gscn_khz(bands[i].last);
	return n;
}

void nr_scan(int band, int32_t khz, int xtal)
{
	const int64_t start = esp_timer_get_time();
	int points = 0, done = 0, all = 0;
	int looks = 0;
	int64_t looking = 0;
	g_n = g_missed = 0;
	if (!found_ready()) {
		P("nr: no memory\n");
		scan_missed++;
		return;
	}
	g_si_work = memory(NR_SI_WORK);
	for (size_t i = 0; i < sizeof(bands) / sizeof(bands[0]) && !khz; i++)
		if (band ? bands[i].band == band : bands[i].band != 1) all += (bands[i].last - bands[i].first) / bands[i].step + 1;
	if (xtal == XTAL_UNKNOWN) P("nr: the crystal is not measured yet: 5 x slower than after a `scan` that finds an LTE cell\n");
	pss_refs(true);
	if (!scan_wide_begin(true)) {
		scan_missed++;
		goto out;
	}
	for (size_t i = 0; i < sizeof(bands) / sizeof(bands[0]); i++) {
		const int u = bands[i].u;
		int g = bands[i].first;
		if (band ? bands[i].band != band : khz ? labs(gscn_khz(g) - khz) > 200000 : bands[i].band == 1) continue;
		if (khz && (done & u)) continue;	/* in a band above already */
		while (g <= bands[i].last) {
			int32_t p[3 * groups];
			int n = 0;
			for (; g <= bands[i].last && n < 3 * groups; g += bands[i].step) {
				const int32_t f = gscn_khz(g);
				if (khz && labs(f - khz) > nr_scan_near) continue;
				if (n && f - p[0] >= 1200 * groups - 100) break;
				p[n++] = f;
			}
			if (!n) break;
			done |= u;
			const int32_t lo = (p[0] + p[n - 1]) / 2;
			nr_scan_part = all ? 1000 * points / all : -1;
			if (watch_scan_point(lo, NULL, g_n)) goto out;
			if (scan_tune(lo) != 0) {
				scan_missed++;
				continue;
			}
			points += n;
			struct hit hits[hits_max];
			int nhits;
			if (!look(lo, p, n, u, nr_tries(xtal, u), hits, &nhits)) goto out;
			const int64_t from_us = esp_timer_get_time();
			for (int k = 0; k < nhits; k++) decode(&hits[k], bands[i].band, u, 4);
			looks += nhits, looking += esp_timer_get_time() - from_us;
		}
	}
out:
	print();
	P("nr: %d points, %d cells, %.0f s; %d closer looks: %.0f s\n", points, g_n, (double)(esp_timer_get_time() - start) / 1e6, looks, (double)looking / 1e6);
	if (g_missed) P("nr: %d tunings not searched completely: the radio returned no capture there\n", g_missed);
	pss_refs(false);
	free(g_si_work);
	g_si_work = NULL;
}

/* ---- the signal meter ---- */

/* The cell pci heard at the hit's place in time: its block decoded now, or NULL. */
static const struct nr_found *hear(const struct hit *h, int pci, int u)
{
	g_n = 0;
	decode(h, 0, u, 0);
	return g_n && g_found[0].c.pci == pci ? &g_found[0] : NULL;
}

/* Where in its 20 ms the cell's block lies: the search of nr_scan() on this one point. */
static const struct nr_found *find(int32_t khz, int pci, int u, int tries, struct hit *at)
{
	struct hit hits[hits_max];
	int nhits;
	if (scan_tune(khz) != 0 || watch_scan_point(khz, NULL, 0) || !look(khz, &khz, 1, u, tries, hits, &nhits)) return NULL;
	for (int k = 0; k < nhits; k++) {
		if (hits[k].nid2 != pci % 3) continue;
		const struct nr_found *f = hear(&hits[k], pci, u);
		if (f) return *at = hits[k], f;
	}
	return NULL;
}

void nr_lock(int32_t khz, int pci, int u, int xtal)
{
	enum { again_s = 20 };	/* the clocks drift apart: search again after this long, or after two misses */
	struct hit at = {0};
	int64_t found_us = 0;
	int misses = 2;
	if (!found_ready()) return;
	P("nr: meter at %ld.%03ld MHz, PCI %d; any key stops\n", (long)(khz / 1000), (long)(khz % 1000), pci);
	while (sdr_console_getc() >= 0) {
	}
	pss_refs(true);
	if (!scan_wide_begin(true)) return;
	g_quiet = true;
	for (int s = 0; s < 600 && sdr_console_getc() < 0; s++) {
		const int64_t t = esp_timer_get_time();
		const struct nr_found *f = NULL;
		if (misses < 2 && t - found_us < again_s * 1000000LL) f = hear(&at, pci, u);
		else if ((f = find(khz, pci, u, nr_tries(xtal, u), &at)) != NULL) found_us = t;
		misses = f ? 0 : misses + 1;
		if (f) P("nr: PCI %d signal %.1f dB SNR %.1f dB%s\n", pci, f->c.signal_db, f->c.snr_db, f->c.mib ? "" : " (no MIB)");
		else P("nr: PCI %d not heard\n", pci);
		const struct cell c = {.signal_db = f ? f->c.signal_db : 0.0f, .snr_db = f ? f->c.snr_db : 0.0f};
		if (watch_meter(f ? &c : NULL)) break;
		const int64_t left = 1000000 - (esp_timer_get_time() - t);
		if (left > 0) watch_rest((uint32_t)left);
	}
	pss_refs(false);
	g_quiet = false;
	g_n = 0;
}
