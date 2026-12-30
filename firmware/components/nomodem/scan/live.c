/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* live.h: sweeps a piece of the band, 20 MHz per tuning, and has it drawn after each sweep. */
#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"

#include <esp_sdr/esp_sdr.h>
#include <esp_sdr/esp_sdr_rx.h>

#include "live.h"
#include "phone_dsp.h"
#include "scan.h"
#include "sdr_os.h"

/* Captures per tuning by how many tunings there are: Wi-Fi and Bluetooth come in bursts, so a narrow piece is watched for longer. */
static int looks(int tunings) { return tunings <= 5 ? 6 : tunings <= 12 ? 3 : 1; }

static struct live *l;	/* for good */
static bool picture(void)
{
	if (!l) l = heap_caps_malloc(sizeof(*l), MALLOC_CAP_SPIRAM);
	if (!l) l = malloc(sizeof(*l));
	return l != NULL;
}

void live_run(void)
{
	enum { gain_scan = 40, gain_low = 10, gain_step = 6, raw = 16380, groups = 3 };
	_Static_assert(LIVE_WORK * sizeof(float) <= 4 * 1024 * sizeof(float), "scan_work[1] holds it");
	int gain = gain_scan, bad = 0, want = 0;
	if (!picture() || watch_live(NULL, &want)) return;
	for (int view = -1;;) {
		if (want < 0 || want >= live_nviews) want = 0;
		if (view != want) {
			view = want;
			live_begin(l, live_views[view].from, live_views[view].to, scan_work[1]);
			if (gain != gain_scan) (void)esp_sdr_rx_set_gain(gain = gain_scan);
		}
		l->clipped = l->samples = 0;
		const int n = live_tunings(l);
		for (int i = 0; i < n; i++) {
			const int32_t khz = live_tuning(l, i);
			if (scan_tune(khz) != 0) continue;
			for (int k = looks(n); k-- > 0;) {
				struct esp_sdr_rx_burst b;
				if (esp_sdr_rx_capture_at(ESP_SDR_RATE_40MSPS, raw, &b, 0, 0, NULL) == 0)
					live_add(l, scan_work[1], b.words, (int)b.count, khz, groups);
				if (k) sdr_sleep_ms(3);
			}
		}
		if (!l->samples && ++bad > 5) break;	/* the radio gives nothing */
		if (l->samples) live_done(l), bad = 0;
		/* Something close by overdrives the radio: less gain, and a new start, as every level is another one then. */
		if (l->clipped > l->samples / 200 && gain > gain_low) {
			(void)esp_sdr_rx_set_gain(gain -= gain_step);
			live_begin(l, live_views[view].from, live_views[view].to, scan_work[1]);
		}
		if (watch_live(l->samples ? l : NULL, &want)) break;
	}
	if (gain != gain_scan) (void)esp_sdr_rx_set_gain(gain_scan);
}

/* Signal Hunt for phones: the pieces where only phones send, over and over. */
void phone_run(int where, const struct phone_seen *only, const struct phone_span *carrier, int ncarriers)
{
	enum { gain_far = 40, gain_near = 16, raw = 16380, groups = 2, tries = 6 };
	static struct phone *p;	/* for good */
	int gain = gain_far, bad = 0;
	if (!p) p = heap_caps_calloc(1, sizeof(*p), MALLOC_CAP_SPIRAM);
	if (!p) p = calloc(1, sizeof(*p));
	if (!p || !picture()) return;
	p->ncarriers = ncarriers < PHONE_CARRIERS ? ncarriers : PHONE_CARRIERS;
	memcpy(p->carrier, carrier, (size_t)p->ncarriers * sizeof(*carrier));
	phone_begin(p, where < 0 || where >= phone_nwhere ? 0 : where, only);
	for (bool stop = false; !stop && bad < 6;) {
		int clipped = 0, samples = 0;
		for (int i = 0; i < PHONE_PIECES && !stop; i++) {
			live_begin(l, p->from[i], p->to[i], scan_work[1]);
			l->sweeps = p->sweeps;
			const int n = live_tunings(l);
			for (int t = 0; t < n && !stop; t++) {
				const int32_t khz = live_tuning(l, t);
				if (scan_tune(khz) != 0) continue;
				for (int k = tries; k-- > 0;) {
					struct esp_sdr_rx_burst b;
					if (esp_sdr_rx_capture_at(ESP_SDR_RATE_40MSPS, raw, &b, 0, 0, NULL) == 0) live_add(l, scan_work[1], b.words, (int)b.count, khz, groups);
					if (k) sdr_sleep_ms(2);
				}
				stop = watch_hunting();	/* the needle goes with the wrist meanwhile */
			}
			clipped += l->clipped, samples += l->samples;
			phone_piece(p, i, l);
		}
		if (stop) break;
		bad = samples ? 0 : bad + 1;
		if (!samples) continue;
		phone_sweep(p, clipped, (uint32_t)sdr_uptime_ms());
		if (gain != (p->near ? gain_near : gain_far)) (void)esp_sdr_rx_set_gain(gain = p->near ? gain_near : gain_far);
		stop = watch_phone(p);
	}
	if (gain != gain_far) (void)esp_sdr_rx_set_gain(gain_far);
}
