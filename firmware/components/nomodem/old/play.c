/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* play.h */
#include <errno.h>
#include <string.h>

#include <esp_sdr/esp_sdr.h>

#include "nomodem_mem.h"
#include "play.h"
#include "sdr_os.h"

static const struct play_head *head;
static const int8_t (*x)[2];	/* or */
static const uint8_t *bits;
static uint32_t nbits;	/* bytes of them */
static int side;
static uint64_t at, samples;	/* the place in the recording x 2^32; samples delivered so far */

bool play_begin(const void *recording, size_t bytes)
{
	head = recording;
	at = samples = 0, bits = NULL;
	if (!head) return true;
	if (bytes > sizeof(*head) && memcmp(head->magic, "NSpb", 4) == 0 && head->n >= 8 && bytes >= sizeof(*head) + head->n / 8) {
		bits = (const uint8_t *)(head + 1), head = NULL;
		nbits = ((const struct play_head *)recording)->n / 8;
		return true;
	}
	if (bytes < sizeof(*head) || memcmp(head->magic, "NSpl", 4) != 0 || head->n < 2 || bytes < sizeof(*head) + 2ULL * head->n || !head->step || head->step > 1ULL << 32) {
		head = NULL;
		return false;
	}
	x = (const int8_t (*)[2])(const void *)(head + 1);
	return true;
}

bool play_on(void) { return head != NULL; }
bool play_bits(uint8_t *to, uint32_t n)
{
	if (bits) for (uint32_t i = 0; i < n; i++) to[i] = bits[i % nbits];
	return bits != NULL;
}
void play_side(int s) { side = s; }

/* The next raw word: between the recording's samples in a straight line; 2G: turned to where the channel lies. */
static inline uint32_t next(void)
{
	const uint32_t i = (uint32_t)(at >> 32);
	const int8_t *const p = x[i], *const t = x[i + 1 < head->n ? i + 1 : 0];
	const int f = (int)((uint32_t)at >> 24);
	int a = (p[0] * (256 - f) + t[0] * f) >> 7, b = (p[1] * (256 - f) + t[1] * f) >> 7;
	if (!head->umts)
		for (int k = (int)((side > 0 ? samples : 0U - samples) & 3U); k > 0; k--) { const int c = a; a = -b, b = c; }
	at += head->step;
	if ((uint32_t)(at >> 32) >= head->n) at -= (uint64_t)head->n << 32;
	samples++;
	return ((uint32_t)a & 1023U) << 10 | ((uint32_t)b & 1023U);
}

int play_span(uint32_t n, struct esp_sdr_rx_span *s)
{
	static uint32_t *w;
	if (!w) w = nomodem_big(ESP_SDR_RX_SPAN_MAX * sizeof(*w));
	if (!w) return -ENOMEM;
	*s = (struct esp_sdr_rx_span){.seg = {{w, n}}, .segs = 1, .count = n, .t0 = samples * 15U};
	for (uint32_t i = 0; i < n; i++) w[i] = next();
	return 0;
}

/* Into the capture's bank, where the radio's runs lie: slower than the radio, as it takes. */
int play_stream(uint64_t *t0, esp_sdr_rx_stream_fn_t fn, void *user)
{
	uint32_t *const bank = esp_sdr_rx_burst_words();
	*t0 = samples * 15U;
	for (uint32_t c = 0;; c++) {
		uint32_t *const w = bank + c % 2U * ESP_SDR_RX_STREAM_RUN;
		for (uint32_t i = 0; i < ESP_SDR_RX_STREAM_RUN; i++) w[i] = next();
		const sdr_irq_state_t key = sdr_irq_mask();
		const bool enough = fn(user, w, ESP_SDR_RX_STREAM_RUN, NULL, 0);
		sdr_irq_restore(key);
		if (enough) return 0;
		if (c % 16U == 15U) sdr_sleep_ms(1);	/* the idle task, for the task watchdog */
	}
}
