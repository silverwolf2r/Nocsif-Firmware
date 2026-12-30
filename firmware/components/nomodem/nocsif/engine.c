/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* nomodem.h: the scan task, its jobs, and the hooks the scans call (watch.h). From NoModem's watch.c and app_main.c. */
#include <errno.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include <esp_sdr/esp_sdr.h>
#include <esp_sdr/esp_sdr_rx.h>

#include "bands.h"
#include "live.h"
#include "lte_phy_internal.h"
#include "nomodem.h"
#include "narrow.h"
#include "nomodem_mem.h"
#include "old_scan.h"
#include "play.h"
#include "scan.h"
#include "sdr_os.h"
#include "sub_scan.h"
#include "watch.h"

#define P sdr_console_printf

/* The screens' core is 1: the scans take 0, where Wi-Fi and Bluetooth would be, below everything that has a job there; the
 * decoder's helper (phy_worker.c) sits on the other one. */
/* Not above the main task (1), on the same core: that one takes locks that others wait for. At 2 it held the I2C bus, and with it the touch panel,
 * for 8 s while a self-test computed. Whatever needs more than its turn (a stream) asks for it. */
enum { scan_core = 0, scan_prio = 1, hang_s = 60, longest_s = 45 * 60 };
_Static_assert(NOMODEM_STACK_END - NOMODEM_STACK_START == 16384, "the scan task's stack, as NoModem has it");

static const char TAG[] = "lte";

struct job {
	uint8_t what;		/* enum nomodem_job; IDLE: an odd one, by `other` */
	uint8_t kind, other;
	int16_t lte_band, nr_band;
	int32_t khz;
	int32_t a, b;
	void *mem;		/* a scan: a recording instead of the radio */
	bool hunt;
	cellscan_cell_t cell;
};
enum { OTHER_NONE, OTHER_XTAL, OTHER_SPAN, OTHER_DIAG, OTHER_SPEED };

enum { READINGS = 32 };	/* two seconds of a hunt */

/* All of it is PSRAM, taken in LTE mode only. */
struct engine {
	struct nomodem_host host;
	struct job job;
	cellscan_box_t box;
	struct nomodem_heard heard;
	struct cell cells[SCAN_CELLS_MAX];
	struct nomodem_reading reading[READINGS];	/* a ring */
	uint32_t nreadings;	/* so far, in all hunts */
	struct phone_seen seen[PHONE_SEEN];
	int nseen;
	struct phone_seen only;	/* of the job: at.to 0: none */
	struct live shown;
	char line[256];
	size_t line_n;
};
static struct engine *e;
static struct nomodem_now now;
static portMUX_TYPE now_lock = portMUX_INITIALIZER_UNLOCKED;
static SemaphoreHandle_t list_lock, hunt_lock, live_lock;
static TaskHandle_t task;
static volatile bool stop, busy, late;	/* late: it is not the user who stops it */
static volatile int want_view;
static bool hunt_runs;
static int64_t job_started, part_started;
static volatile uint32_t alive_ms;
static float faced = -1;
static int32_t span_all;
static int collect;
static uint32_t before;	/* the list's cells from the scan's earlier parts */
/* The present job's list: e->box.cells, which everybody sees and the mailbox keeps, or e->heard.cell. */
static struct { cellscan_cell_t *cell; uint32_t n, max; } list;
static unsigned news;	/* nr_scan_news or old_scan_news as the list has it */

static uint32_t ms_now(void) { return (uint32_t)(esp_timer_get_time() / 1000); }

#define SET(...) do { portENTER_CRITICAL(&now_lock); __VA_ARGS__; portEXIT_CRITICAL(&now_lock); } while (0)

/* ---- the report: NoModem's console output, line by line ---- */

int sdr_console_vprintf(const char *fmt, va_list ap)
{
	char s[200];
	const int n = vsnprintf(s, sizeof(s), fmt, ap);
	if (!e) return n;
	for (const char *c = s; *c; c++) {
		if (*c != '\n' && e->line_n < sizeof(e->line) - 1) { e->line[e->line_n++] = *c; continue; }
		e->line[e->line_n] = 0;
		if (e->line_n) {
			ESP_LOGI(TAG, "%s", e->line);
			if (e->host.said) e->host.said(e->line);
		}
		e->line_n = 0;
	}
	return n;
}

int sdr_console_printf(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	const int n = sdr_console_vprintf(fmt, ap);
	va_end(ap);
	return n;
}

/* The scans look for a key between two steps: stop. */
int sdr_console_getc(void) { return stop ? 'q' : -1; }

/* ---- the crystal ---- */

static bool wait_held(void);

static void xtal_is(bool known, int32_t ppb) { SET(now.xtal_known = known; now.xtal_rough = false; now.xtal_ppb = known ? ppb : 0); }
static int xtal_state(void) { return !now.xtal_known ? XTAL_UNKNOWN : now.xtal_rough ? XTAL_ROUGH : XTAL_EXACT; }

/* The LoRa chip has a better crystal: how far ours is off without a tower. What a tower told before counts for more, unless it no longer fits (heat,
 * years). Not stored: it is measured again at every start, and before each 4G and 5G search: true: now.xtal_ppb is right to some 2 ppm now. */
static bool xtal_by_lora(void)
{
	enum { fits_ppb = 3000, near_ppb = 2000 };
	int32_t ppb;
	if (wait_held() || sub_scan_xtal(&ppb) != 0 /* it has the bus for a second */ || labs(ppb) > SCAN_XTAL_MAX_PPB) return false;
	P("crystal: %ld ppb by the LoRa chip%s\n", (long)ppb, !now.xtal_known ? "" : labs(ppb - now.xtal_ppb) <= fits_ppb ? ", the stored one fits" : ", the stored one does not fit");
	if (now.xtal_known && !now.xtal_rough && labs(ppb - now.xtal_ppb) <= fits_ppb) return labs(ppb - now.xtal_ppb) <= near_ppb;
	SET(now.xtal_known = now.xtal_rough = true; now.xtal_ppb = ppb);
	return true;
}

bool cell_scan_xtal_known(void) { return now.xtal_known; }

void cell_scan_xtal_clear(void)
{
	(void)esp_sdr_set_freq_corr_ppb(0);
	xtal_is(false, 0);
	if (e->host.xtal_save) e->host.xtal_save(false, 0);
}

/* After a scan: measured again on the strongest cell; stored when new or off by more than the tolerance (cells drift a little). */
static void calibrate(int n)
{
	enum { tolerance_ppb = 1000 };
	int32_t ppb;
	int which;
	if (scan_xtal_measure(e->cells, n, &ppb, &which) != 0) return;
	if (labs(ppb) > SCAN_XTAL_MAX_PPB) {
		P("crystal: %ld ppb is beyond +-%d ppm: not used\n", (long)ppb, SCAN_XTAL_MAX_PPB / 1000);
		return;
	}
	const bool store = !now.xtal_known || now.xtal_rough || labs(now.xtal_ppb - ppb) > tolerance_ppb;
	P("crystal: %ld ppb (cell at %ld.%ld MHz, PCI %d)%s\n", (long)ppb, (long)(e->cells[which].khz / 1000), (long)(e->cells[which].khz % 1000 / 100),
	  e->cells[which].pci, store ? ", stored" : ", as before");
	if (store) {
		xtal_is(true, ppb);
		if (e->host.xtal_save) e->host.xtal_save(true, ppb);
	}
	(void)esp_sdr_set_freq_corr_ppb(now.xtal_ppb);
	scan_xtal_fresh = true;
}

/* ---- what the 4G scan covers ---- */

/* Every FDD band the radio reaches (1840-2780 MHz), and the TDD bands with them; kHz. */
static const int32_t all_ranges[][2] = {
	{1840000, 1880000}, {1930000, 2020000}, {2110000, 2200000}, {2350000, 2360000}, {2620000, 2690000},
};
static const int32_t every_range[][2] = {
	{1840000, 1920000}, {1930000, 2025000}, {2110000, 2200000}, {2300000, 2400000}, {2496000, 2690000},
};

/* one: the caller's room for a single range */
static int lte_ranges(int band, int32_t khz, int32_t one[1][2], const int32_t (**r)[2])
{
	*r = (const int32_t (*)[2])one;
	if (khz) return one[0][0] = khz - 1000, one[0][1] = khz + 1000, 1;
	if (band == CELLSCAN_BAND_ALL) return *r = every_range, (int)(sizeof(every_range) / sizeof(every_range[0]));
	if (band == CELLSCAN_BAND_ALL_FDD) return *r = all_ranges, (int)(sizeof(all_ranges) / sizeof(all_ranges[0]));
	return scan_band_range(band, one[0]) ? 1 : 0;
}

int32_t scan_lte_span(int band, int32_t khz)
{
	const int32_t (*r)[2];
	int32_t one[1][2], sum = 0;
	for (int i = lte_ranges(band, khz, one, &r); i-- > 0;) sum += r[i][1] - r[i][0];
	return sum;
}

/* low: with what the LoRa chip hears */
static void cover(int kind, int band, bool low, struct base_cover *to)
{
	const int32_t (*r)[2];
	int32_t some[2 * BASE_RANGES][2];
	int n;
	if (kind == CELLSCAN_KIND_LTE) n = lte_ranges(band, 0, some, &r);
	else if (kind == CELLSCAN_KIND_NR) n = nr_scan_ranges(band, some, 2 * BASE_RANGES), r = (const int32_t (*)[2])some;
	else n = old_scan_ranges(kind == CELLSCAN_KIND_UMTS, &r);
	to->n = 0;
	for (int i = 0; i < n; i++) (void)base_cover_add(to, r[i][0], r[i][1]);
	n = low && kind & CELLSCAN_KIND_OLD ? sub_scan_ranges(&r) : 0;
	for (int i = 0; i < n; i++) (void)base_cover_add(to, r[i][0], r[i][1]);
}
void nomodem_cover(int kind, int band, struct base_cover *to) { cover(kind, band, true, to); }

/* ---- the list ---- */

/* Everybody else reads e->box under the lock; the scan task alone writes it, also under the lock. */
static void list_begin(void) { xSemaphoreTake(list_lock, portMAX_DELAY); }
static void list_end(void)
{
	const bool ours = list.cell == e->box.cells;
	if (ours) {
		e->box.ncells = list.n;
		e->box.state = CELLSCAN_ST_RUNNING;
		cellscan_box_write(&e->box);	/* a crash or a reset keeps what is known */
	}
	xSemaphoreGive(list_lock);
	SET(now.list_seq += ours; now.found = (uint16_t)list.n);
}

static int16_t x10(float v) { return (int16_t)lroundf(fmaxf(-3000.0f, fminf(3000.0f, v * 10.0f))); }

static void more_networks(cellscan_cell_t *o, int mcc, int mnc, int digits)
{
	if (o->nmore >= sizeof(o->more) / sizeof(o->more[0])) return;
	o->more[o->nmore].mcc = (uint16_t)mcc;
	o->more[o->nmore++].mnc = (uint16_t)(mnc | (digits == 3 ? 0x8000 : 0));
}

/* Room for one more behind the earlier parts' cells: when the list is full, the weakest of those makes room. NULL: none. */
static cellscan_cell_t *more(void)
{
	if (list.n == list.max) {
		if (!before) return NULL;
		uint32_t w = 0;
		for (uint32_t i = 1; i < before; i++) if (list.cell[i].snr_x10 < list.cell[w].snr_x10) w = i;
		memmove(&list.cell[w], &list.cell[w + 1], (--list.n - w) * sizeof(list.cell[0]));
		before--;
	}
	return &list.cell[list.n++];
}

static void take_lte(const struct cell *c, int n)
{
	list.n = before;
	for (int i = 0; i < n; i++, c++) {
		cellscan_cell_t *const o = more();
		if (!o) break;
		*o = (cellscan_cell_t){.khz = c->khz, .signal_x10 = x10(c->signal_db), .snr_x10 = x10(c->snr_db),
				       .pci = (uint16_t)c->pci, .band = (uint8_t)scan_cell_band(c), .nprb = (uint8_t)c->nprb,
				       .ports = (uint8_t)c->ports, .tdd_config = -1, .tdd_ssp = -1};
		if (c->layout >= CS_TDD_NORMAL) o->flags |= CELLSCAN_F_TDD;
		if (c->nprb) o->flags |= CELLSCAN_F_MIB;
		if (!c->sib1) continue;
		o->flags |= CELLSCAN_F_SIB1 | (c->si.barred ? CELLSCAN_F_BARRED : 0);
		o->tac = c->si.tac;
		o->cell_id = c->si.cell_id;
		o->tdd_config = (int8_t)c->si.tdd_config, o->tdd_ssp = (int8_t)c->si.tdd_ssp;
		if (c->si.nplmn > 0) {
			o->mcc = (uint16_t)c->si.plmn[0].mcc;
			o->mnc = (uint16_t)c->si.plmn[0].mnc;
			o->mnc_digits = (uint8_t)c->si.plmn[0].mnc_digits;
		}
		for (int k = 1; k < c->si.nplmn; k++) more_networks(o, c->si.plmn[k].mcc, c->si.plmn[k].mnc, c->si.plmn[k].mnc_digits);
	}
}

static void take_nr(void)
{
	int n;
	const struct nr_found *f = nr_scan_found(&n);
	news = nr_scan_news;
	list.n = before;
	for (int i = 0; i < n; i++, f++) {
		cellscan_cell_t *const o = more();
		if (!o) break;
		*o = (cellscan_cell_t){.khz = f->khz, .signal_x10 = x10(f->c.signal_db), .snr_x10 = x10(f->c.snr_db), .pci = (uint16_t)f->c.pci,
				       .band = (uint8_t)f->band, .flags = CELLSCAN_F_NR, .nprb = (uint8_t)(15 * f->u), .tdd_config = -1, .tdd_ssp = -1};
		if (!f->c.mib) continue;
		o->ports = (uint8_t)f->c.ssb;
		o->flags |= CELLSCAN_F_MIB | (f->c.barred ? CELLSCAN_F_BARRED : 0) | (f->c.kssb > 23 ? CELLSCAN_F_ADDON : 0);
		if (!f->sib1) continue;
		const struct nr_si_info *si = &f->si;
		o->flags |= CELLSCAN_F_SIB1 | (si->reserved ? CELLSCAN_F_BARRED : 0);
		o->tac = si->tac;
		o->cell_id = (uint32_t)si->cell_id, o->cell_id_hi = (uint8_t)(si->cell_id >> 32);
		o->mcc = (uint16_t)si->plmn[0].mcc, o->mnc = (uint16_t)si->plmn[0].mnc, o->mnc_digits = (uint8_t)si->plmn[0].mnc_digits;
		for (int k = 1; k < si->nplmn && k < NR_SI_PLMN; k++) more_networks(o, si->plmn[k].mcc, si->plmn[k].mnc, si->plmn[k].mnc_digits);
	}
}

/* The band of a 2G or 3G carrier, by the numbers phones use. */
static int old_band(int32_t khz) { return khz < 900000 ? 5 : khz < 1000000 ? 8 : khz < 1900000 ? 3 : khz < 2000000 ? 2 : khz < 2155000 ? 1 : 4; }

static void take_old(void)
{
	int n;
	const struct old_found *f = old_scan_found(&n);
	news = old_scan_news;
	list.n = before;
	for (int i = 0; i < n; i++, f++) {
		cellscan_cell_t *const o = more();
		if (!o) break;
		*o = (cellscan_cell_t){.khz = f->khz, .signal_x10 = x10(f->signal_db), .snr_x10 = x10(f->snr_db), .pci = (uint16_t)(f->code < 0 ? 0 : f->code),
				       .band = (uint8_t)old_band(f->khz), .tdd_config = -1, .tdd_ssp = -1,
				       .flags = (uint8_t)((f->umts ? CELLSCAN_F_UMTS : CELLSCAN_F_GSM) | CELLSCAN_F_MIB | (f->barred ? CELLSCAN_F_BARRED : 0))};
		if (!f->named || !f->has_id) continue;
		o->flags |= CELLSCAN_F_SIB1;
		o->mcc = f->mcc, o->mnc = f->mnc, o->mnc_digits = f->mnc_digits, o->tac = f->lac, o->cell_id = f->cell_id;
	}
}

/* ---- the scans' hooks (watch.h), in the scan task ---- */

static bool pump(void)
{
	alive_ms = ms_now();
	const uint32_t took = (uint32_t)((esp_timer_get_time() - job_started) / 1000);
	if (took > longest_s * 1000U) late = stop = true;
	SET(now.took_ms = took; now.part_ms = (uint32_t)((esp_timer_get_time() - part_started) / 1000); now.stopping = stop);
	/* The searches wait for the radio now and then, the self-test never does: the idle task must run, or the task watchdog bites. */
	static uint32_t rested;
	if (alive_ms - rested >= 1000) {
		vTaskDelay(pdMS_TO_TICKS(5));
		rested = ms_now();
	}
	return stop;
}

bool watch_alive(void) { return pump(); }

/* Until no other chip is at something that must not be disturbed. True: stop. */
static bool wait_held(void)
{
	if (!e->host.held || !e->host.held()) return stop;
	SET(now.waits = true);
	while (e->host.held() && !pump()) sdr_sleep_ms(50);
	SET(now.waits = false);
	return stop;
}

bool watch_quiet(void)
{
	enum { turn_ms = 200 };
	if (!e->host.quiet) return !stop;
	while (!wait_held()) {
		if (e->host.quiet(turn_ms)) return true;
		(void)pump();
		sdr_sleep_ms(1);
	}
	return false;
}

void watch_loud(void) { if (e->host.loud) e->host.loud(); }

bool watch_scan_point(int32_t khz, const struct cell *cells, int n)
{
	const bool lte = cells || now.now_kind == CELLSCAN_KIND_LTE, nr = !lte && now.now_kind == CELLSCAN_KIND_NR;
	const int part = !lte ? nr ? nr_scan_part : old_scan_part : span_all ? (int)(1000LL * scan_lte_done(khz) / span_all) : -1;
	SET(now.khz = khz; now.naming = !lte && (nr ? nr_scan_naming : old_scan_naming); now.part = (int16_t)part);
	if (collect != CELLSCAN_KIND_NONE && (lte ? cells && n + (int)before != (int)list.n : news != (nr ? nr_scan_news : old_scan_news))) {	/* a new one, or a name */
		list_begin();
		if (lte) take_lte(cells, n);
		else if (nr) take_nr();
		else take_old();
		if (list.cell == e->box.cells) e->box.elapsed_s = now.took_ms / 1000;
		list_end();
	}
	/* Here, not only before a long capture: a cell's timing is no good any more after a long wait. */
	return collect != CELLSCAN_KIND_NONE && wait_held() ? true : pump();
}

/* Where the watch faces; < 0: not known. */
static float facing(void)
{
	float deg;
	return e->host.heading && e->host.heading(&deg) ? deg : -1;
}

/* The middle of two headings: from where a round began to where it ended. */
static float between(float a, float b)
{
	if (a < 0 || b < 0) return b < 0 ? a : b;
	const float by = fmodf(b - a + 540.0f, 360.0f) - 180.0f;
	return fmodf(a + by * 0.5f + 360.0f, 360.0f);
}

static void hear(int score, float db)
{
	const float at = facing();
	if (score) {
		xSemaphoreTake(hunt_lock, portMAX_DELAY);
		e->reading[e->nreadings++ % READINGS] = (struct nomodem_reading){.ms = ms_now(), .heading = between(faced, at), .db = db, .score = (uint8_t)score};
		xSemaphoreGive(hunt_lock);
	}
	faced = at;
}

/* A round of the meter. score: 0 .. 100, how close. */
static bool measured(bool is, float signal_db, float snr_db, float score_)
{
	SET(now.have = is; now.rounds++; if (is) { now.snr_x10 = x10(snr_db); now.signal_x10 = x10(signal_db); });
	if (hunt_runs) {
		const int score = is ? (int)lroundf(score_) : 0;
		hear(!is ? 0 : score < 1 ? 1 : score > 100 ? 100 : score, is ? signal_db : 0);
	}
	return pump();
}

/* 25 dB: as good as it gets. */
bool watch_meter(const struct cell *c) { return measured(c != NULL, c ? c->signal_db : 0, c ? c->snr_db : 0, c ? c->snr_db * 4 : 0); }
/* The strength over the floor: 50 dB next to the tower. */
bool watch_level(bool is, float signal_db, float over_db) { return measured(is, signal_db, over_db, over_db * 2); }
/* In a stream, where nothing may wait and the interrupts are locked. */
ESP_SDR_HOT bool watch_poked(void) { alive_ms = ms_now(); return stop; }

/* The meter waits a second between two rounds; a hunt wants more of them. */
void watch_rest(uint32_t us)
{
	enum { rest_us = 100000 };
	if (hunt_runs && us > rest_us) us = rest_us;
	for (const int64_t end = esp_timer_get_time() + us; esp_timer_get_time() < end && !stop;) sdr_sleep_ms(10);
	faced = facing();
}

bool watch_test(int done, int of, int wrong)
{
	SET(now.done = (uint16_t)done; now.of = (uint16_t)of; now.wrong = (uint16_t)wrong);
	return pump();
}

bool watch_hunting(void) { return pump(); }

bool watch_phone(const struct phone *p)
{
	SET(now.ready = p->learnt >= PHONE_LEARN; now.rounds++; if (p->score) now.phone_khz = p->khz);
	xSemaphoreTake(hunt_lock, portMAX_DELAY);
	e->nseen = p->nseen;
	memcpy(e->seen, p->seen, (size_t)p->nseen * sizeof(p->seen[0]));
	xSemaphoreGive(hunt_lock);
	hear(p->score, (float)p->score * 0.8f);	/* 55 points for 44 dB */
	return pump();
}

/* Where the phones of the towers found send. */
static int carriers(struct phone_span *to)
{
	int n = 0;
	xSemaphoreTake(list_lock, portMAX_DELAY);
	for (uint32_t i = 0; i < e->box.ncells && n < PHONE_CARRIERS; i++) {
		const cellscan_cell_t *c = &e->box.cells[i];
		if (c->flags & (CELLSCAN_F_NR | CELLSCAN_F_TDD)) continue;	/* 5G: khz is not its middle; TDD: the towers send there, too */
		if (!phone_uplink(c->band, c->khz, c->flags & CELLSCAN_F_GSM ? 200 : c->flags & CELLSCAN_F_UMTS ? 5000 : c->nprb == 6 ? 1400 : c->nprb * 200, &to[n])) continue;
		int k = 0;
		while (k < n && (to[k].from != to[n].from || to[k].to != to[n].to)) k++;
		if (k == n) n++;	/* a mast's other sides are on the same one */
	}
	xSemaphoreGive(list_lock);
	return n;
}

bool watch_live(const struct live *l, int *view)
{
	*view = want_view;
	if (l) {
		xSemaphoreTake(live_lock, portMAX_DELAY);
		memcpy(&e->shown, l, sizeof(*l));
		xSemaphoreGive(live_lock);
		SET(now.live_seq++);
	}
	return pump();
}

/* ---- the jobs ---- */

/* One kind of a scan. */
static void part(int kind, const struct job *j)
{
	enum { near_khz = 1000 };	/* a frequency typed in: 1 MHz to either side, as the 4G part */
	part_started = esp_timer_get_time();
	SET(now.now_kind = (uint8_t)kind; now.khz = 0; now.part = -1; now.part_ms = 0; now.naming = false);
	before = list.n;
	if (kind & (CELLSCAN_KIND_LTE | CELLSCAN_KIND_NR) && !j->khz && !scan_xtal_fresh) {	/* the watch warms up, and the crystal drifts: known just now, the search is twice as fast */
		scan_xtal_fresh = xtal_by_lora();
		(void)esp_sdr_set_freq_corr_ppb(now.xtal_ppb);
	}
	if (kind == CELLSCAN_KIND_LTE) {
		const int32_t (*r)[2];
		int32_t one[1][2];
		const int nr = lte_ranges(j->lte_band, j->khz, one, &r);
		span_all = scan_lte_span(j->lte_band, j->khz);
		const int n = nr ? scan_run(r, nr, xtal_state(), e->cells, (int)list.max) : 0;
		scan_print(e->cells, n);
		calibrate(n);
		list_begin();
		take_lte(e->cells, n);
	} else if (kind == CELLSCAN_KIND_NR) {
		const int32_t was = nr_scan_near;
		if (j->khz) nr_scan_near = near_khz;
		nr_scan(j->nr_band, j->khz, xtal_state());
		nr_scan_near = was;
		list_begin();
		take_nr();
	} else {
		if (j->mem) (void)old_scan_play(j->khz, kind == CELLSCAN_KIND_UMTS);
		else if (kind == CELLSCAN_KIND_GSM) (void)gsm_scan(j->khz);
		else (void)umts_scan(j->khz);
		list_begin();
		take_old();
	}
	list_end();
}

static void scan(const struct job *j)
{
	static const uint8_t in_turn[] = {CELLSCAN_KIND_GSM, CELLSCAN_KIND_UMTS, CELLSCAN_KIND_LTE, CELLSCAN_KIND_NR};	/* the short ones first */
	list_begin();
	list.cell = e->box.cells, list.n = before = 0, list.max = CELLSCAN_CELLS;
	e->box.kind = j->kind;
	e->box.band = (uint8_t)(j->khz ? CELLSCAN_BAND_ONE : j->kind == CELLSCAN_KIND_NR ? j->nr_band : j->lte_band);
	e->box.stopped = 1;	/* until it is through */
	e->box.elapsed_s = 0;
	list_end();
	collect = j->kind;
	scan_xtal_fresh = false;
	for (unsigned i = 0; i < sizeof(in_turn) && !stop; i++) {
		if (!(j->kind & in_turn[i]) || (sub_is(j->khz) && in_turn[i] & CELLSCAN_KIND_BOTH)) continue;	/* 4G and 5G: not with the LoRa chip */
		old_scan_no_low = false;
		part(in_turn[i], j);
		if (old_scan_no_low) SET(now.low_missed = true);
	}
	collect = CELLSCAN_KIND_NONE;
	list_begin();
	e->box.stopped = stop;
	e->box.elapsed_s = (uint32_t)((esp_timer_get_time() - job_started) / 1000000);
	list_end();
}

/* nomodem_listen(). Whether all of it was heard is known only after the check of the radio that follows each job: heard(). */
static void listen(const struct job *j)
{
	_Static_assert(NOMODEM_HEARD == SCAN_CELLS_MAX, "a search's cells all have room");
	list.cell = e->heard.cell, list.max = NOMODEM_HEARD;
	collect = j->kind;
	old_scan_no_low = scan_xtal_fresh = false;
	part(j->kind, j);
	collect = CELLSCAN_KIND_NONE;
	if (j->khz) (void)base_cover_add(&e->heard.cover, j->khz, j->khz);	/* a recording */
	else cover(j->kind, j->kind == CELLSCAN_KIND_NR ? j->nr_band : j->lte_band, !old_scan_no_low, &e->heard.cover);	/* without the LoRa chip that search is whole, too, but not of the bands below 1 GHz */
}
static void heard_begin(const struct job *j)
{
	list_begin();
	memset(&e->heard, 0, offsetof(struct nomodem_heard, cell));
	e->heard.kind = j->kind, e->heard.band = (uint8_t)(j->kind == CELLSCAN_KIND_NR ? j->nr_band : j->lte_band);
	list.n = before = 0;
	xSemaphoreGive(list_lock);
	scan_missed = 0;
}
static void heard_end(void)
{
	list_begin();
	e->heard.n = (uint16_t)list.n;
	e->heard.missed = (uint16_t)(scan_missed > 65535 ? 65535 : scan_missed);
	e->heard.stopped = stop && !late;
	e->heard.whole = !stop && !scan_missed && now.rc == 0 && e->heard.cover.n;
	xSemaphoreGive(list_lock);
	P("listened: %d cells, %s, %u places not searched\n", e->heard.n, e->heard.whole ? "complete" : e->heard.stopped ? "stopped" : "incomplete", scan_missed);
	SET(now.heard_seq++);
}

/* One gapless capture: what it took, and how the samples look on both sides of each change of banks. */
static void span_test(int32_t khz, int msps, int count)
{
	const enum esp_sdr_rate rate = msps == 80 ? ESP_SDR_RATE_80MSPS : msps == 40 ? ESP_SDR_RATE_40MSPS : ESP_SDR_RATE_16MSPS;
	struct esp_sdr_rx_span s;
	const int tuned = scan_tune(khz);
	for (int k = 0; k < 4 && watch_quiet(); k++) {
		const uint64_t at = sdr_cycles64() + (ESP_SDR_RX_SPAN_LEAD_US + 2000ULL) * SDR_CYCLES_PER_US;
		const int rc = esp_sdr_rx_capture_span_at(rate, (size_t)count, at, 25000, &s);
		watch_loud();
		if (rc != 0) {
			P("span: %d (tuned %d)\n", rc, tuned);
			sdr_sleep_ms(20);
			continue;
		}
		double p = 0;
		int same = 0;
		for (uint32_t i = 0; i < s.count; i++) {
			const float re = esp_sdr_rx_i(s.seg[0].words[i]), im = esp_sdr_rx_q(s.seg[0].words[i]);
			p += re * re + im * im;
			same += i && s.seg[0].words[i] == s.seg[0].words[i - 1];
		}
		P("span: %lu samples at %d MS/s, %ld kHz: started %ld cycles off, change %lu late; waited %lu us, saved %lu, ran %lu, put back %lu; "
		  "power %.1f, %d repeated\n", (unsigned long)s.count, msps, (long)khz, (long)(int64_t)(s.t0 - at), (unsigned long)s.late,
		  (unsigned long)esp_sdr_span_times.wait, (unsigned long)esp_sdr_span_times.save, (unsigned long)esp_sdr_span_times.run,
		  (unsigned long)esp_sdr_span_times.restore, p / s.count, same);
		sdr_sleep_ms(20);
	}
}

static void run(const struct job *j)
{
	switch (j->what) {
	case NOMODEM_SCAN:
		if (j->mem && !play_begin(j->mem, (size_t)j->a)) P("play: that is no recording\n");
		else scan(j);
		(void)play_begin(NULL, 0);
		break;
	case NOMODEM_LISTEN:
		if (j->mem && !play_begin(j->mem, (size_t)j->a)) P("play: that is no recording\n"), scan_missed++;
		else listen(j);
		(void)play_begin(NULL, 0);
		break;
	case NOMODEM_METER:
		SET(now.now_kind = j->cell.flags & CELLSCAN_F_GSM ? CELLSCAN_KIND_GSM : j->cell.flags & CELLSCAN_F_UMTS ? CELLSCAN_KIND_UMTS : j->cell.flags & CELLSCAN_F_NR ? CELLSCAN_KIND_NR : CELLSCAN_KIND_LTE);
		if (j->cell.flags & (CELLSCAN_F_GSM | CELLSCAN_F_UMTS)) old_lock(j->cell.khz, j->cell.flags & CELLSCAN_F_UMTS);
		else if (j->cell.flags & CELLSCAN_F_NR) nr_lock(j->cell.khz, j->cell.pci, j->cell.nprb / 15, xtal_state());
		else scan_lock(j->cell.khz, j->cell.pci, now.xtal_known ? 3 : CS_SHIFTS_WIDE);
		break;
	case NOMODEM_LIVE:
		live_run();
		break;
	case NOMODEM_PHONES:
		{
			struct phone_span c[PHONE_CARRIERS];
			phone_run(j->a, e->only.at.to ? &e->only : NULL, c, carriers(c));
		}
		break;
	case NOMODEM_TEST:
		if (scan_selftest() == 0 && !stop) {	/* and the 2G and 3G streams: the filter's sums, the load, each of the two with the radio */
			const int more = sub_scan_there() ? 6 : 4;
			SET(now.of += more);
			const int bad = narrow_test(scan_work[0], (uint32_t *)(void *)(scan_work[0] + 1024));
			P("2G filter: %d of 9 wrong\n", bad);
			const bool slow = old_scan_speed() > 95 && old_scan_speed() > 95;	/* once: the screen was being drawn; whether it keeps up while that goes on, the soak tells */
			const int wrong = (bad != 0) + slow + old_scan_soak() + sub_scan_test();	/* (SET() locks the interrupts: nothing that takes time in it) */
			SET(now.done += more; now.wrong += (uint16_t)wrong);
		}
		break;
	default:
		if (j->other == OTHER_XTAL) cell_scan_xtal_clear(), xtal_by_lora(), (void)esp_sdr_set_freq_corr_ppb(now.xtal_ppb);
		else if (j->other == OTHER_SPAN) span_test(j->khz, j->a, j->b);
		else if (j->other == OTHER_SPEED) P("2G filter: %d of 9 wrong\n", narrow_test(scan_work[0], (uint32_t *)(void *)(scan_work[0] + 1024))), (void)old_scan_speed(), (void)old_scan_soak();
		else if (j->other == OTHER_DIAG) {
			const int32_t r[1][2] = {{j->khz, j->khz}};
			scan_diag = 1;
			scan_print(e->cells, scan_run(r, 1, XTAL_UNKNOWN, e->cells, SCAN_CELLS_MAX));
			scan_diag = 0;
		}
		break;
	}
}

/* The radio really delivers. Seen in the first job of a start when a long capture was the last thing before the radio's rest: every short
 * one timed out until the engine had run a long one again, and a search went through all its points in vain. Hence also the short one
 * at the end of radio_start() and of each job. */
static bool hears(void)
{
	for (int k = 0; k < 4; k++) {
		struct esp_sdr_rx_burst b;
		struct esp_sdr_rx_span span;
		uint64_t t;

		if (esp_sdr_rx_capture_at(ESP_SDR_RATE_16MSPS, ESP_SDR_SAMPLES_MIN, &b, 0, 0, &t) == 0) return true;
		P("the radio delivers nothing (%d)\n", k);
		if (k & 1) (void)esp_sdr_rest(true), (void)esp_sdr_rest(false);
		const bool mine = e->host.quiet && e->host.quiet(700);	/* NFC holds the bus for 600 ms at most; without a radio there is nothing to wait for */
		(void)esp_sdr_rx_capture_span_at(ESP_SDR_RATE_16MSPS, ESP_SDR_RX_SPAN_MAX, 0, 0, &span);
		if (mine) watch_loud();
	}
	return false;
}

static int radio_start(void)
{
	int rc = pusch_arena_init();
	if (rc == 0) rc = esp_sdr_set_freq_corr_ppb(now.xtal_known ? now.xtal_ppb : 0);
	if (rc == 0) rc = esp_sdr_init();
	/* About 21 MHz wide: a 20 MHz cell passes. At 0 (69 MHz) carriers 16 and 32 MHz away fold onto the PBCH. */
	if (rc == 0) rc = esp_sdr_rx_set_lpf(32);
	if (rc == 0) rc = esp_sdr_rx_set_gain(40);
	if (rc == 0) rc = scan_init((float *)NOMODEM_BANKS_START);	/* the bank that single captures do not use */
	if (rc == 0) {
		/* The first long capture gets its memory and checks the engine, some 17 ms: not in a search, where it would come too late. */
		struct esp_sdr_rx_span first;

		(void)esp_sdr_rx_capture_span_at(ESP_SDR_RATE_16MSPS, ESP_SDR_SAMPLES_MIN, 0, 0, &first);
	}
	if (rc == 0 && !hears()) rc = -EIO;
	return rc;
}

static void scan_task(void *arg)
{
	(void)arg;
	int rc = radio_start();
	xtal_by_lora();
	(void)esp_sdr_set_freq_corr_ppb(now.xtal_ppb);
	/* One start in fifty is deaf (hears()). A rest helps some, a new start the others. */
	if (rc == -EIO && esp_sdr_rest(true) == 0) {
		vTaskDelay(pdMS_TO_TICKS(100));
		if (esp_sdr_rest(false) == 0 && hears()) rc = 0;
	}
	if (e->host.started) e->host.started(rc == 0);
	SET(now.rc = (int16_t)rc);
	P("receiver start: %d; crystal %ld ppb%s\n", rc, (long)now.xtal_ppb, !now.xtal_known ? " (not measured yet)" : now.xtal_rough ? " (by the LoRa chip)" : "");
	nomodem_report_memory();
	if (rc == 0) (void)esp_sdr_rest(true);
	busy = false;
	for (;;) {
		(void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
		if (rc == 0) {
			alive_ms = ms_now();
			(void)esp_sdr_rest(false);
			const bool listens = e->job.what == NOMODEM_LISTEN;
			if (listens) heard_begin(&e->job);
			if (hears()) {
				run(&e->job);
				if (!hears()) SET(now.rc = -EIO);	/* what it heard before counts; the screens say it */
			} else {
				SET(now.rc = -EIO);
			}
			if (listens) heard_end();
			(void)esp_sdr_rest(true);
		}
		free(e->job.mem), e->job.mem = NULL;
		hunt_runs = false;
		SET(now.job = NOMODEM_IDLE; now.stopping = false; now.naming = false);
		busy = false;
	}
}

/* A radio that never answers must not hold the watch: NocSif comes back by itself. */
static void hang_guard(void *arg)
{
	(void)arg;
	if (!busy || now.job == NOMODEM_IDLE || ms_now() - alive_ms < hang_s * 1000U) return;
	ESP_LOGE(TAG, "the receiver stopped answering: restarting");
	esp_restart();
}

int nomodem_start(const struct nomodem_host *host)
{
	static StaticTask_t tcb;
	if (!nomodem_boot()) return -EPERM;
	if (e) return -EALREADY;
	sdr_os_init();
	struct engine *const mem = nomodem_big(sizeof(*mem));
	list_lock = xSemaphoreCreateMutex(), hunt_lock = xSemaphoreCreateMutex(), live_lock = xSemaphoreCreateMutex();
	if (!mem || !list_lock || !hunt_lock || !live_lock) return -ENOMEM;
	mem->host = *host;
	static struct sub_board low;
	low = (struct sub_board){.power = host->low_power, .bus = host->low_bus};
	if (low.power && low.bus) sub_scan_board(&low);
	if (!cellscan_box_read(&mem->box)) memset(&mem->box, 0, sizeof(mem->box));
	e = mem;
	now.rc = 1, now.part = -1;
	xtal_is(host->xtal_known, host->xtal_ppb);
	busy = true;	/* until the radio runs */
	const esp_timer_create_args_t a = {.callback = hang_guard, .name = "lte_guard"};
	esp_timer_handle_t t;
	if (esp_timer_create(&a, &t) == ESP_OK) (void)esp_timer_start_periodic(t, 1000000);
	task = xTaskCreateStaticPinnedToCore(scan_task, "lte_scan", NOMODEM_STACK_END - NOMODEM_STACK_START, NULL, scan_prio,
					     (StackType_t *)NOMODEM_STACK_START, &tcb, scan_core);
	return task ? 0 : -ENOMEM;
}

/* ---- the screens' side ---- */

static bool ask_for(const struct job *j, const struct phone_seen *only)
{
	bool was;
	if (!e || now.rc != 0) return false;
	portENTER_CRITICAL(&now_lock);
	was = busy;
	busy = true;
	portEXIT_CRITICAL(&now_lock);
	if (was) return false;
	e->job = *j;
	e->only = only ? *only : (struct phone_seen){0};
	stop = late = false;
	job_started = part_started = esp_timer_get_time();
	alive_ms = ms_now();
	faced = -1;
	hunt_runs = j->hunt;
	SET(now.job = j->what; now.stopping = false; now.now_kind = CELLSCAN_KIND_NONE; now.naming = false; now.khz = 0; now.part = -1;
	    now.found = 0; now.took_ms = now.part_ms = 0; now.have = false; now.rounds = 0; now.ready = false; now.phone_khz = 0;
	    if (j->what == NOMODEM_SCAN) now.low_missed = false;
	    if (j->what == NOMODEM_TEST) now.done = now.of = now.wrong = 0);
	xTaskNotifyGive(task);
	return true;
}

static bool ask(const struct job *j) { return ask_for(j, NULL); }

bool nomodem_scan(int kind, int lte_band, int nr_band, int32_t khz)
{
	return ask(&(struct job){.what = NOMODEM_SCAN, .kind = (uint8_t)kind, .lte_band = (int16_t)lte_band, .nr_band = (int16_t)nr_band, .khz = khz});
}

bool nomodem_listen(int kind, int band)
{
	return ask(&(struct job){.what = NOMODEM_LISTEN, .kind = (uint8_t)kind, .lte_band = (int16_t)band, .nr_band = (int16_t)band});
}

bool nomodem_meter(const cellscan_cell_t *cell, bool hunt) { return ask(&(struct job){.what = NOMODEM_METER, .cell = *cell, .hunt = hunt}); }
bool nomodem_phones(int where, const struct phone_seen *only) { return ask_for(&(struct job){.what = NOMODEM_PHONES, .a = where, .hunt = true}, only); }
bool nomodem_test(void) { return ask(&(struct job){.what = NOMODEM_TEST}); }
bool nomodem_forget_xtal(void) { return ask(&(struct job){.other = OTHER_XTAL}); }
bool nomodem_diag(int32_t khz) { return ask(&(struct job){.other = OTHER_DIAG, .khz = khz}); }
bool nomodem_streaming(void) { return esp_sdr_streaming || sub_streaming; }
bool nomodem_speed(void) { return ask(&(struct job){.other = OTHER_SPEED}); }
void nomodem_live_view(int view) { want_view = view; }

bool nomodem_live(int view)
{
	want_view = view;
	return ask(&(struct job){.what = NOMODEM_LIVE});
}

bool nomodem_span_test(int32_t khz, int msps, int samples)
{
	return ask(&(struct job){.other = OTHER_SPAN, .khz = khz, .a = msps, .b = samples});
}

bool nomodem_play(void *recording, size_t bytes, int32_t khz, bool watch)
{
	const struct play_head *const h = recording;
	const bool umts = bytes >= sizeof(*h) && h->umts;
	if (ask(&(struct job){.what = watch ? NOMODEM_LISTEN : NOMODEM_SCAN, .kind = umts ? CELLSCAN_KIND_UMTS : CELLSCAN_KIND_GSM, .khz = khz, .a = (int32_t)bytes, .mem = recording})) return true;
	free(recording);
	return false;
}

void nomodem_stop(void)
{
	if (busy) stop = true;
	SET(now.stopping = busy && now.job != NOMODEM_IDLE);
}

void nomodem_close(void)
{
	if (!e) return;
	nomodem_stop();
	for (int i = 0; i < 150 && now.job != NOMODEM_IDLE; i++) vTaskDelay(pdMS_TO_TICKS(10));
	xSemaphoreTake(list_lock, portMAX_DELAY);
	if (e->box.kind != CELLSCAN_KIND_NONE) {
		e->box.state = CELLSCAN_ST_DONE;
		cellscan_box_write(&e->box);
	}
	xSemaphoreGive(list_lock);
}

void nomodem_now(struct nomodem_now *to) { SET(*to = now); }

void nomodem_cells(cellscan_box_t *to)
{
	if (!e) { memset(to, 0, sizeof(*to)); return; }
	xSemaphoreTake(list_lock, portMAX_DELAY);
	*to = e->box;
	xSemaphoreGive(list_lock);
}

void nomodem_heard(struct nomodem_heard *to)
{
	if (!e) { memset(to, 0, sizeof(*to)); return; }
	xSemaphoreTake(list_lock, portMAX_DELAY);
	*to = e->heard;
	xSemaphoreGive(list_lock);
}

int nomodem_phones_seen(struct phone_seen *to)
{
	if (!e) return 0;
	int n = 0;
	xSemaphoreTake(hunt_lock, portMAX_DELAY);
	for (int i = 0; i < e->nseen; i++) if (ms_now() - e->seen[i].ms <= PHONE_KEEP_MS) to[n++] = e->seen[i];	/* no job runs: they grow old all the same */
	xSemaphoreGive(hunt_lock);
	return n;
}

int nomodem_readings(uint32_t *cursor, struct nomodem_reading *to, int max)
{
	if (!e) return 0;
	int n = 0;
	xSemaphoreTake(hunt_lock, portMAX_DELAY);
	if (!to) *cursor = e->nreadings;
	else if (e->nreadings - *cursor > READINGS) *cursor = e->nreadings - READINGS;
	while (to && n < max && *cursor != e->nreadings) to[n++] = e->reading[(*cursor)++ % READINGS];
	xSemaphoreGive(hunt_lock);
	return n;
}

const struct live *nomodem_live_lock(void)
{
	if (!e || !now.live_seq) return NULL;
	xSemaphoreTake(live_lock, portMAX_DELAY);
	return &e->shown;
}

void nomodem_live_unlock(void) { xSemaphoreGive(live_lock); }

void nomodem_report_memory(void)
{
	P("memory: internal %u free (largest %u, least %u), PSRAM %u free, scan stack %u unused\n",
	  (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL), (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
	  (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL), (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
	  task ? (unsigned)uxTaskGetStackHighWaterMark(task) : 0U);
}
