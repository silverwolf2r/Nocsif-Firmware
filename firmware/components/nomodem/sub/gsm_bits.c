/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* gsm_bits.h */
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "gsm_bits.h"

enum { K = GSMB_OVER, LEVELS = K + 1, LONG = GSM_BURST * K /* a burst */ };

static inline int bit(const uint8_t *v, int i) { return v[i >> 3] >> (7 - (i & 7)) & 1; }
static inline int sym(const uint8_t *v, int i) { int n = 0; for (int k = 0; k < K; k++) n += bit(v, i + k); return n; }	/* the ones of a symbol */

/* ---- the tone: 148 times "the same" ---- */

static int ones(const uint8_t *v, int from, int n) { int k = 0; for (int i = 0; i < n; i++) k += bit(v, from + i); return k; }

int gsmb_tone(const uint8_t *v, int nbits, int from)
{
	enum { win = 140 * K, least = win * 91 / 100, off = 220 * K, piece = 60 * K };
	int k = 0, best = 0, at = -1;
	if (from < 0) from = 0;
	for (int i = from; i < nbits; i++) {
		k += bit(v, i);
		if (i - from >= win) k -= bit(v, i - win);
		if (at >= 0 && i > at + 2 * win) break;
		if (i - from + 1 < win || k < least || k <= best) continue;
		const int b = i - win + 1;
		/* somebody's bare carrier goes on */
		if ((b >= off && ones(v, b - off, piece) > piece * 7 / 8) || (b + win + off <= nbits && ones(v, b + win + off - piece, piece) > piece * 7 / 8)) continue;
		best = k, at = b;
	}
	return at < 0 ? -1 : at - 3 * K;
}

/* ---- a burst ---- */

/* What the chip makes of a change of direction depends on its neighbours in the air (the Gaussian and the chip's filter leave little of a
 * lone one) and, with echoes, on the one before them. How exactly is learned from the bursts' known bits: w->says[the last two changes, this
 * one, the next one][ones in the symbol] = the log of how likely that is, to pure chance. Changes: 1 = "the same as the bit before".
 *   And its clock is not all steady: the place in what it says is part of what the bursts are searched for. */
enum { CTX = 16, S = 16 /* the last four bits */, SLIPS = GSMB_SLIPS, O = 2 * SLIPS + 1 };

static const float evens = 1.0f / LEVELS;

/* Without echoes: by how many of the two beside it go the other way. */
static float plain(int x, int level)
{
	static const float mean[3] = {0.97f, 0.86f, 0.68f}, wide[3] = {0.13f, 0.22f, 0.30f};
	const int is = x >> 1 & 1, q = (is != (x >> 2 & 1)) + (is != (x & 1));
	const float at = (is ? (float)level : (float)(K - level)) / K;
	float all = 0;
	#define BELL(y) (0.004f + expf(-((y) - mean[q]) * ((y) - mean[q]) / (2 * wide[q] * wide[q])))
	for (int l = 0; l < LEVELS; l++) all += BELL((float)l / K);
	return BELL(at) / all;
}

static void learn(struct gsmb_work *w)
{
	const float weight = 8;	/* what is known beforehand counts as much as so many symbols */
	for (int x = 0; x < CTX; x++) {
		float n = weight;
		for (int l = 0; l < LEVELS; l++) n += w->seen[x][l];
		for (int l = 0; l < LEVELS; l++) w->says[x][l] = logf(((float)w->seen[x][l] + weight * plain(x, l)) / (n * evens));
	}
	memset(w->seen, 0, sizeof(w->seen));
}

static void unlearned(struct gsmb_work *w) { memset(w->seen, 0, sizeof(w->seen)); learn(w); }

/* train[0 .. n) are known bits; the first lies at bit `at`. In pieces: a slip between them is no matter. */
static void look_at(struct gsmb_work *w, const uint8_t *v, int nbits, int at, const uint8_t *train, int n)
{
	enum { piece = 20 };
	uint8_t ctx[GSM_BURST];
	for (int i = 1, x = 0; i < n; i++) ctx[i - 1] = (uint8_t)(x = (x << 1 | (train[i] == train[i - 1])) & (CTX - 1));	/* the one of change i - 1 */
	for (int from = 3; from + 8 < n; from += piece) {
		const int to = from + piece < n - 1 ? from + piece : n - 1;
		float best = -1e30f;
		int where = 0;
		for (int j = 0; j < O; j++) {
			const int o = j & 1 ? -(j + 1) / 2 : j / 2;
			float k = 0;
			if (at + from * K + o < 0 || at + to * K + o > nbits) continue;
			for (int i = from; i < to; i++) k += w->says[ctx[i]][sym(v, at + i * K + o)];
			if (k > best + 1) best = k, where = o;
		}
		if (best > 0) for (int i = from; i < to; i++) w->seen[ctx[i]][sym(v, at + i * K + where)]++;
	}
}

static const float slip = 4;	/* what a step to the side costs */

/* Where the known bits fit best around bit *at of a burst (+-side), by what is learned, slips allowed: 1: as well as expected, about 0: chance. */
static float fit(const struct gsmb_work *w, const uint8_t *v, int nbits, int *at, int side, const uint8_t *train, int from, int n)
{
	enum { most = 12 * K };
	float now[2 * most + 3], next[2 * most + 3], good = 0, even = 0;
	int8_t mid[2 * most + 3], to[2 * most + 3];	/* where the way led in the middle */
	const int w_ = 2 * side + 1, at0 = *at - side;
	if (at0 < 0 || at0 + w_ + LONG > nbits) return -9;
	for (int o = 0; o < w_ + 2; o++) now[o] = o && o <= w_ ? 0 : -1e30f, mid[o] = 0;
	for (int i = 1, x = 0; i < n; i++) {
		x = (x << 1 | (train[i] == train[i - 1])) & (CTX - 1);
		if (i < 4) continue;
		const float *const q = w->says[x];	/* symbol from + i - 1 of the burst */
		for (int l = 0; l < LEVELS; l++) good += q[l] * expf(q[l]) * evens, even += q[l] * evens;
		for (int o = 1; o <= w_; o++) {
			int f = o;
			float m = now[o];
			if (now[o - 1] - slip > m) m = now[o - 1] - slip, f = o - 1;
			if (now[o + 1] - slip > m) m = now[o + 1] - slip, f = o + 1;
			next[o] = m + q[sym(v, at0 + o - 1 + (from + i - 1) * K)], to[o] = i == n / 2 ? (int8_t)(o - 1) : mid[f];
		}
		memcpy(now + 1, next + 1, (size_t)w_ * sizeof(*now)), memcpy(mid + 1, to + 1, (size_t)w_);
	}
	float best = -1e30f;
	for (int j = 0; j < w_; j++) {	/* the middle first */
		const int o = side + 1 + (j & 1 ? -(j + 1) / 2 : j / 2);
		if (now[o] > best) best = now[o], *at = at0 + mid[o];
	}
	return (best - even) / (good - even);
}

/* max-log-MAP. known: the bits' logs of odds before (> 0: a 0), v from bit `at` on (+-SLIPS); out: after, less `known`. */
static void burst(struct gsmb_work *w, const uint8_t *v, int nbits, int at, const float *known, float *out)
{
	/* state: the last four bits up to i, the newest lowest; the step to bit i + 1 shows v[i], whose change is the one from i - 1 to i */
	float now[O][S], next[O][S], g[O][2 * S];
	int8_t l_[O];
	uint8_t ctx[2 * S];
	#define V(i, o) ((at) + (i) * K + (o) - SLIPS)
	#define SAID(k, i, o) (l_[o] < 0 ? 0 : w->says[ctx[k]][l_[o]])
	for (int k = 0; k < 2 * S; k++) { int x = 0; for (int i = 3; i >= 0; i--) x = x << 1 | (((k >> i ^ k >> (i + 1)) & 1) ^ 1); ctx[k] = (uint8_t)x; }
	for (int o = 0; o < O; o++) for (int s = 0; s < S; s++) now[o][s] = s < S - 2 ? -1e30f : (s & 1 ? -known[0] / 2 : known[0] / 2) - (float)abs(o - SLIPS) / K;	/* ones before it */
	memcpy(w->left[0], now, sizeof(now));
	for (int i = 0; i < GSM_BURST - 1; i++) {
		float top = -1e30f;
		const float k1 = known[i + 1] / 2;
		for (int o = 0; o < O; o++) l_[o] = (int8_t)(V(i, o) >= 0 && V(i, o) + K <= nbits ? sym(v, V(i, o)) : -1);
		for (int o = 0; o < O; o++) for (int k = 0; k < 2 * S; k++) g[o][k] = SAID(k, i, o) + (k & 1 ? -k1 : k1);
		for (int o = 0; o < O; o++) for (int s = 0; s < S; s++) {
			const int a = s >> 1, b = s >> 1 | S / 2;	/* from s and s + 16, by its bit that falls out */
			float m = now[o][a] + g[o][s], q = now[o][b] + g[o][s | S];
			if (q > m) m = q;
			if (o + 1 < O) { q = fmaxf(now[o + 1][a] + g[o][s], now[o + 1][b] + g[o][s | S]) - slip; if (q > m) m = q; }
			if (o > 0) { q = fmaxf(now[o - 1][a] + g[o][s], now[o - 1][b] + g[o][s | S]) - slip; if (q > m) m = q; }
			next[o][s] = m;
			if (m > top) top = m;
		}
		for (int o = 0; o < O; o++) for (int s = 0; s < S; s++) now[o][s] = next[o][s] - top;
		memcpy(w->left[i + 1], now, sizeof(now));
	}
	memset(now, 0, sizeof(now));	/* from the right */
	for (int i = GSM_BURST - 1; i >= 0; i--) {
		float one[2] = {-1e30f, -1e30f}, top = -1e30f;
		for (int o = 0; o < O; o++) for (int s = 0; s < S; s++) { const float m = w->left[i][o][s] + now[o][s]; if (m > one[s & 1]) one[s & 1] = m; }
		out[i] = one[0] - one[1] - known[i];
		if (!i) break;
		const float k1 = known[i] / 2;
		for (int o = 0; o < O; o++) l_[o] = (int8_t)(V(i - 1, o) >= 0 && V(i - 1, o) + K <= nbits ? sym(v, V(i - 1, o)) : -1);
		for (int o = 0; o < O; o++) for (int k = 0; k < 2 * S; k++) g[o][k] = SAID(k, i - 1, o) + (k & 1 ? -k1 : k1);
		for (int o = 0; o < O; o++) for (int s = 0; s < S; s++) {
			float m = -1e30f;
			for (int b = 0; b < 2; b++) {
				const int k = s << 1 | b, to = k & (S - 1);
				float q = now[o][to] + g[o][k];
				if (q > m) m = q;
				if (o > 0 && (q = now[o - 1][to] + g[o - 1][k] - slip) > m) m = q;
				if (o + 1 < O && (q = now[o + 1][to] + g[o + 1][k] - slip) > m) m = q;
			}
			next[o][s] = m;
			if (m > top) top = m;
		}
		for (int o = 0; o < O; o++) for (int s = 0; s < S; s++) now[o][s] = next[o][s] - top;
	}
	#undef V
	#undef SAID
}

/* ---- the code of rate 1/2, 16 states (45.003 4.1.3), n steps, the last 4 bits are 0 ---- */

/* in: logs of odds of the 2 n bits on the air (> 0: a 0); out: the same from the others (what this bit itself said is not in it); bits: the message. */
static void code(struct gsmb_work *w, const float *in, int n, float *out, uint8_t *bits)
{
	float back[16], next[16];
	#define OUTS(was, u, x, y) const int d1_ = (was) & 1, d3_ = (was) >> 2 & 1, d4_ = (was) >> 3 & 1, x = (u) ^ d3_ ^ d4_, y = x ^ d1_
	for (int s = 0; s < 16; s++) w->fwd[0][s] = s ? -1e30f : 0;
	for (int k = 0; k < n; k++) {
		float top = -1e30f, *f = w->fwd[k + 1];
		for (int s = 0; s < 16; s++) f[s] = -1e30f;
		for (int s = 0; s < 16; s++) for (int u = 0; u < (k < n - 4 ? 2 : 1); u++) {
			OUTS(s, u, x, y);
			const float m = w->fwd[k][s] + (x ? -in[2 * k] : in[2 * k]) / 2 + (y ? -in[2 * k + 1] : in[2 * k + 1]) / 2;
			const int to = (s << 1 | u) & 15;
			if (m > f[to]) f[to] = m;
			if (m > top) top = m;
		}
		for (int s = 0; s < 16; s++) f[s] -= top;
	}
	for (int s = 0; s < 16; s++) back[s] = s ? -1e30f : 0;
	for (int k = n - 1; k >= 0; k--) {
		float x_[2] = {-1e30f, -1e30f}, y_[2] = {-1e30f, -1e30f}, u_[2] = {-1e30f, -1e30f}, top = -1e30f;
		for (int s = 0; s < 16; s++) next[s] = -1e30f;
		for (int s = 0; s < 16; s++) for (int u = 0; u < (k < n - 4 ? 2 : 1); u++) {
			OUTS(s, u, x, y);
			const float a = (x ? -in[2 * k] : in[2 * k]) / 2, b = (y ? -in[2 * k + 1] : in[2 * k + 1]) / 2, t = back[(s << 1 | u) & 15], m = w->fwd[k][s] + t;
			if (m + b > x_[x]) x_[x] = m + b;
			if (m + a > y_[y]) y_[y] = m + a;
			if (m + a + b > u_[u]) u_[u] = m + a + b;
			if (t + a + b > next[s]) next[s] = t + a + b;
			if (t + a + b > top) top = t + a + b;
		}
		for (int s = 0; s < 16; s++) back[s] = next[s] - top;
		out[2 * k] = x_[0] - x_[1], out[2 * k + 1] = y_[0] - y_[1];
		bits[k] = u_[1] > u_[0];
	}
}

static bool parity(const uint8_t *b, int n, uint64_t poly, int size)	/* `size` bits behind n: the remainder is all ones */
{
	const uint64_t top = 1ULL << (size - 1), all = (top << 1) - 1;
	uint64_t r = 0, have = 0;
	for (int i = 0; i < n; i++) {
		const uint64_t f = (r & top ? 1 : 0) ^ b[i];
		r = r << 1 & all;
		if (f) r ^= poly;
	}
	for (int i = 0; i < size; i++) have = have << 1 | b[n + i];
	return have == (r ^ all);
}

static float clip(float x, float m) { return x > m ? m : x < -m ? -m : x; }

/* ---- the sync burst ---- */

enum { certain = 40, rounds = 8 };
static const float roughly = 0.5f;	/* a fit worth a closer look: one in a hundred by chance */

static void fixed(float *known, const uint8_t *train, int from, int n)
{
	memset(known, 0, GSM_BURST * sizeof(*known));
	for (int i = 0; i < 3; i++) known[i] = known[GSM_BURST - 1 - i] = certain;
	for (int i = 0; i < n; i++) known[from + i] = train[i] ? -certain : certain;
}

static bool sync_burst(struct gsmb_work *w, const uint8_t *v, int nbits, int at, struct gsm_cell *c)
{
	float known[GSM_BURST], in[78], out[78], *const air = w->out;
	uint8_t b[39];
	fixed(known, gsm_sync, 42, 64);
	for (int r = 0; r < rounds; r++) {
		burst(w, v, nbits, at, known, air);
		memcpy(in, air + 3, 39 * sizeof(float)), memcpy(in + 39, air + 106, 39 * sizeof(float));
		code(w, in, 39, out, b);
		if (parity(b, 25, 0x175, 10)) {
			/* 44.018 9.1.30a: the bits of each octet are sent lowest first. */
			c->bsic = b[7] << 5 | b[6] << 4 | b[5] << 3 | b[4] << 2 | b[3] << 1 | b[2];
			const int t1 = b[1] << 10 | b[0] << 9 | b[15] << 8 | b[14] << 7 | b[13] << 6 | b[12] << 5 | b[11] << 4 | b[10] << 3 | b[9] << 2 | b[8] << 1 | b[23];
			const int t2 = b[22] << 4 | b[21] << 3 | b[20] << 2 | b[19] << 1 | b[18], t3 = 10 * (b[17] << 2 | b[16] << 1 | b[24]) + 1;
			if (t2 > 25 || t3 > 41) return false;
			c->fn = (uint32_t)(51 * 26 * t1 + 51 * ((t3 + 26 - t2) % 26) + t3);
			return true;
		}
		for (int i = 0; i < 39; i++) known[3 + i] = clip(0.7f * out[i], 12), known[106 + i] = clip(0.7f * out[39 + i], 12);
	}
	return false;
}

/* What it says at another time: with the frame number all of its bits are known. */
static void sync_bits(int bsic, uint32_t fn, uint8_t e[GSM_BURST])
{
	uint8_t b[39] = {0};
	const int t1 = (int)(fn / (51 * 26)), t2 = (int)(fn % 26), t3 = ((int)(fn % 51) - 1) / 10;
	for (int i = 0; i < 6; i++) b[7 - i] = bsic >> (5 - i) & 1;
	b[1] = t1 >> 10 & 1, b[0] = t1 >> 9 & 1;
	for (int i = 0; i < 8; i++) b[15 - i] = t1 >> (8 - i) & 1;
	b[23] = t1 & 1;
	for (int i = 0; i < 5; i++) b[22 - i] = t2 >> (4 - i) & 1;
	b[17] = t3 >> 2 & 1, b[16] = t3 >> 1 & 1, b[24] = t3 & 1;
	unsigned r = 0;
	for (int i = 0; i < 25; i++) { const unsigned f = (r >> 9 & 1) ^ b[i]; r = r << 1 & 0x3FF; if (f) r ^= 0x175; }
	for (int i = 0; i < 10; i++) b[25 + i] = ~r >> (9 - i) & 1;
	memset(e, 0, GSM_BURST), memcpy(e + 42, gsm_sync, 64);
	for (int k = 0, was = 0; k < 39; k++) {
		OUTS(was, b[k], x, y);
		const int i = 2 * k, j = i + 1;
		e[i < 39 ? 3 + i : 67 + i] = (uint8_t)x, e[j < 39 ? 3 + j : 67 + j] = (uint8_t)y;
		was = (was << 1 | b[k]) & 15;
	}
}

/* ---- the broadcast blocks ---- */

static int place(int k) { const int j = 2 * (49 * k % 57) + (k % 8 >> 2); return j < 57 ? 3 + j : 31 + j; }	/* 45.003 4.1.4: burst k % 4 */

/* One message from all the times it was heard: n times four bursts at at[]. */
static bool message(struct gsmb_work *w, const uint8_t *v, int nbits, const int (*at)[4], int n, const uint8_t *train, uint8_t out[23])
{
	float *const known = w->prior, sum[GSM_BURST];
	float (*const soft)[GSM_BURST] = w->soft[0], (*const more)[GSM_BURST] = w->soft[1];
	uint8_t b[228];
	memset(w->soft, 0, sizeof(w->soft));	/* soft: from the air; more: what the code says */
	for (int r = 0; r < rounds; r++) {
		for (int f = 0; f < 4; f++) {
			fixed(known, train, 61, 26);
			known[60] = known[87] = -certain;	/* the flags of a broadcast block */
			for (int i = 0; i < GSM_BURST; i++) if (known[i] == 0) known[i] = more[f][i];
			memset(sum, 0, sizeof(sum));
			for (int m = 0; m < n; m++) {
				burst(w, v, nbits, at[m][f], known, w->out);
				for (int i = 0; i < GSM_BURST; i++) sum[i] += w->out[i];
			}
			memcpy(soft[f], sum, sizeof(sum));
		}
		for (int k = 0; k < 456; k++) w->code[k] = soft[k % 4][place(k)];
		code(w, w->code, 228, w->code, b);	/* in place: it reads a pair before it writes it */
		if (parity(b, 184, 0x4820009ULL, 40)) {
			memset(out, 0, 23);
			for (int i = 0; i < 184; i++) out[i / 8] |= (uint8_t)(b[i] << (i % 8));
			return true;
		}
		for (int k = 0; k < 456; k++) more[k % 4][place(k)] = clip(0.7f * w->code[k], 12);
	}
	return false;
}

bool gsmb_look(struct gsmb_work *w, const uint8_t *v, int nbits)
{
	unlearned(w);
	for (int from = 0, tries = 0; tries < 6; tries++) {
		const int t = gsmb_tone(v, nbits, from);
		int at = t + GSMB_FRAME;
		if (t < 0) return false;
		if (fit(w, v, nbits, &at, 12 * K, gsm_sync, 42, 64) >= roughly) return true;
		from = t + 400 * K;
	}
	return false;
}

int gsmb_read(struct gsmb_work *w, const uint8_t *v, int nbits, struct gsm_cell *c, bool *tone)
{
	enum { most = 4, most_syncs = 24 };
	memset(c, 0, sizeof(*c)), c->bsic = -1, *tone = false;
	int at = -1, syncs[most_syncs], n = 0;
	unlearned(w);
	for (int from = 0, tries = 0; tries < 40 && n < most_syncs; tries++) {
		const int t = gsmb_tone(v, nbits, from);
		if (t < 0) break;
		*tone = true;
		syncs[n] = t + GSMB_FRAME;
		if (fit(w, v, nbits, &syncs[n], 12 * K, gsm_sync, 42, 64) >= roughly) n++;
		from = t + 400 * K;
	}
	for (int round = 0; round < 2; round++) {
		for (int i = 0; i < n; i++) (void)(round && fit(w, v, nbits, &syncs[i], 3 * K, gsm_sync, 42, 64)), look_at(w, v, nbits, syncs[i] + 42 * K, gsm_sync, 64);
		learn(w);
	}
	for (int i = 0; i < n && at < 0; i++) if (sync_burst(w, v, nbits, syncs[i], c)) at = syncs[i];
	if (at < 0) return -1;
	const int t3 = (int)(c->fn % 51), tc = (int)(c->fn / 51 % 8);
	const uint8_t *train = gsm_train[c->bsic & 7];
	/* The chip's clock is exact (sub_rx.c), so all bursts of this slot lie on one line: where, most of their training bits agree on. */
	enum { frames = GSMB_READ / GSMB_FRAME + 1, side = 3 * K };
	int where_is[frames], says_so[2 * side + 1] = {0};
	bool is[frames];
	const int mine = at / GSMB_FRAME;
	int fits = 0, bursts = 0, off = 0;
	uint8_t e[GSM_BURST];
	#define T51(f) (((t3 + (f) - mine) % 51 + 51) % 51)	/* a frame's place in the 51 */
	#define SILENT(t) ((t) < 50 && (t) % 10 == 0)
	#define SYNC(t) ((t) < 50 && (t) % 10 == 1)
	#define PLACE(f) (at + (int)lrintf((float)((f) - mine) * GSMB_STEP))
	memset(w->seen, 0, sizeof(w->seen));
	for (int f = 0; f < frames; f++) {
		const int t = T51(f), p = PLACE(f);
		int q = p;
		where_is[f] = -1, is[f] = false;
		if (SILENT(t) || p < 0 || p + LONG > nbits) continue;
		is[f] = fit(w, v, nbits, &q, side, SYNC(t) ? gsm_sync : train, SYNC(t) ? 42 : 61, SYNC(t) ? 64 : 26) >= (SYNC(t) ? 0.5f : 0.65f);
		if (is[f] && q - p >= -side && q - p <= side) says_so[q - p + side] += 2, where_is[f] = q - p;
	}
	for (int i = 0, most = 0; i <= 2 * side; i++) {	/* neighbours count half */
		const int m = says_so[i] + (i ? says_so[i - 1] / 2 : 0) + (i < 2 * side ? says_so[i + 1] / 2 : 0);
		if (m > most) most = m, off = i - side;
	}
	for (int f = 0; f < frames; f++) {
		const int t = T51(f), p = PLACE(f) + off;
		const bool there = is[f] && abs(where_is[f] - off) <= K / 2;
		where_is[f] = -1;
		if (SILENT(t) || p < 0 || p + LONG > nbits) continue;
		where_is[f] = p;
		if (!SYNC(t)) bursts++, fits += there;
		else if (there) sync_bits(c->bsic, (c->fn + (uint32_t)(f - mine + 2715648)) % 2715648, e), look_at(w, v, nbits, p, e, GSM_BURST);
	}
	/* Ten bits of parity let one wrong sync burst in a thousand pass: the others in this slot must have the training bits it names. */
	if (fits * 2 < bursts) return c->bsic = -1, -1;
	learn(w);
	for (int what = 2; what < 4 && !c->has_ci; what++) {	/* system information 3, or if that is not to be read 4 */
		int where[most][4], n = 0;
		for (int m = -8; m < 40 && n < most; m++) {
			if ((tc + m + 8) % 4 != what) continue;
			bool all = true;
			for (int f = 0; f < 4 && all; f++) {
				const int g = mine + 51 * m + 2 + f - t3;
				where[n][f] = g >= 0 && g < frames ? where_is[g] : -1;
				all = where[n][f] >= 0 && where[n][f] + LONG <= nbits;
			}
			if (!all) continue;
			uint8_t b[23];
			n++;
			if (message(w, v, nbits, (const int (*)[4])&where[n - 1], 1, train, b) || (n > 1 && message(w, v, nbits, (const int (*)[4])where, n, train, b))) {
				c->blocks++, (void)gsm_si(b, c);
				if (what == 2 ? c->has_ci : c->known) break;
			} else c->bad++;
		}
	}
	return 0;
}
