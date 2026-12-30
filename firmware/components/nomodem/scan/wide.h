/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* The PSS at every raster point of a capture at once: the capture's spectrum is made one time, in its own memory, and a point is a piece of it. What
 * stands out is then looked at with the radio on that point (scan.c, nr_scan.c). Plain C, also built on the PC. */
#ifndef WIDE_H_
#define WIDE_H_

#include <stdbool.h>
#include <stdint.h>

#define WIDE_WORDS 16384
#define WIDE_REFS_BYTES (3 * 2048 * 4)
#define WIDE_WORK_BYTES (2 * 2048 * 4)
#define WIDE_OVER_BYTES (2048 * 4)

/* 16-byte aligned, internal RAM: the references, a piece and its product (48 bytes behind them are read, too), the thresholds. */
struct wide_mem {
	int16_t *refs, *work;
	uint32_t *over;
};

/* What to look for. LTE: points of 1 MHz. NR with 15 or 30 kHz subcarriers (u): of 2 or 4 MHz. */
enum wide_kind { WIDE_LTE, WIDE_NR };
void wide_refs(const struct wide_mem *m, enum wide_kind kind);

struct wide_hit {
	float metric, hz;	/* 0..1 as pss_cand's; the cell's frequency less the point's */
	int nid2, at;		/* the raw word where the PSS's useful part begins */
};

/* The spectrum of the raw words x[0..n), n = 16384 or 8192, in their place. */
void wide_spectrum(uint32_t *x, int n);
/* The best place of each root over `min` in such a spectrum, hz from the radio's frequency, looked for at `tries` offsets 4.9 kHz (n = 8192: 9.8 kHz) apart around
 * it. .metric: between the samples too, up to a third more. at: only a PSS that begins between these two raw words; NULL: anywhere. Returns how many roots. */
int wide_point(const struct wide_mem *m, const uint32_t *x, int n, float hz, int tries, float min, const int at[2], struct wide_hit hit[3]);

#endif
