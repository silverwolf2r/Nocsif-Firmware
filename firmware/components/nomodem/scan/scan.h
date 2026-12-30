/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* cell_scan: the scan (scan.c) and SIB1's fields (sib1.c). */
#ifndef SCAN_H_
#define SCAN_H_

#include <stdbool.h>
#include <stdint.h>

#include <esp_sdr/esp_sdr_rx.h>

#include "cell_search.h"
#include "nr_si.h"

struct sib1_info {
	int nplmn, band;
	struct {
		int mcc, mnc, mnc_digits;
	} plmn[6];
	unsigned tac, cell_id;
	bool barred, tdd;
	int tdd_config, tdd_ssp; /* TDD: UL/DL configuration 0..6 and special subframe pattern 0..8; else -1 */
};
int sib1_cell(const uint8_t *b, int size, struct sib1_info *out);

struct cell {
	int32_t khz;		/* the raster point */
	int pci, sf, band;
	enum cs_layout layout;
	float signal_db, snr_db, cfo_hz, sss;
	uint64_t t_pss;		/* cycle count at the PSS's useful part (subframe sf) */
	int nprb, ports, sfn;	/* nprb 0: no MIB */
	int32_t ppb;		/* the crystal value this cell gives (with a MIB) */
	bool xtal_ok;		/* ppb from the CRS sync (precise), not only the PSS */
	bool weak;		/* a weak SSS: kept only with a MIB */
	bool sib1;
	bool sib1_no_mem; /* 15/20 MHz: no memory for the decoder (no PSRAM) */
	struct sib1_info si;
};

#define SCAN_CELLS_MAX 64
#define SCAN_XTAL_MAX_PPB 25000 /* boards are about 10 ppm off; beyond 25 the raster point may be the wrong one */
/* Scan [lo, hi] kHz ranges at every raster point (100 kHz); the cells (by frequency) into out, their count. xtal: how well the crystal is known; a MIB tells it. */
enum { XTAL_UNKNOWN, XTAL_ROUGH /* +-2 ppm, by the LoRa chip */, XTAL_EXACT /* by a tower, once */ };
int scan_run(const int32_t (*ranges)[2], int nranges, int xtal, struct cell *out, int max);
extern bool scan_xtal_fresh;	/* measured just now: a search need not look as far for the cells' offsets */
/* Signal meter: a line per PSS round (about a second) for cell pci (-1: the strongest) at khz until a key comes. */
void scan_lock(int32_t khz, int pci, int shifts);
/* Synthetic cells through the search on the chip: wrong ones, time per burst. */
int scan_selftest(void);
/* Non-zero: the scan prints each burst (power, PSS per root), each SSS verdict and each MIB try (`diag`). */
extern int scan_diag;
/* Memory and the PHY worker. mem: SCAN_FLOATS of the caller's, aligned to 8 bytes, or NULL (the heap). 0 or -errno. */
#define SCAN_FLOATS (CS_PSS_FLOATS + 4 * 1024 + CS_PSS_REFS)
int scan_init(float *mem);
/* pss_init()'s w (CS_PSS_FLOATS) and 4 * 1024 floats: free between scans. */
extern float *scan_work[2];
int scan_tune(int32_t khz);
/* Counts the places that a search had to leave out: no capture, a stream that kept breaking, a full table, no memory. Whoever wants to know
 * whether a search was complete sets it to 0 before. */
extern unsigned scan_missed;
/* The search that takes a capture's 16 MHz at once (wide.h) needs scan_work and the PSS's references (pss_refs()): between scan_wide() and scan_narrow() they
 * are its own. scan_wide_begin(): once before, after pss_refs(); false: no memory. */
struct wide_mem;
bool scan_wide_begin(bool nr);
const struct wide_mem *scan_wide(void);
void scan_narrow(void);
/* When the next one of the phases 0 .. n - 1 not in *done begins, `apart` cycles apart, of something that comes every period_ms since t; marks it. */
uint64_t scan_next_phase(uint64_t t, uint32_t *done, int n, uint32_t apart, uint32_t period_ms);
/* A capture as wide_spectrum() wants it: *b, all of its bank. */
uint32_t *scan_whole(const struct esp_sdr_rx_burst *b);
/* A cell's band: what SIB1 says, else its frequency's. */
int scan_cell_band(const struct cell *c);
/* How far the present scan_run() is at khz, in kHz (watch.c). */
int32_t scan_lte_done(int32_t khz);
/* app_main.c: the kHz cell_scan_lte() (watch.h) covers. */
int32_t scan_lte_span(int band, int32_t khz);
/* A burst at the first at + k * period_ms at least 2 ms ahead, on a clock that runs ppb high; *t0: its start (cycles).
 * 0 or -errno. */
int scan_capture(enum esp_sdr_rate rate, uint64_t at, uint32_t period_ms, int32_t ppb, struct esp_sdr_rx_burst *b, uint64_t *t0);
/* The 5G NR cells of a band (0: every band in reach) or at khz (0: the band): SSB, PCI, MIB; printed. */
void nr_scan(int band, int32_t khz, int xtal);
int nr_scan_ranges(int band, int32_t (*to)[2], int max);	/* what nr_scan() covers, in kHz; how many */
extern int nr_scan_part;	/* how far the present one is, per mille; -1: not known */
extern int32_t nr_scan_near;	/* with khz: the SSB points this close to it count (kHz) */
/* Signal meter like scan_lock(), for the 5G cell pci whose SSB (u x 15 kHz subcarriers) is at khz. */
void nr_lock(int32_t khz, int pci, int u, int xtal);
/* What the last one found. */
struct nr_found {
	int32_t khz;		/* the SSB's centre */
	int band, u;		/* u: its subcarriers / 15 kHz */
	struct nr_cell c;
	uint64_t t_pss;		/* cycle count at c.at */
	int32_t ppb;		/* the cell's milliseconds are this much longer than the board's */
	float hz;		/* the cell's frequency less what the radio was asked for */
	bool sib1;		/* si is known: who runs it */
	uint8_t tries;		/* how often its SIB1 was looked for */
	struct nr_si_info si;
};
const struct nr_found *nr_scan_found(int *n);
extern unsigned nr_scan_news;	/* counts what became known: cells, names */
extern bool nr_scan_naming;	/* a cell's SIB1 is looked for just now */

/* The crystal: the strongest cell's offset measured again (4 subframes); 0 and *ppb, or -1 (no cell with a MIB). */
int scan_xtal_measure(const struct cell *cells, int n, int32_t *ppb, int *which);
void scan_print(const struct cell *c, int n);
#endif
