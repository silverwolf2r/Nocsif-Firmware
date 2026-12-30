/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* The loop of "Watch for changes" (NocSif's src/ltewatch.c) with a made-up receiver, clock and flash: order, giving way, incomplete
 * searches, storage, and that a bench session never touches the real baseline. On the PC, in this component's folder:
 *   python -m ziglang cc -std=gnu11 -Wall -Wextra -O1 -Iinclude -I../../src tests/watch_test.c scan/base.c -lm -o watch_test && ./watch_test */
#include <errno.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nomodem.h"
#include "nvs_pc.h"

/* ---- the made-up watch ---- */

static int64_t clock_us = 1000000;
static bool lte_boot = true, streaming, wrote_in_stream;
static int batt = 80, writes;
static enum { NOCSIF_CHG_DISCHARGING, NOCSIF_CHG_CHARGING } chg;
static void pc_nvs_wrote(void) { writes++, wrote_in_stream |= streaming; }
static int64_t esp_timer_get_time(void) { return clock_us; }
static bool nocsif_ltemode_active(void) { return lte_boot; }
static int nocsif_power_batt_pct(void) { return batt; }
static int nocsif_power_charging(void) { return (int)chg; }

/* The receiver: a job runs until job_end(). */
static struct nomodem_now rx;
static struct nomodem_heard out;
static int asked[256], nasked, bands[256];
static bool rx_stop;
static int32_t cover_to;	/* the present search leaves out what is above; 0: nothing */
void nomodem_now(struct nomodem_now *to) { *to = rx; }
void nomodem_heard(struct nomodem_heard *to) { *to = out; }
bool nomodem_streaming(void) { return streaming; }
void nomodem_stop(void) { if (rx.job != NOMODEM_IDLE) rx_stop = true; }
void nomodem_cover(int kind, int band, struct base_cover *to)
{
	(void)band;
	to->n = 0;
	(void)base_cover_add(to, kind == CELLSCAN_KIND_GSM ? 1805000 : 1840000, 2690000);
}
static bool start_job(int job)
{
	if (rx.job != NOMODEM_IDLE || rx.rc) return false;
	rx.job = (uint8_t)job, rx_stop = false, rx.now_kind = 0;
	return true;
}
bool nomodem_listen(int kind, int band)
{
	if (!start_job(NOMODEM_LISTEN)) return false;
	rx.now_kind = (uint8_t)kind;
	asked[nasked & 255] = kind, bands[nasked++ & 255] = band;
	return true;
}
bool nomodem_play(void *recording, size_t bytes, int32_t khz, bool watch)
{
	(void)bytes, (void)khz, (void)watch;
	free(recording);
	if (!start_job(NOMODEM_LISTEN)) return false;
	rx.now_kind = CELLSCAN_KIND_GSM;
	return true;
}

#define LTEWATCH_TEST 1
#include "../../../src/ltewatch.c"

/* ---- the test ---- */

static int checks, failed;
static void check(bool good, int line, const char *what) { checks++; if (!good) failed++, printf("line %d: %s\n", line, what); }
#define CHECK(x) check(x, __LINE__, #x)

static cellscan_cell_t air[NOMODEM_HEARD];
static int nair;
static int told[LTEWATCH_NEWS];
static cellscan_cell_t about;

static cellscan_cell_t tower(int kind, int32_t khz, int pci, int snr, int mnc, uint32_t id)
{
	return (cellscan_cell_t){.khz = khz, .pci = (uint16_t)pci, .snr_x10 = (int16_t)(10 * snr), .signal_x10 = (int16_t)(10 * snr - 600), .mcc = 310, .mnc = (uint16_t)mnc, .mnc_digits = 3,
				 .tac = 7000, .cell_id = id, .tdd_config = -1, .tdd_ssp = -1,
				 .flags = (uint8_t)(CELLSCAN_F_MIB | (id ? CELLSCAN_F_SIB1 : 0) | (kind == CELLSCAN_KIND_GSM ? CELLSCAN_F_GSM : kind == CELLSCAN_KIND_UMTS ? CELLSCAN_F_UMTS : kind == CELLSCAN_KIND_NR ? CELLSCAN_F_NR : 0))};
}

static void tick(void)
{
	cellscan_cell_t c;
	for (;;) {
		const ltewatch_news_t n = nocsif_ltewatch_tick(&c);
		if (!n) break;
		told[n]++;
		if (n <= LTEWATCH_CHANGE) about = c;
	}
}
static void pass(int seconds) { for (int i = 0; i < 2 * seconds; i++) clock_us += 500000, tick(); }

/* The present search ends: it heard what is on the air, or it was stopped, or it missed something. */
static void job_end(int missed)
{
	if (rx.job == NOMODEM_LISTEN) {
		memset(&out, 0, sizeof(out));
		out.kind = rx.now_kind;
		out.stopped = rx_stop, out.missed = (uint16_t)missed, out.whole = !rx_stop && !missed && !rx.rc;
		nomodem_cover(out.kind, 0, &out.cover);
		if (cover_to) out.cover.n = 0, (void)base_cover_add(&out.cover, 1840000, cover_to);
		for (int i = 0; i < nair; i++) if (base_kind(air[i].flags) == out.kind && !(rx_stop && i)) out.cell[out.n++] = air[i];
		if (missed || rx.rc) out.n /= 2;
		rx.heard_seq++;
	}
	rx.job = NOMODEM_IDLE;
}
static void rounds(int parts)
{
	for (int i = 0; i < parts; i++) {
		if (rx.job != NOMODEM_LISTEN) pass(1);
		CHECK(rx.job == NOMODEM_LISTEN);
		pass(3);
		job_end(0);
		tick();
	}
}
static ltewatch_t st(void) { ltewatch_t s; nocsif_ltewatch_get(&s); return s; }
static void told_nothing(void) { for (int i = 0; i < LTEWATCH_NEWS; i++) CHECK(!told[i]); }
static void restart(void) { free(w), w = NULL, memset(&rx, 0, sizeof(rx)), streaming = false; }

static void usual(void)
{
	nair = 0;
	for (int i = 0; i < 6; i++) air[nair++] = tower(CELLSCAN_KIND_LTE, 1935000 + 10000 * i, 10 + i, 20, 260, 5000 + (uint32_t)i);
	air[nair++] = tower(CELLSCAN_KIND_NR, 2506950, 300, 22, 260, 9000);
	air[nair++] = tower(CELLSCAN_KIND_UMTS, 1962400, 80, 15, 410, 777);
}

static void learning(void)
{
	usual();
	tick();
	CHECK(!st().have && st().mode == LTEWATCH_OFF);
	CHECK(!nocsif_ltewatch_start(false));				/* nothing to compare with */
	CHECK(nocsif_ltewatch_learn(CELLSCAN_KIND_ALL, 254, 0, false));
	CHECK(st().mode == LTEWATCH_LEARN && st().kinds == 15);
	rounds(4);
	CHECK(nasked == 5 && asked[0] == CELLSCAN_KIND_GSM && asked[1] == CELLSCAN_KIND_UMTS && asked[2] == CELLSCAN_KIND_LTE && asked[3] == CELLSCAN_KIND_NR);
	CHECK(bands[2] == 254 && bands[3] == 0 && bands[0] == 0);
	CHECK(st().round == 1 && !st().have && !writes);
	rounds(3);
	/* The last part has holes: it is searched again, and nothing of it is learned */
	pass(1), CHECK(rx.now_kind == CELLSCAN_KIND_NR);
	job_end(2), tick();
	CHECK(st().mode == LTEWATCH_LEARN && !st().have);
	/* Nor when it had to leave out a band */
	pass(1), CHECK(rx.now_kind == CELLSCAN_KIND_NR);
	cover_to = 2000000, job_end(0), cover_to = 0, tick();
	CHECK(st().mode == LTEWATCH_LEARN && !st().have);
	pass(1), CHECK(rx.job == NOMODEM_LISTEN && rx.now_kind == CELLSCAN_KIND_NR);
	job_end(0), tick();
	CHECK(told[LTEWATCH_LEARNED] == 1 && st().mode == LTEWATCH_WATCH && st().have && st().known == 8);
	CHECK(writes == 1);						/* at once, while the receiver is free */
	struct base b;
	nocsif_ltewatch_base(&b);
	for (int i = 0; i < b.n; i++) CHECK(b.cell[i].seen == 2);
	told[LTEWATCH_LEARNED] = 0;
}

static void watching(void)
{
	/* A tower in a band that a search leaves out is not gone */
	const cellscan_cell_t nr = air[6];
	CHECK(nr.khz == 2506950);
	air[6] = air[7], nair = 7, cover_to = 2000000;
	rounds(12);
	told_nothing();
	CHECK(!st().changes && !st().holes);
	air[7] = air[6], air[6] = nr, nair = 8, cover_to = 0;
	w->round = 0;
	rounds(12);
	told_nothing();
	CHECK(st().round == 3 && !st().changes && writes == 1);
	air[nair++] = tower(CELLSCAN_KIND_LTE, 2120000, 200, 18, 260, 6001);
	rounds(4);
	CHECK(told[LTEWATCH_CHANGE] == 1 && !told[LTEWATCH_ODD] && about.pci == 200 && about.why & CELLSCAN_WHY_NEW);
	rounds(4);
	CHECK(told[LTEWATCH_CHANGE] == 1);				/* only once */
	air[nair++] = tower(CELLSCAN_KIND_GSM, 1850200, 21, 30, 260, 1);
	rounds(4);
	CHECK(told[LTEWATCH_ODD] == 1 && told[LTEWATCH_CHANGE] == 1 && about.flags & CELLSCAN_F_GSM && about.why & CELLSCAN_WHY_2G);
	CHECK(st().changes == 2 && st().odd == 1);
	/* one that was usual goes off the air */
	air[0] = air[--nair], air[nair] = (cellscan_cell_t){0};		/* (the 2G one takes its place) */
	rounds(4);
	CHECK(told[LTEWATCH_CHANGE] == 1);				/* one round is not enough */
	rounds(4);
	CHECK(told[LTEWATCH_CHANGE] == 2 && about.why & CELLSCAN_WHY_GONE && about.pci == 10 && st().changes == 3);
	CHECK(writes == 1);						/* what a search finds is not kept */
	memset(told, 0, sizeof(told));
}

static void accepting(void)
{
	cellscan_cell_t c[CELLSCAN_CELLS];
	CHECK(nocsif_ltewatch_changes(c) == 3 && c[0].why & CELLSCAN_WHY_ODD);
	CHECK(nocsif_ltewatch_accept(&c[0]) && !nocsif_ltewatch_accept(&c[0]));
	CHECK(st().changes == 2 && st().known == 9 && st().unsaved);
	/* The receiver is at work in a stream: the flash waits */
	pass(1);
	CHECK(rx.job == NOMODEM_LISTEN && writes == 1);
	streaming = true, rx.now_kind = CELLSCAN_KIND_LTE;
	pass(30);
	CHECK(writes == 1);
	streaming = false;
	pass(1);
	CHECK(writes == 2 && !st().unsaved);
	CHECK(nocsif_ltewatch_accept(NULL) && !st().changes && st().known == 9);	/* one more, one less */
	rx.now_kind = CELLSCAN_KIND_GSM;
	pass(60);
	CHECK(writes == 2);						/* a stream may begin any moment: better wait for the end */
	job_end(0), tick();
	CHECK(writes == 3);
	w->done = 0;
	rounds(8);
	told_nothing();
	CHECK(!st().changes);
}

static void giving_way(void)
{
	pass(1);
	const int kind = rx.now_kind, before = nasked;
	CHECK(rx.job == NOMODEM_LISTEN);
	nair = 0;							/* a stopped search hears next to nothing */
	for (int i = 0; i < 5; i++) {
		nomodem_stop();						/* as a screen does */
		job_end(0);
		CHECK(start_job(NOMODEM_LIVE));
		pass(20);
		CHECK(st().paused && st().mode == LTEWATCH_WATCH && rx.job == NOMODEM_LIVE && !rx_stop);
		job_end(0);
		pass(3);
		CHECK(rx.job == NOMODEM_IDLE);				/* the user may want something else yet */
		pass(2);
		CHECK(rx.job == NOMODEM_LISTEN && rx.now_kind == kind && !st().paused);
	}
	CHECK(nasked == before + 5);
	told_nothing();
	CHECK(!st().changes && !st().lost);
	usual();
	air[nair++] = tower(CELLSCAN_KIND_LTE, 2120000, 200, 18, 260, 6001);
	air[0] = tower(CELLSCAN_KIND_GSM, 1850200, 21, 30, 260, 1);
}

static void holes(void)
{
	/* incomplete searches, round after round: nothing is gone; what is new still counts */
	const int was = nair;
	nair = 0;
	for (int i = 0; i < 24; i++) { pass(1); CHECK(rx.job == NOMODEM_LISTEN); job_end(1), tick(); }
	told_nothing();
	CHECK(st().holes == 15 && !st().changes && !st().lost);
	nair = was;
	rounds(4);
	CHECK(!st().holes);
	told_nothing();
	air[nair++] = tower(CELLSCAN_KIND_GSM, 1860200, 5, 30, 1, 99), air[nair - 1].mcc = 1;
	for (int i = 0; i < 2; i++) air[nair] = air[nair - 1], nair++;	/* (the second half of what is there is lost) */
	for (int i = 0; i < 4; i++) { pass(1); job_end(1), tick(); }
	CHECK(told[LTEWATCH_ODD] == 1 && about.why & CELLSCAN_WHY_TEST);
	CHECK(nocsif_ltewatch_accept(NULL));
	nair -= 3;
	memset(told, 0, sizeof(told));
	/* carried away: everything is gone, one alert */
	nair = 0;
	rounds(12);
	CHECK(told[LTEWATCH_LOST] == 1 && !told[LTEWATCH_CHANGE] && !told[LTEWATCH_ODD] && st().lost);
	usual();
	memset(told, 0, sizeof(told));
}

static void storing(void)
{
	pass(1);							/* a search is on */
	struct base a, b;
	nocsif_ltewatch_base(&a);
	const int had = writes;
	restart();							/* any: a crash, too */
	tick();
	nocsif_ltewatch_base(&b);
	CHECK(st().mode == LTEWATCH_OFF && st().have && !st().changes && a.n == b.n && !memcmp(a.cell, b.cell, a.n * sizeof(a.cell[0])));
	CHECK(!memcmp(a.cover, b.cover, sizeof(a.cover)) && a.kinds == b.kinds && a.lte_band == b.lte_band && a.rounds == b.rounds);
	CHECK(writes == had);
	pass(10);
	CHECK(rx.job == NOMODEM_IDLE);					/* it watches when the user says so */

	/* learning anew: the earlier baseline stays until the new one is complete */
	CHECK(nocsif_ltewatch_learn(CELLSCAN_KIND_LTE, 2, 0, false));
	rounds(1);
	CHECK(st().have && st().known == a.n && writes == had);
	for (int i = 1; i < 5; i++) { pass(1); job_end(5), tick(); }
	CHECK(st().mode == LTEWATCH_LEARN && !told[LTEWATCH_END_UNHEARD]);	/* four incomplete tries: it goes on; the fifth is the last */
	pass(1); job_end(5), tick();
	CHECK(told[LTEWATCH_END_UNHEARD] == 1 && st().mode == LTEWATCH_OFF && st().ended == LTEWATCH_END_UNHEARD && st().known == a.n && st().kinds == 15);
	restart(), tick();
	CHECK(st().known == a.n);

	/* the user stops it in the middle of a search: that one's result is nobody's */
	CHECK(nocsif_ltewatch_start(false) && !st().ended);
	pass(1);
	nocsif_ltewatch_stop();
	CHECK(rx_stop && st().mode == LTEWATCH_OFF);
	CHECK(nocsif_ltewatch_learn(CELLSCAN_KIND_LTE, 254, 0, false));	/* and at once something else */
	nair = 0, job_end(0), usual(), tick();
	CHECK(st().round == 0 && !st().done);
	pass(1);
	CHECK(rx.job == NOMODEM_LISTEN && rx.now_kind == CELLSCAN_KIND_LTE);
	nocsif_ltewatch_stop(), job_end(0), pass(1);
	CHECK(rx.job == NOMODEM_IDLE && st().known == a.n);

	/* a blob of another version, or a damaged one */
	struct pc_nvs *k = pc_nvs_find("cells");
	k->data[0]++;
	restart(), tick();
	CHECK(!st().have);
	k->data[0]--, k->len--;
	restart(), tick();
	CHECK(!st().have);
	k->len++;
	restart(), tick();
	CHECK(st().known == a.n);
	memset(told, 0, sizeof(told));
}

static void bench(void)
{
	struct base real, b;
	nocsif_ltewatch_base(&real);
	uint8_t kept[2048];
	const size_t len = pc_nvs_find("cells")->len;
	memcpy(kept, pc_nvs_find("cells")->data, len);

	CHECK(!nocsif_ltewatch_feed(CELLSCAN_KIND_LTE, air, 1, true));	/* not into the real one */
	CHECK(nocsif_ltewatch_start(false));
	CHECK(!nocsif_ltewatch_feed(CELLSCAN_KIND_LTE, air, 1, true));
	CHECK(!nocsif_ltewatch_learn(CELLSCAN_KIND_LTE, 254, 0, true));	/* the real one is at work */
	nocsif_ltewatch_stop();
	CHECK(!nocsif_ltewatch_start(true) && !st().made_up);				/* made up, and nothing learned */
	CHECK(nocsif_ltewatch_learn(CELLSCAN_KIND_LTE | CELLSCAN_KIND_GSM, 254, 0, true) && st().made_up && !st().have);
	pass(10);
	CHECK(rx.job == NOMODEM_IDLE);					/* the radio is not asked */
	const cellscan_cell_t c = tower(CELLSCAN_KIND_LTE, 2115000, 77, 20, 260, 1234), g = tower(CELLSCAN_KIND_GSM, 1850200, 21, 30, 260, 1);
	for (int i = 0; i < 2; i++) {
		CHECK(nocsif_ltewatch_feed(CELLSCAN_KIND_GSM, NULL, 0, true) && !nocsif_ltewatch_feed(CELLSCAN_KIND_GSM, NULL, 0, true));
		CHECK(nocsif_ltewatch_feed(CELLSCAN_KIND_LTE, &c, 1, true));
	}
	tick();
	CHECK(told[LTEWATCH_LEARNED] == 1 && st().have && st().known == 1 && st().mode == LTEWATCH_WATCH);
	CHECK(pc_nvs_find("test") && pc_nvs_find("test")->len);
	air[0] = g, nair = 1;
	CHECK(nocsif_ltewatch_play(malloc(8), 8, 1850200));		/* the same through the readers */
	job_end(0), tick();
	CHECK(told[LTEWATCH_ODD] == 1 && st().changes == 1);
	CHECK(nocsif_ltewatch_accept(NULL));
	tick();
	restart(), tick();
	CHECK(!st().made_up && st().known == real.n);			/* a restart ends it */
	CHECK(nocsif_ltewatch_start(true) && st().known == 2 && st().made_up);
	CHECK(!nocsif_ltewatch_start(false));
	nocsif_ltewatch_forget();
	CHECK(!st().made_up && st().known == real.n && st().mode == LTEWATCH_OFF);
	tick();
	CHECK(!pc_nvs_find("test"));
	nocsif_ltewatch_base(&b);
	CHECK(!memcmp(&b, &real, sizeof(b)));
	CHECK(pc_nvs_find("cells")->len == len && !memcmp(kept, pc_nvs_find("cells")->data, len));
	usual();
	memset(told, 0, sizeof(told));
}

static void ends(void)
{
	CHECK(nocsif_ltewatch_start(false));
	pass(1);
	batt = 4;
	pass(1);
	CHECK(told[LTEWATCH_END_BATTERY] == 1 && st().mode == LTEWATCH_OFF && rx_stop);
	job_end(0), pass(1);
	chg = NOCSIF_CHG_CHARGING;
	CHECK(nocsif_ltewatch_start(false));
	pass(2);
	CHECK(st().mode == LTEWATCH_WATCH && rx.job == NOMODEM_LISTEN);
	nair = 0, rx.rc = -EIO, job_end(0), tick();			/* the radio went silent in the middle */
	CHECK(told[LTEWATCH_END_DEAF] == 1 && st().ended == LTEWATCH_END_DEAF && !st().changes);
	usual();
	restart(), tick();
	/* what was not saved yet, on the way out */
	CHECK(nocsif_ltewatch_start(false));
	rounds(8);
	cellscan_cell_t c[CELLSCAN_CELLS];
	const int n = nocsif_ltewatch_changes(c), had = writes, known = st().known;
	CHECK(n > 0);
	pass(1), streaming = true;
	CHECK(nocsif_ltewatch_accept(NULL));
	pass(200);
	CHECK(writes == had);
	streaming = false, job_end(0);
	nocsif_ltewatch_flush();
	CHECK(writes == had + 1);
	const int now = st().known;
	restart(), tick();
	CHECK(st().known == now && now != known);
	nocsif_ltewatch_forget(), tick();
	CHECK(!st().have && !pc_nvs_find("cells"));
	restart(), tick();
	CHECK(!st().have);
	lte_boot = false;
	restart();
	CHECK(!nocsif_ltewatch_learn(1, 0, 0, false) && !st().mode && !w);	/* a normal boot: no memory, nothing read */
}

int main(void)
{
	learning(), watching(), accepting(), giving_way(), holes(), storing(), bench(), ends();
	CHECK(!wrote_in_stream);
	printf("watch_test: %d checks, %d failed\n", checks, failed);
	return failed != 0;
}
