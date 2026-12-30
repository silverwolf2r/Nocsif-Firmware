/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* old_scan.h */
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"

#include "esp_heap_caps.h"
#include "esp_timer.h"

#include <esp_sdr/esp_sdr.h>
#include <esp_sdr/esp_sdr_rx.h>

#include "gsm.h"
#include "narrow.h"
#include "old_scan.h"
#include "play.h"
#include "scan.h"
#include "sdr_os.h"
#include "spec.h"
#include "sub_scan.h"
#include "umts_si.h"
#include "watch.h"
#include "wcdma_rx.h"

#define P sdr_console_printf

enum { lpf_scan = 32, lpf_narrow = 63 /* +-6 MHz: at 16 MS/s what lies 16 MHz away folds onto the wanted */, near_khz = 1000 };
static const int32_t gsm_bands[][2] = {{1840000, 1879800}, {1930200, 1989800}};	/* GSM 1800 (from where the radio reaches), 1900 */
static const int32_t umts_bands[][2] = {{1840000, 1879800}, {1930000, 1990000}, {2110000, 2170000}};	/* bands 3 and 9; 2; 1 and 4 */

int old_scan_part = -1;
unsigned old_scan_news;
bool old_scan_naming, old_scan_no_low;
static struct old_found *found;	/* OLD_MAX, slow memory, for good */
static int nfound;
static struct spec *spec;

const struct old_found *old_scan_found(int *n) { return *n = nfound, found; }

int old_scan_ranges(bool umts, const int32_t (**r)[2])
{
	*r = umts ? umts_bands : gsm_bands;
	return (int)(umts ? sizeof(umts_bands) / sizeof(umts_bands[0]) : sizeof(gsm_bands) / sizeof(gsm_bands[0]));
}

static bool room(void)
{
	if (!found) found = heap_caps_calloc(OLD_MAX, sizeof(*found), MALLOC_CAP_SPIRAM);
	if (!spec) spec = heap_caps_calloc(1, sizeof(*spec), MALLOC_CAP_SPIRAM);
	return found && spec;
}

static bool same(const struct old_found *a, const struct old_found *b)
{
	return a->umts == b->umts && a->code == b->code && (a->khz == b->khz || (a->named && b->named && a->has_id && b->has_id && a->cell_id == b->cell_id && a->lac == b->lac && a->mnc == b->mnc && a->mcc == b->mcc));
}
/* One more; the same one heard on two channels: where it is stronger. Full: the weakest goes. */
static void keep(const struct old_found *f)
{
	int at = nfound;
	for (int i = 0; i < nfound; i++) if (same(&found[i], f)) { if (found[i].signal_db >= f->signal_db && found[i].named >= f->named) return; at = i; }
	if (at == OLD_MAX) { scan_missed++, at = 0; for (int i = 1; i < nfound; i++) if (found[i].snr_db < found[at].snr_db) at = i; if (found[at].snr_db >= f->snr_db) return; }
	found[at] = *f;
	if (at == nfound) nfound++;
	old_scan_news++;
}

/* The radio, or a recording (play.h). */
static int rx_span(uint32_t n, struct esp_sdr_rx_span *s)
{
	if (play_on()) return play_span(n, s);
	if (!watch_quiet()) return -EBUSY;
	const int rc = esp_sdr_rx_capture_span_at(ESP_SDR_RATE_16MSPS, n, 0, 0, s);
	watch_loud();
	return rc;
}
static int rx_stream(uint64_t *t0, esp_sdr_rx_stream_fn_t fn) { return play_on() ? play_stream(t0, fn, NULL) : esp_sdr_rx_stream(t0, fn, NULL); }

/* What works while a stream has both banks: internal memory of the heap's, only as long as the scan runs. */
static void *fast(size_t n) { return heap_caps_aligned_calloc(16, 1, n, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT); }

/* ---- where ---- */

/* `looks` captures around lo, added up in fast memory; the spectra taken. */
static int listen(int32_t lo, int looks)
{
	enum { raw = 16380 };
	float *work = scan_work[1], *sum = scan_work[0];
	int n = 0;
	_Static_assert(SPEC_WORK <= 4 * 1024 && SPEC_N <= CS_PSS_FLOATS, "the scan's work memory");
	memset(sum, 0, SPEC_N * sizeof(*sum));
	if (scan_tune(lo) != 0) return 0;
	for (int k = looks; k-- > 0;) {
		struct esp_sdr_rx_burst b;
		if (esp_sdr_rx_capture_at(ESP_SDR_RATE_40MSPS, raw, &b, 0, 0, NULL) == 0) n += spec_add(work, sum, b.words, (int)b.count);
		if (k) sdr_sleep_ms(3);	/* 2G comes in bursts of half a millisecond */
	}
	return n;
}

static bool look_around(int32_t from, int32_t to)	/* true: stop */
{
	enum { looks = 8 };
	bool stop = false;
	spec->from = from, spec->n = (to - from) / SPEC_STEP + 1;
	for (int i = 0; i < SPEC_CHANNELS; i++) spec->db[i] = -999;
	spec_begin(scan_work[1]);
	for (int i = 0; i < spec_tunings(spec) && !stop; i++) {
		const int32_t lo = spec_tuning(spec, i);
		const int n = listen(lo, looks);
		if (n) spec_take(spec, i, scan_work[0], n);
		else scan_missed++;
		stop = watch_scan_point(lo, NULL, 0);
	}
	spec_done(spec);
	return stop;
}

/* A run's cycles in % of those there are: at 100 the stream breaks. */
static uint32_t load(uint32_t cycles) { return cycles / (ESP_SDR_RX_STREAM_RUN * 15U / 100U); }

/* What the last stream was like: the mean load (at 100 % it breaks) and the worst run's, how late a change came at worst (it breaks at 448 us), the
 * longest interruption. */
static const char *stream_text(uint32_t busy)
{
	static char s[96];
	const struct esp_sdr_stream_times *const t = &esp_sdr_stream_times;
	if (play_on()) return "a recording";
	snprintf(s, sizeof(s), "%lu ms, load %lu%%, once %lu%%, %lu us late, others %lu us", (unsigned long)(t->time / 240000U), (unsigned long)(t->time ? t->work * 100U / t->time : 0), (unsigned long)load(busy),
		 (unsigned long)(t->late / 16U), (unsigned long)(t->away / 240U));
	return s;
}

/* ---- 2G ---- */

static struct {
	struct narrow *dsp;
	struct gsm_work *w;
	int16_t (*x)[2];	/* the recording: 500 kS/s, 16 units are one of the radio's */
	int want, have;
	uint32_t runs, busy;
} g;

static ESP_SDR_HOT bool gsm_run(void *user, const uint32_t *w, uint32_t n, const uint32_t *more, uint32_t more_n)
{
	(void)user;
	const uint32_t t = sdr_cycles32();
	int32_t out[NARROW_OUT][2];
	if (!g.runs && n > 2048) {	/* the code is not in the cache yet: only the end of the first run */
		const uint32_t from = (n - 2048) & ~3U;
		narrow_skip_to(g.dsp, from), w += from, n -= from;
	}
	for (; n || more_n; w = more, n = more_n, more_n = 0)
		for (uint32_t m; n; w += m, n -= m) {
			m = n < narrow_block ? n : narrow_block;
			int k = narrow_feed(g.dsp, w, m, out);
			if (k > g.want - g.have) k = g.want - g.have;
			int16_t *to = g.x[g.have];
			for (int i = 0; i < k; i++) {
				const int32_t a = out[i][0] >> 2, b = out[i][1] >> 2;
				*to++ = (int16_t)(a > 32767 ? 32767 : a < -32768 ? -32768 : a), *to++ = (int16_t)(b > 32767 ? 32767 : b < -32768 ? -32768 : b);
			}
			g.have += k;
		}
	g.runs++;
	const uint32_t took = sdr_cycles32() - t;
	if (took > g.busy) g.busy = took;
	return g.have >= g.want || watch_poked();
}

enum { stream_goes = 6 };	/* a flash write breaks a stream, and with a screen in constant motion about every second one */

/* n samples of the channel at khz. 0; 1: the user wants something; -errno. */
static int gsm_record(int32_t khz, int n)
{
	const int side = khz - NARROW_OFFSET_KHZ >= 1840000 ? 1 : -1;
	int rc = 0;
	for (int i = 0; i < stream_goes; i++) {
		uint64_t t0;
		g.want = n, g.have = 0, g.runs = g.busy = 0;
		if ((rc = scan_tune(khz - side * NARROW_OFFSET_KHZ)) != 0) return rc;
		play_side(side);
		narrow_init(g.dsp, side);
		rc = rx_stream(&t0, gsm_run);
		if (rc == 0) return g.have < g.want;
	}
	return rc;
}

/* The recording and what follows it, again after each touch. true: stop. */
static bool gsm_take(int32_t khz, int n, int *rc)
{
	do {
		*rc = gsm_record(khz, n);
		if (watch_scan_point(khz, NULL, 0)) return true;
	} while (*rc == 1);
	return false;
}

static bool gsm_one(int32_t khz)	/* true: stop */
{
	enum { goes = 2 };
	float cfo, clear;
	int rc;
	if (gsm_take(khz, GSM_LOOK, &rc)) return true;
	if (rc != 0) {
		scan_missed++;
		P("gsm: %ld kHz: the radio gave nothing (%d; %s)\n", (long)khz, rc, stream_text(g.busy));
		return false;
	}
	int64_t t = esp_timer_get_time();
	if (gsm_tone(g.w, (const int16_t (*)[2])g.x, GSM_LOOK, &cfo, &clear) < 0) return false;	/* somebody's calls, or no 2G at all */
	const int tone_ms = (int)((esp_timer_get_time() - t) / 1000);
	struct old_found f = {.khz = khz, .code = -1, .signal_db = spec_at(spec, khz, 10)};
	f.snr_db = f.signal_db - spec->floor;
	bool stop = false;
	old_scan_naming = true;
	for (int go = 0; go < goes && !f.has_id && !stop; go++) {
		struct gsm_cell c;
		stop = gsm_take(khz, GSM_READ, &rc);
		if (!stop && rc != 0) scan_missed++;	/* somebody sends there, and nobody knows who */
		if (stop || rc != 0) break;
		t = esp_timer_get_time();
		const int r = gsm_read(g.w, (const int16_t (*)[2])g.x, GSM_READ, khz, esp_sdr_get_freq_corr_ppb(), &c);
		P("gsm: %ld.%ld MHz %5.1f dB: %s, offset %+.0f Hz, %d blocks, %d bad (tone %d ms, read %d ms; %s)\n", (long)(khz / 1000), (long)(khz % 1000 / 100), (double)f.snr_db,
		  r != 0 ? "a tone only" : c.known ? "read" : "no name", (double)(r ? cfo : c.cfo_hz), r ? 0 : c.blocks, r ? 0 : c.bad, tone_ms, (int)((esp_timer_get_time() - t) / 1000), stream_text(g.busy));
		if (r != 0) continue;
		f.code = c.bsic;
		if (c.known) f.named = true, f.mcc = c.mcc, f.mnc = c.mnc, f.mnc_digits = c.mnc_digits, f.lac = c.lac, f.barred = c.barred;
		if (c.has_ci) f.has_id = true, f.cell_id = c.ci;
		keep(&f);
		stop = watch_scan_point(khz, NULL, 0);
	}
	old_scan_naming = false;
	return stop;
}

static void print(void)
{
	for (int i = 0; i < nfound; i++) {
		const struct old_found *f = &found[i];
		P("%s: %4ld.%ld MHz %5.1f dB code %3d", f->umts ? "umts" : "gsm", (long)(f->khz / 1000), (long)(f->khz % 1000 / 100), (double)f->snr_db, f->code);
		if (f->named) P("  %03u-%0*u area %u cell %lu%s", f->mcc, f->mnc_digits, f->mnc, f->lac, (unsigned long)f->cell_id, f->barred ? " (closed)" : "");
		P("\n");
	}
	P("%d towers\n", nfound);
}

static void gsm_end(void)
{
	heap_caps_free(g.dsp), g.dsp = NULL;
	free(g.x), g.x = NULL;
}

static bool gsm_begin(void)
{
	if (!g.w) g.w = heap_caps_calloc(1, sizeof(*g.w), MALLOC_CAP_SPIRAM);
	g.x = heap_caps_malloc((size_t)GSM_READ * sizeof(*g.x), MALLOC_CAP_SPIRAM);
	g.dsp = fast(sizeof(*g.dsp));
	if (room() && g.w && g.x && g.dsp) return true;
	gsm_end();
	scan_missed++;
	P("gsm: no memory\n");
	return false;
}

/* Below 1 GHz the LoRa chip hears (sub_scan.h): half of a whole search. */
static bool halves;
static void part_is(int p) { old_scan_part = halves ? p / 2 : p; }
static void part_second(int p) { old_scan_part = 500 + p / 2; }
static void low(int32_t khz, bool stop, bool (*scan)(int32_t, void (*)(const struct old_found *), void (*)(int)))
{
	if (stop || (khz && !sub_is(khz)) || !sub_scan_there()) return;
	if ((old_scan_no_low = !sub_scan_begin())) return;
	(void)scan(khz, keep, khz ? part_is : part_second);
	sub_scan_end();
}

int gsm_scan(int32_t khz)
{
	enum { picks = 60 };
	int32_t at[picks];
	const int bands = khz ? 1 : (int)(sizeof(gsm_bands) / sizeof(gsm_bands[0]));
	bool stop = false;
	nfound = 0, old_scan_part = 0, halves = !khz && sub_scan_there();
	if (!gsm_begin()) return -1;
	for (int b = 0; b < bands && !stop && !sub_is(khz); b++) {
		const int32_t mid = (khz + 100) / 200 * 200;
		(void)esp_sdr_rx_set_lpf(lpf_scan);
		stop = khz ? look_around(mid - near_khz, mid + near_khz) : look_around(gsm_bands[b][0], gsm_bands[b][1]);
		const int n = stop ? 0 : spec_gsm(spec, at, picks);
		P("gsm: %d carriers from %ld to %ld MHz, the band's floor %.1f dB\n", n, (long)(spec->from / 1000), (long)((spec->from + spec->n * SPEC_STEP) / 1000), (double)spec->floor);
		(void)esp_sdr_rx_set_lpf(lpf_narrow);
		for (int i = 0; i < n && !stop; i++) part_is(1000 * (b * n + i) / (bands * n)), stop = gsm_one(at[i]);
		(void)esp_sdr_rx_set_lpf(lpf_scan);
	}
	gsm_end();
	low(khz, stop, sub_scan_gsm);
	old_scan_part = 1000;
	print();
	return nfound;
}

/* ---- 3G: a stored capture finds the slot, then a stream is read in two halves (wcdma_rx.h) ---- */

enum { span_n = ESP_SDR_RX_SPAN_MAX, slots = 5, slots_least = 2, read_ms = 2600 /* the name's blocks come round in 1.3 s at the most */ };
static struct {
	struct wcdma_rx *rx;		/* slow memory */
	struct wcdma_lean *lean;	/* fast memory, as the slots */
	struct wcdma_lean_slot *slot[slots];
	uint32_t nslots;		/* as many as there was memory for */
	volatile uint32_t put, got, dropped;	/* put, got: slots ever; set to 0 only while slot_task() is not there (it would see one of them first) */
	volatile bool full, stop, quit, done;
	uint64_t origin, t0;
	uint32_t skip;			/* words to leave out */
	uint32_t busy, runs, most;
	uint32_t rest_us, rest_n, rest_most;	/* the slot side: what its slots took (each lasts 667 us) */
	struct umts_si *si;		/* slow memory */
} u;

static TaskHandle_t slot_side;

static void block(struct wcdma_rx *rx, const uint8_t b[WCDMA_BCH_BITS]) { (void)rx; if (umts_si_block(u.si, b)) u.full = true; }

static ESP_SDR_HOT struct wcdma_lean_slot *next_slot(struct wcdma_lean *l, struct wcdma_lean_slot *done)
{
	(void)l;
	if (done) {
		__atomic_store_n(&u.put, u.put + 1, __ATOMIC_RELEASE);
		if (slot_side) xTaskNotifyGive(slot_side);	/* in IRAM. Looking each tick instead (1 ms, 1.5 slots) took 5 places to be in time: 6 KB each */
	}
	if (u.put - __atomic_load_n(&u.got, __ATOMIC_ACQUIRE) < u.nslots) return u.slot[u.put % u.nslots];
	u.dropped = u.dropped + 1;
	return NULL;
}

static ESP_SDR_HOT bool umts_run(void *user, const uint32_t *w, uint32_t n, const uint32_t *more, uint32_t more_n)
{
	(void)user;
	enum { later = ESP_SDR_RX_STREAM_RUN - 2048 };
	const uint32_t t = sdr_cycles32();
	/* The code is not in the cache yet and takes much longer at first: the first run only sets things up, for the end of the second. */
	if (!u.runs) wcdma_lean_start(u.lean, u.rx, (int64_t)((u.t0 - u.origin) / 15U) + n + more_n + later), u.skip = n + more_n + later;	/* a sample is 15 cycles */
	for (int part = 0; part < 2; part++, w = more, n = more_n) {
		const uint32_t skip = u.skip < n ? u.skip : n;
		u.skip -= skip;
		if (skip < n) wcdma_lean_feed(u.lean, w + skip, (int)(n - skip));
	}
	const uint32_t took = sdr_cycles32() - t;
	if (took > u.busy) u.busy = took;
	return ++u.runs >= u.most || u.full || u.stop || watch_poked();
}

/* The other core, before the screens: every slot's rest. */
static void slot_task(void *arg)
{
	(void)arg;
	while (!u.quit) {
		if (u.got == __atomic_load_n(&u.put, __ATOMIC_ACQUIRE)) { (void)ulTaskNotifyTake(pdTRUE, 1); continue; }
		const int64_t t = esp_timer_get_time();
		wcdma_rx_slot(u.rx, u.lean, u.slot[u.got % u.nslots]);
		const uint32_t took = (uint32_t)(esp_timer_get_time() - t);
		u.rest_us += took, u.rest_n++;
		if (took > u.rest_most) u.rest_most = took;
		if (u.rx->stage == WCDMA_SEARCH) u.stop = true;	/* it was none, or it is lost */
		__atomic_store_n(&u.got, u.got + 1, __ATOMIC_RELEASE);
	}
	u.done = true;
	vTaskSuspend(NULL);
}

static void umts_load(void)
{
	P("umts: %s; %lu of %lu slots left out, the others' rest took %lu us each, once %lu; stack %u unused\n", stream_text(u.busy), (unsigned long)u.dropped, (unsigned long)(u.dropped + u.rest_n),
	  (unsigned long)(u.rest_us / (u.rest_n ? u.rest_n : 1)), (unsigned long)u.rest_most, (unsigned)uxTaskGetStackHighWaterMark(slot_side));
}

static int umts_find(void)	/* 1: a slot was found at the tuning's frequency */
{
	struct esp_sdr_rx_span span = {0};
	int rc = 0;
	for (int i = 0; i < 3; i++) if ((rc = rx_span(span_n, &span)) == 0) break;
	if (rc != 0) return rc;
	wcdma_rx_reset(u.rx);
	for (unsigned s = 0; s < span.segs; s++) wcdma_rx_feed(u.rx, span.seg[s].words, (int)span.seg[s].count);
	u.origin = span.t0;
	return u.rx->stage != WCDMA_SEARCH;
}

static void umts_go(void)	/* all ready for a stream */
{
	umts_si_reset(u.si);
	u.full = u.stop = false, u.busy = u.runs = u.dropped = u.rest_us = u.rest_n = u.rest_most = 0, u.most = read_ms * 16000U / ESP_SDR_RX_STREAM_RUN;
	memset(u.lean, 0, sizeof(*u.lean));
	u.lean->next = next_slot;
}

/* A carrier at khz or up to 100 kHz beside it; *at: where it is. true: stop. */
static bool umts_one(int32_t khz, int goes, int32_t *at, bool *is)
{
	bool stop = false, moved = false, looked = false;
	*is = false;
	for (int go = 0, tries = 0; go < goes && !stop && tries < 12; go++, tries++) {
		if (scan_tune(khz) != 0) break;
		u.rx->carrier_hz = 1e3f * (float)khz;
		u.rx->rate0 = (float)WCDMA_SLOT_UNITS * (1e-9f * (float)esp_sdr_get_freq_corr_ppb() - (float)esp_sdr_get_lo_residual_hz() / u.rx->carrier_hz);
		const int64_t t = esp_timer_get_time();
		int r = umts_find();
		const int find_ms = (int)((esp_timer_get_time() - t) / 1000);
		if (r == 1 && fabsf(u.rx->freq_hz) > 50000 && !moved) {	/* half a channel beside it: there, and from the start */
			khz += 100 * (int32_t)lrintf(u.rx->freq_hz / 1e5f), moved = true, go--;
			continue;
		}
		stop = watch_scan_point(khz, NULL, 0);
		looked |= r == 0;	/* nobody there; < 0: the radio gave nothing */
		if (r != 1 || stop) continue;
		umts_go();
		old_scan_naming = true;
		r = rx_stream(&u.t0, umts_run);
		while (u.got != u.put) vTaskDelay(1);
		const bool broken = !u.full && !u.stop && u.runs < u.most /* a touch, or something held it up for too long */, here = u.rx->stage == WCDMA_TRACK || u.si->blocks > 0;
		P("umts: %ld.%ld MHz: peak %.1f, %s code %d, offset %+.0f Hz, %lu blocks, %lu bad, %lu ms, rc %d (find %d ms)\n", (long)(khz / 1000), (long)(khz % 1000 / 100), (double)u.rx->search_ratio,
		  u.full ? "read" : here ? "heard" : "nobody", u.rx->code, (double)u.rx->freq_hz, (unsigned long)u.rx->blocks_ok, (unsigned long)u.rx->blocks_bad, (unsigned long)(u.runs * ESP_SDR_RX_STREAM_RUN / 16000U), r, find_ms);
		umts_load();
		if (here) {
			struct old_found f = {.khz = khz, .umts = true, .code = u.rx->code, .signal_db = spec_at(spec, khz, 1800)};
			f.snr_db = f.signal_db - spec->floor - 12.8f;	/* 19 channels */
			if (u.si->plmn && u.si->area) f.named = true, f.mcc = u.si->mcc, f.mnc = u.si->mnc, f.mnc_digits = u.si->mnc_digits, f.lac = u.si->lac;
			if (u.si->cell) f.has_id = true, f.cell_id = u.si->cell_id;
			keep(&f);
			*is = true, *at = khz;
		}
		stop = watch_scan_point(khz, NULL, 0);
		old_scan_naming = false;
		if (u.full) break;
		if (broken) go--;
		else looked = true;
	}
	if (!looked && !*is && !stop) scan_missed++;
	old_scan_naming = false;
	return stop;
}

static void umts_room(void)
{
	if (!u.rx) u.rx = heap_caps_aligned_calloc(16, 1, sizeof(*u.rx), MALLOC_CAP_SPIRAM);
	if (!u.si) u.si = heap_caps_calloc(1, sizeof(*u.si), MALLOC_CAP_SPIRAM);
}

static void slots_free(void)
{
	while (u.nslots > 1) u.nslots--, heap_caps_free(u.slot[u.nslots]->words), heap_caps_free(u.slot[u.nslots]);
	u.nslots = 0, u.lean = NULL;
}

/* What the stream works on: `own` is on the scan task's stack, most of which nobody needs just then; the rest comes from the heap. The screens
 * and the other chips want some fast memory too: with little of it the slot side may lag less. */
struct own { struct wcdma_lean_slot slot; uint32_t words[WCDMA_LEAN_WORDS]; struct wcdma_lean lean; } __attribute__((aligned(16)));
static bool slots_get(struct own *own)
{
	enum { leave = 8 * 1024, words = WCDMA_LEAN_WORDS * sizeof(uint32_t) };
	u.lean = &own->lean, u.slot[0] = &own->slot, own->slot.words = own->words;
	for (u.nslots = 1; u.nslots < slots; u.nslots++) {
		if (u.nslots >= slots_least && heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA) < leave + words + sizeof(struct wcdma_lean_slot)) break;
		struct wcdma_lean_slot *const s = u.slot[u.nslots] = fast(sizeof(*s));
		if (!s) break;
		if (!(s->words = fast(words))) { heap_caps_free(s); break; }
	}
	if (u.nslots >= slots_least) return true;
	slots_free();
	return false;
}

static void umts_end(void)
{
	if (slot_side) {
		u.quit = true;
		while (!u.done) vTaskDelay(1);
		vTaskDeleteWithCaps(slot_side), slot_side = NULL;
	}
	slots_free();
}

static bool umts_begin(struct own *own)
{
	enum { stack = 8192, prio = 6 /* the screens' is 4 */ };
	umts_room();
	u.quit = u.done = false, u.put = u.got = 0;
	if (!room() || !u.rx || !u.si || !slots_get(own) || xTaskCreatePinnedToCoreWithCaps(slot_task, "lte_slot", stack, NULL, prio, &slot_side, 1 - xPortGetCoreID(), MALLOC_CAP_SPIRAM) != pdPASS) {
		slot_side = NULL;
		umts_end();
		scan_missed++;
		P("umts: no memory\n");
		return false;
	}
	u.rx->block = block, u.rx->later = NULL;
	return true;
}

int umts_scan(int32_t khz)
{
	struct own own;
	enum { picks = 48, sure = 8 /* the likeliest get a second look */, goes = 3, apart_khz = 4300 /* carriers do not overlap */ };
	int32_t at[picks];
	const int bands = khz ? 1 : (int)(sizeof(umts_bands) / sizeof(umts_bands[0]));
	bool stop = false;
	nfound = 0, old_scan_part = 0, halves = !khz && sub_scan_there();
	if (!umts_begin(&own)) return -1;
	for (int b = 0; b < bands && !stop && !sub_is(khz); b++) {
		int32_t have[OLD_MAX];
		int nhave = 0;
		(void)esp_sdr_rx_set_lpf(lpf_scan);
		const int32_t mid = (khz + 100) / 200 * 200;
		enum { wide = 2 * near_khz + 2000 };	/* the picking wants to see the whole carrier and its edges */
		stop = khz ? look_around(mid - wide, mid + wide) : look_around(umts_bands[b][0], umts_bands[b][1]);
		const int n = stop ? 0 : spec_umts(spec, at, picks);
		P("umts: %d places from %ld to %ld MHz\n", n, (long)(spec->from / 1000), (long)((spec->from + spec->n * SPEC_STEP) / 1000));
		(void)esp_sdr_rx_set_lpf(lpf_narrow);
		for (int i = 0; i < n && !stop; i++) {
			int32_t where = 0;
			bool is = false, taken = khz && (at[i] < khz - near_khz || at[i] > khz + near_khz);
			for (int k = 0; k < nhave; k++) taken |= at[i] > have[k] - apart_khz && at[i] < have[k] + apart_khz;
			part_is(1000 * (b * n + i) / (bands * n));
			if (taken) continue;
			stop = umts_one(at[i], i < sure ? goes : 1, &where, &is);
			if (is && nhave < OLD_MAX) have[nhave++] = where;
		}
		(void)esp_sdr_rx_set_lpf(lpf_scan);
	}
	umts_end();
	low(khz, stop, sub_scan_umts);
	old_scan_part = 1000;
	print();
	return nfound;
}

/* ---- a recording instead of the radio ---- */

int old_scan_play(int32_t khz, bool umts)
{
	struct own own;
	bool is;
	int32_t at;
	nfound = 0, old_scan_part = 0;
	if (sub_is(khz)) {
		if (!room() || !sub_scan_begin()) return -1;
		sub_scan_play(khz, umts, keep);
		sub_scan_end();
		old_scan_part = 1000;
		print();
		return nfound;
	}
	if (umts ? !umts_begin(&own) : !gsm_begin()) return -1;
	/* as if the look around had seen it */
	spec->from = khz - 5000, spec->n = 51, spec->floor = -75;
	for (int i = 0; i < spec->n; i++) spec->db[i] = abs(i - 25) <= (umts ? 9 : 0) ? -45 : -75;
	(void)(umts ? umts_one(khz, 3, &at, &is) : gsm_one(khz));
	if (umts) umts_end();
	else gsm_end();
	old_scan_part = 1000;
	print();
	return nfound;
}

/* ---- are they fast enough? ---- */

int old_scan_speed(void)
{
	enum { times = 8, run = ESP_SDR_RX_STREAM_RUN };
	uint32_t each[2][times];	/* % */
	const uint32_t *const w = esp_sdr_rx_burst_words();	/* whatever was heard last */
	struct own own;
	umts_room();
	g.x = heap_caps_malloc((size_t)times * (run / narrow_step) * sizeof(*g.x), MALLOC_CAP_SPIRAM);
	g.dsp = fast(sizeof(*g.dsp));
	if (!u.rx || !g.x || !g.dsp || !slots_get(&own)) {
		gsm_end();
		P("speed: no memory\n");
		return 100;
	}
	g.want = times * (run / narrow_step), g.have = 0, g.runs = g.busy = 0;
	narrow_init(g.dsp, 1);
	for (int i = 0; i < times; i++) {
		const sdr_irq_state_t key = sdr_irq_mask();
		g.busy = 0;
		(void)gsm_run(NULL, w, run, NULL, 0);
		sdr_irq_restore(key);
		each[0][i] = load(g.busy);
	}
	gsm_end();

	wcdma_rx_reset(u.rx);
	u.rx->stage = WCDMA_FRAMES;	/* a slot was found */
	memset(u.lean, 0, sizeof(*u.lean));
	u.lean->next = next_slot;
	u.t0 = u.origin = 0, u.put = u.got = 0;
	u.full = u.stop = false, u.busy = u.runs = u.dropped = 0, u.most = times;
	for (int i = 0; i < times; i++) {
		const sdr_irq_state_t key = sdr_irq_mask();
		u.busy = 0;
		(void)umts_run(NULL, w, run, NULL, 0);
		sdr_irq_restore(key);
		each[1][i] = load(u.busy);
		u.lean->slot0 = 0;	/* as if the code were known: the most work */
		u.got = u.put;
	}
	slots_free();
	/* The first run waits for the flash (its code is not in the cache yet), and a stream knows that: gsm_run(), umts_run(). */
	uint32_t most[2] = {0, 0};
	for (int k = 0; k < 2; k++) {
		P("speed: %dG", k + 2);
		for (int i = 0; i < times; i++) {
			P(" %lu", (unsigned long)each[k][i]);
			if (i > 1 && each[k][i] > most[k]) most[k] = each[k][i];
		}
		P(" %% of the time there is\n");
	}
	return (int)(most[0] > most[1] ? most[0] : most[1]);	/* at 100 a stream breaks */
}

/* And with the radio at its own pace, as long as the longest real ones and with the most work: nothing else shows that a stream holds. There is no
 * tower in this one: the slot side is told that it has found one, again and again. */
static ESP_SDR_HOT bool umts_soak(void *user, const uint32_t *w, uint32_t n, const uint32_t *more, uint32_t more_n)
{
	const bool end = umts_run(user, w, n, more, more_n);
	if (u.runs == 1) u.rx->stage = WCDMA_TRACK, u.rx->reacq = 0, u.rx->slot = 0, u.lean->slot0 = 0;
	u.rx->miss = 0;
	return end;
}

int old_scan_soak(void)
{
	struct own own;
	uint64_t t0;
	int rc = -1, bad = 0;
	const struct esp_sdr_stream_times *const s = &esp_sdr_stream_times;
	if (scan_tune(1950000) != 0) return 2;
	(void)esp_sdr_rx_set_lpf(lpf_narrow);
	if (gsm_begin()) {
		for (int i = 0; i < stream_goes && rc != 0; i++) {
			g.want = GSM_READ, g.have = 0, g.runs = g.busy = 0;
			narrow_init(g.dsp, 1);
			rc = esp_sdr_rx_stream(&t0, gsm_run, NULL);
			P("soak: 2G rc %d, %lu of %lu runs without a pause; %s\n", rc, (unsigned long)s->full, (unsigned long)s->runs, stream_text(g.busy));
		}
		gsm_end();
	}
	bad += rc != 0, rc = -1;
	if (umts_begin(&own)) {
		for (int i = 0; i < stream_goes && rc != 0; i++) {
			wcdma_rx_reset(u.rx);
			u.rx->stage = WCDMA_FRAMES, u.rx->carrier_hz = 1.95e9f, u.rx->rate0 = 0;
			umts_go();
			u.origin = sdr_cycles64();
			rc = esp_sdr_rx_stream(&u.t0, umts_soak, NULL);
			while (u.got != u.put) vTaskDelay(1);
			P("soak: 3G rc %d, %lu of %lu runs without a pause\n", rc, (unsigned long)s->full, (unsigned long)s->runs);
			umts_load();
		}
		umts_end();
	}
	(void)esp_sdr_rx_set_lpf(lpf_scan);
	return bad + (rc != 0);
}

/* ---- the meter ---- */

void old_lock(int32_t khz, bool umts)
{
	enum { looks = 12, round_ms = 250 };
	if (sub_is(khz)) { sub_lock(khz, umts); return; }
	/* the carrier beside the radio's own; what is quiet within the tuning is the floor */
	const int32_t lo = khz - 5000 >= 1840000 ? khz - 5000 : khz + 5000, half = umts ? 1900 : 80;
	P("lock: %ld.%ld MHz, %s; any key stops\n", (long)(khz / 1000), (long)(khz % 1000 / 100), umts ? "3G" : "2G");
	while (sdr_console_getc() >= 0) {
	}
	(void)esp_sdr_rx_set_lpf(lpf_scan);
	spec_begin(scan_work[1]);
	for (bool stop = false; !stop && sdr_console_getc() < 0;) {
		const int64_t t = esp_timer_get_time();
		const int n = listen(lo, looks);
		const float *sum = scan_work[0];
		float floor = 1000;
		if (n) for (int32_t f = -8000; f <= 8000; f += 200) if (f < -300 || f > 300) floor = fminf(floor, spec_db(sum, n, f, 80));
		const float db = n ? spec_db(sum, n, khz - lo, half) : -999, over = db - floor - (umts ? 10 * log10f((float)half / 80) : 0);
		P("lock: %6.1f dB, %5.1f over the floor\n", (double)db, (double)over);
		stop = watch_level(n && over > 1.5f, db, over);
		const int64_t left = round_ms * 1000 - (esp_timer_get_time() - t);
		if (left > 0) watch_rest((uint32_t)left);
	}
	P("lock: stopped\n");
}
