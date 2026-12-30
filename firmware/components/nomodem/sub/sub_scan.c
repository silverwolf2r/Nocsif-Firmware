/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* sub_scan.h */
#include <errno.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_heap_caps.h"
#include "esp_rom_sys.h"
#include "esp_timer.h"

#include <esp_sdr/esp_sdr_rx.h>

#include "gsm_bits.h"
#include "lte_phy_internal.h"
#include "play.h"
#include "scan.h"
#include "sdr_os.h"
#include "spec.h"
#include "sub_scan.h"
#include "umts_bits.h"
#include "watch.h"

#define P sdr_console_printf

/* GSM 850 (also WCDMA band 5) and the extended GSM 900 (band 8), what towers send there. kHz. */
static const int32_t bands[][2] = {{869200, 893800}, {925200, 959800}};
enum { nbands = sizeof(bands) / sizeof(bands[0]), spi_hz = 8000000, near_khz = 1000, gsm_fdev = 67708, noise_db = -113 /* dBm in 312 kHz, by the data sheet's noise figure */ };

enum { stream_prio = 7 /* above the screens (4) and most others; it sleeps nearly all the time */ };
volatile bool sub_streaming;
static const struct sub_board *board;
static struct {
	struct gsmb_work *w;	/* fast memory: where the other radio puts its captures. It rests meanwhile */
	struct umtsb_work *u;
	uint8_t *bits;
	struct spec *spec;
	int patience;	/* so many more rests in this part, for all its channels together */
} s;

void sub_scan_board(const struct sub_board *b) { board = b; }
bool sub_scan_there(void) { return board != NULL; }
int sub_scan_ranges(const int32_t (**r)[2]) { return *r = bands, board ? nbands : 0; }

bool sub_scan_begin(void)
{
	if (!board) return false;
	if (!s.bits) s.bits = heap_caps_malloc(GSMB_READ / 8 + 8, MALLOC_CAP_SPIRAM);
	if (!s.spec) s.spec = heap_caps_calloc(1, sizeof(*s.spec), MALLOC_CAP_SPIRAM);
	const int rc = s.bits && s.spec ? sub_open(board, spi_hz) : -ENOMEM;
	if (rc != 0) P("sub: no LoRa chip (%d)\n", rc), sub_scan_end();
	else s.patience = 40;
	return rc == 0;
}

void sub_scan_end(void)
{
	sub_close();
	free(s.u), free(s.bits), free(s.spec);
	memset(&s, 0, sizeof(s));
}

static void room_gsm(void)
{
	_Static_assert(sizeof(*s.w) <= 2 * ESP_SDR_RX_STREAM_RUN * sizeof(uint32_t), "the bank");
	s.w = (struct gsmb_work *)(void *)esp_sdr_rx_burst_words();
	memset(s.w, 0, sizeof(*s.w));
}

/* Somebody had the bus or the CPU for longer than a stream can wait (a card being read, a heavy screen): once more, a little later. false: no more
 * of that, or stop. */
static bool rest(int32_t khz)
{
	enum { rest_ms = 250 };
	if (s.patience <= 0 || watch_scan_point(khz, NULL, 0)) return false;
	s.patience--;
	sdr_sleep_ms(rest_ms);
	return true;
}

/* The strength of every 200 kHz channel, dBm; `looks` times, some ms apart: 2G comes in bursts. true: stop. */
static bool look_around(int32_t from, int32_t to, int looks)
{
	float sum[SPEC_CHANNELS] = {0};
	bool stop = false;
	s.spec->from = from, s.spec->n = (to - from) / SPEC_STEP + 1;
	for (int l = 0; l < looks && !stop; l++)
		for (int k = 0; k < s.spec->n && !stop; k++) {
			const int32_t khz = from + k * SPEC_STEP;
			int rc;
			while ((rc = sub_tune((uint32_t)khz * 1000U, SUB_BW_187K, GSMB_RATE, gsm_fdev)) != 0 && rest(khz)) {}
			if (rc != 0) continue;
			esp_rom_delay_us(400);
			sum[k] += powf(10, (float)sub_rssi_x2() / 20);
			if (k % 16 == 15) stop = watch_scan_point(khz, NULL, 0);
		}
	for (int k = 0; k < s.spec->n; k++) {
		if (!(sum[k] > 0) && !stop) scan_missed++;	/* the chip did not take that frequency */
		s.spec->db[k] = sum[k] > 0 ? 10 * log10f(sum[k] / (float)looks) : -999;
	}
	spec_done(s.spec);
	return stop;
}

static bool poked(void) { return watch_poked(); }

int sub_scan_xtal(int32_t *ppb)
{
	enum { bytes = 90000 /* 1.2 s */, goes = 3 };
	if (!board) return -ENODEV;
	uint8_t *const b = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM);
	int rc = b ? sub_open(board, spi_hz) : -ENOMEM;
	if (rc == 0) {
		const UBaseType_t was = uxTaskPriorityGet(NULL);
		vTaskPrioritySet(NULL, stream_prio);
		sub_streaming = true;
		for (int i = 0; i < goes && (rc = sub_xtal(b, bytes, ppb)) != 0; i++) {}
		sub_streaming = false;
		vTaskPrioritySet(NULL, was);
	}
	sub_close();
	free(b);
	if (rc != 0) P("sub: the crystal could not be measured by the LoRa chip (%d)\n", rc);
	return rc;
}

/* n bits of the channel, gapless. */
static int record(int32_t khz, enum sub_bw bw, uint32_t rate, int n)
{
	enum { goes = 3 };
	struct sub_stream st = {.out = s.bits, .want = (uint32_t)n / 8, .wait_ms = 100, .sync = {0xFF}, .sync_bits = 5 /* whatever: it only has to begin */, .poked = poked};
	if (play_bits(s.bits, (uint32_t)n / 8)) return 0;
	int rc;
	do {
		rc = sub_tune((uint32_t)khz * 1000U, bw, rate, gsm_fdev);
		const UBaseType_t was = uxTaskPriorityGet(NULL);
		vTaskPrioritySet(NULL, stream_prio);
		sub_streaming = true;
		for (int i = 0; i < goes && rc == 0; i++) if ((rc = sub_stream(&st)) >= 0) break; else if (i < goes - 1) rc = 0;
		sub_streaming = false;
		vTaskPrioritySet(NULL, was);
	} while (rc < 0 && rest(khz));
	if (rc < 0) scan_missed++;
	if (rc < 0) P("sub: %ld kHz: the stream broke (%d): %lu bytes, %lu at once, a look %lu us\n", (long)khz, rc, (unsigned long)st.have, (unsigned long)st.most_new, (unsigned long)st.most_us);
	return rc;
}

static bool one_gsm(int32_t khz, void (*keep)(const struct old_found *))
{
	enum { goes = 2 };
	int rc = record(khz, SUB_BW_312K, GSMB_RATE, GSMB_LOOK);
	if (watch_scan_point(khz, NULL, 0)) return true;
	if (rc != 0 || !gsmb_look(s.w, s.bits, GSMB_LOOK)) return false;
	struct old_found f = {.khz = khz, .code = -1, .signal_db = spec_at(s.spec, khz, 10)};
	f.snr_db = f.signal_db - fmaxf(noise_db, fminf(s.spec->floor, noise_db + 10));
	bool stop = false, tone;
	old_scan_naming = true;
	for (int go = 0; go < goes && !f.has_id && !stop; go++) {
		struct gsm_cell c;
		/* the second time through the narrower filter: less noise, but echoes hurt more */
		if ((rc = record(khz, go ? SUB_BW_234K : SUB_BW_312K, GSMB_RATE, GSMB_READ)) != 0) break;
		const int64_t t = esp_timer_get_time();
		const int r = gsmb_read(s.w, s.bits, GSMB_READ, &c, &tone);
		P("gsm: %ld.%ld MHz %5.1f dBm (LoRa chip): %s, %d blocks, %d bad (read %d ms)\n", (long)(khz / 1000), (long)(khz % 1000 / 100), (double)f.signal_db,
		  r != 0 ? tone ? "a tone only" : "nothing" : c.known ? "read" : "no name", c.blocks, c.bad, (int)((esp_timer_get_time() - t) / 1000));
		stop = watch_scan_point(khz, NULL, 0);
		if (r != 0) continue;
		f.code = c.bsic;
		if (c.known) f.named = true, f.mcc = c.mcc, f.mnc = c.mnc, f.mnc_digits = c.mnc_digits, f.lac = c.lac, f.barred = c.barred;
		if (c.has_ci) f.has_id = true, f.cell_id = c.ci;
		keep(&f);
	}
	old_scan_naming = false;
	return stop || watch_scan_point(khz, NULL, 0);
}

bool sub_scan_gsm(int32_t khz, void (*keep)(const struct old_found *), void (*part)(int))
{
	enum { looks = 6, least = 5 /* dB over the chip's own noise */ };
	const int32_t mid = (khz + 100) / 200 * 200;
	bool stop = false;
	room_gsm();
	for (int b = 0; b < (khz ? 1 : nbands) && !stop; b++) {
		const int n = khz ? 1 : nbands;
		int tried = 0;
		stop = khz ? look_around(mid - near_khz, mid + near_khz, looks) : look_around(bands[b][0], bands[b][1], looks);
		/* Every channel that is not just noise: a tone takes 65 ms to see, and what stands out is no safe guess between wide carriers. */
		for (int k = 0; k < s.spec->n && !stop; k++) {
			if (part) part(1000 * b / n + 1000 * k / (s.spec->n * n));
			if (s.spec->db[k] < noise_db + least) continue;
			tried++;
			stop = one_gsm(s.spec->from + k * SPEC_STEP, keep);
		}
		P("gsm: %d of %d channels tried from %ld to %ld MHz (LoRa chip), the band's floor %.1f dBm\n", tried, s.spec->n, (long)(s.spec->from / 1000), (long)((s.spec->from + s.spec->n * SPEC_STEP) / 1000), (double)s.spec->floor);
	}
	return stop;
}

/* ---- 3G ---- */

static bool room_umts(void)
{
	if (!s.u) s.u = heap_caps_calloc(1, sizeof(*s.u), MALLOC_CAP_SPIRAM);
	if (!s.u) return false;
	_Static_assert(2 * UMTSB_FRAME == 2 * ESP_SDR_RX_STREAM_RUN, "the bank");
	s.u->t = (int16_t (*)[2])(void *)esp_sdr_rx_burst_words();	/* as room_gsm() */
	s.u->z = s.u->t + UMTSB_FRAME;
	s.u->turn = (int16_t (*)[2])(void *)scan_work[0];	/* the 4G search's: 3072 complex floats */
	s.u->fft = fft1024_rev_sc16;
	return true;
}

/* The middle of the carrier around channel k: between the places where it falls to a quarter. In 100 kHz. */
static int32_t middle(const struct spec *q, int32_t khz)
{
	enum { inner = 7, most = 14 };
	const int k = (int)((khz - q->from) / SPEC_STEP);
	float p = 0, edge[2] = {0};
	int n = 0;
	#define DB(i) ((i) < 0 || (i) >= q->n ? q->floor : q->db[i])
	for (int i = k - inner; i <= k + inner; i++) p += powf(10, DB(i) / 10), n++;
	p = 10 * log10f(p / (float)n) - 6;
	for (int d = 0; d < 2; d++) {
		const int way = d ? 1 : -1;
		int i = inner;
		while (i < most && DB(k + way * i) > p) i++;
		const float a = DB(k + way * (i - 1)), b = DB(k + way * i);
		edge[d] = (float)(i - 1) + (a > b && a > p ? (a - p) / (a - b) : 0);
	}
	#undef DB
	const int32_t at = khz + 100 * (int32_t)lrintf((edge[1] - edge[0]) / 2 * SPEC_STEP / 100);
	return at < khz - 400 ? khz - 400 : at > khz + 400 ? khz + 400 : at;
}

static bool one_umts(int32_t khz, void (*keep)(const struct old_found *), bool *is)
{
	enum { frames = 100, most = 3 };
	_Static_assert(frames * UMTSB_FRAME <= GSMB_READ, "bits[]");
	struct umtsb_cell c[most];
	*is = false;
	const int rc = record(khz, SUB_BW_467K, UMTSB_RATE, frames * UMTSB_FRAME);
	if (watch_scan_point(khz, NULL, 0)) return true;
	if (rc != 0) return false;
	const int64_t t = esp_timer_get_time();
	const int n = umtsb_search(s.u, s.bits, frames * UMTSB_FRAME, (float)sub_rate(UMTSB_RATE), c, most, watch_alive);
	P("umts: %ld.%ld MHz (LoRa chip): code %d %.1f, then %d %.1f (%d ms)\n", (long)(khz / 1000), (long)(khz % 1000 / 100), n > 0 ? c[0].code : -1, n > 0 ? (double)c[0].sigma : 0, n > 1 ? c[1].code : -1, n > 1 ? (double)c[1].sigma : 0,
	  (int)((esp_timer_get_time() - t) / 1000));
	for (int i = 0; i < n && c[i].sigma >= fmaxf(UMTSB_SURE, 0.2f * c[0].sigma) /* the codes are not quite foreign to each other */; i++) {
		struct old_found f = {.khz = khz, .umts = true, .code = c[i].code, .signal_db = spec_at(s.spec, khz, 1800)};
		f.snr_db = f.signal_db - 12.8f /* 19 channels */ - fmaxf(noise_db, fminf(s.spec->floor, noise_db + 10));
		if (i) f.signal_db -= 5 * log10f(c[0].sigma / c[i].sigma) * 2, f.snr_db -= 5 * log10f(c[0].sigma / c[i].sigma) * 2;
		keep(&f), *is = true;
	}
	return watch_scan_point(khz, NULL, 0);
}

bool sub_scan_umts(int32_t khz, void (*keep)(const struct old_found *), void (*part)(int))
{
	enum { looks = 8, picks = 48, wide = 3000, apart = 4300 /* carriers do not overlap */, beside = 900 /* the same try again */, most = 12 /* in a band, the likeliest */ };
	const int32_t mid = (khz + 100) / 200 * 200;
	bool stop = false;
	if (!room_umts()) return scan_missed++, false;
	for (int b = 0; b < (khz ? 1 : nbands) && !stop; b++) {
		int32_t at[picks], have[most], tried[most];
		int nhave = 0, ntried = 0;
		stop = khz ? look_around(mid - wide, mid + wide, looks) : look_around(bands[b][0] - 1200, bands[b][1] + 1200, looks);
		const int n = stop ? 0 : spec_umts(s.spec, at, picks);
		P("umts: %d places from %ld to %ld MHz (LoRa chip), the band's floor %.1f dBm\n", n, (long)(s.spec->from / 1000), (long)((s.spec->from + s.spec->n * SPEC_STEP) / 1000), (double)s.spec->floor);
		for (int i = 0; i < n && !stop && ntried < most; i++) {
			const int32_t f = middle(s.spec, at[i]);
			bool is, taken = khz && (f < khz - near_khz || f > khz + near_khz);
			for (int k = 0; k < nhave; k++) taken |= f > have[k] - apart && f < have[k] + apart;
			for (int k = 0; k < ntried; k++) taken |= f > tried[k] - beside && f < tried[k] + beside;
			if (taken) continue;
			if (part) part(1000 * (b * most + ntried) / ((khz ? 1 : nbands) * most));
			tried[ntried++] = f;
			stop = one_umts(f, keep, &is);
			if (is) have[nhave++] = f;
		}
		/* The one that was asked for: also when it does not stand out. Its pilot is found under four times as much noise. */
		bool is, taken = nhave > 0;
		for (int k = 0; k < ntried; k++) taken |= labs(khz - tried[k]) < 200;
		if (khz && !taken && !stop) stop = one_umts(khz, keep, &is);
	}
	return stop;
}

void sub_scan_play(int32_t khz, bool umts, void (*keep)(const struct old_found *))
{
	bool is;
	/* as if the look around had seen it */
	s.spec->from = khz - 5000, s.spec->n = 51, s.spec->floor = noise_db;
	for (int i = 0; i < s.spec->n; i++) s.spec->db[i] = abs(i - 25) <= (umts ? 9 : 0) ? noise_db + 30 : noise_db;
	if (umts ? !room_umts() : (room_gsm(), false)) return;
	(void)(umts ? one_umts(khz, keep, &is) : one_gsm(khz, keep));
}

int sub_scan_test(void)
{
	int32_t ppb = 0;
	if (!board) return 0;
	int rc = sub_scan_xtal(&ppb), wrong = rc != 0 || labs(ppb) > 50000;
	P("LoRa chip: %d, the crystal %ld ppb off\n", rc, (long)ppb);
	rc = sub_scan_begin() ? s.patience = 0, record(881600, SUB_BW_312K, GSMB_RATE, GSMB_READ) : -ENODEV;
	sub_scan_end();
	P("LoRa chip: a stream of %d ms: %d\n", (int)(GSMB_READ / (GSMB_RATE / 1000)), rc);
	return wrong + (rc != 0);
}

void sub_lock(int32_t khz, bool umts)
{
	enum { reads = 40, round_ms = 250 };
	P("lock: %ld.%ld MHz (LoRa chip), %s; any key stops\n", (long)(khz / 1000), (long)(khz % 1000 / 100), umts ? "3G" : "2G");
	if (!sub_scan_begin()) return;
	const enum sub_bw bw = umts ? SUB_BW_467K : SUB_BW_187K;
	const float floor = umts ? noise_db + 2 : noise_db - 2;
	for (bool stop = sub_tune((uint32_t)khz * 1000U, bw, GSMB_RATE, gsm_fdev) != 0; !stop && sdr_console_getc() < 0;) {
		const int64_t t = esp_timer_get_time();
		float p = 0;
		for (int i = 0; i < reads; i++) p += powf(10, (float)sub_rssi_x2() / 20), esp_rom_delay_us(50);
		const float db = 10 * log10f(p / reads), over = db - floor;
		stop = watch_level(over > 1.5f, db, over);
		const int64_t left = round_ms * 1000 - (esp_timer_get_time() - t);
		if (left > 0) watch_rest((uint32_t)left);
	}
	sub_scan_end();
	P("lock: stopped\n");
}
