/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Who runs a 5G cell: SIB1 (38.331), the message every cell that phones may camp on repeats. From the MIB follow its control
 * channel (CORESET 0: any of the sizes of 38.213 tables 13-1 to 13-4, 15 and 30 kHz) and its slot (table 13-11); there the
 * order for SIB1 (PDCCH, DCI 1_0) and the block itself (PDSCH). Plain C, floats, no hurry: a slot is captured whole and read
 * afterwards. Receive only. nr_si_plan(), nr_si_slot() and nr_si_read() are also built on the PC. */
#ifndef NR_SI_H_
#define NR_SI_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <esp_sdr/esp_sdr_rx.h>

#include "cell_search.h"

#define NR_SI_TICK 30720000	/* all times: ticks of 30.72 MHz */
#define NR_SI_PLMN 6

struct nr_si_info {
	int nplmn;		/* the networks listed (at most NR_SI_PLMN are kept) */
	struct {
		int mcc, mnc, mnc_digits;
	} plmn[NR_SI_PLMN];
	bool has_tac, reserved;	/* reserved: for the operator's own use */
	uint32_t tac;
	uint64_t cell_id;	/* 36 bits */
};

struct nr_si {
	/* nr_si_plan(): */
	int pci, dmrs, u;	/* dmrs: the MIB's first pilot symbol; u: subcarriers / 15 kHz of the control channel and SIB1 */
	int prbs, symbols, first;	/* CORESET 0: blocks, symbols, the first symbol of the slot */
	int slot;		/* SIB1's slot from an even frame's start on (it may lie in the odd one); the next slot is as good */
	int32_t low_khz, lo_khz;	/* its lowest subcarrier; where to tune */
	enum esp_sdr_rate rate;
	int32_t frame_ticks;	/* the SSB's PSS (its useful part) in its frame */
	/* the caller's: */
	float *mem[2];		/* scan_work: fast memory, 3072 and 2048 complex values */
	void *work;		/* NR_SI_WORK bytes, 16-byte aligned, may be slow; zeroed before the first cell */
	/* over the looks: */
	int seen, orders;	/* slots with pilots of a control channel; with an order for SIB1 */
	int tbs, copies;	/* the block in the soft bits; copies: how many looks are in them */
};
#define NR_SI_WORK (384 * 1024)

/* 0, or -1: no SIB1 here, or a layout that is not used in reach. */
int nr_si_plan(struct nr_si *s, int32_t khz, int u, const struct nr_cell *c);
/* Ticks from a slot's start to the useful part of its symbol l. */
int nr_si_symbol(int u, int l);
/* Slot `slot` (of the frame's 10 u) of a capture at s->rate, tuned to s->lo_khz; the cell cfo_hz above it; at: where the slot
 * starts in it (ticks), known to +-near. 1: SIB1 is in out (*bytes long); 0: not yet. *late: how much later than `at` the slot
 * came, when a control channel was there (else unchanged). */
int nr_si_slot(struct nr_si *s, const struct esp_sdr_rx_span *span, float at, float near, int slot, float cfo_hz, uint8_t *out, int *bytes, float *late);
/* The message's networks, area and cell number. 0, or -1: not a SIB1. */
int nr_si_read(const uint8_t *b, int bytes, struct nr_si_info *o);
#endif
