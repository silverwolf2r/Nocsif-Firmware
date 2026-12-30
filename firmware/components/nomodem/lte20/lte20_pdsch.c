/* SPDX-FileCopyrightText: Copyright (C) 2013-2026 Software Radio Systems Limited */
/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* One transport block (one code block, QPSK/16QAM/64QAM) from a 20 MHz subframe capture, DCI 1A or DCI 2 (TM4):
 * CRS channel and residual CFO, soft demap and rate dematch per data symbol, turbo decode and CRC24A. */
#include <errno.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "sdr_os.h"

#include "srsran.h"

#include "lte_phy_internal.h"
#include "rm_dematch.h"
#include "turbo.h"
#include "lte20_grid.h"
#include "lte20_priv.h"

static bool has_crs(int l)
{
	return l == 0 || l == 4 || l == 7 || l == 11 || (L20_FOUR && (l == 1 || l == 8));
}

/* PSS/SSS (symbols 5, 6 of subframes 0 and 5) and PBCH (symbols 7..10 of subframe 0) take the
 * centre 6 PRB. TDD: the SSS is symbol 13 of subframes 0 and 5, the PSS symbol 2 of subframes 1 and 6. */
static bool centre_reserved(unsigned sf, int l)
{
	if (l20_tdd)
		return ((sf == 0U || sf == 5U) && l == 13) || ((sf == 1U || sf == 6U) && l == 2) ||
		       (sf == 0U && l >= 7 && l <= 10);
	return (sf == 0U || sf == 5U) && ((l >= 5 && l <= 6) || (sf == 0U && l >= 7 && l <= 10));
}

struct dematch {
	int16_t *wb;
	int K_p, nrows, ndummy, Ncb, jp;
	srsran_sequence_state_t seq;
	float block[128];
	int pos;
	int left; /* bits still to take (E) */
	float scale;
};

static inline void dematch_put(struct dematch *d, float soft)
{
	if (d->left <= 0) return;
	if (d->pos >= 128) {
		srsran_sequence_state_gen_f(&d->seq, 1.0f, d->block, 128);
		d->pos = 0;
	}
	/* The decoder takes positive = bit 1. */
	const float llr = -soft * d->block[d->pos++] * d->scale;

	while (rm_isdummy(d->jp, d->K_p, d->nrows, d->ndummy)) {
		if (++d->jp == d->Ncb) d->jp = 0;
	}
	const int16_t v = (int16_t)(CLAMP(llr, -127.0f, 127.0f) + (llr < 0.0f ? -0.5f : 0.5f));

	d->wb[d->jp] = (int16_t)(d->wb[d->jp] + v);
	if (++d->jp == d->Ncb) d->jp = 0;
	d->left--;
}

/* 16QAM/64QAM soft bits (36.211 7.1, max-log) of z = conj(h) y with g = |h|^2; u = the constellation unit over g.
 * sums != NULL: only accumulate to learn u. Kept out of the QPSK loop (its size slows QPSK). */
static __attribute__((noinline)) void qam_put(struct dematch *d, cf z, float g, int qm, float u, float *sums)
{
	const float zr = crealf(z), zi = cimagf(z), ar = fabsf(zr), ai = fabsf(zi), t = g * u;
	float soft[6] = {zr, zi, 2.0f * t - ar, 2.0f * t - ai, 0, 0};

	if (sums != NULL) {
		sums[0] += ar + ai;
		sums[1] += g;
		return;
	}
	if (qm == 6) {
		soft[2] = 4.0f * t - ar;
		soft[3] = 4.0f * t - ai;
		soft[4] = 2.0f * t - fabsf(ar - 4.0f * t);
		soft[5] = 2.0f * t - fabsf(ai - 4.0f * t);
	}
	for (int i = 0; i < qm; i++) dematch_put(d, soft[i]);
}

/* HARQ soft combining: a failed C-RNTI block's circular buffer (int8, one block) is kept and the next copy of
 * the same block (RNTI, process, NDI, size) added: chase combining at RV 0, else incremental redundancy. Copies
 * are weighted by their SNR. Freed on success, on a new block in that process, and 40 ms after the failure. */
#define HARQ_MAX_BYTES 4096 /* up to 1344-bit blocks; the heap keeps 20 KB free with it */
#define HARQ_KEEP_SF 40U

static struct {
	int8_t *soft;   /* the weighted mean of the copies so far */
	float weight;   /* the sum of their weights */
	uint32_t at;    /* l20_now of the failed copy */
	uint16_t rnti, tbs, ncb;
	uint8_t harq, ndi;
} held;
uint32_t l20_now;

static void harq_free(void)
{
	free(held.soft);
	held.soft = NULL;
}

void l20_harq_age(uint32_t now)
{
	l20_now = now;
	if (held.soft != NULL && now - held.at > HARQ_KEEP_SF) harq_free();
}

static bool harq_rnti(uint16_t rnti)
{
	return rnti >= 0x3dU && rnti <= 0xfff3U;
}

/* Is the held block an earlier copy of this one? A new block in its process ends it. */
static bool harq_match(const struct lte20_dl_grant *g, int ncb)
{
	l20_harq_age(l20_now);
	if (held.soft == NULL || held.rnti != g->rnti || held.harq != g->harq) return false;
	if (held.ndi != g->ndi || held.tbs != g->tbs || held.ncb != (uint16_t)ncb) {
		harq_free();
		return false;
	}
	return true;
}

/* This copy (weight w) and the held one as their weighted mean. Returns the result's weight. */
static float harq_mix(int16_t *wb, int ncb, float w)
{
	const float total = held.weight + w;
	const int a = (int)(256.0f * held.weight / total + 0.5f);

	for (int i = 0; i < ncb; i++) wb[i] = (int16_t)((a * held.soft[i] + (256 - a) * wb[i] + 128) >> 8);
	return total;
}

/* After the turbo decoder: keep a failed C-RNTI block's soft bits (weight w), drop them once it decoded. */
static void harq_after(const struct lte20_dl_grant *g, const int16_t *wb, int ncb, bool ok, float w)
{
	const bool same = held.soft != NULL && held.rnti == g->rnti && held.harq == g->harq;

	if (ok) {
		if (same) harq_free();
		return;
	}
	if (!harq_rnti(g->rnti) || ncb > HARQ_MAX_BYTES) return;
	if (!same || held.ncb != (uint16_t)ncb) {
		harq_free();
		held.soft = malloc((size_t)ncb);
		if (held.soft == NULL) return;
	}
	for (int i = 0; i < ncb; i++) held.soft[i] = (int8_t)CLAMP(wb[i], -127, 127);
	held.weight = w;
	held.at = l20_now;
	held.rnti = g->rnti;
	held.tbs = g->tbs;
	held.ncb = (uint16_t)ncb;
	held.harq = g->harq;
	held.ndi = g->ndi;
}

static struct pusch_workspace turbo_workspace(void **heap)
{
	struct pusch_workspace w = {0};

	*heap = NULL;
#if CONFIG_LTE_PHY_ANY_CELL
	/* Receive-only builds keep off the DAC banks' API: the same 128 KB (the decoder's own buffers come from it too)
	 * from the heap, PSRAM on boards that have it. */
	const size_t bytes = 128U * 1024U;

	*heap = l20_alloc(bytes);
	w.data = *heap;
	w.capacity = *heap ? (uint32_t)bytes : 0U;
	return w;
#else
	size_t words = 0;
	uint32_t *bank = phy_spare_bank(2, &words);

	/* DAC banks 2 and 1 are contiguous and free once demapped: a large block needs more than one 64 KB bank. */
	w.data = (uint8_t *)bank;
	w.capacity = (uint32_t)(2U * words * sizeof(uint32_t));
	return w;
#endif
}

int lte20_pdsch(const struct esp_sdr_rx_span *span, int start, unsigned sf,
		const struct lte20_control *control, const struct lte20_dl_grant *grant,
		uint8_t *out, size_t cap)
{
	const struct l20_control_state *cs = &l20_cs;
	const int cfi = control->cfi, K = grant->tbs + 24;
	srsran_cbsegm_t seg;
	int lo = grant->rb_start, hi = lo;

	for (int p = lo; p < L20_NPRB; p++) {
		if (grant->prb[p / 32] & (1U << (p % 32))) hi = p + 1;
	}
	if (!cs->valid || cs->start != start || cs->sf != sf || cfi < 1 || cfi > 3 || hi <= lo || grant->tbs == 0U) {
		return -EINVAL;
	}
	const int qm = grant->modulation;

	if ((qm != 2 && qm != 4 && qm != 6) || grant->unsupported || srsran_cbsegm(&seg, grant->tbs) != 0 || seg.C != 1U ||
	    seg.F != 0U || seg.K1 != (uint32_t)K) {
		return -ENOTSUP;
	}
	if (cap < (size_t)grant->tbs / 8U) return -ENOSPC;
	if ((uint32_t)(start + l20_symbol_end(13)) > span->count) return -ENODATA;

	/* Pilot grid over the allocation: 4 points per PRB and port, one more each side. pil[slot][port][point]: slot 0
	 * symbols 0 and 4, slot 1 symbols 7 and 11 (0.5 ms later); slot 0 becomes the channel. */
	const int vs3 = L20_VSHIFT % 3, sc0 = lo * 12;
	const int np = (hi - lo) * 4 + 2;
	const int kp0 = sc0 + vs3 - 3; /* subcarrier of grid point 0 */
	/* FFT buffer 0 holds the grid (<= 402 points, 6432 of 8192 bytes), the PDCCH soft bits area a symbol's pilots. */
	int16_t *pil = l20.fft[0];
	cf *all = (cf *)l20.soft;
	int ret = 0;
	struct l20_stream stream;
	uint8_t order[3 + 14];
	int norder = 0;

	_Static_assert(4 * (4 * LTE20_NPRB + 2) * 2 * sizeof(int16_t) <= 2U * L20_NFFT * sizeof(int16_t), "grid");
	_Static_assert(L20_NCRS_MAX * sizeof(cf) <= L20_PDCCH_BITS, "pilots");
	memset(pil, 0, 4U * (size_t)np * 2U * sizeof(int16_t));
#define PIL(slot, port, g) (pil + (((slot) * 2 + (port)) * np + (g)) * 2)
	order[norder++] = 4;
	order[norder++] = 7;
	order[norder++] = 11;
	for (int l = cfi; l < 14; l++) order[norder++] = (uint8_t)l;
	static const int crs_symbol[4] = {0, 4, 7, 11};
	const int first0[2] = {cs->first0, cs->first1};
	const int16_t *buf = NULL;

	l20_stream_open(&stream, span, start, cs->shift, order, norder);
	for (int c = 0; c < 4; c++) {
		const int l = crs_symbol[c];

		if (c > 0) {
			buf = l20_stream_next(&stream);
			if (buf == NULL) {
				ret = -ENODATA;
				goto done;
			}
		}
		for (int port = 0; port < 2; port++) {
			int first;

			if (c == 0) {
				memcpy(all, port ? cs->h1 : cs->h0, L20_NCRS * sizeof(cf));
				first = first0[port];
			} else {
				l20_crs(buf, 2U * sf + (unsigned)(l / 7), (unsigned)(l % 7), (unsigned)port, all, &first);
			}
			for (int g = 0; g < np; g++) {
				const int k = kp0 + 3 * g;

				if (k >= 0 && k < L20_NSC && (k - first) % 6 == 0) {
					const cf v = all[(k - first) / 6];
					int16_t *q = PIL(c / 2, port, g);

					q[0] = (int16_t)CLAMP(crealf(v), -32767.0f, 32767.0f);
					q[1] = (int16_t)CLAMP(cimagf(v), -32767.0f, 32767.0f);
				}
			}
		}
	}
	cf turn = 0;

	for (int i = 0; i < 2 * np; i++) {
		const int16_t *a = pil + 2 * i, *b = pil + 2 * (2 * np + i);

		turn += ((float)b[0] + (float)b[1] * I) * ((float)a[0] - (float)a[1] * I);
	}
	float slot_turn = cargf(turn); /* radians per 0.5 ms */
	{
		const float hint = l20_cfo_hz * (float)(2.0 * M_PI * 0.0005);

		slot_turn += (float)(2.0 * M_PI) * roundf((hint - slot_turn) * (float)(1.0 / (2.0 * M_PI)));
	}
	/* Phase of symbol l against symbol 0. */
#define SYMBOL_TURN(l) (slot_turn * (float)(l20_symbol_offset(l) - l20_symbol_offset(0)) * (1.0f / 15360.0f))
	/* One layer: the second port's precoder weight (36.211 table 6.3.4.2.3-1). */
	static const cf weight[4] = {1, -1, I, -I};
	const bool diversity = grant->precoding == 0U;
	const cf w = diversity ? 0 : weight[grant->precoding - 1U];
	float power = 0;

	for (int port = 0; port < 2; port++) {
		for (int g = 0; g < np; g++) {
			const int k = kp0 + 3 * g, la = (k - first0[port]) % 6 == 0 ? 0 : 4;
			int16_t *a = PIL(0, port, g);
			const int16_t *b = PIL(1, port, g);
			const cf v = (((float)a[0] + (float)a[1] * I) * cexpf(-I * SYMBOL_TURN(la)) +
				      ((float)b[0] + (float)b[1] * I) * cexpf(-I * SYMBOL_TURN(la + 7))) * 0.5f;

			a[0] = (int16_t)crealf(v);
			a[1] = (int16_t)cimagf(v);
		}
		for (int g = 0; g < np; g++) {
			const int k = kp0 + 3 * g;
			int16_t *a = PIL(0, port, g);

			if (k < 0) {
				memcpy(a, PIL(0, port, g + 1 + (kp0 + 3 * (g + 1) < 0)), 2 * sizeof(int16_t));
			} else if (k >= L20_NSC) {
				memcpy(a, PIL(0, port, g - 1), 2 * sizeof(int16_t));
			}
		}
	}
	/* Each port's channel smoothed over 5 grid points (15 subcarriers), the mean phase step (timing) taken out and
	 * back: in a precoder's null the estimate's noise limits. The result goes to slot 1's grid. */
	for (int port = 0; port < 2; port++) {
		cf turn = 0;

		for (int g = 0; g + 1 < np; g++) {
			const int16_t *a = PIL(0, port, g), *b = PIL(0, port, g + 1);

			turn += ((float)b[0] + (float)b[1] * I) * ((float)a[0] - (float)a[1] * I);
		}
		const cf u = cabsf(turn) > 0.0f ? turn / cabsf(turn) : 1.0f;
		const cf back[5] = {u * u, u, 1, conjf(u), conjf(u * u)}; /* point g + d to g: times u^-d, d = -2..2 */

		for (int g = 0; g < np; g++) {
			cf sum = 0;
			int n = 0;

			for (int d = MAX(-2, -g); d <= 2 && g + d < np; d++, n++) {
				const int16_t *a = PIL(0, port, g + d);

				sum += ((float)a[0] + (float)a[1] * I) * back[d + 2];
			}
			int16_t *q = PIL(1, port, g);

			static const float inv[6] = {0, 1.0f, 0.5f, 1.0f / 3.0f, 0.25f, 0.2f};

			q[0] = (int16_t)(crealf(sum) * inv[n]);
			q[1] = (int16_t)(cimagf(sum) * inv[n]);
		}
		memcpy(PIL(0, port, 0), PIL(1, port, 0), 2 * sizeof(int16_t) * (size_t)np);
	}
	/* Soft-bit scale: the mean power of the data's channel. The ports' paths differ ~20 ns on the lab cable, so a
	 * precoder nulls 20-30 PRBs; scaled by the ports' power those soft bits rounded to 0. */
	for (int g = 0; g < np; g++) {
		const int16_t *a = PIL(0, 0, g), *b = PIL(0, 1, g);
		const cf h0 = (float)a[0] + (float)a[1] * I, h1 = (float)b[0] + (float)b[1] * I;

		if (diversity) {
			power += crealf(h0 * conjf(h0)) + crealf(h1 * conjf(h1));
		} else {
			const cf h = h0 + w * h1;

			power += crealf(h * conjf(h));
		}
	}
	power /= (float)np;

	/* E: the allocation's data REs, two bits each. */
	int e_bits = 0;

	for (int l = cfi; l < 14; l++) {
		const bool crs = has_crs(l), reserved = centre_reserved(sf, l);

		for (int p = lo; p < hi; p++) {
			if (grant->prb[p / 32] & (1U << (p % 32))) {
				const unsigned mask = lte20_pdsch_re_mask(L20_NSC, p, reserved, crs, vs3);

				e_bits += qm * __builtin_popcount(mask);
			}
		}
	}

	struct dematch d = {.pos = 128, .left = e_bits};
	const int outlen = 3 * (K + 4);

	d.nrows = ((outlen / 3 - 1) / NCOLS_RM) + 1;
	d.K_p = d.nrows * NCOLS_RM;
	d.Ncb = 3 * d.K_p;
	d.ndummy = MAX(d.K_p - outlen / 3, 0);
	d.jp = d.nrows * (24 * grant->rv + 2);
	d.scale = power > 0.0f ? 40.0f / power : 1.0f;
	pusch_arena_reset();
	d.wb = pusch_arena_alloc(sizeof(int16_t) * (uint32_t)(d.Ncb + 32));
	if (d.wb == NULL) {
		ret = -ENOMEM;
		goto done;
	}
	memset(d.wb, 0, sizeof(int16_t) * (size_t)d.Ncb);
	srsran_sequence_state_init(&d.seq, ((uint32_t)grant->rnti << 14) + (sf << 9) + LTE20_PCI);

	float sums[2] = {0, 0}, unit = 0; /* 16QAM, 64QAM: sum |Re z| + |Im z|, sum g; the unit */

#if CONFIG_LTE_PHY_ANY_CELL
	unsigned pair = 0; /* transmit diversity RE pairs so far: with 4 ports even ones on ports 0/2, odd on 1/3 */
#endif

	for (int l = cfi; l < 14; l++) {
		const bool crs = has_crs(l), reserved = centre_reserved(sf, l);
		const cf rot = cexpf(-I * SYMBOL_TURN(l));

		buf = l20_stream_next(&stream);
		if (buf == NULL) {
			ret = -ENODATA;
			goto done;
		}
		/* 16QAM/64QAM: the first data symbol is read twice, first for the constellation's unit. */
		for (int pass = qm > 2 && l == cfi ? 0 : 1; pass < 2; pass++) {
			for (int p = lo; p < hi; p++) {
				if (!(grant->prb[p / 32] & (1U << (p % 32)))) {
					continue;
				}
				const unsigned mask = lte20_pdsch_re_mask(L20_NSC, p, reserved, crs, vs3);
				int a = -1;
				cf ra = 0;

				for (int k = 0; k < 12; k++) {
					if (!(mask & (1U << k))) continue;
					const int kabs = p * 12 + k;
					const int16_t *q = buf + 2 * l20.bin[kabs];
					const cf y = ((float)q[0] + (float)q[1] * I) * rot;

					if (diversity && a < 0) {
						a = kabs;
						ra = y;
						continue;
					}
					const int kk = (diversity ? (a + kabs) >> 1 : kabs) - kp0, g = (kk * 21846) >> 16; /* kk / 3 */
					const float f = (float)(kk - 3 * g) * (1.0f / 3.0f);
					cf hh[2];

					for (int port = 0; port < 2; port++) {
						const int16_t *h0 = PIL(0, port, g);
						const cf u = (float)h0[0] + (float)h0[1] * I, v = (float)h0[2] + (float)h0[3] * I;

						hh[port] = u + (v - u) * f;
					}
					if (diversity) {
						float soft[4];

#if CONFIG_LTE_PHY_ANY_CELL
						if (L20_FOUR) { /* SFBC-FSTD: ports 2 and 3 from the control region's symbol 1 */
							const int mid = (a + kabs) >> 1;

							if (pair & 1U) hh[0] = hh[1], hh[1] = l20_h(cs->h3, cs->first3, mid);
							else hh[1] = l20_h(cs->h2, cs->first2, mid);
						}
						pair++;
#endif
						l20_sfbc(ra, y, hh[0], hh[1], hh[0], hh[1], soft);
						if (qm == 2) {
							for (int i = 0; i < 4; i++) dematch_put(&d, soft[i]);
						} else {
							const float gain = crealf(hh[0] * conjf(hh[0])) + crealf(hh[1] * conjf(hh[1]));

							qam_put(&d, soft[0] + soft[1] * I, gain, qm, unit, pass == 0 ? sums : NULL);
							qam_put(&d, soft[2] + soft[3] * I, gain, qm, unit, pass == 0 ? sums : NULL);
						}
						a = -1;
					} else {
						const cf h = hh[0] + w * hh[1], x = conjf(h) * y;

						if (qm == 2) {
							dematch_put(&d, crealf(x));
							dematch_put(&d, cimagf(x));
						} else {
							qam_put(&d, x, crealf(h * conjf(h)), qm, unit, pass == 0 ? sums : NULL);
						}
					}
				}
			}
			if (pass == 0) unit = sums[1] > 0.0f ? sums[0] / (sums[1] * (qm == 4 ? 4.0f : 8.0f)) : 0.0f;
		}
	}
#undef SYMBOL_TURN
#undef PIL
	/* HARQ weight: the data's channel power over the CRS noise. */
	float snr = 1.0f;
	{
		float p0 = 0;

		for (int m = 0; m < L20_NCRS; m++) p0 += crealf(cs->h0[m] * conjf(cs->h0[m]));
		p0 /= (float)L20_NCRS;
		if (p0 > 0.0f && power > 0.0f) snr = power / p0 * powf(10.0f, 0.1f * MAX(control->snr_db, 0.0f));
	}
	if (harq_match(grant, d.Ncb)) snr = harq_mix(d.wb, d.Ncb, snr);
	{
		void *heap;
		struct pusch_workspace saved = pusch_arena_exchange(turbo_workspace(&heap));
		int8_t *in = pusch_arena_alloc((uint32_t)outlen);
		uint8_t *bytes = pusch_arena_alloc((uint32_t)(K / 8 + 16));

		if (in == NULL || bytes == NULL) {
			ret = -ENOMEM;
		} else {
			rm_collect(in, d.wb, outlen / 3, d.nrows, d.ndummy, 0); /* places never written are 0 */
			ret = lte_turbo_arena(in, K, 5, bytes);
			harq_after(grant, d.wb, d.Ncb, ret == 1, snr);
			if (ret == 1) {
				memcpy(out, bytes, (size_t)grant->tbs / 8U);
				ret = grant->tbs / 8;
			} else if (ret == 0) {
				ret = -EBADMSG;
			}
		}
		(void)pusch_arena_exchange(saved);
		free(heap);
	}
done:
	l20_stream_close(&stream);
	return ret;
}
