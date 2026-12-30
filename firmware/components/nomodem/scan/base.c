/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* base.h */
#include <string.h>

#include "base.h"

enum { NAMED = CELLSCAN_F_SIB1, GENS = CELLSCAN_F_NR | CELLSCAN_F_GSM | CELLSCAN_F_UMTS,
       KEPT = GENS | CELLSCAN_F_SIB1 | CELLSCAN_F_TDD | CELLSCAN_F_ADDON };
enum { clear_db = 7 /* over the noise: less comes and goes with the weather */, sure_db = 10 /* heard in every round, or something has changed */, louder_db = 20, loud_db = 18, odd_points = 3,
       gone_after = 2 /* rounds */, wait_rounds = 3, most_of = 60 /* per cent */ };

int base_kind(unsigned f)
{
	return f & CELLSCAN_F_GSM ? CELLSCAN_KIND_GSM : f & CELLSCAN_F_UMTS ? CELLSCAN_KIND_UMTS : f & CELLSCAN_F_NR ? CELLSCAN_KIND_NR : CELLSCAN_KIND_LTE;
}

int base_gen(int kind) { return kind == CELLSCAN_KIND_GSM ? 0 : kind == CELLSCAN_KIND_UMTS ? 1 : kind == CELLSCAN_KIND_NR ? 3 : 2; }

/* ---- where was searched ---- */

bool base_cover_add(struct base_cover *c, int32_t lo_khz, int32_t hi_khz)
{
	uint16_t lo = (uint16_t)(lo_khz / 100), hi = (uint16_t)((hi_khz + 99) / 100);
	for (int i = 0; i < c->n; i++) {	/* what touches becomes one */
		if (hi < c->r[i].lo || lo > c->r[i].hi) continue;
		if (c->r[i].lo < lo) lo = c->r[i].lo;
		if (c->r[i].hi > hi) hi = c->r[i].hi;
		c->r[i] = c->r[--c->n], i = -1;
	}
	if (c->n == BASE_RANGES) return false;
	int at = c->n++;	/* in order, so that the same search always gives the same */
	for (; at > 0 && c->r[at - 1].lo > lo; at--) c->r[at] = c->r[at - 1];
	c->r[at].lo = lo, c->r[at].hi = hi;
	return true;
}
bool base_covers(const struct base_cover *c, int32_t khz)
{
	for (int i = 0; i < c->n; i++) if (khz >= 100 * (int32_t)c->r[i].lo && khz <= 100 * (int32_t)c->r[i].hi) return true;
	return false;
}

/* The same place on the dial: a scan may take a cell for one a raster step away. */
static bool near(unsigned f, int32_t a, int32_t b)
{
	const int32_t d = a < b ? b - a : a - b;
	return d <= (f & CELLSCAN_F_NR ? 300 : f & CELLSCAN_F_GSM ? 0 : 100);
}
static bool match(unsigned f1, int32_t khz1, unsigned pci1, unsigned f2, int32_t khz2, unsigned pci2)
{
	return ((f1 ^ f2) & GENS) == 0 && pci1 == pci2 && near(f1, khz1, khz2);
}
bool base_same(const cellscan_cell_t *a, const cellscan_cell_t *b) { return match(a->flags, a->khz, a->pci, b->flags, b->khz, b->pci); }

static bool same_net(const struct base_known *k, const cellscan_cell_t *c) { return k->mcc == c->mcc && (k->mnc & 0x7FFF) == c->mnc; }
/* A tower's number is its own within its network; in 2G within its area. */
static bool same_id(const struct base_known *k, const cellscan_cell_t *c)
{
	return same_net(k, c) && k->cell_id == c->cell_id && k->cell_id_hi == c->cell_id_hi && (!(c->flags & CELLSCAN_F_GSM) || k->tac == c->tac);
}

/* Countries with more than one number. */
static unsigned land(unsigned mcc)
{
	return mcc >= 310 && mcc <= 316 ? 310 : mcc == 235 ? 234 : mcc == 405 || mcc == 406 ? 404 : mcc == 441 ? 440 : mcc == 461 ? 460 : mcc;
}

static int8_t db(int x10) { const int v = (x10 + (x10 < 0 ? -5 : 5)) / 10; return (int8_t)(v < -127 ? -127 : v > 127 ? 127 : v); }

static void name(struct base_known *k, const cellscan_cell_t *c)
{
	k->flags |= NAMED;
	k->mcc = c->mcc, k->mnc = (uint16_t)(c->mnc | (c->mnc_digits == 3 ? 0x8000 : 0));
	k->tac = c->tac, k->cell_id = c->cell_id, k->cell_id_hi = c->cell_id_hi;
}
static struct base_known known(const cellscan_cell_t *c)
{
	struct base_known k = {.khz = c->khz, .pci = c->pci, .signal = db(c->signal_x10), .snr = db(c->snr_x10), .flags = c->flags & KEPT & ~NAMED, .seen = 1, .band = c->band};
	if (c->flags & NAMED) name(&k, c);
	return k;
}

static int find(const struct base *b, const cellscan_cell_t *c)
{
	for (int i = 0; i < b->n; i++) if (match(b->cell[i].flags, b->cell[i].khz, b->cell[i].pci, c->flags, c->khz, c->pci)) return i;
	return -1;
}

/* Full: the least dependable makes room, if the new one is better. */
static int put(struct base *b, const struct base_known *k)
{
	int w = b->n;
	if (w < BASE_KNOWN) b->n++;
	else {
		w = 0;
		for (int i = 1; i < b->n; i++) if (b->cell[i].seen < b->cell[w].seen || (b->cell[i].seen == b->cell[w].seen && b->cell[i].snr < b->cell[w].snr)) w = i;
		if (b->cell[w].seen > k->seen || b->cell[w].snr >= k->snr) return -1;
	}
	b->cell[w] = *k;
	return w;
}

static bool same_cover(const struct base_cover *a, const struct base_cover *b)
{
	return a->n == b->n && memcmp(a->r, b->r, a->n * sizeof(a->r[0])) == 0;
}

bool base_learn(struct base *b, const struct base_cover cover[BASE_GENS], const cellscan_cell_t *c, int n)
{
	if (!b->rounds) b->n = 0, memcpy(b->cover, cover, sizeof(b->cover));
	for (int g = 0; g < BASE_GENS; g++) if (!same_cover(&b->cover[g], &cover[g])) return false;
	b->rounds++;
	for (int i = 0; i < n; i++, c++) {
		const int at = find(b, c);
		if (at < 0) {
			const struct base_known k = known(c);
			(void)put(b, &k);
			continue;
		}
		struct base_known *k = &b->cell[at];
		if (k->seen < b->rounds) k->seen++;
		if (db(c->signal_x10) > k->signal) k->signal = db(c->signal_x10);
		if (db(c->snr_x10) > k->snr) k->snr = db(c->snr_x10);
		if (c->flags & NAMED && !(k->flags & NAMED)) name(k, c);
	}
	return true;
}

int base_count(const struct base *b, int kinds)
{
	int n = 0;
	for (int i = 0; i < b->n; i++) n += (base_kind(b->cell[i].flags) & kinds) != 0;
	return n;
}

/* Every round of the learning had it, and clearly. */
static bool sure(const struct base *b, const struct base_known *k) { return k->seen >= b->rounds && b->rounds > 1 && k->snr >= sure_db; }

/* What is not as usual about a cell: CELLSCAN_WHY_*, 0: nothing. *at: its place in the baseline, -1: none. */
static unsigned why(const struct base *b, const cellscan_cell_t *c, int *at)
{
	const bool named = c->flags & NAMED;
	unsigned w = 0;
	int points = 0;
	bool first = named;	/* a name that is new for this place on the dial */
	*at = find(b, c);
	if (*at >= 0) {
		const struct base_known *k = &b->cell[*at];
		if (named && k->flags & NAMED) {
			if (!same_id(k, c)) w |= CELLSCAN_WHY_SWAPPED, points += 3;
			else if (k->tac != c->tac) w |= CELLSCAN_WHY_AREA, points += 3;
		}
		if (db(c->signal_x10) >= k->signal + louder_db) w |= CELLSCAN_WHY_LOUD, points++;
		first = named && (w & CELLSCAN_WHY_SWAPPED || !(k->flags & NAMED));
	} else w |= CELLSCAN_WHY_NEW, points++;

	const int kind = base_kind(c->flags);
	int loudest = -128;
	bool net = false, country = false, area = false, moved = false, areas = false, names = false;
	for (int i = 0; i < b->n; i++) {
		const struct base_known *k = &b->cell[i];
		if (base_kind(k->flags) == kind && k->signal > loudest) loudest = k->signal;
		if (!named || !(k->flags & NAMED)) continue;
		names = true, country |= land(k->mcc) == land(c->mcc);
		if (!same_net(k, c)) continue;
		net = true;
		if (base_kind(k->flags) != kind) continue;
		areas = true, area |= k->tac == c->tac;
		moved |= i != *at && same_id(k, c);
	}
	if (*at < 0) {
		if (kind == CELLSCAN_KIND_GSM && !base_count(b, kind)) w |= CELLSCAN_WHY_2G, points += 3;	/* the most telling: old and less safe, and phones still take it */
		if (kind == CELLSCAN_KIND_UMTS && !base_count(b, kind)) w |= CELLSCAN_WHY_3G, points += 2;
		if (loudest > -128 && db(c->signal_x10) > loudest && db(c->snr_x10) >= loud_db) w |= CELLSCAN_WHY_LOUD, points++;
		/* one tower may send the same 5G cell in two places */
		if (moved && kind != CELLSCAN_KIND_NR) w |= CELLSCAN_WHY_MOVED, points += 3;
	}
	if (first) {
		if (c->mcc == 1) w |= CELLSCAN_WHY_TEST, points += 3;
		else if (!country && names) w |= CELLSCAN_WHY_COUNTRY, points += 3;
		else if (!net && names && w) w |= CELLSCAN_WHY_NETWORK, points++;
		if (areas && !area && w) w |= CELLSCAN_WHY_AREA, points += 2;
	}
	if (!w) return 0;
	if (db(c->snr_x10) < sure_db) points--;	/* what is weak is far away, or was only just missed while learning */
	if (points >= odd_points) return w | CELLSCAN_WHY_ODD;
	/* More towers here than the baseline holds: the weak ones it had to leave out are no news. */
	if (b->n == BASE_KNOWN && w & CELLSCAN_WHY_NEW) {
		int least = 127;
		for (int i = 0; i < b->n; i++) if (b->cell[i].snr < least) least = b->cell[i].snr;
		if (db(c->snr_x10) < least + louder_db / 2) return 0;
	}
	return w;
}

/* ---- the list of changes ---- */

static int listed(const struct base_list *x, const cellscan_cell_t *c)
{
	for (int i = 0; i < (int)x->ncells; i++) if (base_same(&x->cells[i], c)) return i;
	return -1;
}
static void drop(struct base_list *x, int i)
{
	memmove(&x->cells[i], &x->cells[i + 1], (size_t)(--x->ncells - (uint32_t)i) * sizeof(x->cells[0]));
}
/* In front of its own sort. Full: the oldest one that is not odd goes, or the oldest. */
static void list(struct base_list *x, const cellscan_cell_t *c, unsigned w)
{
	cellscan_cell_t k = *c;
	int at = 0;
	k.why = (uint16_t)w;
	if (x->ncells == CELLSCAN_CELLS) {
		if (!(w & CELLSCAN_WHY_ODD) && x->cells[x->ncells - 1].why & CELLSCAN_WHY_ODD) return;
		drop(x, (int)x->ncells - 1);
	}
	while (!(w & CELLSCAN_WHY_ODD) && at < (int)x->ncells && x->cells[at].why & CELLSCAN_WHY_ODD) at++;
	memmove(&x->cells[at + 1], &x->cells[at], (size_t)(x->ncells++ - (uint32_t)at) * sizeof(k));
	x->cells[at] = k;
}

/* A new one that is not odd and not clear: true once it was heard before, some rounds ago at most. */
static bool again(struct base_run *r, const cellscan_cell_t *c)
{
	for (int i = 0; i < r->nwait; i++) {
		if (!base_same(&r->wait[i], c)) continue;
		if (!r->waited[i]) return false;	/* this very round */
		r->wait[i] = r->wait[--r->nwait], r->waited[i] = r->waited[r->nwait];
		return true;
	}
	if (r->nwait == BASE_WAIT) {
		int w = 0;
		for (int i = 1; i < r->nwait; i++) if (r->waited[i] > r->waited[w]) w = i;
		r->wait[w] = r->wait[--r->nwait], r->waited[w] = r->waited[r->nwait];
	}
	r->wait[r->nwait] = *c, r->waited[r->nwait++] = 0;
	return false;
}

static cellscan_cell_t gone(const struct base_known *k)
{
	return (cellscan_cell_t){.khz = k->khz, .signal_x10 = (int16_t)(10 * k->signal), .snr_x10 = (int16_t)(10 * k->snr), .pci = k->pci, .band = k->band, .flags = k->flags,
				 .mnc_digits = k->mnc >> 15 ? 3 : 2, .mcc = k->mcc, .mnc = k->mnc & 0x7FFF, .tac = k->tac, .cell_id = k->cell_id, .cell_id_hi = k->cell_id_hi,
				 .tdd_config = -1, .tdd_ssp = -1};
}

/* 2G and 3G: only the strongest cell of a frequency is read, so another one there hides it. */
static bool hidden(const struct base_known *k, const cellscan_cell_t *c, int n)
{
	if (!(k->flags & (CELLSCAN_F_GSM | CELLSCAN_F_UMTS))) return false;
	for (int i = 0; i < n; i++) if (((c[i].flags ^ k->flags) & GENS) == 0 && near(k->flags, k->khz, c[i].khz)) return true;
	return false;
}

enum base_alert base_check(struct base_run *r, struct base_list *x, int kind, const struct base_cover *cover, bool whole, const cellscan_cell_t *c, int n)
{
	struct base *b = &x->base;
	enum base_alert a = BASE_SAME;
	bool here[BASE_KNOWN] = {false};
	int all = 0, less = 0, every = 0, fewer = 0;
	for (int i = 0; i < n; i++) { const int at = find(b, &c[i]); if (at >= 0) here[at] = true; }
	for (int i = 0; i < b->n; i++) {
		const bool mine = base_kind(b->cell[i].flags) == kind;
		if (mine && (here[i] || hidden(&b->cell[i], c, n))) r->missed[i] = 0;
		else if (mine && whole && base_covers(cover, b->cell[i].khz) && r->missed[i] < 255) r->missed[i]++;
		if (!sure(b, &b->cell[i])) continue;
		every++, fewer += r->missed[i] != 0;
		if (mine) all++, less += r->missed[i] != 0;
	}
	/* The watch was carried away, or something drowns the towers out: then every cell here is a new one, and that is one alert, not twenty. */
	const uint8_t was = r->lost;
	const bool most = (less >= 3 && less * 100 >= all * most_of) || (every >= 4 && less && fewer * 100 >= every * most_of);
	if (most && whole) r->lost |= (uint8_t)kind;
	else if (!most) r->lost &= (uint8_t)~kind;
	x->lost = r->lost != 0;
	if (x->lost && !was) a = BASE_LOST;

	for (int i = 0; whole && i < r->nwait; i++) if (base_kind(r->wait[i].flags) == kind && base_covers(cover, r->wait[i].khz) && ++r->waited[i] > wait_rounds) r->wait[i] = r->wait[--r->nwait], r->waited[i] = r->waited[r->nwait], i--;
	for (int i = 0; i < n; i++) {
		int at;
		if (!base_covers(&b->cover[base_gen(kind)], c[i].khz)) continue;	/* nobody listened there while learning: what is usual is not known */
		const unsigned w = why(b, &c[i], &at);
		const int in = listed(x, &c[i]);
		if (!w) {
			if (at >= 0 && c[i].flags & NAMED && !(b->cell[at].flags & NAMED)) name(&b->cell[at], &c[i]), b->fresh = 1;	/* it was too weak to read while learning */
			if (in >= 0 && x->cells[in].why & CELLSCAN_WHY_GONE) drop(x, in);	/* there it is again */
			continue;	/* (what was odd about it for a while stays listed) */
		}
		const unsigned had = in >= 0 ? x->cells[in].why : 0;
		if (in < 0 && !(w & CELLSCAN_WHY_ODD) && db(c[i].snr_x10) < clear_db && !again(r, &c[i])) continue;
		if (in >= 0 && !(had & CELLSCAN_WHY_GONE)) {
			if (!(c[i].flags & NAMED) && x->cells[in].flags & NAMED) {	/* the same, only its name was not read now */
				x->cells[in].signal_x10 = c[i].signal_x10, x->cells[in].snr_x10 = c[i].snr_x10;
				continue;
			}
			if (!(w & CELLSCAN_WHY_ODD & ~had)) { x->cells[in] = c[i], x->cells[in].why = (uint16_t)(w | had); continue; }
		}
		if (in >= 0) drop(x, in);
		list(x, &c[i], w | (had & ~(unsigned)CELLSCAN_WHY_GONE));
		if (r->lost) continue;
		if (w & CELLSCAN_WHY_ODD) a = BASE_ODD;
		else if (a == BASE_SAME && db(c[i].snr_x10) >= clear_db) a = BASE_CHANGED;	/* a weak one is listed, but nobody is called for it */
	}
	for (int i = 0; i < b->n && !r->lost; i++) {
		if (base_kind(b->cell[i].flags) != kind || r->missed[i] < gone_after || !sure(b, &b->cell[i])) continue;
		const cellscan_cell_t k = gone(&b->cell[i]);
		if (listed(x, &k) >= 0) continue;
		list(x, &k, CELLSCAN_WHY_GONE);
		if (a == BASE_SAME) a = BASE_CHANGED;
	}
	return a;
}

void base_accept(struct base_run *r, struct base_list *x, int i)
{
	struct base *b = &x->base;
	if (i < 0 || i >= (int)x->ncells) return;
	const cellscan_cell_t c = x->cells[i];
	int at = find(b, &c);
	drop(x, i);
	if (c.why & CELLSCAN_WHY_GONE) {
		if (at < 0) return;
		b->n--;
		memmove(&b->cell[at], &b->cell[at + 1], (size_t)(b->n - at) * sizeof(b->cell[0]));
		memmove(&r->missed[at], &r->missed[at + 1], (size_t)(b->n - at));
		r->missed[b->n] = 0;
	} else {
		struct base_known k = known(&c);
		k.seen = 1;	/* it may come and go: only what every round of the learning had is ever "gone" */
		if (at >= 0) k.seen = b->cell[at].seen, b->cell[at] = k;
		else if ((at = put(b, &k)) < 0) {	/* a full baseline of better ones: the user's word counts more */
			b->n--;
			at = put(b, &k);
		}
		if (at >= 0) r->missed[at] = 0;
	}
	b->fresh = 1;
}
