/* phone_dsp.c on the PC, with made-up sweeps. From components/nomodem:
 *   python -m ziglang cc -O1 -fsanitize=undefined -Iinclude tests/phone_test.c scan/phone_dsp.c -o phone_test.exe && ./phone_test.exe */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "phone_dsp.h"

static struct phone p;
static struct live l;
static uint32_t ms = 1000;
static int bad;

#define CHECK(x) do { if (!(x)) printf("wrong, line %d: %s\n", __LINE__, #x), bad++; } while (0)

int32_t live_khz(const struct live *q, int c) { return q->from + (int32_t)((int64_t)(q->to - q->from) * (2 * c + 1) / (2 * LIVE_W)); }

static float dice(void) { return (float)rand() / (float)RAND_MAX; }

static void put(int32_t from, int32_t to, float db)
{
	for (int c = 0; c < LIVE_W; c++) if (live_khz(&l, c) >= from && live_khz(&l, c) <= to) l.now[c] += 300.0f * powf(10, db / 10);
}

/* What sends: anywhere in lo .. hi, that wide, that loud, in that part of the sweeps. */
static struct { int32_t lo, hi, wide; float db, part; } tx[] = {
	{1877500, 1887500, 1500, 30, 0.5f},	/* phones on a tower's carrier */
	{1905000, 1905200, 200, 20, 0.4f},
	{2307000, 2307400, 400, 14, 0.3f},
};
enum { NTX = sizeof(tx) / sizeof(tx[0]) };

static void sweep(int step_ms)
{
	int32_t at[NTX];
	bool on[NTX];
	for (int i = 0; i < NTX; i++) at[i] = tx[i].lo + (int32_t)(dice() * (float)(tx[i].hi - tx[i].lo - tx[i].wide)), on[i] = dice() < tx[i].part;
	for (int i = 0; i < PHONE_PIECES; i++) {
		memset(&l, 0, sizeof(l));
		l.from = p.from[i], l.to = p.to[i];
		for (int c = 0; c < LIVE_W; c++) l.now[c] = l.to > l.from ? 300.0f * (0.7f + 0.6f * dice()) : -1;
		if (l.to > l.from) {
			put(1890000, 1890300, 25);	/* always there: no phone */
			for (int k = 0; k < NTX; k++) if (on[k]) put(at[k], at[k] + tx[k].wide, tx[k].db + 2 * dice());
		}
		phone_piece(&p, i, &l);
	}
	phone_sweep(&p, 0, ms += (uint32_t)step_ms);
}

/* The entry at khz; a carrier: that has it. */
static const struct phone_seen *entry(int32_t khz)
{
	for (int i = 0; i < p.nseen; i++) if (khz > p.seen[i].at.from - 300 && khz < p.seen[i].at.to + 300) return &p.seen[i];
	static const struct phone_seen none;
	return &none;
}

int main(void)
{
	struct phone_span c;
	CHECK(phone_uplink(2, 1962500, 10000, &c) && c.from == 1877500 && c.to == 1887500);
	CHECK(!phone_uplink(66, 2120000, 10000, &c));	/* they send at 1710 .. 1780 MHz: out of reach */

	/* All of them: three entries, the hopping one as its carrier. */
	phone_uplink(2, 1962500, 10000, &p.carrier[0]), p.ncarriers = 1;
	phone_begin(&p, 0, NULL);
	for (int i = 0; i < 100; i++) sweep(250);
	CHECK(p.nseen == 3);
	CHECK(entry(1882500)->carrier && entry(1882500)->at.from == 1877500 && entry(1882500)->at.to == 1887500);
	CHECK(entry(1905100)->score && !entry(1905100)->carrier && entry(1905100)->at.to - entry(1905100)->at.from < 800);
	CHECK(entry(2307200)->score && entry(1882500)->score > entry(1905100)->score);

	/* Only the narrow one: the louder one must not count. It still learns for two seconds, though a sweep is short now. */
	const int before = entry(1882500)->times;
	phone_begin(&p, 0, entry(1905100));
	CHECK(p.nseen == 3 && !p.to[1]);
	int learnt = 0, heard = 0, other = 0;
	for (int i = 1; i <= 400; i++) {
		sweep(50);
		if (!learnt && p.learnt >= PHONE_LEARN) learnt = i;
		if (p.score) heard++, other += abs(p.khz - 1905100) > 300;
	}
	CHECK(learnt >= 30 && learnt <= 50 && heard > 100 && !other && entry(1882500)->times == before);

	/* Only the carrier. */
	phone_begin(&p, 0, entry(1882500));
	heard = other = 0;
	for (int i = 0; i < 400; i++) {
		sweep(50);
		if (p.score) heard++, other += p.khz < 1877500 || p.khz > 1887500;
	}
	CHECK(heard > 120 && !other);

	/* It goes further away: so does its entry. */
	const int near = entry(1882500)->score;
	tx[0].db = 14;
	for (int i = 0; i < 200; i++) sweep(50);
	CHECK(entry(1882500)->score < near - 10);

	/* Silence: they are forgotten. */
	for (int i = 0; i < NTX; i++) tx[i].part = -1;
	phone_begin(&p, 0, NULL);
	for (int i = 0; i < 500; i++) sweep(250);
	CHECK(!p.nseen);

	/* Many: each its own entry, and no more than fit. */
	for (int s = 0; s < 60; s++) {
		for (int k = 0; k < NTX; k++) tx[k].lo = 1888000 + 3000 * ((s * 3 + k) % 9), tx[k].hi = tx[k].lo + 300, tx[k].wide = 300, tx[k].db = 20, tx[k].part = 2;
		sweep(250);
	}
	CHECK(p.nseen >= 8 && p.nseen <= PHONE_SEEN);

	/* Another country: other pieces, none of these. */
	phone_begin(&p, 1, NULL);
	CHECK(!p.nseen);
	puts(bad ? "phone_test: WRONG" : "phone_test: all right");
	return bad;
}
