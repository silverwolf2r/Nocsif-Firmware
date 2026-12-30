/* SPDX-License-Identifier: AGPL-3.0-or-later */
/*
 * From raw 40 MS/s capture words to OFDM symbols of the 20 MHz cell: resample to 30.72 MS/s (96/125, 8-tap
 * polyphase) into an FFT buffer, 2048-point int16 FFT (bit-reversed: l20.bin maps subcarriers), CRS estimates
 * and the CP timing refine.
 */
#include <errno.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "sdr_os.h"

#include "srsran.h"

#include "lte20_priv.h"
#include "lte_phy_internal.h"
#include "l20_resamp_taps.h"

struct l20_mem l20;
#if CONFIG_LTE_PHY_ANY_CELL
struct l20_control_state *l20_cs_mem;
#else
struct l20_control_state l20_cs;
#endif
struct lte20_carrier lte20_carrier;
float l20_cfo_hz;
#if CONFIG_LTE_PHY_ANY_CELL
int l20_nprb = LTE20_NPRB;
#endif

static unsigned rev_bits(unsigned v, unsigned bits)
{
	unsigned r = 0;

	for (unsigned i = 0; i < bits; i++) r = (r << 1) | ((v >> i) & 1U);
	return r;
}

void *l20_alloc(size_t n)
{
#if CONFIG_LTE_PHY_ANY_CELL && CONFIG_SPIRAM
	void *p = heap_caps_aligned_alloc(16, n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);

	if (p != NULL) return p;
#endif
	return heap_caps_aligned_alloc(16, n, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
}

int lte20_init(void)
{
	if (l20.bin != NULL) return 0;
	/* A block each, the large ones first: they fit where a split heap has no 16 KB piece. */
	const size_t size[] = {
		2U * L20_NFFT * sizeof(int16_t), 2U * L20_NFFT * sizeof(int16_t), 2U * L20_NFFT * sizeof(int16_t),
		L20_TRACE_BYTES, L20_PDCCH_BITS + L20_PDCCH_BITS / 8, sizeof(l20_resamp_groups) + sizeof(l20_resamp_step),
		L20_NSC_MAX * sizeof(uint16_t),
#if CONFIG_LTE_PHY_ANY_CELL
		2U * L20_NCRS_MAX * sizeof(cf) + sizeof(l20_cs), /* ports 2 and 3's channels, the control state */
#endif
	};
	uint8_t *m[ARRAY_SIZE(size)];

	for (unsigned i = 0; i < ARRAY_SIZE(size); i++) {
		m[i] = l20_alloc(size[i]);
		if (m[i] == NULL) {
			while (i-- > 0) free(m[i]);
			return -ENOMEM;
		}
	}
	for (int i = 0; i < L20_BUFS; i++) l20.fft[i] = (int16_t *)m[i];
	l20.trace = m[3];
	l20.soft = (int8_t *)m[4];
	l20.scramble = m[4] + L20_PDCCH_BITS;
	l20.rs_groups = memcpy(m[5], l20_resamp_groups, sizeof(l20_resamp_groups));
	l20.rs_step = memcpy(m[5] + sizeof(l20_resamp_groups), l20_resamp_step, sizeof(l20_resamp_step));
	l20.bin = (uint16_t *)m[6];
#if CONFIG_LTE_PHY_ANY_CELL
	cf *const h2 = (cf *)m[7];

	l20_cs_mem = (struct l20_control_state *)(h2 + 2 * L20_NCRS_MAX);
	l20_cs = (struct l20_control_state){.h2 = h2, .h3 = h2 + L20_NCRS_MAX};
#endif
	l20_bins();
	return 0;
}

void l20_bins(void)
{
	const unsigned nsc = (unsigned)L20_NSC;

	for (unsigned i = 0; i < nsc; i++) {
		const unsigned bin = i < nsc / 2 ? L20_NFFT - nsc / 2 + i : i - nsc / 2 + 1U;

		l20.bin[i] = (uint16_t)rev_bits(bin, 11);
	}
}

/* The capture's words */

/* n words from sample `from`: a pointer into the capture, or the scratch copy across a seam. */
static const uint32_t *span_words(const struct esp_sdr_rx_span *span, uint32_t from, uint32_t n,
				  uint32_t *scratch)
{
	uint32_t at = from;

	for (unsigned s = 0; s < span->segs; s++) {
		if (at < span->seg[s].count) {
			if (at + n <= span->seg[s].count) return span->seg[s].words + at;
			break;
		}
		at -= span->seg[s].count;
	}
	esp_sdr_rx_span_copy(span, from, n, scratch);
	return scratch;
}

int l20_shift(const struct esp_sdr_rx_span *span, int start)
{
	uint32_t scratch[4];
	uint64_t sum = 0;
	unsigned n = 0;

	for (uint32_t at = (uint32_t)MAX(start, 0); at + 4U <= span->count && n < 512U; at += 16U, n++) {
		const uint32_t w = *span_words(span, at, 1, scratch);
		const int i = esp_sdr_rx_i(w), q = esp_sdr_rx_q(w);

		sum += (uint32_t)(i * i + q * q);
	}
	if (n == 0U || sum == 0U) return 0;
	/* rms of one component; after scaling by 32 << shift FFT_LEVEL at most. */
	const float rms = sqrtf((float)sum / (float)(2U * n));
	int shift = 0;

	while (shift < 6 && rms * (float)(64 << shift) < FFT_LEVEL) shift++;
	return shift;
}

/* Resampler */

/* 4 outputs a group, 24 groups a cycle of 96 outputs / 125 inputs, 12 inputs a group (lte20_pie.S). */
enum { rs_groups = 24, rs_inputs = 12, rs_words = 140 };

void l20_unpack_pie(uint32_t *words, int quads);
const int16_t *l20_resamp_pie(const int16_t *x, int16_t *out, const int16_t *coef, const int32_t *step,
			      int groups, int down);

bool l20_resample(const struct esp_sdr_rx_span *span, int start, int l, int shift, int16_t *buf)
{
	const int q0 = (l20_symbol_offset(l) - L20_ADV) * L20_DOWN;
	const int ph0 = q0 % L20_UP; /* a multiple of 4 for every symbol */
	const int down = 9 - shift;
	uint32_t words[rs_words] __attribute__((aligned(16)));
	int in = start + q0 / L20_UP - 3;
	int g = (5 * (ph0 / 4)) % rs_groups; /* the group that starts at phase ph0: 20 g = ph0 mod 96 */

	if (in < 0 || (uint32_t)(in + (L20_NFFT * L20_DOWN) / L20_UP + 2 * rs_inputs) > span->count) return false;
	for (int left = L20_NFFT / 4; left > 0;) {
		const int n = MIN(rs_groups, left), first = MIN(n, rs_groups - g);
		const int16_t *x = (const int16_t *)words;

		esp_sdr_rx_span_copy(span, (size_t)in, MIN((size_t)rs_words, span->count - (size_t)in), words);
		l20_unpack_pie(words, rs_words / 4);
		x = l20_resamp_pie(x, buf, l20.rs_groups + 96 * g, l20.rs_step + g, first, down);
		x = l20_resamp_pie(x, buf + 8 * first, l20.rs_groups, l20.rs_step, n - first, down);
		in += (int)(x - (const int16_t *)words) / 2;
		g = (g + n) % rs_groups;
		buf += 8 * n;
		left -= n;
	}
	return true;
}

/* FFT */

/* The FFT runs on the PHY worker's core while this one resamples the next symbol (the resampler kernel faults
 * there). */
static void fft_run(void *buf)
{
	fft2048_rev_sc16(buf);
}

void l20_job_start(void (*fn)(void *), void *arg)
{
	/* A finished job nobody joined would end our wait at once. */
	(void)sdr_phy_worker_try_join();
	sdr_phy_worker_submit(fn, arg);
}

void l20_fft_start(int16_t *buf)
{
	l20_job_start(fft_run, buf);
}

void l20_job_wait(void)
{
	sdr_phy_worker_join();
}

void l20_stream_open(struct l20_stream *s, const struct esp_sdr_rx_span *span, int start, int shift,
		     const uint8_t *list, int count)
{
	*s = (struct l20_stream){.span = span, .start = start, .shift = shift, .list = list, .count = count};
	if (count > 0 && l20_resample(span, start, list[0], shift, l20.fft[1])) {
		l20_fft_start(l20.fft[1]);
		s->running = true;
	} else {
		s->count = 0;
	}
}

const int16_t *l20_stream_next(struct l20_stream *s)
{
	const int i = s->next;
	bool more = false;

	if (i >= s->count) return NULL;
	if (i + 1 < s->count) {
		more = l20_resample(s->span, s->start, s->list[i + 1], s->shift, l20.fft[1 + (i + 1) % 2]);
		if (!more) s->count = i + 1;
	}
	l20_job_wait();
	s->running = more;
	if (more) l20_fft_start(l20.fft[1 + (i + 1) % 2]);
	s->next = i + 1;
	return l20.fft[1 + i % 2];
}

void l20_stream_close(struct l20_stream *s)
{
	if (s->running) {
		l20_job_wait();
		s->running = false;
	}
}

/* CRS */

void l20_crs(const int16_t *buf, unsigned ns, unsigned l, unsigned port, cf *h, int *first)
{
	/* 36.211 6.10.1: m' = m + 110 - N; v = 0 or 3 by port and symbol. */
	const int skip = 2 * (110 - L20_NPRB);
	/* Ports 0/1: 0 or 3 by symbol; ports 2/3 (symbol 1): 3 (ns mod 2), and 3 more for port 3. */
	const unsigned v = port < 2U ? ((port == 0U) == (l == 0U) ? 0U : 3U) : (3U * (port - 2U) + 3U * (ns % 2U)) % 6U;
	const int k0 = (int)((v + L20_VSHIFT) % 6U);
	float seq[2 * 110 + 2 * LTE20_NPRB]; /* skip + 2 L20_NCRS at most */
	srsran_sequence_state_t state;

	srsran_sequence_state_init(&state, 1024U * (7U * (ns + 1U) + l + 1U) * (2U * LTE20_PCI + 1U) +
						   2U * LTE20_PCI + 1U);
	srsran_sequence_state_gen_f(&state, 1.0f, seq, skip + 2 * L20_NCRS);
	for (int m = 0; m < L20_NCRS; m++) {
		const cf y = l20_at(buf, 6 * m + k0);
		const float a = seq[skip + 2 * m], b = seq[skip + 2 * m + 1];

		h[m] = (crealf(y) * a + cimagf(y) * b) + (cimagf(y) * a - crealf(y) * b) * I;
	}
	*first = k0;
}

void l20_crs_smooth(cf *h)
{
	cf prev = h[0];

	for (int m = 1; m + 1 < L20_NCRS; m++) {
		const cf here = h[m];

		h[m] = (prev + here + h[m + 1]) * (1.0f / 3.0f);
		prev = here;
	}
}

/* Timing by the cyclic prefixes */

static inline uint32_t span_word(const struct esp_sdr_rx_span *span, uint32_t at)
{
	if (at < span->seg[0].count) return span->seg[0].words[at];
	uint32_t w = 0;

	esp_sdr_rx_span_copy(span, at, 1, &w);
	return w;
}

/* Without the capture's mean (LO leakage), in half steps of the ADC: left in, it correlates at no frequency offset, pulls the measure
 * to 0 on an idle cell's weak pilots and passes for a lock on empty symbols. */
struct cp_sum {
	int32_t re, im;
	int dc_i, dc_q;
};

static inline void cp_iq(const struct cp_sum *s, uint32_t word, int *i, int *q)
{
	*i = 2 * esp_sdr_rx_i(word) - s->dc_i;
	*q = 2 * esp_sdr_rx_q(word) - s->dc_q;
}

static inline void cp_add(struct cp_sum *s, const struct esp_sdr_rx_span *span, uint32_t at, int sign)
{
	enum { lag = 2667 }; /* the useful symbol, 66.67 us */
	const uint32_t a = span_word(span, at), b = span_word(span, at + lag);
	int ar, ai, br, bi;

	cp_iq(s, a, &ar, &ai);
	cp_iq(s, b, &br, &bi);
	s->re += sign * (ar * br + ai * bi);
	s->im += sign * (ai * br - ar * bi);
}

enum { refine_syms = 2 };
/* CPs of symbols 1 and 2 (187.5 samples each), 2854.17 samples apart; of symbols 0 (from 10 in its 208) and 4: both
 * carry CRS, so an idle subframe locks too. */
static const int refine_cp12[refine_syms] = {2875, 5729}, refine_cp04[refine_syms] = {10, 11438};

int lte20_refine(const struct esp_sdr_rx_span *span, int nominal, int radius, bool *locked, float *cfo_hz)
{
	enum { cp = 187, lag = 2667, syms = refine_syms };
	const int *cp_at = (uint32_t)(nominal + radius + refine_cp04[1] + cp + lag) <= span->count ? refine_cp04 : refine_cp12;
	const int lo = nominal - radius, n = 2 * radius + 1;
	struct cp_sum sum = {0, 0, 0, 0};
	int64_t best = -1;
	int best_at = 0, best_end = 0;
	struct cp_sum best_sum = {0, 0, 0, 0};

	if (locked != NULL) *locked = false;
	if (lo < 0 || (uint32_t)(lo + n + cp_at[syms - 1] + cp + lag) > span->count) return nominal;
	for (int j = 0; j < 2048; j++) {
		const uint32_t word = span_word(span, (uint32_t)(lo + 2 * j));

		sum.dc_i += esp_sdr_rx_i(word);
		sum.dc_q += esp_sdr_rx_q(word);
	}
	sum.dc_i = (sum.dc_i + 512) >> 10;
	sum.dc_q = (sum.dc_q + 512) >> 10;
	for (int s = 0; s < syms; s++) {
		for (int j = 0; j < cp; j++) cp_add(&sum, span, (uint32_t)(lo + cp_at[s] + j), 1);
	}
	for (int d = 0; d < n; d++) {
		const int64_t mag = (int64_t)sum.re * sum.re + (int64_t)sum.im * sum.im;

		if (mag > best) {
			best = mag;
			best_at = best_end = d;
			best_sum = sum;
		} else if (mag * 20 >= best * 19 && best_end == d - 1) {
			best_end = d; /* the flat top of the peak */
		}
		for (int s = 0; s < syms; s++) {
			cp_add(&sum, span, (uint32_t)(lo + d + cp_at[s]), -1);
			cp_add(&sum, span, (uint32_t)(lo + d + cp_at[s] + cp), 1);
		}
	}
	const int at = lo + (best_at + best_end) / 2;
	int64_t ea = 0, eb = 0;

	for (int s = 0; s < syms; s++) {
		for (int j = 0; j < cp; j += 2) {
			const uint32_t a = span_word(span, (uint32_t)(at + cp_at[s] + j));
			const uint32_t b = span_word(span, (uint32_t)(at + cp_at[s] + j + lag));

			int ar, ai, br, bi;

			cp_iq(&sum, a, &ar, &ai);
			cp_iq(&sum, b, &br, &bi);
			ea += ar * ar + ai * ai;
			eb += br * br + bi * bi;
		}
	}
	const float norm = 2.0f * sqrtf((float)ea * (float)eb);
	const float rho = norm > 0.0f ? sqrtf((float)best) / norm : 0.0f;


	if (cfo_hz != NULL) {
		/* x[n] conj(x[n + lag]) turns by -2 pi f lag / fs; the symbol is 2666.67 samples, so lags 2666 and 2667 cancel a
		 * spectral asymmetry phase. */
		float re66 = 0, im66 = 0;

		for (int s = 0; s < syms; s++) {
			for (int j = 0; j < cp; j++) {
				const uint32_t a = span_word(span, (uint32_t)(at + cp_at[s] + j));
				const uint32_t b = span_word(span, (uint32_t)(at + cp_at[s] + j + lag - 1));
				int ar, ai, br, bi;

				cp_iq(&sum, a, &ar, &ai);
				cp_iq(&sum, b, &br, &bi);
				re66 += (float)(ar * br + ai * bi);
				im66 += (float)(ai * br - ar * bi);
			}
		}
		const float p67 = atan2f((float)best_sum.im, (float)best_sum.re);
		const float d = atan2f(im66 * (float)best_sum.re - re66 * (float)best_sum.im,
				       re66 * (float)best_sum.re + im66 * (float)best_sum.im);

		*cfo_hz = -(p67 + d * (1.0f / 3.0f)) * (float)(LTE20_RATE_HZ / (2.0 * M_PI * 2666.667));
	}
	if (rho < 0.35f || best_at == 0 || best_end == n - 1) return nominal;
	if (locked != NULL) *locked = true;
	return at;
}
