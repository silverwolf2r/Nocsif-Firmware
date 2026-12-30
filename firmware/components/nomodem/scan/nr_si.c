/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* nr_si.h. 38.211 5.3, 7.3, 7.4.1; 38.212 7.2, 7.3; 38.213 13; 38.214 5.1. */
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "srsran.h"

#include "nr_code.h"
#include "nr_dl.h"
#include "nr_si.h"

static const float two_pi = 6.28318530718f;
enum { prb_max = 96, tone_max = 12 * prb_max, fft_max = 2048, taps = 8, phases = 128, soft_max = 52 * 384, block_max = 3824 / 8 + 2,
       cce_max = 48, ldpc_room = 112 * 1024 };
struct cx { float re, im; };

/* What lies in s->work. */
struct work {
	struct cx grid[14][tone_max];	/* the slot's tones from CORESET 0's lowest on */
	struct cx h[4][tone_max];	/* the channel at up to 4 pilot symbols */
	float sure[prb_max];		/* 1 / noise */
	float soft[soft_max];
	float seq[2 * tone_max];
	int8_t ldpc[ldpc_room] __attribute__((aligned(16)));
	struct cx turn[fft_max / 2];	/* the transform's factors */
	float taps[phases][taps];	/* the resampler's */
	bool ready;
};
_Static_assert(sizeof(struct work) <= NR_SI_WORK, "nr_si.h: NR_SI_WORK");

/* ---- where (38.213 13) ---- */

int nr_si_symbol(int u, int l)
{
	/* 38.211 5.3.1: a prefix of 144 / u ticks, 16 more at the start of each half millisecond. */
	return u == 1 ? 160 + l * (2048 + 144) + (l >= 7 ? 16 : 0) : 88 + l * (1024 + 72);
}

int nr_si_plan(struct nr_si *s, int32_t khz, int u, const struct nr_cell *c)
{
	/* {blocks, symbols, blocks below the SSB} of tables 13-1, 13-2 (SSB 15 kHz), 13-3, 13-4 (30 kHz); by the MIB's 15 or 30 kHz. */
	static const uint8_t table[2][2][16][3] = {
		{{{24, 2, 0}, {24, 2, 2}, {24, 2, 4}, {24, 3, 0}, {24, 3, 2}, {24, 3, 4}, {48, 1, 12}, {48, 1, 16}, {48, 2, 12}, {48, 2, 16},
		  {48, 3, 12}, {48, 3, 16}, {96, 1, 38}, {96, 2, 38}, {96, 3, 38}},
		 {{24, 2, 5}, {24, 2, 6}, {24, 2, 7}, {24, 2, 8}, {24, 3, 5}, {24, 3, 6}, {24, 3, 7}, {24, 3, 8}, {48, 1, 18}, {48, 1, 20},
		  {48, 2, 18}, {48, 2, 20}, {48, 3, 18}, {48, 3, 20}}},
		{{{48, 1, 2}, {48, 1, 6}, {48, 2, 2}, {48, 2, 6}, {48, 3, 2}, {48, 3, 6}, {96, 1, 28}, {96, 2, 28}, {96, 3, 28}},
		 {{24, 2, 0}, {24, 2, 1}, {24, 2, 2}, {24, 2, 3}, {24, 2, 4}, {24, 3, 0}, {24, 3, 1}, {24, 3, 2}, {24, 3, 3}, {24, 3, 4},
		  {48, 1, 12}, {48, 1, 14}, {48, 1, 16}, {48, 2, 12}, {48, 2, 14}, {48, 2, 16}}},
	};
	/* Table 13-11: the first SSB's slot (ms), slots per SSB x 2, the first symbol (3: behind the CORESET of the SSB before). */
	static const uint8_t when[16][3] = {{0, 2, 0}, {0, 1, 3}, {2, 2, 0}, {2, 1, 3}, {5, 2, 0}, {5, 1, 3}, {7, 2, 0}, {7, 1, 3},
					    {0, 4, 0}, {5, 4, 0}, {0, 2, 1}, {0, 2, 2}, {2, 2, 1}, {2, 2, 2}, {5, 2, 1}, {5, 2, 2}};
	if (!c->mib || c->kssb > 23 || c->coreset0 > 15 || c->ss0 > 15) return -1;
	const int wide = c->scs == 30;
	const uint8_t *t = table[u == 2][wide][c->coreset0], *w = when[c->ss0];
	if (!t[0]) return -1;
	s->pci = c->pci, s->dmrs = c->dmrs, s->u = 1 + wide;
	s->prbs = t[0], s->symbols = t[1];
	s->first = w[2] < 3 ? w[2] : c->ssb % 2 ? s->symbols : 0;
	s->slot = w[0] * s->u + c->ssb * w[1] / 2;
	/* The SSB's lowest subcarrier lies kssb x 15 kHz above the start of a block of the grid the CORESET is counted in. */
	s->low_khz = khz - 120 * 15 * u - 15 * c->kssb - 12 * 15 * s->u * t[2];
	s->lo_khz = s->low_khz + 6 * s->prbs * 15 * s->u;
	s->rate = s->prbs * s->u > 48 ? ESP_SDR_RATE_40MSPS : ESP_SDR_RATE_16MSPS;
	/* Blocks at symbols 2 and 8 of each slot (38.213 4.1, cases A and C: all bands in reach). */
	s->frame_ticks = c->half * (NR_SI_TICK / 200) + c->ssb / 2 * (NR_SI_TICK / 1000 / u) + nr_si_symbol(u, c->ssb % 2 ? 8 : 2);
	s->seen = s->orders = s->tbs = s->copies = 0;
	return 0;
}

/* ---- tones ---- */

static void prepare(struct work *w)
{
	if (w->ready) return;
	for (int i = 0; i < fft_max / 2; i++) {
		const float a = -two_pi * (float)i / fft_max;
		w->turn[i] = (struct cx){cosf(a), sinf(a)};
	}
	/* A windowed sinc: flat to 0.27 of the rate, images from 0.73 on away. */
	for (int p = 0; p < phases; p++) {
		float sum = 0;
		for (int k = 0; k < taps; k++) {
			const float x = (float)k - (taps / 2 - 1) - (float)p / phases, v = x / (taps / 2);
			const float sinc = fabsf(x) < 1e-4f ? 1.0f : sinf(two_pi / 2 * x) / (two_pi / 2 * x);
			w->taps[p][k] = fabsf(v) >= 1 ? 0 : sinc * (0.42f + 0.5f * cosf(two_pi / 2 * v) + 0.08f * cosf(two_pi * v));
			sum += w->taps[p][k];
		}
		for (int k = 0; k < taps; k++) w->taps[p][k] /= sum;
	}
	w->ready = true;
}

/* In place, n <= fft_max a power of two. */
static void fft(const struct work *w, struct cx *x, int n)
{
	for (int i = 1, j = 0; i < n; i++) {
		int bit = n >> 1;
		for (; j & bit; bit >>= 1) j ^= bit;
		j ^= bit;
		if (i < j) {
			const struct cx t = x[i];
			x[i] = x[j], x[j] = t;
		}
	}
	for (int len = 2; len <= n; len *= 2) {
		const int h = len / 2, step = fft_max / len;
		for (int k = 0; k < h; k++) {
			const float c = w->turn[k * step].re, d = w->turn[k * step].im;
			for (int i = k; i < n; i += len) {
				struct cx *a = x + i, *b = a + h;
				const float re = b->re * c - b->im * d, im = b->re * d + b->im * c;
				b->re = a->re - re, b->im = a->im - im;
				a->re += re, a->im += im;
			}
		}
	}
}

/* The words' mean: the receiver's own carrier. */
static struct cx mean(const struct esp_sdr_rx_span *span)
{
	float re = 0, im = 0;
	for (unsigned k = 0; k < span->segs; k++) {
		int32_t i = 0, q = 0;
		for (uint32_t j = 0; j < span->seg[k].count; j++) i += esp_sdr_rx_i(span->seg[k].words[j]), q += esp_sdr_rx_q(span->seg[k].words[j]);
		re += (float)i, im += (float)q;
	}
	return (struct cx){re / (float)span->count, im / (float)span->count};
}

struct look { struct nr_si *s; struct work *w; const struct esp_sdr_rx_span *span; struct cx dc; float at, cfo_hz; };

/* The tones of the slot's symbol l, the slot `more` ticks later than l->at. False: not in the capture. */
static bool tones(const struct look *k, int l, float more, struct cx *out)
{
	const struct nr_si *s = k->s;
	const float fs = (float)esp_sdr_rx_rate_hz(s->rate), rate = fs / NR_SI_TICK;
	const int n = (s->rate == ESP_SDR_RATE_40MSPS ? 2048 : 1024) / s->u, back = 36 / s->u, whole = 2048 / s->u;	/* back: into the prefix */
	const int useful = nr_si_symbol(s->u, l);
	const float from = (k->at + more + (float)(useful - back)) * rate, step = (float)(whole / n) * rate;
	const int first = (int)floorf(from) - (taps / 2 - 1), count = (int)((float)n * step) + taps + 2;
	struct cx *x = (struct cx *)s->mem[0], *y = (struct cx *)s->mem[1];
	if (first < 0 || (uint32_t)(first + count) > k->span->count) return false;
	int skip = first, have = 0;
	for (unsigned g = 0; g < k->span->segs && have < count; g++) {
		const int c = (int)k->span->seg[g].count;
		for (; skip < c && have < count; skip++, have++) {
			const uint32_t v = k->span->seg[g].words[skip];
			x[have] = (struct cx){(float)esp_sdr_rx_i(v) - k->dc.re, (float)esp_sdr_rx_q(v) - k->dc.im};
		}
		skip -= c;
		if (skip < 0) skip = 0;
	}
	/* To the grid, turned back by the offset: one turning over the whole capture. */
	const float w = -two_pi * k->cfo_hz / fs, a = fmodf(k->cfo_hz * (from / fs), 1.0f) * -two_pi;
	const float c = cosf(w * step), d = sinf(w * step);
	struct cx p = {cosf(a), sinf(a)};
	float pos = from - (float)first;	/* of the sample itself */
	for (int i = 0; i < n; i++, pos += step) {
		int at = (int)pos, ph = (int)((pos - (float)at) * phases + 0.5f);
		if (ph == phases) at++, ph = 0;
		const float *t = k->w->taps[ph];
		const struct cx *v = x + at - (taps / 2 - 1);
		float re = 0, im = 0;
		for (int j = 0; j < taps; j++) re += v[j].re * t[j], im += v[j].im * t[j];
		y[i] = (struct cx){re * p.re - im * p.im, re * p.im + im * p.re};
		const float q = p.re * c - p.im * d;
		p.im = p.re * d + p.im * c, p.re = q;
	}
	fft(k->w, y, n);
	/* Every symbol starts with phase 0 at the radio frequency (38.211 5.4), not at our oscillator's. */
	const float lo = (float)((int64_t)s->lo_khz * useful % 30720) / 30720.0f * two_pi;
	const int count_t = 12 * s->prbs;
	const float tw = two_pi * (float)back / (float)whole;	/* a tone, for the early start */
	struct cx r = {cosf(lo - tw * (float)(count_t / 2)), sinf(lo - tw * (float)(count_t / 2))};
	const float rc = cosf(tw), rs = sinf(tw);
	for (int i = 0; i < count_t; i++) {
		const struct cx v = y[(i - count_t / 2) & (n - 1)];
		out[i] = (struct cx){v.re * r.re - v.im * r.im, v.re * r.im + v.im * r.re};
		const float q = r.re * rc - r.im * rs;
		r.im = r.re * rs + r.im * rc, r.re = q;
	}
	return true;
}

static struct cx against(struct cx y, const float *v) { return (struct cx){y.re * v[0] + y.im * v[1], y.im * v[0] - y.re * v[1]}; }

/* ---- the control channel ---- */

/* CORESET 0's pilots in the tones y of the slot's symbol l against their sequence: how alike neighbours are (0..1), and by the turn
 * from one to the next how much later than expected the symbol came (ticks). */
static float pilots_there(const struct look *k, const struct cx *y, int slot, int l, float *late)
{
	const struct nr_si *s = k->s;
	srsran_sequence_state_t q;
	float re = 0, im = 0, all = 0;
	struct cx before = {0, 0};
	nr_pilot_sequence(&q, s->pci, slot, l, 0);
	srsran_sequence_state_gen_f(&q, 1.0f, k->w->seq, (uint32_t)(6 * s->prbs));
	for (int i = 0; i < 3 * s->prbs; i++) {
		const struct cx h = against(y[4 * i + 1], k->w->seq + 2 * i);
		re += h.re * before.re + h.im * before.im, im += h.im * before.re - h.re * before.im;
		all += h.re * h.re + h.im * h.im;
		before = h;
	}
	*late = -atan2f(im, re) / two_pi * (float)(2048 / s->u) / 4.0f;
	return sqrtf(re * re + im * im) / (all + 1e-9f);
}

struct order { int prb, prbs, mcs, rv, symbol, symbols, tbs, data; bool mixed, b; };

static unsigned take(const uint8_t **b, int n)
{
	unsigned v = 0;
	while (n--) v = v << 1 | *(*b)++;
	return v;
}

/* The pilots of the block: how many symbols; at[] (38.214 5.1.6.2, 38.211 table 7.4.1.1.2-3). */
static int block_pilots(const struct nr_si *s, const struct order *o, int at[4])
{
	int n = 0;
	if (o->b) {
		at[n++] = o->symbol;
		if (o->symbols == 7) at[n++] = o->symbol + 4;
		return n;
	}
	for (int l = o->symbol; l < o->symbol + o->symbols && n < 4; l++)
		if (nr_is_pilot(s->dmrs, o->symbol, o->symbols, l)) at[n++] = l;
	return n;
}

/* DCI 1_0 for SIB1 (38.212 7.3.1.2.1), its times from the default table A (38.214 table 5.1.2.1.1-2). */
static bool read_order(const struct nr_si *s, const uint8_t *p, int riv_bits, struct order *o)
{
	static const uint8_t time[16][3] = {{2, 12, 0}, {2, 10, 0}, {2, 9, 0}, {2, 7, 0}, {2, 5, 0}, {9, 4, 1}, {4, 4, 1}, {5, 7, 1},
					    {5, 2, 1}, {9, 2, 1}, {12, 2, 1}, {1, 13, 0}, {1, 6, 0}, {2, 4, 0}, {4, 7, 1}, {8, 4, 1}};
	const int n = s->prbs, riv = (int)take(&p, riv_bits), row = (int)take(&p, 4);
	*o = (struct order){.prbs = riv / n + 1, .prb = riv % n, .symbol = time[row][0], .symbols = time[row][1], .b = time[row][2]};
	if (o->prb + o->prbs > n) o->prbs = n - riv / n + 1, o->prb = n - 1 - riv % n;
	if (s->dmrs == 3) {
		if (row < 5) o->symbol++, o->symbols--;
		else if (row == 5) o->symbol = 10;
		else if (row == 6) o->symbol = 6;
	}
	o->mixed = take(&p, 1);
	o->mcs = (int)take(&p, 5);
	o->rv = (int)take(&p, 2);
	if (take(&p, 1)) return false;	/* other system information, in the same place */
	int at[4];
	const int np = block_pilots(s, o, at);
	/* Pilots take their symbol whole, but in a block of two symbols (38.214 5.1.6.2). */
	o->data = 12 * (o->symbols - np) + (o->b && o->symbols == 2 ? 6 : 0);	/* a block's tones */
	if (o->mcs > 9 || np == 0 || o->prbs < 1 || o->prb + o->prbs > n || !(np == 1 || o->symbols > 2)) return false;	/* SIB1 is sent as QPSK */
	o->tbs = nr_block_bits(o->mcs, o->prbs, o->data, 0);
	return o->tbs > 0;
}

/* The bundle of 6 REGs a CCE stands on (38.211 7.3.2.2): it covers 6 / symbols blocks over all symbols. */
static int bundle_of(const struct nr_si *s, int cce)
{
	const int all = s->prbs * s->symbols / 6, c = all / 2;
	return (cce % 2 * c + cce / 2 + s->pci) % all;
}

/* The channel at tone k of the bundle that starts at block `prb`, by its pilots z[symbol][pilot] over all symbols. */
static struct cx near_pilots(const struct cx (*z)[3 * 6], int symbols, int pilots, int k)
{
	enum { reach = 12 };
	struct cx h = {0, 0};
	float sum = 0;
	for (int i = 0; i < pilots; i++) {
		const int far = abs(4 * i + 1 - k);
		if (far > reach) continue;
		const float w = (float)(reach + 4 - far);
		for (int l = 0; l < symbols; l++) h.re += w * z[l][i].re, h.im += w * z[l][i].im, sum += w;
	}
	return (struct cx){h.re / sum, h.im / sum};
}

/* The order for SIB1 among the 7 places it may have (38.213 table 10.1-1): 16, 8 or 4 CCEs. The tones of the CORESET's symbols are
 * in the grid. */
static bool find_order(const struct look *k, int slot, struct order *o)
{
	const struct nr_si *s = k->s;
	struct work *w = k->w;
	const int cces = s->prbs * s->symbols / 6, wide = 6 / s->symbols, np = 3 * wide;	/* blocks, pilots of a bundle in a symbol */
	int riv_bits = 0;
	while (1 << riv_bits < s->prbs * (s->prbs + 1) / 2) riv_bits++;
	const int size = 28 + riv_bits;
	/* All soft bits first: a tone's two values at grid's place, over the pilots' ones. */
	struct cx *bits[3] = {w->h[0], w->h[1], w->h[2]};
	for (int l = 0; l < s->symbols; l++) {
		srsran_sequence_state_t q;
		nr_pilot_sequence(&q, s->pci, slot, s->first + l, 0);
		srsran_sequence_state_gen_f(&q, 1.0f, w->seq, (uint32_t)(6 * s->prbs));
		for (int i = 0; i < 3 * s->prbs; i++) bits[l][4 * i + 1] = against(w->grid[s->first + l][4 * i + 1], w->seq + 2 * i);
	}
	for (int b = 0; b < cces; b++) {
		struct cx z[3][3 * 6];
		float rest = 0, power = 0;
		for (int l = 0; l < s->symbols; l++)
			for (int i = 0; i < np; i++) z[l][i] = bits[l][12 * wide * b + 4 * i + 1];
		for (int i = 0; i < np; i++) {
			const struct cx h = near_pilots(z, s->symbols, np, 4 * i + 1);
			for (int l = 0; l < s->symbols; l++) {
				const float re = z[l][i].re - h.re, im = z[l][i].im - h.im;
				rest += re * re + im * im, power += h.re * h.re + h.im * h.im;
			}
		}
		const float sure = 1.0f / (rest + 0.01f * power + 1e-9f);
		for (int t = 0; t < 12 * wide; t++) {
			if (t % 4 == 1) continue;
			const struct cx h = near_pilots(z, s->symbols, np, t);
			for (int l = 0; l < s->symbols; l++) {
				const struct cx y = w->grid[s->first + l][12 * wide * b + t];
				bits[l][12 * wide * b + t] = (struct cx){(y.re * h.re + y.im * h.im) * sure, (y.im * h.re - y.re * h.im) * sure};
			}
		}
	}
	srsran_crc_t crc;
	srsran_crc_init(&crc, 0x1B2B117, 24);
	static const uint8_t tries[7][2] = {{16, 0}, {8, 0}, {8, 1}, {4, 0}, {4, 1}, {4, 2}, {4, 3}};
	for (int t = 0; t < 7; t++) {
		const int level = tries[t][0], most = level == 16 ? 1 : level == 8 ? 2 : 4, places = cces / level;
		if (!places) continue;	/* a small one has the same place more than once: no matter */
		const int from = level * (tries[t][1] * cces / (level * most) % places), sent = 108 * level;
		bool used[prb_max] = {false};
		for (int c = from; c < from + level; c++)
			for (int p = 0; p < wide; p++) used[wide * bundle_of(s, c) + p] = true;
		/* Along the frequency first, then the next symbol (38.211 7.3.2.5); unscrambled, and repeated bits added. */
		float *llr = (float *)s->mem[1], v[2];
		memset(llr, 0, 512 * sizeof(*llr));
		srsran_sequence_state_t q;
		srsran_sequence_state_init(&q, (uint32_t)s->pci);
		int e = sent < 512 ? 512 - sent : 0;	/* a short message lacks the first of the 512 */
		for (int l = 0; l < s->symbols; l++)
			for (int p = 0; p < s->prbs; p++) {
				if (!used[p]) continue;
				for (int i = 0; i < 12; i++) {
					if (i % 4 == 1) continue;
					srsran_sequence_state_gen_f(&q, 1.0f, v, 2);
					llr[nr_polar_index(e++)] += bits[l][12 * p + i].re * v[0];
					llr[nr_polar_index(e++)] += bits[l][12 * p + i].im * v[1];
				}
			}
		float sum = 0;
		for (int i = 0; i < 512; i++) sum += fabsf(llr[i]);
		int16_t *u = (int16_t *)(((uintptr_t)s->mem[0] + 15U) & ~(uintptr_t)15U);
		for (int i = 0; i < 512; i++) u[i] = (int16_t)fmaxf(fminf(llr[i] * 100.0f * 512 / (sum + 1e-9f), 3000.0f), -3000.0f);
		uint8_t b[24 + 80], *d = b + 24;
		memset(b, 1, 24);
		nr_polar_decode(u, size + 24, d);
		for (int i = 0; i < 16; i++) d[size + 8 + i] ^= 1;	/* the RNTI: 0xffff */
		const uint8_t *tail = d + size;
		if (srsran_crc_checksum(&crc, b, 24 + size) == take(&tail, 24)) return read_order(s, d, riv_bits, o);
	}
	return false;
}

/* ---- the block ---- */

/* The block a virtual one stands on (38.211 7.3.1.6): pairs, interleaved over two rows. */
static int real_prb(const struct nr_si *s, bool mixed, int v)
{
	const int pairs = s->prbs / 2, j = v / 2;
	return mixed && j < pairs - 1 ? 2 * (j % 2 * (pairs / 2) + j / 2) + v % 2 : v;
}

/* The soft bits of a slot's block onto those of the looks before. */
static bool add_block(const struct look *k, int slot, const struct order *o)
{
	struct nr_si *s = k->s;
	struct work *w = k->w;
	bool mine[prb_max] = {false};
	int at[4];
	const int np = block_pilots(s, o, at);
	const bool dense = o->b && o->symbols == 2;
	for (int v = o->prb; v < o->prb + o->prbs; v++) mine[real_prb(s, o->mixed, v)] = true;
	/* The channel: the mean over the pilots (every second tone) within a block to either side. */
	float rest[prb_max] = {0}, power = 0;
	for (int i = 0; i < np; i++) {
		enum { reach = 12 };
		srsran_sequence_state_t q;
		const struct cx *y = w->grid[at[i]];
		struct cx *z = (struct cx *)s->mem[0];
		nr_pilot_sequence(&q, s->pci, slot, at[i], 0);
		srsran_sequence_state_gen_f(&q, 1.0f, w->seq, (uint32_t)(12 * s->prbs));
		for (int j = 0; j < 6 * s->prbs; j++) z[j] = against(y[2 * j], w->seq + 2 * j);
		for (int p = 0; p < s->prbs; p++) {
			if (!mine[p]) continue;
			for (int t = 12 * p; t < 12 * p + 12; t++) {
				struct cx h = {0, 0};
				float sum = 0;
				for (int j = (t - reach + 1) / 2; j <= (t + reach) / 2; j++) {
					if (j < 0 || j >= 6 * s->prbs || !mine[j / 6]) continue;
					const float g = (float)(reach + 2 - abs(2 * j - t));
					h.re += g * z[j].re, h.im += g * z[j].im, sum += g;
				}
				h.re /= sum, h.im /= sum;
				w->h[i][t] = h;
				if (t % 2) continue;
				const float re = z[t / 2].re - h.re, im = z[t / 2].im - h.im;
				rest[p] += re * re + im * im, power += h.re * h.re + h.im * h.im;
			}
		}
	}
	power /= (float)(6 * o->prbs * np);
	for (int p = 0; p < s->prbs; p++) {	/* the noise, over a block and its neighbours */
		float sum = 0;
		int n = 0;
		for (int j = p - 1; j <= p + 1; j++) if (j >= 0 && j < s->prbs && mine[j]) sum += rest[j], n++;
		w->sure[p] = n ? 1.0f / (sum / (float)(6 * np * n) + 0.003f * power + 1e-9f) : 0;
	}
	struct nr_ldpc p;
	nr_ldpc_plan(o->tbs, &p);
	if (52 * p.z > soft_max) return false;
	if (s->tbs != o->tbs) memset(w->soft, 0, sizeof(w->soft)), s->copies = 0;
	s->tbs = o->tbs;
	/* 38.212 5.4.2: the ring of code bits without the filler; a tone's two bits come from the two halves of what is sent. */
	static const uint8_t start[4] = {0, 13, 25, 43};
	const int z = p.z, fill = 10 * z - p.k, gap = p.k - 2 * z, all = p.n - fill, half = o->data * o->prbs, from = start[o->rv] * z;
	int i = 0;
	srsran_sequence_state_t q;
	srsran_sequence_state_init(&q, (0xffffU << 15) + (uint32_t)s->pci);
	for (int l = o->symbol; l < o->symbol + o->symbols; l++) {
		int a = 0;	/* the pilot symbols around it */
		bool pilot = false;
		for (int j = 0; j < np; j++) pilot |= at[j] == l;
		if (pilot && !dense) continue;
		while (a < np - 1 && at[a + 1] <= l) a++;
		const bool between = a < np - 1 && at[a] < l;
		const float g = between ? (float)(l - at[a]) / (float)(at[a + 1] - at[a]) : 0;
		const struct cx *ha = w->h[a], *hb = w->h[between ? a + 1 : a];
		for (int v = o->prb; v < o->prb + o->prbs; v++) {
			const int prb = real_prb(s, o->mixed, v);
			float c[24];
			const int each = pilot ? 6 : 12;
			srsran_sequence_state_gen_f(&q, 1.0f, c, (uint32_t)(2 * each));
			for (int n = 0; n < each; n++, i++) {
				const int t = 12 * prb + (pilot ? 2 * n + 1 : n);
				const struct cx y = w->grid[l][t], h = {ha[t].re + g * (hb[t].re - ha[t].re), ha[t].im + g * (hb[t].im - ha[t].im)};
				const float b[2] = {(y.re * h.re + y.im * h.im) * w->sure[prb], (y.im * h.re - y.re * h.im) * w->sure[prb]};
				for (int j = 0; j < 2; j++) {
					const int e = ((from > gap ? from - fill : from) + i + j * half) % all;
					w->soft[2 * z + e + (e < gap ? 0 : fill)] += b[j] * c[2 * n + j];
				}
			}
		}
	}
	s->copies++;
	return true;
}

static int decode(struct nr_si *s, uint8_t *out)
{
	struct work *w = s->work;
	struct nr_ldpc p;
	nr_ldpc_plan(s->tbs, &p);
	const int n = 52 * p.z;
	float sum = 0;
	int came = 0, last = 0;
	for (int i = 2 * p.z; i < n; i++) if (w->soft[i] != 0) sum += fabsf(w->soft[i]), came++, last = i;
	if (!came) return 0;
	const float scale = 12.0f * (float)came / sum;
	int rows = last / p.z - 9;	/* no row beyond the last column that came */
	rows = rows > 42 ? 42 : rows < 4 ? 4 : rows;
	while (rows > 4 && nr_ldpc_bytes(&p, rows) > ldpc_room) rows--;
	memset(w->ldpc, 0, (size_t)n);
	for (int i = 2 * p.z; i < n; i++) w->ldpc[i] = (int8_t)fmaxf(-120, fminf(120, roundf(w->soft[i] * scale)));
	if (!nr_ldpc_decode(&p, w->ldpc, rows, 20, out)) return 0;
	/* 16 bits of checksum, looked at after each of 20 rounds: a hopeless block passes once in some thousand. One that is really decoded
	 * stays as it is in one more round. */
	uint8_t again[block_max];
	return nr_ldpc_decode(&p, w->ldpc, rows, 1, again) == 1 && !memcmp(out, again, (size_t)s->tbs / 8);
}

int nr_si_slot(struct nr_si *s, const struct esp_sdr_rx_span *span, float at, float near, int slot, float cfo_hz, uint8_t *out, int *bytes, float *late)
{
	struct work *w = s->work;
	struct look k = {.s = s, .w = w, .span = span, .dc = mean(span), .at = at, .cfo_hz = cfo_hz};
	const float step = 160.0f / (float)s->u;	/* the pilots tell the time within +-256 / u */
	float best = 0, when = 0;
	prepare(w);
	struct cx *y = w->grid[s->first];
	for (int i = 0; (float)i * step <= near; i++)
		for (int sign = i ? -1 : 1; sign <= 1; sign += 2) {
			float l;
			if (!tones(&k, s->first, (float)(sign * i) * step, y)) continue;
			const float m = pilots_there(&k, y, slot, s->first, &l);
			if (m > best) best = m, when = (float)(sign * i) * step + l;
		}
	/* Noise alone: 1 / sqrt(pilots) on the mean, the best of a dozen tries twice that. */
	if (best < 2.2f / sqrtf((float)(3 * s->prbs))) return 0;
	for (int i = 0; i < 2; i++) {	/* now from the right place */
		float l;
		if (!tones(&k, s->first, when, y)) return 0;
		(void)pilots_there(&k, y, slot, s->first, &l);
		if (fabsf(l) < 2) break;
		when += l;
	}
	k.at += when;
	s->seen++;
	for (int l = 0; l < s->symbols; l++) if (!tones(&k, s->first + l, 0, w->grid[s->first + l])) return 0;
	struct order o;
	if (!find_order(&k, slot, &o)) return 0;
	s->orders++;
	if (late) *late = when;
	for (int l = o.symbol; l < o.symbol + o.symbols; l++) if (!tones(&k, l, 0, w->grid[l])) return 0;
	if (!add_block(&k, slot, &o)) return 0;
	if (!decode(s, out)) {
		if (s->copies >= 8) s->tbs = 0;	/* the message changed meanwhile, or it is hopeless: anew */
		return 0;
	}
	*bytes = s->tbs / 8;
	return 1;
}

/* ---- the message (38.331; UPER) ---- */

struct in { const uint8_t *b; int at, end; bool bad; };

static uint64_t get(struct in *i, int n)
{
	uint64_t v = 0;
	for (; n; n--, i->at++) {
		if (i->at >= i->end) return i->bad = true, 0;
		v = v << 1 | (i->b[i->at / 8] >> (7 - i->at % 8) & 1);
	}
	return v;
}

/* The additions behind an extensible sequence (X.691 19.7 to 19.9). */
static void skip_additions(struct in *i)
{
	const int n = get(i, 1) ? 65 : (int)get(i, 6) + 1;	/* more than 64: never */
	if (n > 64) i->bad = true;
	const uint64_t there = i->bad ? 0 : get(i, n);
	for (int k = 0; k < n && !i->bad; k++) {
		if (!(there >> (n - 1 - k) & 1)) continue;
		int size = (int)get(i, 8);
		if (size & 0x80) size = size & 0x40 ? (i->bad = true, 0) : (size & 0x3f) << 8 | (int)get(i, 8);
		i->at += 8 * size;
	}
}

int nr_si_read(const uint8_t *b, int bytes, struct nr_si_info *o)
{
	struct in i = {.b = b, .end = 8 * bytes};
	memset(o, 0, sizeof(*o));
	if (get(&i, 2) != 1) return -1;	/* c1, systemInformationBlockType1 */
	const unsigned parts = (unsigned)get(&i, 11);	/* which optional parts there are; cellSelectionInfo first */
	if (parts >> 10 & 1) {
		const unsigned have = (unsigned)get(&i, 4);
		(void)get(&i, 6);		/* q-RxLevMin */
		if (have & 8) (void)get(&i, 3);	/* its offset */
		if (have & 4) (void)get(&i, 6);	/* q-RxLevMinSUL */
		if (have & 2) (void)get(&i, 5);	/* q-QualMin */
		if (have & 1) (void)get(&i, 3);
	}
	(void)get(&i, 2);	/* cellAccessRelatedInfo: additions (behind what is read here), cellReservedForOtherUse */
	const int groups = (int)get(&i, 4) + 1;
	int mcc = -1;
	for (int g = 0; g < groups && !i.bad; g++) {	/* PLMN-IdentityInfo */
		const bool more = get(&i, 1), tac = get(&i, 1), ranac = get(&i, 1);
		const int n = (int)get(&i, 4) + 1;
		for (int k = 0; k < n && !i.bad; k++) {
			if (get(&i, 1)) {
				mcc = 0;
				for (int d = 0; d < 3; d++) mcc = 10 * mcc + (int)get(&i, 4);
			}
			const int digits = 2 + (int)get(&i, 1);
			int mnc = 0;
			for (int d = 0; d < digits; d++) mnc = 10 * mnc + (int)get(&i, 4);
			if (mcc < 0 || mcc > 999 || mnc > 999) return -1;
			bool known = false;	/* the same network with a second area */
			for (int j = 0; j < o->nplmn && j < NR_SI_PLMN; j++) known |= o->plmn[j].mcc == mcc && o->plmn[j].mnc == mnc && o->plmn[j].mnc_digits == digits;
			if (known) continue;
			if (o->nplmn < NR_SI_PLMN) o->plmn[o->nplmn].mcc = mcc, o->plmn[o->nplmn].mnc = mnc, o->plmn[o->nplmn].mnc_digits = digits;
			o->nplmn++;
		}
		const uint32_t area = tac ? (uint32_t)get(&i, 24) : 0;
		if (ranac) (void)get(&i, 8);
		const uint64_t id = get(&i, 36);
		const bool reserved = !get(&i, 1);
		if (g == 0) o->has_tac = tac, o->tac = area, o->cell_id = id, o->reserved = reserved;
		if (more) skip_additions(&i);
	}
	return i.bad || !o->nplmn ? -1 : 0;
}
