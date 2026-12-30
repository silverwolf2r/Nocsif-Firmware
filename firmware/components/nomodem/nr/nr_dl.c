/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* 38.211 7.3 and 7.4.1, 38.212 7.2 and 7.3, 38.214 5.1. The tones come from nr_front.c. */
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "srsran.h"

#include "nr_code.h"
#include "nr_dl.h"
#include "nr_dl_priv.h"


/* 1 / v to 0.2 %: the chip has no division. */
static inline float one_over(float v)
{
	uint32_t b;
	memcpy(&b, &v, 4);
	b = 0x7ef311c7U - b;
	float y;
	memcpy(&y, &b, 4);
	y *= 2.0f - v * y;
	return y * (2.0f - v * y);
}

void nr_pilots_start(srsran_sequence_state_t *q, int id, int seed, int slot, int l, int skip)
{
	srsran_sequence_state_init(q, (uint32_t)(((uint64_t)(14 * slot + l + 1) * (uint64_t)(2 * id + 1) << 17) + 2U * (uint32_t)id + (uint32_t)seed) & 0x7fffffffU);
	srsran_sequence_state_advance(q, 2U * (uint32_t)skip);
}

void nr_pilots(const int16_t *y, const float *v, int step, int count, int reach, struct ch *h)
{
	struct cf raw[6 * NR_CORESET0_PRB];
	for (int i = 0; i < count; i++, y += 2 * step, v += 2)
		raw[i] = (struct cf){(float)y[0] * v[0] + (float)y[1] * v[1], (float)y[1] * v[0] - (float)y[0] * v[1]};
	static const float part[2 * 6 + 2] = {0, 1, 1 / 2.0f, 1 / 3.0f, 1 / 4.0f, 1 / 5.0f, 1 / 6.0f, 1 / 7.0f, 1 / 8.0f, 1 / 9.0f, 1 / 10.0f, 1 / 11.0f, 1 / 12.0f, 1 / 13.0f};
	float re = 0, im = 0, sum = 0;
	int n = 0;
	/* rest[i]: what is left of pilot i, squared; its mean follows reach pilots behind the channel's. */
	float *rest = &raw[0].re;	/* over the raw ones the channel is done with */
	for (int i = -reach; i < count; i++) {
		if (i + reach < count) re += raw[i + reach].re, im += raw[i + reach].im, n++;
		if (i < 0) continue;
		h[i].re = re * part[n], h[i].im = im * part[n];
		if (i >= reach) re -= raw[i - reach].re, im -= raw[i - reach].im, n--;
	}
	for (int i = 0; i < count; i++) {
		const float dr = raw[i].re - h[i].re, di = raw[i].im - h[i].im;
		rest[i] = dr * dr + di * di;
	}
	n = 0;
	for (int i = -reach; i < count; i++) {
		if (i + reach < count) sum += rest[i + reach], n++;
		if (i < 0) continue;
		h[i].sure = one_over(sum * part[n] + 1e-3f);
		if (i >= reach) sum -= rest[i - reach], n--;
	}
}

static unsigned take(const uint8_t **b, int n)
{
	unsigned v = 0;
	while (n--) v = v << 1 | *(*b)++;
	return v;
}

bool nr_is_pilot_of(int more, int first, int symbol, int symbols, int l)
{
	const int end = symbol + symbols;
	if (more < 2) return l == first || (more && end >= 8 && l == (end >= 13 ? 11 : end >= 10 ? 9 : 7));
	return l == first || (end >= 13 ? l == 7 || l == 11 : end >= 10 ? l == 6 || l == 9 : end >= 8 && l == 7);
}

int nr_block_bits(int mcs, int prbs, int tones, int scale)
{
	static const uint16_t rate[17] = {120, 157, 193, 251, 308, 379, 449, 526, 602, 679, 340, 378, 434, 490, 553, 616, 658};	/* table 5.1.3.1-1 */
	static const uint16_t tbs[93] = {
		24, 32, 40, 48, 56, 64, 72, 80, 88, 96, 104, 112, 120, 128, 136, 144, 152, 160, 168, 176, 184, 192, 208,
		224, 240, 256, 272, 288, 304, 320, 336, 352, 368, 384, 408, 432, 456, 480, 504, 528, 552, 576, 608, 640,
		672, 704, 736, 768, 808, 848, 888, 928, 984, 1032, 1064, 1128, 1160, 1192, 1224, 1256, 1288, 1320, 1352,
		1416, 1480, 1544, 1608, 1672, 1736, 1800, 1864, 1928, 2024, 2088, 2152, 2216, 2280, 2408, 2472, 2536, 2600,
		2664, 2728, 2792, 2856, 2976, 3104, 3240, 3368, 3496, 3624, 3752, 3824};
	if (mcs > 16 || scale > 2) return 0;
	int info = prbs * (tones < 156 ? tones : 156) * nr_mcs_bits(mcs) * rate[mcs] / (1024 << scale), n = 3;
	while (info >> (n + 7)) n++;	/* floor(log2) - 6 */
	info = info >> n << n;
	for (int i = 0; i < 93; i++)
		if (tbs[i] >= info) return tbs[i];
	return 0;
}

static int blocks_bits(int n) { return n > 1 ? 32 - __builtin_clz((unsigned)(n * (n + 1) / 2) - 1U) : 0; }

static void read_dci(const struct nr_dl_slot *s, enum nr_kind kind, struct nr_dci *d)
{
	/* The default table A (38.214 table 5.1.2.1.1-2), mapping type A only. */
	static const uint8_t table[16][2] = {{2, 12}, {2, 10}, {2, 9}, {2, 7}, {2, 5}, {0, 0}, {0, 0}, {0, 0},
					     {0, 0}, {0, 0}, {0, 0}, {1, 13}, {1, 6}, {2, 4}, {0, 0}, {0, 0}};
	const uint8_t *p = d->bits;
	const int n = s->down_prbs ? s->down_prbs : NR_CORESET0_PRB;
	d->uplink = kind == NR_TC && !take(&p, 1);
	if (d->uplink) {	/* 38.212 7.3.1.1.1 */
		const int m = s->up_prbs;
		if (m < 1) return;
		const int up = (int)take(&p, blocks_bits(m));
		d->prbs = up / m + 1, d->prb = up % m;
		if (d->prb + d->prbs > m) d->prbs = m - up / m + 1, d->prb = m - 1 - up % m;
		d->row = (int)take(&p, 4), d->hop = take(&p, 1), d->mcs = (int)take(&p, 5), d->ndi = take(&p, 1), d->rv = (int)take(&p, 2);
		d->harq = (int)take(&p, 4), d->tpc = (int)take(&p, 2);
		return;
	}
	const int riv = (int)take(&p, blocks_bits(n)), row = d->row = (int)take(&p, 4);
	const bool interleaved = take(&p, 1);
	d->mcs = (int)take(&p, 5);
	d->prbs = riv / n + 1, d->prb = riv % n;
	if (d->prb + d->prbs > n) d->prbs = n - riv / n + 1, d->prb = n - 1 - riv % n;
	if (s->down_prbs) d->prb += s->down_prb - s->block0;	/* tone 0 is block0's */
	d->symbol = table[row][0], d->symbols = table[row][1];
	if (s->first_pilot == 3 && row < 5) d->symbol++, d->symbols--;	/* the first five start later, end the same */
	if (s->times && kind != NR_SI) {
		d->symbols = 0;
		if (row < s->ntimes && !s->times[row].type_b && (s->times[row].k == 0 || s->times[row].k == 0xff))
			d->symbol = s->times[row].symbol, d->symbols = s->times[row].symbols;
	}
	const int scale = kind == NR_RA ? (int)take(&p, 2) : 0;
	if (kind == NR_TC) d->ndi = take(&p, 1);
	if (kind != NR_RA) d->rv = (int)take(&p, 2);
	if (kind == NR_TC) {
		d->harq = (int)take(&p, 4);
		(void)take(&p, 2);
		d->tpc = (int)take(&p, 2), d->pucch = (int)take(&p, 3), d->k1 = (int)take(&p, 3) + 1;
	}
	int data = 0;
	for (int l = d->symbol; l < d->symbol + d->symbols; l++) data += !nr_is_pilot(s->first_pilot, d->symbol, d->symbols, l);
	if (!interleaved && d->symbols && d->prb >= 0 && d->prb + d->prbs <= NR_CORESET0_PRB) d->tbs = nr_block_size(d->mcs, d->prbs, data, scale);
}

int nr_dl_control(const struct nr_dl_slot *s, uint16_t rnti, enum nr_kind kind, uint8_t *mem, struct nr_dci *d)
{
	enum { bundle = 108, all = 8 * bundle };	/* values of a bundle: 6 blocks, one precoder, one CCE */
	int16_t *llr = (int16_t *)mem, *soft = llr + 1024, *o = soft;
	struct ch *h = (struct ch *)(soft + all);
	const int16_t *y = s->tones[0];
	srsran_sequence_state_t q;
	/* The scrambling starts anew for every message: kept for the cell. */
	static int8_t c[all];
	static int c_pci = -1;
	if (c_pci != s->pci) {
		float *v = (float *)h;
		srsran_sequence_state_init(&q, (uint32_t)s->pci);
		srsran_sequence_state_gen_f(&q, 1.0f, v, all);
		for (int i = 0; i < all; i++) c[i] = v[i] < 0 ? -1 : 0;
		c_pci = s->pci;
	}
	float *v = (float *)(h + 144), sum = 0;
	nr_pilot_sequence(&q, s->pci, s->slot, 0, s->down_prbs ? 3 * s->block0 : 0);
	srsran_sequence_state_gen_f(&q, 1.0f, v, 288);
	for (int b = 0; b < 8; b++) nr_pilots(y + 144 * b + 2, v + 36 * b, 4, 18, 5, h + 18 * b);
	float power[8] = {0};
	for (int i = 0; i < 144; i++) {
		const float e = h[i].re * h[i].re + h[i].im * h[i].im;
		power[i / 18] += e, sum += e * h[i].sure;
	}
	const float scale = 100.0f * 144.0f * 1.41421356f / (sum + 1e-9f);	/* 100 on the mean */
	for (int i = 0; i < 144; i++, y += 8) {
		const float sure = h[i].sure * scale;
		o = nr_soft6(y, h[i].re * sure, h[i].im * sure, o);
	}
	const int size = 28 + blocks_bits(s->down_prbs ? s->down_prbs : NR_CORESET0_PRB);
	static const uint8_t tries[3][2] = {{0, 8}, {0, 4}, {4, 4}};
	static srsran_crc_t crc;
	if (!crc.order) srsran_crc_init(&crc, 0x1B2B117, 24);
	/* Pilots stand only where a message is: on all 8 CCEs, or on one half (or a message on each). */
	unsigned half[2] = {0, 0};	/* the bundles of CCEs 0 to 3, 4 to 7 (38.211 7.3.2.2) */
	float there[2] = {0, 0};
	for (int i = 0; i < 8; i++) {
		const int b = s->down_prbs ? i : (i % 2 * 4 + i / 2 + s->pci) % 8;
		half[i / 4] |= 1U << b, there[i / 4] += power[b];
	}
	const bool low = there[0] > 0.3f * there[1], high = there[1] > 0.3f * there[0];
	for (int t = 0; t < 3; t++) {
		if ((t == 0 && !(low && high)) || (t == 1 && !low) || (t == 2 && !high)) continue;
		const int cces = tries[t][1], bits = bundle * cces;
		const unsigned used = t == 0 ? 0xff : half[t - 1];
		uint8_t b[24 + NR_DCI_BITS + 24], *u = b + 24;
		memset(llr, 0, 512 * sizeof(*llr));
		const int8_t *flip = c;
		for (int k = 0, e = bits < 512 ? 512 - bits : 0; k < 8; k++) {	/* a short message lacks the first of the 512 */
			if (!(used >> k & 1)) continue;
			for (int i = 0; i < bundle;) {
				int16_t *to = llr + nr_polar_index(e);
				const int run = 16 - e % 16 < bundle - i ? 16 - e % 16 : bundle - i;
				for (int j = 0; j < run; j++, flip++) to[j] += (int16_t)((soft[bundle * k + i + j] ^ *flip) - *flip);
				i += run, e += run;
			}
		}
		nr_polar_decode(llr, size + 24, u);
		for (int i = 0; i < 16; i++) u[size + 8 + i] ^= rnti >> (15 - i) & 1U;
		const uint8_t *tail = u + size;
		const unsigned got = take(&tail, 24);
		memset(b, 1, 24);
		const unsigned differs = srsran_crc_checksum(&crc, b, 24 + size) ^ got;
		if (t == 0 && differs && !(differs >> 16)) return 0;	/* the RNTI covers 16 of the 24 bits: a message, but not for us */
		if (differs) continue;
		memset(d, 0, sizeof(*d));
		d->cce = tries[t][0], d->cces = cces, d->strength = sum / (t ? 72.0f : 144.0f);
		memcpy(d->bits, u, (size_t)size);
		read_dci(s, kind, d);
		return 1;
	}
	return 0;
}

static bool pilot_symbol(const struct nr_run *r, int l) { return nr_is_pilot_of(r->s->sch && r->kind != NR_SI ? r->s->sch->more : 2, r->s->first_pilot, r->d.symbol, r->d.symbols, l); }
/* Half symbols with data in symbol l. */
static int halves(const struct nr_run *r, int l) { return !pilot_symbol(r, l) ? 2 : r->d.dense; }

/* Jobs of a run: bit l: symbol l's tones; the control channel; the pilots of pilot symbol i; the soft bits of symbol l. */
enum { control = NR_CONTROL, pilots0 = 15, bits0 = 18 };

/* After the DCI: what is where. */
static void plan(struct nr_run *r)
{
	const struct nr_dci *d = &r->d;
	if (!r->found || !d->tbs) return;
	nr_ldpc_plan(d->tbs, &r->p);
	if (52 * r->p.z > NR_SOFT || d->mcs > 9) r->d.tbs = 0;	/* only QPSK is read */
	if (r->soft && r->held && r->held != 1 + d->ndi + 2 * d->harq) memset(r->soft, 0, NR_SOFT);
	for (int l = d->symbol; l < d->symbol + d->symbols; l++) {
		r->data += halves(r, l);
		if (pilot_symbol(r, l)) r->pilot[r->npilot++] = (uint8_t)l;
	}
	r->until = d->symbol + d->symbols;
	/* A block repeated often needs not all of it: three times its bits at a good signal, five at a fair one, one pilot symbol among them. */
	const int enough = (d->strength > 8 ? 3 : d->strength > 3 ? 5 : 99) * r->p.k;
	if (r->kind != NR_SI && 12 * d->prbs * r->data * 3 >= enough * 5)
		for (int l = d->symbol, n = 0; l < r->until; l++)
			if ((n += halves(r, l) * 12 * d->prbs) >= enough && l >= r->pilot[0]) r->until = l + 1;
	r->one = 12 * d->prbs * r->data > r->p.n - (10 * r->p.z - r->p.k);
}

static struct ch *channel(const struct nr_run *r, int i) { return (struct ch *)r->mem + 6 * r->d.prbs * i; }

/* The block's pilots of symbol l. SIB1's count from CORESET 0, all others from point A (7.4.1.1.2). */
static void block_sequence(const struct nr_run *r, int l, srsran_sequence_state_t *q)
{
	const int32_t id = r->s->sch && r->kind != NR_SI ? r->s->sch->pilots[r->d.seed] : -1;
	nr_pilots_start(q, id < 0 ? r->s->pci : id, r->d.seed, r->s->slot, l, (r->kind != NR_SI ? 6 * r->s->block0 : 0) + 6 * r->d.prb);
}

static void block_pilots(struct nr_run *r, int i)
{
	const int np = 6 * r->d.prbs, first = 12 * r->d.prb;
	struct ch *h = channel(r, i);
	float *v = (float *)(r->mem + 3 * 6 * NR_CORESET0_PRB * sizeof(*h)) + 2 * 6 * NR_CORESET0_PRB * i;
	srsran_sequence_state_t q;
	block_sequence(r, r->pilot[i], &q);
	srsran_sequence_state_gen_f(&q, 1.0f, v, 2U * (uint32_t)np);
	nr_pilots(r->s->tones[r->pilot[i]] + 2 * first, v, 2, np, 6, h);
	if (i) return;
	float sum = 0;
	for (int k = 0; k < np; k++) sum += (h[k].re * h[k].re + h[k].im * h[k].im) * h[k].sure;
	r->scale = fminf(14.0f * (float)np / (sum + 1e-9f), 8.0f);	/* by the noise; 10 on the mean at most */
}

/* How much later than s->start the slot lies, in samples at 15.36 MS/s, by the turn from one pilot of the control channel to the
 * next; 0 if they are too weak to tell. Good for +-128; the control channel itself needs +-10. quiet: there is no message at all. */
static float slot_late(const struct nr_dl_slot *s, bool *quiet)
{
	enum { some = 48, count = 3 * NR_CORESET0_PRB };
	const int16_t *y = s->tones[0] + 2;
	srsran_sequence_state_t q;
	float v[2 * some], re = 0, im = 0, all = 0;
	struct cf before = {0, 0};
	nr_pilot_sequence(&q, s->pci, s->slot, 0, s->down_prbs ? 3 * s->block0 : 0);
	for (int i = 0; i < count; i++, y += 8) {
		const float *c = v + 2 * (i % some);
		if (i % some == 0) srsran_sequence_state_gen_f(&q, 1.0f, v, 2 * some);
		const struct cf h = {(float)y[0] * c[0] + (float)y[1] * c[1], (float)y[1] * c[0] - (float)y[0] * c[1]};
		re += h.re * before.re + h.im * before.im, im += h.im * before.re - h.re * before.im;
		all += h.re * h.re + h.im * h.im;
		before = h;
	}
	/* Noise alone gives 1 / 12 of the power on the mean. */
	*quiet = re * re + im * im < 0.06f * all * all;	/* noise passes once in some thousand slots, a signal 4 dB under it too; a slot searched in vain may cost the next */
	return re * re + im * im < 0.16f * all * all ? 0 : -atan2f(im, re) * 1024.0f / (4.0f * 6.28318531f);
}

/* The pilot symbols around l: the first, and whether it lies between two. */
static int around(const struct nr_run *r, int l, bool *between)
{
	int b = 0;
	while (b < r->npilot - 1 && r->pilot[b] < l && r->pilot[b + 1] < r->until) b++;
	*between = b && r->pilot[b] > l;
	return *between ? b - 1 : b;
}

static void block_bits(struct nr_run *r, int l)
{
	static const uint8_t start[4] = {0, 13, 25, 43};	/* 38.212 table 5.4.2.1-2 */
	enum { most = 96 };
	const struct nr_ldpc *p = &r->p;
	const int step = pilot_symbol(r, l) ? 2 : 1, half_symbol = 6 * r->d.prbs, count = 12 * r->d.prbs / step, z = p->z, fill = 10 * z - p->k, gap = p->k - 2 * z, all = p->n - fill;	/* the filler bits are not sent */
	bool between;
	const int a = around(r, l, &between);
	const float w = between ? (float)(l - r->pilot[a]) / (float)(r->pilot[a + 1] - r->pilot[a]) : 0.0f;
	const struct ch *u = channel(r, a), *v = channel(r, between ? a + 1 : a);
	const int16_t *y = r->s->tones[l] + 24 * r->d.prb + 2 * (step - 1);
	int i = 0;	/* half symbols with data before this one */
	for (int k = r->d.symbol; k < l; k++) i += halves(r, k);
	const int32_t id = r->s->sch && r->kind != NR_SI ? r->s->sch->data : -1;
	srsran_sequence_state_t q;
	srsran_sequence_state_init(&q, ((uint32_t)r->rnti << 15) + (uint32_t)(id < 0 ? r->s->pci : id));
	srsran_sequence_state_advance(&q, 2U * (uint32_t)(i * half_symbol));
	/* The two bits of a tone come from the two halves of the block (38.212 5.4.2.2): where each half stands. */
	int at[2];
	const int from = start[r->d.rv] * z;
	for (int half = 0; half < 2; half++) at[half] = ((from ? from - fill : 0) + (i + half * r->data) * half_symbol) % all;
	for (int k0 = 0; k0 < count; k0 += most) {
		const int n = count - k0 < most ? count - k0 : most;
		float x[2 * most], c[2 * most];
		srsran_sequence_state_gen_f(&q, r->scale, c, 2U * (uint32_t)n);
		for (int k = 0; k < n; k++, y += 2 * step) {
			const struct ch *g = u + (k0 + k) * step / 2, *h = v + (k0 + k) * step / 2;
			const float sure = g->sure + h->sure, re = (g->re + w * (h->re - g->re)) * sure, im = (g->im + w * (h->im - g->im)) * sure;
			x[2 * k] = ((float)y[0] * re + (float)y[1] * im) * c[2 * k];
			x[2 * k + 1] = ((float)y[1] * re - (float)y[0] * im) * c[2 * k + 1];
		}
		for (int half = 0; half < 2; half++)
			for (int k = 0; k < n;) {	/* runs without a gap or wrap */
				const int stop = at[half] < gap ? gap : all, run = stop - at[half] < n - k ? stop - at[half] : n - k;
				int8_t *o = r->soft + 2 * z + at[half] + (at[half] < gap ? 0 : fill);
				const float *e = x + 2 * k + half;
				for (int j = 0; j < run; j++, e += 2) {
					const int t = o[j] + (int)(*e + 128.5f) - 128;
					o[j] = (int8_t)(t > 120 ? 120 : t < -120 ? -120 : t);
				}
				k += run;
				at[half] = at[half] + run == all ? 0 : at[half] + run;
			}
	}
}

void nr_run_known(struct nr_run *r, const struct nr_dci *d)
{
	r->d = *d;
	r->found = 1;
	plan(r);
	r->claimed = r->done = 1L << control;
}

/* Symbol l is there, and its bank can be read. */
static bool ready(const struct nr_run *r, int l, bool changer)
{
	return l < (int)__atomic_load_n(&r->arrived, __ATOMIC_SEQ_CST) &&
	       (!__atomic_load_n(&r->guarded, __ATOMIC_SEQ_CST) || (__atomic_load_n(&r->open, __ATOMIC_SEQ_CST) == r->words[l] && (changer || !r->closed())));
}

/* The control symbol: the level, and the slot's time, which may need a second look: from a copy, its bank closes too soon. */
static void first_symbol(struct nr_run *r, int16_t *room)
{
	enum { more = 40 };
	struct nr_dl_slot *s = r->s;
	const int from = nr_symbol_end(s, 0) - 1024 * 25 / 24 - 2 * more, count = 1024 * 25 / 24 + 3 * more;
	uint32_t *copy = (uint32_t *)r->mem;
	const int at = (int)((s->first + (uint32_t)from) % 16384U), one = count < 16384 - at ? count : 16384 - at;
	memcpy(copy, r->words[0] + at, 4 * (size_t)one);
	memcpy(copy + one, r->words[0], 4 * (size_t)(count - one));
	const uint32_t *words = copy - from, first = s->first;
	s->first = 0;
	nr_front_shift(s, copy + 2 * more);
	nr_dl_tones(s, words, 0, room, s->tones[0]);
	r->late = slot_late(s, &r->quiet);
	if (fabsf(r->late) > 3 && fabsf(r->late) <= NR_LATE) {	/* more: for the next slot */
		s->start += (int)lroundf(r->late);
		nr_dl_tones(s, words, 0, room, s->tones[0]);	/* the control channel bears more, the frequency does not */
	}
	s->first = first;
}

enum nr_step nr_run_step(struct nr_run *r, int16_t *room, bool tones_only)
{
	const long claimed = __atomic_load_n(&r->claimed, __ATOMIC_SEQ_CST), done = __atomic_load_n(&r->done, __ATOMIC_SEQ_CST);
	const struct nr_dci *d = &r->d;
	int job = -1;
	bool over = false;
	if (!(done >> control & 1)) {
		/* The control channel first; then the symbols any block may use. */
		if (!(claimed >> control & 1) && (done & 1) && !tones_only) job = control;
		for (int l = 0; l < 14 && job < 0; l = l ? l + 1 : r->s->first_pilot) {
			if (l && (r->look || !(done & 1))) break;	/* the first one sets level and time */
			if (!l && tones_only) continue;	/* several transforms' time */
			if (!(claimed >> l & 1) && ready(r, l, tones_only)) job = l;
		}
	} else if (r->found && d->tbs && r->soft) {
		over = true;
		for (int l = d->symbol; l < r->until && job < 0; l++) {
			int i = 0;
			while (i < r->npilot && r->pilot[i] != l) i++;
			const bool pilot = i < r->npilot && !(d->dense && (claimed >> (pilots0 + i) & 1));	/* then its data */
			const int bit = pilot ? pilots0 + i : bits0 + l;
			over &= done >> bit & 1 && !(pilot && d->dense);
			if (!(claimed >> l & 1)) {
				if (ready(r, l, tones_only)) job = l;
				continue;
			}
			if ((claimed >> bit & 1) || !(done >> l & 1) || tones_only) continue;
			if (!pilot) {
				bool between;
				const int a = around(r, l, &between);
				if (!(done >> (pilots0 + a) & 1) || !(done >> pilots0 & 1) || (between && !(done >> (pilots0 + a + 1) & 1))) continue;
				if (r->one && (claimed & ~done) >> bits0) continue;
			}
			job = bit;
		}
	} else
		over = true;
	if (over && job < 0) return NR_OVER;
	if (job < 0) return NR_NOTHING;
	long expect = claimed;
	if (!__atomic_compare_exchange_n(&r->claimed, &expect, claimed | 1L << job, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) return NR_DID;
	if (job == 0 && r->look) {
		r->found = r->look(r), plan(r);
		__atomic_fetch_or(&r->claimed, 1L << control, __ATOMIC_SEQ_CST);
		__atomic_fetch_or(&r->done, 1L << control, __ATOMIC_SEQ_CST);
	} else if (job == 0 && !(done >> control & 1)) first_symbol(r, room);	/* a known block has no control pilots to tell the time by */
	else if (job < control) nr_dl_tones(r->s, r->words[job], job, room, r->s->tones[job]);
	else if (job == control) r->found = (!r->quiet || r->kind == NR_SI) && nr_dl_control(r->s, r->rnti, r->kind, r->mem, &r->d), plan(r);
	else if (job < bits0) block_pilots(r, job - pilots0);
	else block_bits(r, job - bits0);
	__atomic_fetch_or(&r->done, 1L << job, __ATOMIC_SEQ_CST);
	return NR_DID;
}

bool nr_run_rest(struct nr_run *r)
{
	const int end = r->d.symbol + r->d.symbols;
	const bool more = r->found && r->d.tbs && r->until < end;
	if (!more) return false;
	/* The decoder worked where the channel was. */
	__atomic_fetch_and(&r->claimed, ~(7L << pilots0), __ATOMIC_SEQ_CST);
	__atomic_fetch_and(&r->done, ~(7L << pilots0), __ATOMIC_SEQ_CST);
	__atomic_store_n(&r->until, end, __ATOMIC_SEQ_CST);
	return true;
}

int nr_run_block(struct nr_run *r, int rounds, uint8_t *out)
{
	if (!r->found || !r->d.tbs) return 0;
	/* Rows whose own parity column was sent; no more than fit. */
	int come = 0;	/* half symbols */
	for (int l = r->d.symbol; l < r->until; l++) come += halves(r, l);
	const bool all = r->until >= r->d.symbol + r->d.symbols;
	int rows = r->d.rv || !all ? 42 : come * 12 * r->d.prbs / r->p.z - 7;
	if (!all && rounds > 6) rounds = 6;	/* the rest helps more */
	rows = rows > 42 ? 42 : rows < 4 ? 4 : rows;
	const bool big = all && r->whole && nr_ldpc_bytes(&r->p, rows) > NR_DL_MEM;
	uint8_t *mem = big ? r->whole : r->mem;
	while (rows > 4 && nr_ldpc_bytes(&r->p, rows) > (big ? 65536 : NR_DL_MEM)) rows--;
	memcpy(mem, r->soft, 52 * (size_t)r->p.z);
	return nr_ldpc_decode(&r->p, (int8_t *)mem, rows, rounds, out);
}

/* A pilot of symbol l against its sequence: tone k of CORESET 0. */
static struct cf pilot_at(const struct nr_run *r, int l, int k, const float *v)
{
	const int16_t *y = r->s->tones[l] + 2 * k;
	return (struct cf){(float)y[0] * v[0] + (float)y[1] * v[1], (float)y[1] * v[0] - (float)y[0] * v[1]};
}

/* The turn from symbol la to lb (0: the control channel) by their pilots, in Hz; *wraps: at which the reading repeats, 0: too weak to tell. */
static float turn(const struct nr_run *r, int la, int lb, float *wraps)
{
	const struct nr_dl_slot *s = r->s;
	const int from = 3 * r->d.prb, count = 3 * r->d.prbs;
	srsran_sequence_state_t a, b;
	if (la) block_sequence(r, la, &a);
	else nr_pilot_sequence(&a, s->pci, s->slot, 0, (s->down_prbs ? 3 * s->block0 : 0) + from);
	block_sequence(r, lb, &b);
	float re = 0, im = 0, pa = 0, pb = 0;
	for (int i = from; i < from + count; i++) {	/* every fourth tone */
		float u[4], v[4];
		srsran_sequence_state_gen_f(&a, 1.0f, u, la ? 4 : 2);
		srsran_sequence_state_gen_f(&b, 1.0f, v, 4);
		const struct cf x = pilot_at(r, la, la ? 4 * i : 4 * i + 1, u), y = pilot_at(r, lb, 4 * i, v);
		re += y.re * x.re + y.im * x.im, im += y.im * x.re - y.re * x.im;
		pa += x.re * x.re + x.im * x.im, pb += y.re * y.re + y.im * y.im;
	}
	*wraps = re * re + im * im < 0.16f * pa * pb ? 0 : 16e6f / (float)(nr_symbol_end(s, lb) - nr_symbol_end(s, la));	/* at 16 MS/s */
	return atan2f(im, re) / 6.28318531f * *wraps;
}

float nr_run_offset(struct nr_run *r, int16_t *room)
{
	int n = r->npilot;
	const int first = r->pilot[0];
	while (n > 1 && r->pilot[n - 1] >= r->until) n--;	/* not looked at */
	float wraps, far;
	if (!r->found || r->d.uplink || !n || (r->look && (n < 2 || !r->soft))) return 0;	/* a wide control region's tones are not kept */
	if (!r->soft) nr_dl_tones(r->s, r->words[first], first, room, r->s->tones[first]);
	if (!r->soft || n < 2) return turn(r, 0, first, &wraps);
	/* Two pilot symbols of the block, which went out alike. The nearest two tell within +-1.4 kHz, the farthest more exactly but +-0.8 kHz. */
	const float near = turn(r, first, r->pilot[1], &wraps);
	if (n < 3 || !wraps) return near;
	const float fine = turn(r, first, r->pilot[n - 1], &far);
	return far ? fine + far * roundf((near - fine) / far) : near;
}
