/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* base.c on the PC: made-up neighbourhoods, learned and then watched. What must be seen is, and ordinary comings and goings are not
 * called odd. cc -Iinclude -I../../src tests/base_test.c scan/base.c -lm -o t && ./t */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "base.h"
#define CELLSCAN_DOT "-"
#include "cellscan_text.h"

static int bad, checks;
#define CHECK(c, ...) do { checks++; if (!(c)) { bad++; printf("FAILED line %d: %s ", __LINE__, #c); printf("" __VA_ARGS__); printf("\n"); } } while (0)
static double uni(void) { return (rand() + 0.5) / (RAND_MAX + 1.0); }
static double gauss(void) { return sqrt(-2 * log(uni())) * cos(6.283185307179586 * uni()); }

enum { GSM = CELLSCAN_F_GSM | CELLSCAN_F_MIB | CELLSCAN_F_SIB1, UMTS = CELLSCAN_F_UMTS | CELLSCAN_F_MIB | CELLSCAN_F_SIB1, LTE = CELLSCAN_F_MIB | CELLSCAN_F_SIB1, NR = LTE | CELLSCAN_F_NR };
static cellscan_cell_t cell(unsigned flags, int32_t khz, unsigned pci, int snr, unsigned mcc, unsigned mnc, unsigned area, unsigned id)
{
	return (cellscan_cell_t){.khz = khz, .signal_x10 = (int16_t)(10 * snr - 500), .snr_x10 = (int16_t)(10 * snr), .pci = (uint16_t)pci, .flags = (uint8_t)flags, .mnc_digits = mcc == 310 ? 3 : 2,
				 .mcc = (uint16_t)mcc, .mnc = (uint16_t)mnc, .tac = area, .cell_id = id, .tdd_config = -1, .tdd_ssp = -1};
}
static struct base_list box;
static struct base_run run;
static const int kinds[] = {CELLSCAN_KIND_GSM, CELLSCAN_KIND_UMTS, CELLSCAN_KIND_LTE, CELLSCAN_KIND_NR};

/* What the learning and the rounds search; everything, if not said otherwise. */
static struct base_cover cover[BASE_GENS];
static void cover_all(void) { memset(cover, 0, sizeof(cover)); for (int g = 0; g < BASE_GENS; g++) (void)base_cover_add(&cover[g], 600000, 2800000); }
static bool learn(const cellscan_cell_t *c, int n) { return base_learn(&box.base, cover, c, n); }
static bool whole = true;

/* A round: each kind by itself. */
static enum base_alert round_(const cellscan_cell_t *c, int n)
{
	enum base_alert a = BASE_SAME;
	for (int k = 0; k < 4; k++) {
		cellscan_cell_t mine[64];
		int m = 0;
		for (int i = 0; i < n; i++) if (base_kind(c[i].flags) == kinds[k]) mine[m++] = c[i];
		const enum base_alert b = base_check(&run, &box, kinds[k], &cover[base_gen(kinds[k])], whole, mine, m);
		if (b > a) a = b;
	}
	return a;
}
static cellscan_cell_t town[64];
static int ntown;
static void start(bool with_2g)
{
	memset(&box, 0, sizeof(box)), memset(&run, 0, sizeof(run));
	ntown = 0;
	if (with_2g) for (int i = 0; i < 3; i++) town[ntown++] = cell(GSM, 1850000 + 1000 * i, 10U + (unsigned)i, 20, 262, 1, 700, 5000U + (unsigned)i);
	for (int i = 0; i < 8; i++) town[ntown++] = cell(LTE, 1845000 + 20000 * (i % 4), 100U + (unsigned)i, 9 + 2 * i, 262, 1 + (unsigned)i % 3, 40U + (unsigned)i % 3, 90000U + 256U * (unsigned)i);
	for (int i = 0; i < 4; i++) town[ntown++] = cell(NR, 2110000 + 1000 * i, 300U + (unsigned)i, 15, 262, 2, 77, 70000U + (unsigned)i);
	learn(town, ntown), learn(town, ntown);
}
static unsigned why_of(const cellscan_cell_t *c) { for (int i = 0; i < (int)box.ncells; i++) if (base_same(&box.cells[i], c)) return box.cells[i].why; return 0; }
static enum base_alert with(cellscan_cell_t c, unsigned *w)
{
	town[ntown] = c;
	const enum base_alert a = round_(town, ntown + 1);
	*w = why_of(&c);
	return a;
}

/* Bands: only what both the learning and the round have searched is compared. */
static void bands(void)
{
	unsigned w;
	struct base_cover c = {0};
	CHECK(base_cover_add(&c, 1930000, 1990000) && base_cover_add(&c, 869200, 893800) && base_cover_add(&c, 1840000, 1880000) && c.n == 3 && c.r[0].lo == 8692 && c.r[2].hi == 19900);
	CHECK(base_cover_add(&c, 1880000, 1930000) && c.n == 2 && c.r[1].lo == 18400 && c.r[1].hi == 19900);
	CHECK(base_covers(&c, 869200) && base_covers(&c, 1990000) && !base_covers(&c, 1990100) && !base_covers(&c, 900000));
	for (int i = 0; i < 40; i++) (void)base_cover_add(&c, 100000 + 2000 * i, 101000 + 2000 * i);
	CHECK(c.n == BASE_RANGES && !base_cover_add(&c, 5000000, 5001000) && base_cover_add(&c, 100000, 6000000) && c.n == 1);

	/* learned without the 850 and 900 MHz bands: what a later version hears there is no news, it says nothing about before */
	cover_all();
	memset(&cover[0], 0, sizeof(cover[0])), (void)base_cover_add(&cover[0], 1840000, 1990000);
	start(false);
	const cellscan_cell_t low = cell(GSM, 935200, 7, 25, 262, 1, 999, 1), high = cell(GSM, 1860000, 7, 25, 262, 1, 999, 1);
	(void)base_cover_add(&cover[0], 869000, 960000);
	CHECK(with(low, &w) == BASE_SAME && !w && !box.ncells);
	CHECK(with(high, &w) == BASE_ODD && w & CELLSCAN_WHY_2G);
	/* learned with them: it is */
	start(false);
	CHECK(with(low, &w) == BASE_ODD && w & CELLSCAN_WHY_2G);
	/* a round (or a part of one: two radios may share a generation) that does not go there does not miss them */
	cover_all();
	start(true);
	town[0].khz = 935200, town[1].khz = 936200, town[2].khz = 937200;
	memset(&box, 0, sizeof(box)), memset(&run, 0, sizeof(run));
	CHECK(learn(town, ntown) && learn(town, ntown));
	memset(&cover[0], 0, sizeof(cover[0])), (void)base_cover_add(&cover[0], 1840000, 1990000);
	for (int i = 0; i < 4; i++) CHECK(round_(town + 3, ntown - 3) == BASE_SAME && !box.ncells && !box.lost);
	cover_all();
	CHECK(round_(town + 3, ntown - 3) == BASE_LOST);	/* all three of the 2G ones */
	/* two rounds of a learning must have searched the same */
	cover_all();
	memset(&box, 0, sizeof(box));
	CHECK(learn(town, ntown));
	memset(&cover[1], 0, sizeof(cover[1]));
	CHECK(!learn(town, ntown) && box.base.rounds == 1);
	cover_all();
}

/* A round that was not complete: what is new in it is new, what is missing is not gone. */
static void broken(void)
{
	unsigned w;
	start(true);
	whole = false;
	for (int i = 0; i < 6; i++) CHECK(round_(town, 2) == BASE_SAME && !box.ncells && !box.lost);
	for (int i = 0; i < 6; i++) CHECK(round_(NULL, 0) == BASE_SAME && !box.ncells && !box.lost);
	const cellscan_cell_t odd = cell(LTE, 1845000, 222, 15, 1, 1, 1, 1);
	CHECK(with(odd, &w) == BASE_ODD && w & CELLSCAN_WHY_TEST);
	/* one whole round without a tower and any number of broken ones: not gone; the second whole one: gone */
	start(true);
	whole = true;
	const cellscan_cell_t c = town[7];
	for (int i = 7; i < ntown - 1; i++) town[i] = town[i + 1];
	ntown--;
	CHECK(round_(town, ntown) == BASE_SAME && !box.ncells);
	whole = false;
	for (int i = 0; i < 5; i++) CHECK(round_(town, ntown) == BASE_SAME && !box.ncells);
	whole = true;
	CHECK(round_(town, ntown) == BASE_CHANGED && why_of(&c) == CELLSCAN_WHY_GONE);
	/* heard in a broken one: it is there */
	start(true);
	const cellscan_cell_t weak = cell(LTE, 1865000, 201, 4, 262, 2, 41, 111112);
	CHECK(with(weak, &w) == BASE_SAME && !w);
	whole = false;
	CHECK(round_(town, ntown) == BASE_SAME);
	whole = true;
	CHECK(with(weak, &w) == BASE_SAME && w == CELLSCAN_WHY_NEW);
	/* most of them missing, in broken rounds only: not lost; and lost ones that are back in a broken round are back */
	start(true);
	CHECK(round_(NULL, 0) == BASE_LOST && box.lost);
	whole = false;
	CHECK(round_(town, ntown) == BASE_SAME && !box.lost);
	whole = true;
}

int main(void)
{
	unsigned w;
	cover_all();
	/* nothing changes: silence */
	start(true);
	CHECK(box.base.n == ntown && box.base.rounds == 2 && base_count(&box.base, CELLSCAN_KIND_GSM) == 3 && base_count(&box.base, CELLSCAN_KIND_LTE) == 8);
	for (int i = 0; i < 5; i++) CHECK(round_(town, ntown) == BASE_SAME && !box.ncells);

	/* one more tower of a network that is here, in its area: a change, nothing odd; said once */
	const cellscan_cell_t more = cell(LTE, 1845000, 200, 15, 262, 1, 40, 111111);
	CHECK(with(more, &w) == BASE_CHANGED && w == CELLSCAN_WHY_NEW, "%x", w);
	CHECK(with(more, &w) == BASE_SAME && box.ncells == 1);
	base_accept(&run, &box, 0);
	CHECK(box.base.fresh && !box.ncells && with(more, &w) == BASE_SAME && !box.ncells);
	CHECK(round_(town, ntown) == BASE_SAME && round_(town, ntown) == BASE_SAME && !box.ncells);	/* and it may be gone again */
	/* a weak one must come twice, and is only listed */
	start(true);
	const cellscan_cell_t weak = cell(LTE, 1865000, 201, 4, 262, 2, 41, 111112);
	CHECK(with(weak, &w) == BASE_SAME && !box.ncells && with(weak, &w) == BASE_SAME && box.ncells == 1);
	start(true);
	CHECK(with(weak, &w) == BASE_SAME && round_(town, ntown) == BASE_SAME && with(weak, &w) == BASE_SAME && w == CELLSCAN_WHY_NEW);
	start(true);
	CHECK(with(weak, &w) == BASE_SAME);
	for (int i = 0; i < 4; i++) CHECK(round_(town, ntown) == BASE_SAME);
	CHECK(with(weak, &w) == BASE_SAME && !box.ncells);

	/* odd ones */
	start(false);
	CHECK(with(cell(GSM, 1860000, 7, 25, 262, 1, 999, 1), &w) == BASE_ODD && w & CELLSCAN_WHY_2G && w & CELLSCAN_WHY_ODD, "%x", w);
	CHECK(!strcmp(cellscan_reason(w, 0), "there was no 2G here before"));
	CHECK(with(cell(GSM, 1860000, 7, 25, 262, 1, 999, 1), &w) == BASE_SAME && box.ncells == 1 && box.cells[0].why & CELLSCAN_WHY_ODD);
	start(false);
	CHECK(with(cell(UMTS, 2112400, 400, 12, 262, 1, 1, 1), &w) == BASE_ODD && w & CELLSCAN_WHY_3G, "%x", w);
	start(false);
	CHECK(with(cell(GSM, 1860000, 7, 8, 262, 1, 999, 1), &w) == BASE_ODD, "%x", w);
	start(true);	/* 2G is usual here: one more of it is not odd by itself, but in a new area it is */
	CHECK(with(cell(GSM, 1861000, 7, 15, 262, 1, 700, 1), &w) == BASE_CHANGED && !(w & CELLSCAN_WHY_ODD), "%x", w);
	start(true);
	CHECK(with(cell(GSM, 1861000, 7, 15, 262, 1, 12, 1), &w) == BASE_ODD && w & CELLSCAN_WHY_AREA, "%x", w);
	start(true);
	CHECK(with(cell(LTE, 1845000, 222, 15, 1, 1, 1, 1), &w) == BASE_ODD && w & CELLSCAN_WHY_TEST, "%x", w);
	start(true);
	CHECK(with(cell(LTE, 1845000, 222, 15, 208, 1, 1, 1), &w) == BASE_ODD && w & CELLSCAN_WHY_COUNTRY, "%x", w);
	start(true);
	CHECK(with(cell(LTE, 1845000, 222, 10, 262, 23, 1, 1), &w) == BASE_CHANGED && w == (CELLSCAN_WHY_NEW | CELLSCAN_WHY_NETWORK), "%x", w);
	start(true);	/* a known tower's frequency and code, another number; another area; its number elsewhere */
	cellscan_cell_t c = town[5];
	const int i5 = 5;
	c.cell_id++, town[i5] = c;
	CHECK(round_(town, ntown) == BASE_ODD && why_of(&c) & CELLSCAN_WHY_SWAPPED, "%x", why_of(&c));
	start(true);
	c = town[i5], c.tac++, town[i5] = c;
	CHECK(round_(town, ntown) == BASE_ODD && why_of(&c) & CELLSCAN_WHY_AREA, "%x", why_of(&c));
	start(true);
	c = town[i5], c.khz += 5000;
	CHECK(with(c, &w) == BASE_ODD && w & CELLSCAN_WHY_MOVED, "%x", w);
	start(true);	/* the loudest of all: more telling, not odd */
	CHECK(with(cell(LTE, 1845000, 223, 40, 262, 1, 40, 5), &w) == BASE_CHANGED && w == (CELLSCAN_WHY_NEW | CELLSCAN_WHY_LOUD), "%x", w);
	start(true);
	c = town[i5], c.signal_x10 = (int16_t)(c.signal_x10 + 250), town[i5] = c;
	CHECK(round_(town, ntown) == BASE_CHANGED && why_of(&c) == CELLSCAN_WHY_LOUD, "%x", why_of(&c));
	start(true);	/* a faint one needs more */
	CHECK(with(cell(LTE, 1845000, 222, 1, 262, 1, 99, 1), &w) == BASE_SAME && !w, "%x", w);

	/* a name read later than the learning is no news, unless it is a strange one */
	memset(&box, 0, sizeof(box)), memset(&run, 0, sizeof(run));
	c = cell(CELLSCAN_F_MIB, 1845000, 5, 10, 0, 0, 0, 0);
	const cellscan_cell_t c2 = cell(LTE, 1865000, 6, 10, 262, 1, 4, 5);
	town[0] = c, town[1] = c2;
	learn(town, 2), learn(town, 2);
	town[0] = cell(LTE, 1845000, 5, 10, 262, 1, 3, 99);
	CHECK(round_(town, 2) == BASE_SAME && box.base.cell[0].flags & CELLSCAN_F_SIB1 && box.base.cell[0].cell_id == 99);
	box.base.cell[0].flags &= ~CELLSCAN_F_SIB1;
	town[0] = cell(LTE, 1845000, 5, 10, 1, 1, 3, 99);
	CHECK(round_(town, 2) == BASE_ODD);

	/* gone: after two rounds, once, and back; only what was dependable */
	start(true);
	c = town[7];
	CHECK(c.snr_x10 >= 100);
	for (int i = 7; i < ntown - 1; i++) town[i] = town[i + 1];
	CHECK(round_(town, ntown - 1) == BASE_SAME && round_(town, ntown - 1) == BASE_CHANGED && why_of(&c) == CELLSCAN_WHY_GONE);
	CHECK(round_(town, ntown - 1) == BASE_SAME && box.ncells == 1);
	CHECK(with(c, &w) == BASE_SAME && !box.ncells);
	CHECK(round_(town, ntown - 1) == BASE_SAME && round_(town, ntown - 1) == BASE_CHANGED);
	const int nb = box.base.n;
	base_accept(&run, &box, 0);
	CHECK(box.base.n == nb - 1 && !box.ncells && round_(town, ntown - 1) == BASE_SAME && !box.ncells);

	/* carried away: one alert, not many; and back */
	start(true);
	cellscan_cell_t far[8];
	for (int i = 0; i < 8; i++) far[i] = cell(LTE, 1845000 + 20000 * (i % 4), 20U + (unsigned)i, 20, 262, 1 + (unsigned)i % 3, 900, 10000U + 256U * (unsigned)i);
	CHECK(round_(far, 8) == BASE_LOST && box.lost);
	CHECK(round_(far, 8) == BASE_SAME && box.lost);
	CHECK(round_(town, ntown) == BASE_SAME && !box.lost);

	/* where there was nothing at all */
	memset(&box, 0, sizeof(box)), memset(&run, 0, sizeof(run));
	learn(NULL, 0), learn(NULL, 0);
	CHECK(round_(NULL, 0) == BASE_SAME && !box.lost);
	c = cell(LTE, 1845000, 5, 12, 262, 1, 3, 99);
	CHECK(round_(&c, 1) == BASE_CHANGED && box.cells[0].why == CELLSCAN_WHY_NEW, "%x", box.cells[0].why);

	bands();
	broken();

	/* more than fits, and anything at all: no harm */
	for (int t = 0; t < 3000; t++) {
		if (t % 100 == 0) memset(&box, 0, sizeof(box)), memset(&run, 0, sizeof(run));
		static cellscan_cell_t many[64];
		const int n = rand() % 64;
		static const unsigned f[] = {GSM, UMTS, LTE, NR, CELLSCAN_F_MIB, CELLSCAN_F_NR, 0};
		for (int i = 0; i < n; i++) many[i] = cell(f[rand() % 7], 1840000 + 200 * (rand() % 300), (unsigned)rand() % 8, rand() % 40 - 5, rand() % 9 ? 262 : (unsigned)rand() % 1000, (unsigned)rand() % 4, (unsigned)rand() % 3, (unsigned)rand() % 50);
		if (t % 100 < 2) learn(many, n);
		else (void)round_(many, n);
		CHECK(box.ncells <= CELLSCAN_CELLS && box.base.n <= BASE_KNOWN && run.nwait <= BASE_WAIT);
		bool odd = true;	/* odd ones first */
		for (int i = 0; i < (int)box.ncells; i++) { const bool o = box.cells[i].why & CELLSCAN_WHY_ODD; CHECK(o <= odd && box.cells[i].why); odd = o; }
		if (box.ncells && t % 7 == 0) base_accept(&run, &box, rand() % (int)box.ncells);
	}

	/* a real place: levels move by 3 dB, weak ones come and go, names are not always read. 200 places, two rounds, then a day of 60. */
	int odds = 0, changes = 0, lost = 0;
	for (int place = 0; place < 200; place++) {
		static cellscan_cell_t air[40], got[40];
		int n = 0;
		memset(&box, 0, sizeof(box)), memset(&run, 0, sizeof(run));
		for (int i = 0; i < 36; i++) air[i] = cell(i < 4 && place % 2 ? GSM : i < 26 ? LTE : NR, 1840000 + 1000 * i, (unsigned)rand() % 500, (int)(-3 + 30 * uni() * uni()), 262, 1 + (unsigned)rand() % 3, 40U + (unsigned)rand() % 2, 256U * (unsigned)i + 7);
		for (int r = 0; r < 62; r++) {
			n = 0;
			for (int i = 0; i < 36; i++) {
				cellscan_cell_t k = air[i];
				const double db = 3 * gauss(), snr = k.snr_x10 / 10.0 + db;
				if (snr < 1 + gauss()) continue;
				k.snr_x10 = (int16_t)(10 * snr), k.signal_x10 = (int16_t)(k.signal_x10 + 10 * db);
				if (snr < 5 + gauss() || uni() < 0.03) k.flags &= ~CELLSCAN_F_SIB1, k.mcc = k.mnc = 0, k.tac = k.cell_id = 0;
				got[n++] = k;
			}
			if (r < 2) { learn(got, n); continue; }
			const enum base_alert a = round_(got, n);
			if (a == BASE_ODD && getenv("V")) printf("odd: %x at %d dB\n", box.cells[0].why, box.cells[0].snr_x10 / 10);
			if (a == BASE_LOST && getenv("V")) { int s_ = 0; for (int i = 0; i < box.base.n; i++) s_ += box.base.cell[i].seen > 1 && box.base.cell[i].snr >= 10; printf("lost: %x of %d sure ones\n", run.lost, s_); }
			odds += a == BASE_ODD, changes += a == BASE_CHANGED, lost += a == BASE_LOST;
		}
	}
	printf("an ordinary day (60 rounds), over 200 places: %.2f changes, %.3f odd ones, %.3f times lost\n", changes / 200.0, odds / 200.0, lost / 200.0);
	CHECK(odds <= 10 && lost <= 2 && changes < 200 * 3);	/* a false "odd" in 20 days, "lost" in 100 (in a place where every tower has an area code at random) */
	printf("%d checks, %d failed\n", checks, bad);
	return bad != 0;
}
