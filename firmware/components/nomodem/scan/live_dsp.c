/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* live_dsp.h */
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "live_dsp.h"

enum { fft_n = 512, bins_side = 144 /* 11 MHz at 40 MS/s */, bins_middle = 3 /* the radio's own carrier */ };
#define BIN_KHZ 78.125f

const struct live_view live_views[] = {
	{"Wi-Fi + Bluetooth", 2400000, 2484000}, {"Everything", 1840000, 2780000}, {"Towers 1930-1995", 1930000, 1995000},
	{"Towers 2110-2200", 2110000, 2200000}, {"Towers 2300-2400", 2300000, 2400000}, {"Towers 2496-2690", 2496000, 2690000},
	{"Cordless phones", 1880000, 1930000}, {"Satellites", 2200000, 2300000},
};
const int live_nviews = sizeof(live_views) / sizeof(live_views[0]);

void live_what(int32_t khz, char *s, size_t n)
{
	static const struct { uint16_t to; const char *what; } t[] = {
		{1850, "cell towers (band 3)"}, {1880, "cell towers (band 3) or phones (US)"}, {1900, "cordless phones or phones (US)"},
		{1920, "phones (US) or towers (China)"}, {1930, "cordless phones (US) or phones"}, {1980, "cell towers (US) or phones"},
		{1995, "cell towers (US)"}, {2025, "cell towers or satellites"}, {2110, "TV crews and space links"},
		{2200, "cell towers (bands 1, 4, 66)"}, {2300, "satellites and spacecraft"}, {2400, "cell towers (bands 30, 40) or ham radio"},
		{2484, NULL}, {2496, "satellite phones"}, {2570, "cell towers (band 41) or phones"}, {2690, "cell towers (bands 7, 38, 41)"},
		{9999, "airport and weather radar"},
	};
	const int mhz = (int)(khz / 1000);
	size_t i = 0;
	while (mhz >= t[i].to) i++;
	if (t[i].what) { snprintf(s, n, "%s", t[i].what); return; }
	int ch = (int)((khz - 2407000 + 2500) / 5000);
	ch = ch < 1 ? 1 : ch > 13 ? 13 : ch;
	snprintf(s, n, "Wi-Fi channel %d, Bluetooth, gadgets", ch);
}

/* work: 512 complex, 256 complex turns, 512 of window, 512 of power. */
void live_fft(float *x, const float *turn, int n)
{
	for (int i = 1, j = 0; i < n; i++) {
		int bit = n >> 1;
		for (; j & bit; bit >>= 1) j ^= bit;
		j ^= bit;
		if (i >= j) continue;
		const float a = x[2 * i], b = x[2 * i + 1];
		x[2 * i] = x[2 * j], x[2 * i + 1] = x[2 * j + 1], x[2 * j] = a, x[2 * j + 1] = b;
	}
	for (int half = 1; half < n; half *= 2)
		for (int k = 0; k < half; k++) {
			const float wr = turn[2 * (k * (n / 2 / half))], wi = turn[2 * (k * (n / 2 / half)) + 1];
			for (int i = k; i < n; i += 2 * half) {
				float *a = x + 2 * i, *b = a + 2 * half;
				const float r = b[0] * wr - b[1] * wi, m = b[0] * wi + b[1] * wr;
				b[0] = a[0] - r, b[1] = a[1] - m, a[0] += r, a[1] += m;
			}
		}
}

void live_begin(struct live *l, int32_t from, int32_t to, float *work)
{
	memset(l, 0, sizeof(*l));
	l->from = from, l->to = to;
	for (int i = 0; i < LIVE_W; i++) l->now[i] = -1;
	float *turn = work + 2 * fft_n, *window = turn + fft_n;
	for (int i = 0; i < fft_n / 2; i++) turn[2 * i] = cosf(6.2831853f * (float)i / fft_n), turn[2 * i + 1] = -sinf(6.2831853f * (float)i / fft_n);
	for (int i = 0; i < fft_n; i++) window[i] = 0.5f - 0.5f * cosf(6.2831853f * ((float)i + 0.5f) / fft_n);
}

int live_tunings(const struct live *l) { return (int)((l->to - l->from + LIVE_STEP_KHZ - 1) / LIVE_STEP_KHZ); }

int32_t live_tuning(const struct live *l, int i)
{
	const int n = live_tunings(l);
	const int64_t span = l->to - l->from;
	/* A little to either side in turn: what the radio's own carrier hides in one sweep shows in the next. */
	return (int32_t)(l->from + (span * (2 * i + 1) / (2 * n) + 500) / 1000 * 1000) + (l->sweeps % 2 ? 1000 : -1000);
}

int32_t live_khz(const struct live *l, int column) { return l->from + (int32_t)((int64_t)(l->to - l->from) * (2 * column + 1) / (2 * LIVE_W)); }

void live_add(struct live *l, float *work, const uint32_t *words, int count, int32_t lo_khz, int groups)
{
	float *x = work, *turn = work + 2 * fft_n, *window = turn + fft_n, *top = window + fft_n;
	float sum[2 * bins_side + 1];
	const int all = 4 * groups, step = count >= fft_n && all > 1 ? (count - fft_n) / (all - 1) : 0;
	if (count < fft_n) return;
	memset(top, 0, (2 * bins_side + 1) * sizeof(float));
	for (int g = 0; g < groups; g++) {
		memset(sum, 0, sizeof(sum));
		for (int k = 0; k < 4; k++) {	/* four in a row stay together: 50 us, about the shortest burst there is */
			const uint32_t *w = words + step * 4 * g + k * (step < fft_n ? step : fft_n);
			for (int i = 0; i < fft_n; i++) {
				const int32_t a = (int32_t)(w[i] << 12) >> 22, b = (int32_t)(w[i] << 22) >> 22;
				l->clipped += a > 508 || a < -508 || b > 508 || b < -508;
				x[2 * i] = (float)a * window[i], x[2 * i + 1] = (float)b * window[i];
			}
			l->samples += fft_n;
			live_fft(x, turn, fft_n);
			for (int i = -bins_side; i <= bins_side; i++) {
				const float *v = x + 2 * (i & (fft_n - 1));
				sum[i + bins_side] += v[0] * v[0] + v[1] * v[1];
			}
		}
		for (int i = 0; i <= 2 * bins_side; i++) if (sum[i] > top[i]) top[i] = sum[i];
	}
	for (int i = -bins_side; i <= bins_side; i++) {
		if (i > -bins_middle && i < bins_middle) continue;
		const float at = ((float)(lo_khz - l->from) + (float)i * BIN_KHZ) * (float)LIVE_W / (float)(l->to - l->from);
		if (at < 0 || at >= (float)LIVE_W) continue;
		const int c = (int)at;
		if (top[i + bins_side] > l->now[c]) l->now[c] = top[i + bins_side];
	}
}

void live_done(struct live *l)
{
	enum { lowest = -20, range = 128 };
	uint16_t many[range] = {0};
	float *v = l->now;
	/* columns without a bin: between their neighbours */
	for (int i = 0, last = -1; i <= LIVE_W; i++) {
		if (i < LIVE_W && v[i] < 0) continue;
		for (int k = last + 1; k < i; k++) v[k] = last < 0 ? (i < LIVE_W ? v[i] : 1) : i == LIVE_W ? v[last] : v[last] + (v[i] - v[last]) * (float)(k - last) / (float)(i - last);
		last = i;
	}
	for (int i = 0; i < LIVE_W; i++) {
		v[i] = 10.0f * log10f(v[i] + 1e-3f);
		const int k = (int)v[i] - lowest;
		many[k < 0 ? 0 : k >= range ? range - 1 : k]++;
	}
	int sum = 0, k = 0;
	while ((sum += many[k]) < LIVE_W / 5) k++;	/* a fifth of the picture is quiet, or quiet enough */
	const float floor_now = (float)(k + lowest) + 0.5f;
	l->floor = l->any ? l->floor + 0.15f * (floor_now - l->floor) : floor_now;
	l->top = (l->top + LIVE_ROWS - 1) % LIVE_ROWS;
	uint8_t *row = l->fall + l->top * LIVE_W;
	for (int i = 0; i < LIVE_W; i++) {
		l->level[i] = l->any && l->level[i] - 1.2f > v[i] ? l->level[i] - 1.2f : v[i];
		const float up = l->level[i] - l->floor, h = (up + 2.0f) * (float)LIVE_H / 48.0f, c = (v[i] - l->floor - 3.0f) / 2.0f;
		l->bar[i] = (uint8_t)(h < 1 ? 1 : h > LIVE_H ? LIVE_H : h);
		row[i] = (uint8_t)(c < 0 ? 0 : c > 15 ? 15 : c);
	}
	/* the loudest place (power over five columns); it stays where it was until another is clearly louder */
	float best = -1000, old = -1000;
	for (int i = 0; i < LIVE_W; i++) v[i] = powf(10.0f, (l->level[i] - l->floor) * 0.1f);
	int at = 0;
	const int was = l->peak_khz ? (int)((int64_t)(l->peak_khz - l->from) * LIVE_W / (l->to - l->from)) : -10;
	for (int i = 2; i < LIVE_W - 2; i++) {
		const float a = 10.0f * log10f((v[i - 2] + v[i - 1] + v[i] + v[i + 1] + v[i + 2]) / 5);
		if (a > best) best = a, at = i;
		if (i == was) old = a;
	}
	if (best < 6) l->peak_khz = 0, l->peak_db = 0;
	else {
		if (old < best - 3) {	/* a wide signal's top is flat: its middle, not its luckiest column */
			int a = at, b = at;
			while (a > 0 && l->level[a - 1] - l->floor > best - 9) a--;
			while (b < LIVE_W - 1 && l->level[b + 1] - l->floor > best - 9) b++;
			l->peak_khz = live_khz(l, (a + b) / 2), old = best;
		}
		l->peak_db = (int)lroundf(old);
	}
	l->any = true, l->sweeps++;
	for (int i = 0; i < LIVE_W; i++) l->now[i] = -1;
}
