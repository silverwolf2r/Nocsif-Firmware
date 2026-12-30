/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* phone_dsp.h */
#include <math.h>
#include <stddef.h>
#include <string.h>

#include "phone_dsp.h"

#define NONE 1e6f
/* Bands' uplinks within 1840 .. 2780 MHz where no tower sends: 2/25, 30; 2, 7; 1, 7. (In the USA towers send on 2500 .. 2570 too.) */
const struct phone_where phone_where[] = {
	{"USA", {{1850000, 1915000}, {2305000, 2315000}}},
	{"Canada, Latin Am.", {{1850000, 1910000}, {2500000, 2570000}}},
	{"rest of the world", {{1920000, 1980000}, {2500000, 2570000}}},
};
const int phone_nwhere = sizeof(phone_where) / sizeof(phone_where[0]);

int phone_guess(int mcc)
{
	if (mcc == 0 || (mcc >= 310 && mcc <= 316) || mcc == 330 || mcc == 332) return 0;
	return mcc != 724 && ((mcc >= 300 && mcc < 400) || (mcc >= 700 && mcc < 800)) ? 1 : 2;	/* Brazil has band 1 */
}

bool phone_uplink(int band, int32_t khz, int32_t width, struct phone_span *to)
{
	static const struct { uint8_t band; int32_t below; } pair[] = {{1, 190000}, {2, 80000}, {25, 80000}, {7, 120000}, {30, 45000}};
	for (unsigned i = 0; i < sizeof(pair) / sizeof(pair[0]); i++) {
		if (pair[i].band != band) continue;
		if (!width) width = 10000;
		to->from = khz - pair[i].below - width / 2, to->to = to->from + width;
		return true;
	}
	return false;
}

void phone_begin(struct phone *p, int where, const struct phone_seen *only)
{
	const struct phone_seen it = only ? *only : (struct phone_seen){0};	/* it may be one of p's */
	if (where != p->where) p->where = where, p->nseen = 0;
	memset(p, 0, offsetof(struct phone, carrier));
	for (int i = 0; i < PHONE_PIECES; i++) {
		p->from[i] = phone_where[where].piece[i].from, p->to[i] = phone_where[where].piece[i].to;
		if (only) {
			/* Enough around it to see what is usual there, so that it cannot be taken for a change of the radio's gain. One or two
			 * tunings instead of five: as many more readings for the needle. */
			enum { lowest = 1840000, highest = 2780000, least = 10000, slack = 1000 };
			const int32_t mid = (it.at.from + it.at.to) / 2, wide = (it.at.to - it.at.from) * 3 / 2, half = wide > least ? wide : least;
			p->from[i] = i ? 0 : mid - half < lowest ? lowest : mid - half, p->to[i] = i ? 0 : mid + half > highest ? highest : mid + half;
			p->only.from = it.at.from - (it.carrier ? 0 : slack), p->only.to = it.at.to + (it.carrier ? 0 : slack);
		}
		for (int c = 0; c < LIVE_W; c++) p->base[0][i][c] = p->base[1][i][c] = p->v[i][c] = NONE;
	}
}

void phone_piece(struct phone *p, int i, const struct live *l)
{
	for (int c = 0; c < LIVE_W; c++) p->v[i][c] = l->now[c] < 0 ? NONE : 10.0f * log10f(l->now[c] + 1e-3f);
}

/* The level that `part` per cent of the piece's columns are under (of v, or of what v has over base); NONE: nothing measured. */
static float percentile(const float *v, const float *base, int part)
{
	enum { lowest = -60, steps = 400 };	/* half dB */
	uint16_t many[steps] = {0};
	int n = 0, k = 0;
	for (int c = 0; c < LIVE_W; c++) {
		if (v[c] >= NONE || (base && base[c] >= NONE)) continue;
		const int at = (int)(((base ? v[c] - base[c] : v[c]) - (float)lowest) * 2.0f);
		many[at < 0 ? 0 : at >= steps ? steps - 1 : at]++, n++;
	}
	if (!n) return NONE;
	for (int sum = many[0]; sum * 100 < n * part; sum += many[k]) k++;
	return (float)k * 0.5f + (float)lowest + 0.25f;
}

struct thing { float db; int32_t khz; struct phone_span at; };
enum { THINGS = 16 };
/* What stands out over what is always there, the loudest at [0]: dB over one transform bin's noise, with its whole width counted. */
static int things(const struct phone *p, float all, float flat, struct thing *t)
{
	const float over = 6, edge = 3, bin_khz = 117;	/* a bin with its window */
	int many = 0;
	for (int i = 0; i < PHONE_PIECES; i++) {
		const float *v = p->v[i], *base = p->base[p->sweeps & 1][i], step = (float)(p->to[i] - p->from[i]) / (float)LIVE_W;
		const float ref = p->near ? flat : percentile(base, NULL, 50);
#define UP(c) (v[c] - (p->near ? flat : base[c]) - all)
		for (int c = 0; c < LIVE_W;) {
			if (v[c] >= NONE || (!p->near && base[c] >= NONE) || UP(c) < edge) { c++; continue; }
			float sum = 0, top = 0;
			int n = 0, last = c;
			const int first = c;
			for (; c < LIVE_W && (c - last) * step < 400; c++) {	/* narrow gaps do not part it */
				if (v[c] >= NONE || (!p->near && base[c] >= NONE) || UP(c) < edge) continue;
				if (UP(c) > top) top = UP(c);
				sum += powf(10.0f, (v[c] - ref) * 0.1f), n++, last = c;
			}
			const float width = (float)(last - first + 1) * step;
			const float db = 10.0f * log10f(sum / (float)n * (width > bin_khz ? width / bin_khz : 1));
			const struct thing it = {db, p->from[i] + (int32_t)((float)(first + last + 1) * 0.5f * step),
						 {p->from[i] + (int32_t)((float)first * step), p->from[i] + (int32_t)((float)(last + 1) * step)}};
			if (top < over || db <= 0 || (p->only.to && (it.khz < p->only.from || it.khz > p->only.to))) continue;
			if (many == THINGS && t[many - 1].db >= db) continue;	/* full: the faintest goes */
			int k = many < THINGS ? many++ : many - 1;
			for (; k > 0 && t[k - 1].db < db; k--) t[k] = t[k - 1];
			t[k] = it;
		}
#undef UP
	}
	return many;
}

static void remember(struct phone *p, const struct thing *t, int score, uint32_t ms)
{
	enum { apart = 1500, widest = 10000 /* kHz */ };
	const struct phone_span *c = NULL;
	struct phone_seen *s = NULL;
	for (int i = 0; i < p->ncarriers && !c; i++) if (t->khz >= p->carrier[i].from && t->khz <= p->carrier[i].to) c = &p->carrier[i];
	for (int i = 0; i < p->nseen && !s; i++) {
		struct phone_seen *q = &p->seen[i];
		const int32_t from = q->at.from < t->at.from ? q->at.from : t->at.from, to = q->at.to > t->at.to ? q->at.to : t->at.to;
		if (c ? q->carrier && q->at.from == c->from && q->at.to == c->to : !q->carrier && t->khz > q->at.from - apart && t->khz < q->at.to + apart && to - from <= widest) {
			s = q;
			if (!c) s->at.from = from, s->at.to = to;
		}
	}
	if (!s) {
		s = &p->seen[0];
		if (p->nseen < PHONE_SEEN) s = &p->seen[p->nseen++];
		else for (int i = 1; i < PHONE_SEEN; i++) if (ms - p->seen[i].ms > ms - s->ms) s = &p->seen[i];
		*s = (struct phone_seen){.at = c ? *c : t->at, .carrier = c != NULL, .ms = ms};
	}
	if (!s->score || ms - s->ms > 1500) s->score = (uint8_t)score;
	else s->score = (uint8_t)(score >= s->score ? (s->score + 3 * score + 2) / 4 : (15 * s->score + score) / 16);	/* up at once, down slowly */
	s->khz = t->khz, s->ms = ms;
	if (s->times < UINT16_MAX) s->times++;
}

static int within(int v, int least, int most) { return v < least ? least : v > most ? most : v; }
static int far_score(float db) { return within(5 + (int)((db - 6) * 55 / 44), 1, 60); }
static int near_score(float db) { return within(60 + (int)((db - 36) * 40 / 22), 50, 100); }	/* with less gain */

void phone_sweep(struct phone *p, int clipped, uint32_t ms)
{
	enum { back_ms = 6000, learn_ms = 2000, overdriven = 30 /* samples */ };
	struct thing t[THINGS];
	int score = 0, n = 0;
	float (*base)[LIVE_W] = p->base[p->sweeps & 1];
	/* What moves every place at once is the radio's gain, not a phone (the calmer piece says it: a phone can fill the other). */
	float all = NONE, flat = NONE;
	for (int i = 0; i < PHONE_PIECES; i++) {
		all = fminf(all, percentile(p->v[i], base[i], 50));
		flat = fminf(flat, percentile(p->v[i], NULL, 20));
	}
	if (all >= NONE || all < 0) all = 0;
	if (p->near) {
		/* With this gain only what is close shows: no need to know what is always there. The numbers: where the other gain ends is about
		 * 36 here. */
		n = things(p, 0, flat + 2, t);
		while (n && t[n - 1].db <= 28) n--;
		if (n) score = near_score(t[0].db), p->near_ms = ms;
		for (int i = 0; i < n; i++) remember(p, &t[i], near_score(t[i].db), ms);
		if (ms - p->near_ms > back_ms) p->near = false;
	} else if (p->learnt < PHONE_LEARN) {
		/* Sweeps of one place are quick: they, too, must take long enough that a phone pauses meanwhile. */
		if (p->learnt >= PHONE_LEARN - 2 || !p->learnt || ms - p->learn_ms >= learn_ms / PHONE_LEARN) p->learnt++, p->learn_ms = ms;
		const bool last = p->learnt > PHONE_LEARN - 2;
		for (int i = 0; i < PHONE_PIECES; i++)
			for (int c = 0; c < LIVE_W; c++) {
				base[i][c] = fminf(base[i][c], p->v[i][c]);	/* the least: a phone comes and goes */
				if (last && base[i][c] < NONE) base[i][c] += 1.0f;	/* which is less than usual */
			}
	} else {
		n = things(p, all, 0, t);
		if (n) score = far_score(t[0].db);
		for (int i = 0; i < n; i++) remember(p, &t[i], far_score(t[i].db), ms);
		const float s = ms - p->last_ms < 1000 ? (float)(ms - p->last_ms) * 1e-3f : 1.0f;
		const float rise = 0.1f * 2 * s;	/* 0.1 dB a second: a phone may send for minutes on end; each `base` has every other sweep */
		for (int i = 0; i < PHONE_PIECES; i++)
			for (int c = 0; c < LIVE_W; c++) {
				float *b = &base[i][c];
				const float v = p->v[i][c];
				if (v >= NONE) continue;
				if (*b >= NONE) *b = v;
				else if (v < *b) *b += 0.3f * (v - *b);
				else *b += fminf(rise, 0.3f * (v - *b));
			}
	}
	if (clipped > overdriven && !p->near && p->learnt >= PHONE_LEARN) p->near = true, p->near_ms = ms, score = score ? 60 : 0;
	p->sweeps++, p->last_ms = ms;
	p->score = score, p->khz = n ? t[0].khz : 0;
	for (int i = 0; i < p->nseen;) if (ms - p->seen[i].ms > PHONE_KEEP_MS) p->seen[i] = p->seen[--p->nseen]; else i++;
}
