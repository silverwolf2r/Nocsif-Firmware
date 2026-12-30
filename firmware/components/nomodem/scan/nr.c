/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* 5G NR broadcast: one SS/PBCH block (38.211 7.4.2, 7.4.3) from raw words: SSS for the cell number, PBCH (38.212 7.1)
 * for the MIB (38.331). Tones by direct DFT, so any rate and any place in the capture do. Plain C. */
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "srsran.h"

#include "cell_search.h"
#include "nr_code.h"

enum { polar_n = 512, pbch_k = 56, pbch_e = 864, dft_n = 533, tones = 240, sym_cp = 9 };
static const float two_pi = 6.28318530718f;
static const float sym_len = 1600.0f / 3.0f, sym_step = 1600.0f / 3.0f * (1.0f + 144.0f / 2048.0f);

int nr_mix(const uint32_t *words, int n, int from, int d, float hz, float *out, int max)
{
	const int taps = 2 * d - 1;
	float cr[2 * NR_DEC], ci[2 * NR_DEC], mi = 0, mq = 0;
	int32_t si = 0, sq = 0;
	if (from < 0) return 0;
	for (int k = from; k < n; k++) {
		si += (int32_t)(words[k] << 12) >> 22;
		sq += (int32_t)(words[k] << 22) >> 22;
	}
	if (n > from) mi = (float)si / (float)(n - from), mq = (float)sq / (float)(n - from);
	const float w = -two_pi * hz / CS_RAW_HZ;
	for (int t = 0; t < taps; t++) {
		const float g = (float)(t < d ? t + 1 : taps - t) / (float)(d * d);
		cr[t] = g * cosf(w * (float)(t - d + 1));
		ci[t] = g * sinf(w * (float)(t - d + 1));
	}
	const float sr = cosf(w * (float)d), sn = sinf(w * (float)d);
	float pr = 1, pi = 0;
	int count = 0;
	for (int b = from; count < max && b + taps <= n; b += d, count++) {
		float re = 0, im = 0;
		for (int t = 0; t < taps; t++) {
			const float i = (float)((int32_t)(words[b + t] << 12) >> 22) - mi;
			const float q = (float)((int32_t)(words[b + t] << 22) >> 22) - mq;
			re += i * cr[t] - q * ci[t];
			im += i * ci[t] + q * cr[t];
		}
		out[2 * count] = re * pr - im * pi;
		out[2 * count + 1] = re * pi + im * pr;
		const float t = pr * sr - pi * sn;
		pi = pr * sn + pi * sr;
		pr = t;
	}
	return count;
}

/* Tones first.. (from the SSB's centre) of the symbol whose useful part starts at t0, times c. */
static void dft(const float *x, float t0, int first, int count, float *y)
{
	const int s = (int)floorf(t0) - sym_cp;
	for (int k = 0; k < count; k++) {
		const float w = -two_pi * (float)(first + k) / sym_len, a = w * ((float)s - t0);
		const float c = cosf(w), d = sinf(w);
		float pr = cosf(a), pi = sinf(a), re = 0, im = 0;
		for (const float *v = x + 2 * s, *end = v + 2 * dft_n; v < end; v += 2) {
			re += v[0] * pr - v[1] * pi;
			im += v[0] * pi + v[1] * pr;
			const float t = pr * c - pi * d;
			pi = pr * d + pi * c;
			pr = t;
		}
		y[2 * k] = re;
		y[2 * k + 1] = im;
	}
}

static unsigned bits(const uint8_t *a, int n)
{
	unsigned v = 0;
	while (n--) v = v << 1 | *a++;
	return v;
}

/* The payload (38.212 7.1.1, 7.1.2 undone) into out if its CRC agrees. half: the half frame expected, or -1. */
static bool payload(uint8_t *c, int half, struct nr_cell *out)
{
	static const uint8_t g[32] = {16, 23, 18, 17, 8, 30, 10, 6, 24, 7, 0, 5, 3, 2, 1, 4,
				      9, 11, 12, 13, 14, 15, 19, 20, 21, 22, 25, 26, 27, 28, 29, 31};
	uint8_t a[32];
	srsran_crc_t crc;
	srsran_crc_init(&crc, 0x1B2B117, 24);
	if (srsran_crc_checksum(&crc, c, 32) != bits(c + 32, 24)) return false;
	/* Not scrambled: the SFN's 3rd and 2nd last bits (g[7], g[8]) and the half frame (g[10]). */
	float s[4 * 29];
	srsran_sequence_state_t seq;
	srsran_sequence_state_init(&seq, (uint32_t)out->pci);
	srsran_sequence_state_gen_f(&seq, 1.0f, s, 4 * 29);
	const float *sc = s + 29U * bits((uint8_t[2]){c[g[7]], c[g[8]]}, 2);
	for (int i = 0; i < 32; i++)
		if (i != g[7] && i != g[8] && i != g[10]) c[i] ^= *sc++ < 0;
	/* a: the MIB's 24 bits (the SFN's first 6 at 1..6), the SFN's last 4, half frame, block index (or k_SSB) x 3. */
	for (int i = 0, sfn = 0, other = 14; i < 32; i++)
		a[i] = c[g[(i >= 1 && i <= 6) || (i >= 24 && i <= 27) ? sfn++ : i == 28 ? 10 : i > 28 ? i - 18 : other++]];
	if (a[0] || (half >= 0 && a[28] != half)) return false;	/* a[0]: not a MIB */
	out->sfn = (int)(bits(a + 1, 6) << 4 | bits(a + 24, 4));
	out->scs = a[7] ? 30 : 15;
	out->kssb = (int)(a[29] << 4 | bits(a + 8, 4));
	out->dmrs = a[12] ? 3 : 2;
	out->coreset0 = (int)bits(a + 13, 4);
	out->ss0 = (int)bits(a + 17, 4);
	out->barred = !a[21];
	return true;
}

/* The PBCH of block hypothesis i (the DMRS's 3 bits) on the tones y of symbols 1..3. */
static bool pbch(const float *y, int i, int lmax, float *llr, struct nr_cell *out)
{
	enum { reach = 16 };	/* tones to either side whose pilots estimate a tone's channel */
	const int id = out->pci, v = id % 4;
	float h[2 * 60], *r = llr + 2 * polar_n;
	uint8_t c[pbch_k];
	memset(llr, 0, sizeof(*llr) * polar_n);
	srsran_sequence_state_t s;
	srsran_sequence_state_init(&s, (uint32_t)(((i + 1) * (id / 4 + 1) << 11) + ((i + 1) << 6) + v));
	srsran_sequence_state_gen_f(&s, 1.0f, r, 288);
	srsran_sequence_state_init(&s, (uint32_t)id);
	srsran_sequence_state_advance(&s, (uint32_t)((i & (lmax - 1)) * pbch_e));
	const float *pn = r;
	for (int sym = 0, e = 0; sym < 3; sym++, y += 2 * tones) {
#define PBCH_TONE(k) (sym != 1 || (k) < 48 || (k) >= 192)
		for (int k = v; k < tones; k += 4) {	/* the channel at the pilots */
			float *p = &h[2 * (k / 4)];
			p[0] = p[1] = 0;
			if (!PBCH_TONE(k)) continue;
			p[0] = y[2 * k] * pn[0] + y[2 * k + 1] * pn[1];
			p[1] = y[2 * k + 1] * pn[0] - y[2 * k] * pn[1];
			pn += 2;
		}
		for (int k = 0; k < tones; k++) {
			if (k % 4 == v || !PBCH_TONE(k)) continue;
			float re = 0, im = 0, pn2[2];
			for (int p = 0; p < tones / 4; p++) {
				const int far = abs(4 * p + v - k);
				if (far > reach) continue;
				const float w = (float)(reach + 4 - far);
				re += w * h[2 * p];
				im += w * h[2 * p + 1];
			}
			srsran_sequence_state_gen_f(&s, 1.0f, pn2, 2);
			const float b[2] = {y[2 * k] * re + y[2 * k + 1] * im, y[2 * k + 1] * re - y[2 * k] * im};
			for (int q = 0; q < 2; q++, e++) {
				llr[nr_polar_index(e)] += b[q] * pn2[q];
			}
		}
	}
	float sum = 0;
	for (int k = 0; k < polar_n; k++) sum += fabsf(llr[k]);
	int16_t *u = (int16_t *)(((uintptr_t)(llr + polar_n) + 15U) & ~(uintptr_t)15U);	/* llr is done with above its first polar_n */
	for (int k = 0; k < polar_n; k++) u[k] = (int16_t)fmaxf(fminf(llr[k] * 100.0f * polar_n / (sum + 1e-9f), 3000.0f), -3000.0f);
	nr_polar_decode(u, pbch_k, c);
	if (!payload(c, lmax == 4 ? i >> 2 : -1, out)) return false;
	if (lmax == 4) out->half = i >> 2;
	return true;
}

int nr_ssb(const uint32_t *words, int n, int at, int nid2, float hz, int u, int near_us, float *mem[2], struct nr_cell *out)
{
	/* Offset and time on the search's grid. */
	static const float there = 0.1f;	/* of a block whose SSS can be read, 0.2 and more; of noise in +-4 us, less than 0.1 but for 1 time in 30 */
	const int d = NR_DEC / u, lmax = 4 * u, wide = (1024 - NR_PSS_LEN) / 2, side = near_us && near_us * 16 / d < wide ? near_us * 16 / d : wide, from = at - side * d;
	struct pss_hit hit;
	memset(out, 0, sizeof(*out));
	float *x = mem[1];
	const int m = nr_mix(words, n, from, d, hz, x, NR_PSS_LEN + 2 * side);
	pss_search_at(x, m, 0, 2, 3, &hit);
	struct pss_cand c = hit.cand[nid2][0];
	pss_refine(x, m, &c);
	if (!(c.metric > (near_us ? there : 0))) return out->at = -1, 0;
	out->cfo_hz = c.cfo_hz * (float)u;
	out->snr_db = 10.0f * log10f(c.metric / (1.001f - c.metric));
	/* The block at 8 (16) MS/s, centred: x, then the tones y. */
	const int d2 = 2 / u, start = from + c.pos * d - 24 * d2;
	out->at = from + c.pos * d + d - 1;
	float *y = mem[1], h[2 * 127], z[2 * 127];
	x = mem[0];
	if (nr_mix(words, n, start, d2, hz + out->cfo_hz, x, 2335) < 2325) return 0;
	const float t0 = 24.0f + (float)(d - d2) / (float)d2;
	dft(x, t0, -64, 127, h);
	dft(x, t0 + 2 * sym_step, -64, 127, y);
	float e = 0, second = 0, sr = 0, si = 0;
	for (int k = 0; k < 127; k++) {
		float re = 0, im = 0;
		for (int j = k < 8 ? 0 : k - 8; j <= k + 8 && j < 127; j++) {
			const float s = (float)nr_pss_value(nid2, j);
			re += s * h[2 * j];
			im += s * h[2 * j + 1];
		}
		sr += (float)nr_pss_value(nid2, k) * h[2 * k];
		si += (float)nr_pss_value(nid2, k) * h[2 * k + 1];
		z[2 * k] = y[2 * k] * re + y[2 * k + 1] * im;
		z[2 * k + 1] = y[2 * k + 1] * re - y[2 * k] * im;
		e += z[2 * k] * z[2 * k] + z[2 * k + 1] * z[2 * k + 1];
	}
	out->signal_db = 10.0f * log10f((sr * sr + si * si) / (127.0f * dft_n * dft_n * 262144.0f) + 1e-12f);
	int8_t x0[127], x1[127];
	nr_mseq(x0, 4, 1);
	nr_mseq(x1, 1, 1);
	for (int id = nid2; id < 1008; id += 3) {
		const int m0 = 15 * (id / 336) + 5 * nid2, m1 = id / 3 % 112;
		float re = 0, im = 0;
		for (int k = 0; k < 127; k++) {
			const float s = (float)(x0[(k + m0) % 127] * x1[(k + m1) % 127]);
			re += s * z[2 * k];
			im += s * z[2 * k + 1];
		}
		const float v = (re * re + im * im) / (127.0f * e + 1e-9f);
		if (v > out->sss) second = out->sss, out->sss = v, out->pci = id, out->turn = atan2f(im, re) / 6.28318531f;
		else if (v > second) second = v;
	}
	if (out->sss < 0.08f || out->sss < 1.3f * second) return 0;
	for (int s = 0; s < 3; s++) dft(x, t0 + (float)(s + 1) * sym_step, -120, tones, y + 2 * tones * s);
	for (int i = 0; i < 8 && !out->mib; i++) {
		out->ssb = i & (lmax - 1);
		out->mib = pbch(y, i, lmax, y + 6 * tones, out);
	}
	return 1 + out->mib;
}
