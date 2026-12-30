/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* "Watch for changes": the towers that are usual here (the baseline), learned over some rounds of the scans, and what is
 * not as usual in a later round: a new tower, a tower that is gone, and the things that are odd about a new one. Odd is what a tower that
 * is not a network's own often shows: 2G or 3G where there was none, an area code or a network never seen here, a known tower's number
 * in the wrong place. Networks do most of these too when they rebuild, so the word is "worth a look", not more.
 * Receive only, and only what towers tell everybody. Plain C, also built on the PC (tests/base_test.c). */
#ifndef BASE_H_
#define BASE_H_

#include <stdbool.h>
#include <stdint.h>

#include "cellscan_box.h"

#ifdef __cplusplus
extern "C" {
#endif

enum { BASE_ROUNDS = 2 /* to learn in */, BASE_WAIT = 16, BASE_KNOWN = 48 /* towers in the baseline */, BASE_RANGES = 12, BASE_GENS = 4 };
enum base_alert { BASE_SAME, BASE_CHANGED, BASE_LOST, BASE_ODD };	/* what is new since the last call, the most urgent */

/* Where one kind of cells was searched, in 100 kHz. Only what both the baseline and a round have searched is compared: the bands are the
 * user's choice, and a later version may reach others. */
struct base_cover {
	uint16_t n;
	struct { uint16_t lo, hi; } r[BASE_RANGES];
};
bool base_cover_add(struct base_cover *c, int32_t lo_khz, int32_t hi_khz);	/* false: no room; then that range counts as not searched */
bool base_covers(const struct base_cover *c, int32_t khz);

struct base_known {
	int32_t khz;
	uint32_t tac, cell_id;
	uint16_t mcc, mnc;	/* with F_SIB1; mnc bit 15: 3 digits */
	uint16_t pci;
	int8_t signal, snr;	/* dB */
	uint8_t flags;		/* CELLSCAN_F_* */
	uint8_t cell_id_hi;
	uint8_t seen;		/* in so many of the rounds */
	uint8_t band;
};
struct base {			/* stored as it is (NocSif's ltewatch.c): a change of the layout needs another version there */
	uint8_t n;		/* cells; 0 with rounds: nothing is on the air here */
	uint8_t rounds;		/* it was learned in; 0: there is no baseline */
	uint8_t kinds;		/* what was listened for: CELLSCAN_KIND_* */
	uint8_t lte_band, nr_band;	/* and where, CELLSCAN_BAND_* */
	uint8_t fresh;		/* it changed: to be stored */
	uint8_t pad[2];
	struct base_cover cover[BASE_GENS];	/* by base_gen() */
	struct base_known cell[BASE_KNOWN];
};
_Static_assert(sizeof(struct base_cover) == 50 && sizeof(struct base_known) == 24 && sizeof(struct base) == 208 + 48 * 24, "the stored layout");

struct base_list {		/* the baseline and what is not like it now: odd ones first, then the newest */
	struct base base;
	uint32_t ncells;
	cellscan_cell_t cells[CELLSCAN_CELLS];
	bool lost;		/* most of the baseline's cells are not heard now */
};

struct base_run {	/* the watching's memory; slow memory will do */
	uint8_t missed[BASE_KNOWN];		/* rounds in a row in which a known cell was not heard */
	cellscan_cell_t wait[BASE_WAIT];	/* new ones that are too weak to be sure of: they count once they are heard again */
	uint8_t waited[BASE_WAIT];		/* rounds since */
	int nwait;
	uint8_t lost;				/* CELLSCAN_KIND_*: of these most are missing */
};

/* One complete round's cells (all kinds) into the baseline; the first one starts it anew. false: it searched elsewhere than the rounds before. */
bool base_learn(struct base *b, const struct base_cover cover[BASE_GENS], const cellscan_cell_t *c, int n);

/* One kind of cells was searched in `cover`: what is not as usual goes into x->cells. whole: all of it was; else a new cell counts, but
 * nothing is taken for gone. */
enum base_alert base_check(struct base_run *r, struct base_list *x, int kind, const struct base_cover *cover, bool whole, const cellscan_cell_t *c, int n);

/* "This is normal": change i becomes part of the baseline, or (a tower that is gone) leaves it. */
void base_accept(struct base_run *r, struct base_list *x, int i);

int base_kind(unsigned flags);					/* CELLSCAN_KIND_* of a cell */
int base_gen(int kind);						/* of one kind: 0 .. BASE_GENS - 1 */
bool base_same(const cellscan_cell_t *a, const cellscan_cell_t *b);	/* the same transmission: kind, frequency, code */
int base_count(const struct base *b, int kinds);

#ifdef __cplusplus
}
#endif
#endif
