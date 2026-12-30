// SPDX-FileCopyrightText: Copyright (C) 2013-2026 Software Radio Systems Limited
// SPDX-License-Identifier: AGPL-3.0-or-later
// Onboard LTE downlink decoder: 16 MS/s captures resampled to 15.36 MS/s, CP removed, 1024-point FFTs.
#include <errno.h>
#include <stdlib.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <math.h>
#include <complex.h>
#ifndef CMPLXF	/* IDF 5.5's newlib hides it outside of strict C11 */
#define CMPLXF(x, y) __builtin_complex((float)(x), (float)(y))
#endif
#include "sdr_os.h"
#include "esp_sdr/dl_decode.h"
#include "esp_sdr/esp_sdr_rx.h"
#include "srsran.h"
#include "cell_regs.h"
#include "nomodem_mem.h"

#include "lte_phy_internal.h"

/* -O3 for the grant and Msg4 deadline; cold paths (cell search, MIB/SI, EVM test) stay small to save flash. */
#define DL_COLD __attribute__((cold))

#define NFFT 1024
#define NUSED 600
#define NSYM 14
#define CP0 80
#define CPN 72
#define SLOT_LEN (ESP_SDR_DL_SUBFRAME_SAMPLES / 2)
/* 16 -> 15.36 MS/s: 24 outputs per 25 inputs. */
#define RS_UP 24
#define RS_DOWN 25

static void sym_offsets(int* off)
{
	for (int sl = 0; sl < 2; sl++) {
		int p = 0;
		for (int s = 0; s < 7; s++) {
			p += (s == 0) ? CP0 : CPN;
			off[sl * 7 + s] = sl * SLOT_LEN + p;
			p += NFFT;
		}
	}
}

/* CRS channel estimation + validation */
/* Physical cell id the DL chain works on (esp_sdr_dl_set_pci()). */
static int g_pci = -1;
#define PCI g_pci
void esp_sdr_dl_set_pci(int pci) { g_pci = pci; }
int esp_sdr_dl_get_pci(void) { return g_pci; }

#define NCRS 100                 /* 2 per PRB * 50 */
#define MAXPRB 110

/* Antenna ports of the cell (esp_sdr_dl_set_ports(), any-cell builds): with 4, PCFICH, PDCCH and PDSCH are
 * SFBC-FSTD and ports 2/3's channels come from symbol 1's CRS (g_h2, g_h3). The sign-in builds stay 2-port. */
#if CONFIG_LTE_PHY_ANY_CELL
#define FOUR_PORTS (cell_ports == 4)
static cplxf *g_h2, *g_h3;	/* [NCRS]: dl_rar_mem() */
#else
#define FOUR_PORTS 0
static cplxf g_h2[1], g_h3[1];
#endif

int dl_rar_mem(void)
{
	if (!cell_pdcch_regs) cell_pdcch_regs = nomodem_big(3 * sizeof(*cell_pdcch_regs));
	if (!g_h2) g_h2 = nomodem_big(sizeof(cplxf) * NCRS);
	if (!g_h3) g_h3 = nomodem_big(sizeof(cplxf) * NCRS);
	return cell_pdcch_regs && g_h2 && g_h3 ? 0 : -ENOMEM;
}

/* demod one OFDM symbol (0..13) at the synced start into fd[768].
 * CFO removed in demod_symbol, phase from the absolute sample index (continuous across symbols). */
static float g_cfo_hz;
void esp_sdr_dl_set_cfo(float hz) { g_cfo_hz = hz; }
float esp_sdr_dl_get_cfo(void) { return g_cfo_hz; }
/* The receiver's own DC, from the last full sync. Left in, the CFO correction moves it between the subcarriers at the
 * carrier's centre: with 20 counts on a weak signal the data blocks there fail from 2.3 kHz on, the DCIs do not. */
static float g_dc_i, g_dc_q;

/* Used subcarrier (0 to 599, without the one at 0 Hz) -> bin. */
static inline int used_bin(int used_sc) { return used_sc + (used_sc >= NUSED / 2); }
static inline cplxf grid_at(const cplxf* fd, int used_sc) { return fd[used_bin(used_sc)]; }

static inline uint32_t capture_word(const uint32_t *words, int count, int index, bool complete)
{
	return complete || (index >= 0 && index < count) ? words[index] : 0;
}

/* 1024 samples of a symbol, linearly interpolated (24/25; the guard bands make droop and images tolerable) and turned in the same pass: the CFO out, and
 * the lowest used subcarrier (-300) to 0 Hz, so that the used ones are the transform's first 601 bins. x 32. */
static void demod_samples(const uint32_t *w, int nw, int start, int osym, int16_t *d16)
{
	int off[NSYM]; sym_offsets(off);
	int s0 = start + off[osym];
	const float w0 = -2.0f * (float)M_PI * g_cfo_hz / 15.36e6f, step = w0 + 2.0f * (float)M_PI * (NUSED / 2) / NFFT;
	const float a = fmodf(w0 * (float)s0, 2.0f * (float)M_PI), sr = cosf(step), si = sinf(step);
	float pr = cosf(a), pi = sinf(a);
	/* Incremental base/phase: no per-output divide/modulo (~30 cycles each on Xtensa). */
	long pos0 = (long)s0 * RS_DOWN;
	int base = (int)(pos0 / RS_UP);
	int ph = (int)(pos0 - (long)base * RS_UP);
	if (ph < 0) { ph += RS_UP; base--; }
	const float dc_i = g_dc_i, dc_q = g_dc_q;	/* not read again in the loop */
	const float inv_up = 1.0f / (float)RS_UP;
	bool all_samples = base >= 0 && base + (NFFT * RS_DOWN) / RS_UP + 2 <= nw;
	uint32_t first_word = capture_word(w, nw, base, all_samples);
	float a0r = esp_sdr_rx_i(first_word) - dc_i, a0i = esp_sdr_rx_q(first_word) - dc_q;
	for (int i = 0; i < NFFT; i++) {
		float frac = (float)ph * inv_up;
		uint32_t next = capture_word(w, nw, ++base, all_samples);
		float a1r = esp_sdr_rx_i(next) - dc_i, a1i = esp_sdr_rx_q(next) - dc_q;
		float xr = a0r + (a1r - a0r) * frac;
		float xi = a0i + (a1i - a0i) * frac;
		/* At 25/24 the right endpoint becomes the next left one, except when the phase wraps. */
		ph += RS_DOWN - RS_UP;
		a0r = a1r;
		a0i = a1i;
		if (ph >= RS_UP) {
			ph -= RS_UP;
			next = capture_word(w, nw, ++base, all_samples);
			a0r = esp_sdr_rx_i(next) - dc_i;
			a0i = esp_sdr_rx_q(next) - dc_q;
		}
		const float outr = xr * pr - xi * pi, outi = xr * pi + xi * pr, npr = pr * sr - pi * si;
		pi = pr * si + pi * sr; pr = npr;
		d16[2 * i] = (int16_t)(outr * 32.0f);
		d16[2 * i + 1] = (int16_t)(outi * 32.0f);
	}
}

/* Bins 0 to 607 into tones, whose room is 8 KB in all. A step is 32 of the DFT of the samples. */
static __attribute__((noinline)) void demod_fast16(const uint32_t *w, int nw, int start, int osym, int16_t *tones)
{
	int16_t *x = tones + 2 * NFFT;
	demod_samples(w, nw, start, osym, x);
	fft1024_rev_sc16(x);
	fft1024_tones(x, tones, 19, fft_rev5);
}

/* The same as floats, in those units. */
static void demod_symbol(const uint32_t *w, int nw, int start, int osym, cplxf *td)
{
	typedef int16_t alias_sc16 __attribute__((may_alias));
	demod_fast16(w, nw, start, osym, (int16_t *)td);
	/* From the end, so that each int16 is read before it is overwritten. */
	for (int k = 2 * (NUSED + 1) - 1; k >= 0; k--) ((float *)td)[k] = (float)((alias_sc16 *)td)[k] * 32.0f;
}

/* A control-symbol grid: float bins (601, or the 600 used when compact) or demod_fast16's int16 bins (x 32). */
struct grid_ref {
	const cplxf *f;
	const int16_t *s;
	bool compact;
};

static inline cplxf grid_ref_at(struct grid_ref g, int used_sc)
{
	if (g.s) {
		const int bin = used_bin(used_sc);
		return CMPLXF((float)g.s[2 * bin] * 32.0f,
			      (float)g.s[2 * bin + 1] * 32.0f);
	}
	return g.compact ? g.f[used_sc] : grid_at(g.f, used_sc);
}

static inline struct grid_ref float_grid(const cplxf *grid, bool compact)
{
	return (struct grid_ref){.f = grid, .compact = compact};
}

/* CRS reference for OFDM symbol osym (0, 4, 7, 11) in slot ns, port 0 -> ref[NCRS], subcarriers kpos[NCRS]. */
static void crs_ref(int ns, int lp, int ref_idx_in_slot, cplxf* ref, int* kpos, float* buf)
{
	/* lp = within-SLOT symbol index (0 or 4), per 36.211 CRS c_init. */
	uint32_t c_init = 1024u * (7u * (ns + 1) + lp + 1) * (2u * PCI + 1) + 2u * PCI + 1u;
	srsran_sequence_state_t st;
	srsran_sequence_state_init(&st, c_init);
	srsran_sequence_state_gen_f(&st, (float)M_SQRT1_2, buf, 2 * (MAXPRB - 50 + NCRS));
	int v = (ref_idx_in_slot % 2) ? 3 : 0;
	int shift = (v + (PCI % 6)) % 6;
	for (int i = 0; i < NCRS; i++) {
		int mp = i + MAXPRB - 50;
		ref[i] = CMPLXF(buf[2 * mp], buf[2 * mp + 1]);
		kpos[i] = 6 * i + shift;      /* 0..597, fftshifted index below */
	}
}

/* Full onboard PDSCH decode: RE demap, descramble and streaming rate dematch (no full E-LLR buffer);
 * K = TBS + 24 (single CB), E = nof_bits. */
#include "rm_dematch.h"
#include "turbo.h"
#define RXNULL 10000.0f

struct dl_control_crs {
	cplxf h0[NCRS], h1[NCRS];
	const cplxf *data[2];
	struct pusch_workspace turbo_workspace;
	int first_cached_symbol;
};

static cplxf crs_interp(const cplxf *h, int off, int k);
static inline void sfbc_pair(const cplxf *fft, const cplxf *h0, const cplxf *h1,
			     int a, int b, float soft[4], bool normalize);
static inline void sfbc_pair_samples(cplxf r0, cplxf r1, const cplxf *h0, const cplxf *h1,
				     int a, int b, float soft[4], bool normalize);
static inline void sfbc_fstd(cplxf r0, cplxf r1, const cplxf *h0, const cplxf *h1, int a, int b, bool odd,
			     float soft[4], bool normalize);

static bool pdsch_has_crs(int symbol)
{
	return symbol == 0 || symbol == 4 || symbol == 7 || symbol == 11 || (FOUR_PORTS && (symbol == 1 || symbol == 8));
}

static bool pdsch_has_central_signals(int subframe, int symbol)
{
	/* FDD, normal CP: SSS/PSS at symbols 5 and 6, PBCH at 7–10 of SF0. */
	return (subframe == 0 || subframe == 5) &&
	       ((symbol >= 5 && symbol <= 6) || (subframe == 0 && symbol >= 7 && symbol <= 10));
}

static int pdsch_qpsk_bits(int subframe, int cfi, int rb_start, int nprb)
{
	int first = rb_start > 22 ? rb_start : 22;
	int last = rb_start + nprb < 28 ? rb_start + nprb : 28;
	int center_prbs = last > first ? last - first : 0;
	int elements = 0;
	for (int l = cfi; l < NSYM; l++) {
		int mapped_prbs = nprb - (pdsch_has_central_signals(subframe, l) ? center_prbs : 0);
		elements += mapped_prbs * (pdsch_has_crs(l) ? 8 : 12);
	}
	return 2 * elements;
}

static int pdsch_decode(const uint32_t* words, int n, int start, int subframe, int rb_start,
		       int nprb, int rv, int cfi, uint32_t cinit, int K, int E,
		       uint8_t* out, int* crc_ok, const struct dl_control_crs *control)
{
	if (K <= 24 || K > 6144 || E <= 0 || rv < 0 || rv > 3 || nprb < 1 ||
	    nprb > 50 || rb_start < 0 || rb_start > 50 - nprb || cfi < 0 || cfi > 3) {
		return -EINVAL;
	}
	pusch_arena_reset();
	int nsc = nprb * 12, sc0 = rb_start * 12;
	int Kp_ = (((3*(K+4))/3-1)/32+1)*32;
	int16_t* wb = pusch_arena_alloc(sizeof(int16_t) * (3 * Kp_ + 32));   /* persists */
	if (!wb) return -11;
	size_t rate_buffer_end = pusch_arena_mark();
	size_t mk = pusch_arena_mark();
	cplxf* td = pusch_arena_alloc(sizeof(cplxf) * NFFT);
	cplxf *invh = control ? NULL : pusch_arena_alloc(sizeof(cplxf) * nsc);        /* persists through RE-demap */
	if (!td || (!control && !invh)) return -11;
	size_t mk2 = pusch_arena_mark();
	if (!control) {
		cplxf *ref = pusch_arena_alloc(sizeof(cplxf) * NCRS);
		float *sbuf = pusch_arena_alloc(sizeof(float) * 340);
		if (!ref || !sbuf) {
			return -111;
		}
		/* The CRS of symbols 0 and 4 cover both pilot shifts: half the demod cost (~1.8 -> ~0.9 ms) at high SNR. */
		static const int pilot_symbols[] = {0, 4};
		int hits[NUSED];
		memset(invh, 0, sizeof(*invh) * nsc);
		memset(hits, 0, sizeof(*hits) * nsc);
		for (int c = 0; c < 2; c++) {
			int slot = 2 * subframe + c / 2;
			int kpos[NCRS];
			demod_symbol(words, n, start, pilot_symbols[c], td);
			crs_ref(slot, c % 2 ? 4 : 0, c % 2, ref, kpos, sbuf);
			for (int i = 0; i < NCRS; i++) {
				int k = kpos[i] - sc0;
				if (k >= 0 && k < nsc) {
					invh[k] += grid_at(td, kpos[i]) * conjf(ref[i]);
					hits[k]++;
				}
			}
		}
		int previous = -1;
		for (int i = 0; i < nsc; i++) {
			if (hits[i] == 0) {
				continue;
			}
			invh[i] /= hits[i];
			if (previous < 0) {
				for (int k = 0; k < i; k++) {
					invh[k] = invh[i];
				}
			} else {
				for (int k = previous + 1; k < i; k++) {
					float f = (float)(k - previous) / (i - previous);
					invh[k] = invh[previous] * (1.0f - f) + invh[i] * f;
				}
			}
			previous = i;
		}
		if (previous >= 0) {
			for (int i = previous + 1; i < nsc; i++) {
				invh[i] = invh[previous];
			}
		}
		for (int i = 0; i < nsc; i++) {
			float power = crealf(invh[i]) * crealf(invh[i]) + cimagf(invh[i]) * cimagf(invh[i]);
			invh[i] = power > 1e-9f ? conjf(invh[i]) / power : 0;
		}
	}
	pusch_arena_rewind(mk2);   /* free ref/sbuf before the RE-demap FFTs */
	int outlen = 3*(K+4);
	int nrows = ((outlen/3 - 1)/NCOLS_RM) + 1, K_p = nrows*NCOLS_RM, Ncb = 3*K_p;
	int ndummy = K_p - outlen/3; if (ndummy<0) ndummy=0;
	int jp = nrows * (24 * rv + 2); /* ceil(3 * 32 / 8) is 12. */
	for (int i=0;i<Ncb;i++) wb[i]=(int16_t)RXNULL;
	srsran_sequence_state_t sq; srsran_sequence_state_init(&sq, cinit);
	float seqblk[128]; int seqpos=128;
	/* RE demap: symbols cfi..13, CRS REs skipped; QPSK soft demod */
	int offset[NSYM];
	sym_offsets(offset);
	int kidx_in=0;
	int pair = 0;   /* RE pairs so far: with 4 ports, even ones are on ports 0/2, odd ones on 1/3 */
	for (int l=cfi; l<14; l++){
		/* Uncaptured observations keep their zero LLRs. */
		if ((start + offset[l]) * RS_DOWN >= n * RS_UP) break;
		bool is_crs = pdsch_has_crs(l);
		bool central = pdsch_has_central_signals(subframe, l);
		int cached_index = control ? l - control->first_cached_symbol : -1;
		const cplxf *grid = cached_index >= 0 && cached_index < 2 ?
				    control->data[cached_index] : NULL;
		if (grid == NULL) {
			if (control) {
				demod_symbol(words, n, start, l, td);
			} else {
				demod_symbol(words, n, start, l, td);
			}
			grid = td;
		}
		int first = -1;
		for (int sc=0; sc<nsc; sc++){
			int kabs = sc0 + sc;
			if (central && kabs >= 22 * 12 && kabs < 28 * 12) continue;
			if (is_crs && (kabs % 3) == (PCI % 3)) continue;
			float bits[4];
			int nbits = 2;
			if (control) {
				if (first < 0) {
					first = kabs;
					continue;
				}
				if (FOUR_PORTS)
					sfbc_fstd(grid_at(grid, first), grid_at(grid, kabs), control->h0, control->h1,
						  first, kabs, pair & 1, bits, true);
				else
					sfbc_pair(grid, control->h0, control->h1, first, kabs, bits, true);
				pair++;
				first = -1;
				nbits = 4;
			} else {
				cplxf y = grid_at(grid, kabs), h = invh[sc];
				bits[0] = crealf(y) * crealf(h) - cimagf(y) * cimagf(h);
				bits[1] = crealf(y) * cimagf(h) + cimagf(y) * crealf(h);
			}
			for (int bi=0; bi<nbits; bi++){
				if (seqpos>=128){ srsran_sequence_state_gen_f(&sq,1.0f,seqblk,128); seqpos=0; }
				float s = seqblk[seqpos++];   /* +1 (bit0) or -1 (bit1) */
				float llr = -bits[bi] * s * 20.0f;   /* descramble (xor->*s) + QPSK convention (bit1->+LLR) */
				while (rm_isdummy(jp, K_p, nrows, ndummy)) {
					if (++jp == Ncb) jp = 0;
				}
				int16_t lv=(int16_t)(llr>127?127:llr<-127?-127:llr);
				if (wb[jp]==(int16_t)RXNULL) wb[jp]=lv; else wb[jp]=(int16_t)(wb[jp]+lv);
				if (++jp == Ncb) jp = 0;
				kidx_in++;
				if (kidx_in>=E) goto demap_done;
			}
		}
	}
demap_done:;
	pusch_arena_rewind(mk);   /* free dft/td/ref/sbuf/invh; wb persists */
	int8_t *input = pusch_arena_alloc((uint32_t)outlen);
	if (!input) return -14;
	rm_collect(input, wb, outlen / 3, nrows, ndummy, (int16_t)RXNULL);
	/* Reuse the dead rate buffer for the decoder input. */
	memcpy(wb, input, (size_t)outlen);
	pusch_arena_rewind(rate_buffer_end);
	bool borrowed = control && control->turbo_workspace.data;
	struct pusch_workspace saved;
	if (borrowed) saved = pusch_arena_exchange(control->turbo_workspace);
	int result = lte_turbo_arena((int8_t *)wb, K, 4, out);
	if (borrowed) (void)pusch_arena_exchange(saved);
	*crc_ok = result == 1;
	return result < 0 ? result : 0;
}

/* Subframe sync for a capture at any phase:
 * 1) slot timing: CP correlation folded on the 8000-sample slot (16 MS/s);
 * 2) subframe and slot: CRS coherence over the candidate starts x subframes 0..9;
 * 3) fine timing: +-12 samples (11.52 MS/s) by coherence.
 * Out-of-capture samples read as zeros. */
#define SLOT16 8000
#define FBIN 4
#define NFB (SLOT16 / FBIN)
struct cp_window {
	int xr, xi, yr, yi, xx, yy, re, im;
};

static void cp_pair(struct cp_window *sum, const uint32_t *words, int at, int sign)
{
	enum { lag = 1067 };
	uint32_t x = words[at], y = words[at + lag];
	int xr = esp_sdr_rx_i(x), xi = esp_sdr_rx_q(x);
	int yr = esp_sdr_rx_i(y), yi = esp_sdr_rx_q(y);
	sum->xr += sign * xr;
	sum->xi += sign * xi;
	sum->yr += sign * yr;
	sum->yi += sign * yi;
	sum->xx += sign * (xr * xr + xi * xi);
	sum->yy += sign * (yr * yr + yi * yi);
	sum->re += sign * (xr * yr + xi * yi);
	sum->im += sign * (xi * yr - xr * yi);
}

static bool dl_align_cp(const uint32_t *words, int n, int nominal, int cp, int radius,
			bool reject_edge, int *aligned)
{
	/* Search around the expected CP and remove local DC from both windows. */
	enum { lag = 1067 };
	const int raw = nominal * RS_DOWN / RS_UP;
	const int low = raw - radius > 0 ? raw - radius : 0;
	const int end = n - lag - cp;
	const int high = raw + radius < end ? raw + radius : end;
	if (low > high) return false;

	struct cp_window sum = {0};
	for (int i = 0; i < cp; i++) cp_pair(&sum, words, low + i, 1);
	int best = raw;
	float best_num = 0.0f, best_den = 1.0f;
	const float inv_cp = 1.0f / cp;
	for (int at = low; at <= high; at++) {
		float xr = (float)sum.xr, xi = (float)sum.xi;
		float yr = (float)sum.yr, yi = (float)sum.yi;
		float re = (float)sum.re - (xr * yr + xi * yi) * inv_cp;
		float im = (float)sum.im - (xi * yr - xr * yi) * inv_cp;
		float x = (float)sum.xx - (xr * xr + xi * xi) * inv_cp;
		float y = (float)sum.yy - (yr * yr + yi * yi) * inv_cp;
		float num = re * re + im * im, den = x * y;
		if (den > 0.0f && num * best_den > best_num * den) {
			best_num = num;
			best_den = den;
			best = at;
		}
		if (at != high) {
			cp_pair(&sum, words, at, -1);
			cp_pair(&sum, words, at + cp, 1);
		}
	}
	if (best_num <= 0.36f * best_den) return false;
	/* Require the peak clear of both window edges and above a delay-spread side lobe (cell peaks 0.68-0.91). */
	enum { edge_guard = 6 };
	if (reject_edge && (best < low + edge_guard || best > high - edge_guard ||
			    best_num <= 0.6f * best_den)) {
		return false;
	}
	*aligned = (best * RS_UP + RS_DOWN / 2) / RS_DOWN;
	return true;
}

/* Symbol 0 first, then symbol 1. */
static int refine_cp_symbols(const uint32_t *words, int n, int nominal, int radius,
			     bool reject_edge, bool *locked)
{
	/* At 16 MS/s the first CP is 83 samples, the others 75; the second symbol starts 1104 later (15.36 MS/s units). */
	const int second_symbol = NFFT + CP0;
	int aligned;
	*locked = true;
	if (dl_align_cp(words, n, nominal, 83, radius, reject_edge, &aligned)) return aligned;
	if (dl_align_cp(words, n, nominal + second_symbol, 75, radius, reject_edge, &aligned)) {
		return aligned - second_symbol;
	}
	*locked = false;
	return nominal;
}

int esp_sdr_dl_refine_cp_status(const uint32_t *words, int n, int nominal, int radius,
				bool reject_edge, bool *locked)
{
	bool found;
	int at = refine_cp_symbols(words, n, nominal, radius, reject_edge, &found);
	if (locked) *locked = found;
	return at;
}

int esp_sdr_dl_refine_cp_tracked(const uint32_t *words, int n, int nominal, int *drift)
{
	bool locked;
	int at = refine_cp_symbols(words, n, nominal + *drift, ESP_SDR_DL_CP_TRACK_RADIUS, true, &locked);
	if (!locked) at = refine_cp_symbols(words, n, nominal, ESP_SDR_DL_CP_WIDE_RADIUS, false, &locked);
	if (locked) *drift = at - nominal;
	return at;
}

int esp_sdr_dl_refine_cp(const uint32_t *words, int n, int nominal)
{
	return esp_sdr_dl_refine_cp_status(words, n, nominal, 224, false, NULL);
}

/* dl_sync step 1: slot timing (CP correlation folded on the slot) and CFO; PCI-independent. */
int esp_sdr_dl_sync_timing(const uint32_t* words, int n, int* slot16_out)
{
	g_cfo_hz = 0.0f;
	pusch_arena_reset();
	float* fr = pusch_arena_alloc(sizeof(float) * NFB);
	float* fi = pusch_arena_alloc(sizeof(float) * NFB);
	if (!fr || !fi) return -13;
	for (int b = 0; b < NFB; b++) { fr[b] = 0; fi[b] = 0; }
	const int lag = 1067;
	/* DC (LO leakage) biases the CFO toward 0: remove the capture mean first. */
	int32_t sum_i = 0, sum_q = 0;
	for (int k = 0; k < n; k++) {
		sum_i += esp_sdr_rx_i(words[k]);
		sum_q += esp_sdr_rx_q(words[k]);
	}
	const float mi = (float)sum_i / (float)n, mq = (float)sum_q / (float)n, mm = mi * mi + mq * mq;
	g_dc_i = mi;
	g_dc_q = mq;
	/* fr += (a - m) conj(b - m) per bin: integer products per FBIN samples, mean terms once per group. */
	for (int k0 = 0, b = 0; k0 + lag < n; k0 += FBIN, b = b + 1 == NFB ? 0 : b + 1) {
		const int k1 = k0 + FBIN < n - lag ? k0 + FBIN : n - lag;
		int32_t re = 0, im = 0, si = 0, sq = 0, di = 0, dq = 0;
		for (int k = k0; k < k1; k++) {
			const uint32_t a = words[k], delayed = words[k + lag];
			const int32_t ia = esp_sdr_rx_i(a), qa = esp_sdr_rx_q(a);
			const int32_t ib = esp_sdr_rx_i(delayed), qb = esp_sdr_rx_q(delayed);
			re += ia * ib + qa * qb;   /* a * conj(b) */
			im += qa * ib - ia * qb;
			si += ia + ib; sq += qa + qb;
			di += ia - ib; dq += qa - qb;
		}
		fr[b] += (float)re - mi * (float)si - mq * (float)sq + (float)(k1 - k0) * mm;
		fi[b] += (float)im - mi * (float)dq + mq * (float)di;
	}
	int cps[7], cpl[7];
	cps[0] = 0; cpl[0] = 83 / FBIN;
	for (int s = 1; s < 7; s++) { cps[s] = (int)((1150.0f + (s - 1) * 1141.67f) / FBIN + 0.5f); cpl[s] = 75 / FBIN; }
	/* The 7 CP windows' sum at every slot start, as a running sum. */
	float best = -1; int bt = 0;
	float sr = 0, si = 0;
	for (int s = 0; s < 7; s++)
		for (int j = 0; j < cpl[s]; j++) { int b = (cps[s] + j) % NFB; sr += fr[b]; si += fi[b]; }
	for (int tb = 0; tb < NFB; tb++) {
		float m = sr * sr + si * si;
		if (m > best) { best = m; bt = tb; }
		for (int s = 0; s < 7; s++) {
			int out = tb + cps[s], in = out + cpl[s];
			if (out >= NFB) out -= NFB;
			if (in >= NFB) in -= NFB;
			sr += fr[in] - fr[out];
			si += fi[in] - fi[out];
		}
	}
	int slot16 = bt * FBIN;
	*slot16_out = slot16;
	{
		/* CFO from the CP correlation phase: exp(-j 2 pi f N / fs), N = 1066.67; range +-7.5 kHz. */
		float sr = 0, si = 0;
		for (int s = 0; s < 7; s++)
			for (int j = 0; j < cpl[s]; j++) { int b = (bt + cps[s] + j) % NFB; sr += fr[b]; si += fi[b]; }
		/* CFO modulo 15 kHz (no integer part); 0.0f - x keeps a zero estimate +0. */
		g_cfo_hz = 0.0f - atan2f(si, sr) * 16e6f / (2.0f * (float)M_PI * 1066.667f);
	}
	return 0;
}

/* r_i+1 conj(r_i) of the port-0 CRS in slot ns, symbol 0 or 4 (li), as a power of j. */
static void crs_quarters(int ns, int li, uint8_t quarter[NCRS - 1], cplxf *ref, float *buf)
{
	int kpos[NCRS];
	crs_ref(ns, li ? 4 : 0, li, ref, kpos, buf);
	for (int i = 0; i + 1 < NCRS; i++) {
		const cplxf y = ref[i + 1] * conjf(ref[i]);
		quarter[i] = fabsf(crealf(y)) >= fabsf(cimagf(y)) ? (crealf(y) > 0 ? 0 : 2) : (cimagf(y) > 0 ? 1 : 3);
	}
}

/* crs_quarters() of every slot and CRS symbol, built once per PCI. NULL without scratch. */
static const uint8_t (*dl_sync_crs_quarters(void))[2][NCRS - 1]
{
	static uint8_t (*table)[2][NCRS - 1];	/* [20] */
	static int built_pci = -1;
	if (!table && !(table = nomodem_big(20 * sizeof(*table)))) return NULL;
	if (built_pci == (int)PCI) return (const uint8_t (*)[2][NCRS - 1])table;
	float *buf = malloc(sizeof(float) * (2 * MAXPRB + 2 * NCRS + 8) + sizeof(cplxf) * NCRS);
	if (!buf) return NULL;
	for (int ns = 0; ns < 20; ns++) {
		for (int li = 0; li < 2; li++) crs_quarters(ns, li, table[ns][li], (cplxf *)(buf + 2 * MAXPRB + 2 * NCRS + 8), buf);
	}
	free(buf);
	built_pci = (int)PCI;
	return (const uint8_t (*)[2][NCRS - 1])table;
}

/* The first symbol of a slot is one of 7 in a row: each against the CRS of all 504 cells and 20 slots, by the coherence of
 * neighbouring CRS REs as below (int8 products: 8 KB). */
DL_COLD int esp_sdr_dl_find_pci(const uint32_t *words, int n)
{
	int slot16, best = -1;
	if (esp_sdr_dl_sync_timing(words, n, &slot16)) return -1;
	pusch_arena_reset();
	cplxf *td = pusch_arena_alloc(sizeof(cplxf) * NFFT), *ref = pusch_arena_alloc(sizeof(cplxf) * NCRS);
	float *buf = pusch_arena_alloc(sizeof(float) * (2 * MAXPRB + 2 * NCRS + 8));
	int8_t (*x)[6][NCRS - 1][2] = pusch_arena_alloc(7 * sizeof(*x));
	if (!td || !ref || !buf || !x) return -1;
	for (int j = 0; j < 7; j++) {
		demod_symbol(words, n, (int)floorf(((float)slot16 + 83.33f + (float)j * 1141.67f) * 0.96f + 0.5f) - CP0, 0, td);
		for (int s = 0; s < 6; s++) {
			float mean = 1e-9f;
			for (int i = 0; i + 1 < NCRS; i++) mean += cabsf(grid_at(td, 6 * i + s) * grid_at(td, 6 * i + 6 + s)) / (NCRS - 1);
			for (int i = 0; i + 1 < NCRS; i++) {
				const cplxf v = 40.0f / mean * grid_at(td, 6 * i + s) * conjf(grid_at(td, 6 * i + 6 + s));
				x[j][s][i][0] = (int8_t)fmaxf(-127, fminf(127, crealf(v)));
				x[j][s][i][1] = (int8_t)fmaxf(-127, fminf(127, cimagf(v)));
			}
		}
	}
	int top = 40 * (NCRS - 1) / 2;	/* coherence 0.5 */
	for (g_pci = 0; g_pci < 504; g_pci++) {
		for (int ns = 0; ns < 20; ns++) {
			uint8_t q[NCRS - 1];
			crs_quarters(ns, 0, q, ref, buf);
			for (int j = 0; j < 7; j++) {
				int sum = 0;	/* Re(x j^q) */
				for (int i = 0; i + 1 < NCRS && (i != NCRS / 3 || sum > 8 * i); i++) {	/* 0.2 so far, or no use */
					const int v = x[j][g_pci % 6][i][q[i] & 1U];
					sum += q[i] == 1U || q[i] == 2U ? -v : v;
				}
				if (sum > top) top = sum, best = g_pci;
			}
		}
	}
	g_pci = best;
	return best < 0 ? -1 : 0;
}

/* Fine CFO from the CRS of subframe sf at start, added to the CFO in force: symbols 0/7 and 4/11 (0.5 ms apart,
 * ambiguous every 2 kHz); 4 -> 7 (unambiguous to +-2.3 kHz) picks the branch. *coh: the CRS coherence there. */
int esp_sdr_dl_track_cfo(const uint32_t *words, int n, int start, int sf, float *coh)
{
	pusch_arena_reset();
	cplxf* td2 = pusch_arena_alloc(sizeof(cplxf) * NFFT);
	cplxf* hs = pusch_arena_alloc(sizeof(cplxf) * NCRS * 4);
	cplxf* ref2 = pusch_arena_alloc(sizeof(cplxf) * NCRS);
	float* sb2 = pusch_arena_alloc(sizeof(float) * (2 * MAXPRB + 2 * NCRS + 8));
	if (!td2 || !hs || !ref2 || !sb2) return -13;
	static const int8_t cs[4] = {0, 4, 7, 11};
	for (int c = 0; c < 4; c++) {
		int kp[NCRS];
		demod_symbol(words, n, start, cs[c], td2);
		crs_ref(2 * sf + (c >= 2), (c & 1) ? 4 : 0, c & 1, ref2, kp, sb2);
		for (int i = 0; i < NCRS; i++) hs[c * NCRS + i] = grid_at(td2, kp[i]) * conjf(ref2[i]);
	}
	const cplxf *h0 = hs, *h4 = hs + NCRS, *h7 = hs + 2 * NCRS, *h11 = hs + 3 * NCRS;
	double pr = 0, pi = 0, mr = 0, mi = 0;
	for (int i = 0; i < NCRS; i++) {
		cplxf x = h7[i] * conjf(h0[i]) + h11[i] * conjf(h4[i]);
		pr += crealf(x); pi += cimagf(x);
	}
	/* h7[i] at 6i + s0, h4[j] at 6j + s4 (s4 = s0 + 3 mod 6): neighbours j = i, i+1 when s4 < s0, else i-1, i. */
	const int s0 = PCI % 6, jo = ((s0 + 3) % 6 < s0) ? 0 : -1;
	for (int i = 1; i + 1 < NCRS; i++) {
		cplxf hi4 = 0.5f * (h4[i + jo] + h4[i + jo + 1]);
		cplxf x = h7[i] * conjf(hi4);
		mr += crealf(x); mi += cimagf(x);
	}
	const double t_p = 0.5e-3, t_m = 3296.0 / 15.36e6;
	double fp = atan2(pi, pr) / (2.0 * M_PI * t_p);
	double fm = atan2(mi, mr) / (2.0 * M_PI * t_m);
	double best_f = fp, bd = 1e9;
	for (int m = -2; m <= 2; m++) {
		double c = fp + m / t_p;
		double d = fabs(c - fm);
		if (d < bd) { bd = d; best_f = c; }
	}
	g_cfo_hz += (float)best_f;
	/* The coherence esp_sdr_rar_chest_test gives at start, from the same 4 CRS symbols. */
	double cn = 0, cd = 0;
	for (int c = 0; c < 4; c++) {
		const cplxf* hc = hs + c * NCRS;
		for (int i = 0; i + 1 < NCRS; i++) {
			cn += crealf(hc[i] * conjf(hc[i + 1]));
			cd += cabsf(hc[i]) * cabsf(hc[i + 1]);
		}
	}
	*coh = (float)(cn / (cd + 1e-9));
	return 0;
}

int esp_sdr_dl_sync(const uint32_t* words, int n, int* start11_out, int* sf_out, float* coh_out,
		    int* slot16_out)
{
	int slot16 = 0;
	int rt = esp_sdr_dl_sync_timing(words, n, &slot16);
	if (rt) return rt;
	if (slot16_out) *slot16_out = slot16;
	/* 2) slot16 is a symbol boundary: FFT every candidate symbol once and test it against the CRS of all 20 slots x
	 * {l = 0, 4}; the best fixes slot and subframe. */
	pusch_arena_reset();
	cplxf* td = pusch_arena_alloc(sizeof(cplxf) * NFFT);
	float (*pr)[NCRS - 1] = pusch_arena_alloc(sizeof(float) * 2 * (NCRS - 1));
	float (*pim)[NCRS - 1] = pusch_arena_alloc(sizeof(float) * 2 * (NCRS - 1));
	if (!td || !pr || !pim) return -13;
	const uint8_t (*quarter)[2][NCRS - 1] = dl_sync_crs_quarters();
	if (!quarter) return -13;
	/* Coherence per (ns, l): sum Re(h_i conj h_i+1) / sum |h_i||h_i+1|; denominator and g_i conj(g_i+1) depend only
	 * on symbol and shift, r_i+1 conj(r_i) is a power of j: two passes per symbol, then 40 signed sums. */
	float den[2];
	float bc = -2; float bq = 0; int bns = 0, blp = 0;
	for (int j = -16; j <= 16; j++) {
		float q16 = slot16 + 83.33f + j * 1141.67f;          /* useful-part start, 16 MS/s */
		if (q16 < 0 || q16 + 1067 > n) continue;
		int st11 = (int)floorf(q16 * 0.96f + 0.5f) - CP0;   /* demod_symbol osym 0 adds CP0 */
		demod_symbol(words, n, st11, 0, td);
		for (int li = 0; li < 2; li++) {
			const int shift = ((li ? 3 : 0) + (PCI % 6)) % 6;
			cplxf gp = grid_at(td, shift);
			float ap = sqrtf(crealf(gp) * crealf(gp) + cimagf(gp) * cimagf(gp));
			float d = 0;
			for (int i = 0; i + 1 < NCRS; i++) {
				const cplxf g = grid_at(td, 6 * (i + 1) + shift);
				const float a = sqrtf(crealf(g) * crealf(g) + cimagf(g) * cimagf(g));
				const cplxf x = gp * conjf(g);
				pr[li][i] = crealf(x);
				pim[li][i] = cimagf(x);
				d += ap * a;
				gp = g;
				ap = a;
			}
			den[li] = d + 1e-9f;
		}
		for (int ns = 0; ns < 20; ns++) {
			for (int li = 0; li < 2; li++) {
				const uint8_t *q = quarter[ns][li];
				const float *xr = pr[li], *xi = pim[li];
				float cn = 0;
				for (int i = 0; i + 1 < NCRS; i++) {
					switch (q[i]) {	/* Re(x j^q) */
					case 0: cn += xr[i]; break;
					case 1: cn -= xi[i]; break;
					case 2: cn -= xr[i]; break;
					default: cn += xi[i]; break;
					}
				}
				float coh = cn / den[li];
				if (coh > bc) { bc = coh; bq = q16; bns = ns; blp = li ? 4 : 0; }
			}
		}
	}
	/* subframe start (16 MS/s) from the winning symbol */
	float sym_off = 83.33f + (blp == 4 ? 4 * 1141.67f + 0.0f : 0.0f);
	if (blp == 4) sym_off = 1150.0f + 3 * 1141.67f + 75.0f;   /* symbol 4 useful start */
	float sf16 = bq - sym_off - (bns % 2) * SLOT16;
	int bsf = bns / 2;
	int bst = (int)floorf(sf16 * 0.96f + 0.5f);
	/* 3) fine timing at bst - 12 .. + 12 in steps of 3: a shift of d samples turns each CRS pair product by
	 * e^(-j 2 pi gap d / NFFT), so one FFT of the 4 CRS symbols gives all 9 offsets. */
	int fst = bst;
	{
		pusch_arena_reset();
		cplxf* fd3 = pusch_arena_alloc(sizeof(cplxf) * NFFT);
		cplxf* ref3 = pusch_arena_alloc(sizeof(cplxf) * NCRS);
		float* sb3 = pusch_arena_alloc(sizeof(float) * (2 * MAXPRB + 2 * NCRS + 8));
		if (!fd3 || !ref3 || !sb3) return -13;
		static const int8_t cs3[4] = {0, 4, 7, 11};
		double s6r = 0, s6i = 0, s7r = 0, s7i = 0, den = 0;
		for (int c = 0; c < 4; c++) {
			int kp[NCRS];
			demod_symbol(words, n, bst, cs3[c], fd3);
			crs_ref(2 * bsf + (c >= 2), (c & 1) ? 4 : 0, c & 1, ref3, kp, sb3);
			cplxf hp = grid_at(fd3, kp[0]) * conjf(ref3[0]);
			for (int i = 1; i < NCRS; i++) {
				const cplxf h = grid_at(fd3, kp[i]) * conjf(ref3[i]);
				const cplxf x = h * conjf(hp);	/* h_i+1 conj(h_i): the conjugate pair, turns by +gap */
				if (kp[i - 1] < 300 && kp[i] >= 300) { s7r += crealf(x); s7i += cimagf(x); }
				else { s6r += crealf(x); s6i += cimagf(x); }
				den += cabsf(h) * cabsf(hp);
				hp = h;
			}
		}
		bc = -2;
		for (int d = -12; d <= 12; d += 3) {
			const double a6 = 2.0 * M_PI * 6.0 * d / NFFT, a7 = 2.0 * M_PI * 7.0 * d / NFFT;
			const double re = s6r * cos(a6) - s6i * sin(a6) + s7r * cos(a7) - s7i * sin(a7);
			const float coh = (float)(re / (den + 1e-9));
			if (coh > bc) { bc = coh; fst = bst + d; }
		}
	}
	if (esp_sdr_dl_track_cfo(words, n, fst, bsf, &bc)) return -13;
	*start11_out = fst; *sf_out = bsf; *coh_out = bc;
	return 0;
}

/* SIB1 from one capture at any phase: sync, place subframe 5 (SI-RNTI, PRBs 0-9, QPSK), try CFI 2/1/3 and RV 0..3.
 * Returns 1 if a CRC-checked decode was found, 0 if not, <0 on error. */
DL_COLD int esp_sdr_sib1_from_capture(const uint32_t* words, int n, uint8_t* out)
{
	int st = 0, sf = -1, s16 = 0; float coh = 0;
	int r = esp_sdr_dl_sync(words, n, &st, &sf, &coh, &s16);
	if (r) return r;
	if (coh < 0.6f) return 0;
	int st5 = esp_sdr_dl_subframe_start(st, sf, 5);
	if (st5 < -1800 || st5 > 1900) return 0;
	const uint32_t cinit = 0xFFFFu * 16384u + 5u * 512u + (uint32_t)PCI;   /* SI-RNTI, SF5 */
	/* No PDCCH decode here: try the plausible (CFI, PRB) grants of this cell, CRC decides.
	 * E = 2 * (nprb * 12 * (14 - cfi) - CRS REs in symbols 4, 7, 11). */
	static const int8_t hyp[][2] = {{2, 10}, {3, 11}, {1, 10}, {3, 10}, {2, 11}, {1, 11},
					{2, 12}, {3, 12}, {1, 12}, {2, 9}, {3, 9}, {1, 9}};
	int pcfi = 0; float pm = 0;
	if (esp_sdr_pcfich(words, n, st5, 5, &pcfi, &pm) != 0 || pm < 0.9f) pcfi = 0;
	for (unsigned h = 0; h < sizeof(hyp) / sizeof(hyp[0]); h++) {
		int cfi = hyp[h][0], nprb = hyp[h][1];
		if (pcfi && cfi != pcfi) continue;
		int E = pdsch_qpsk_bits(5, cfi, 0, nprb);
		for (int rv = 0; rv < 4; rv++) {
			int ok = 0;
			r = pdsch_decode(words, n, st5, 5, 0, nprb, rv, cfi, cinit, 280, E, out, &ok, NULL);
			if (r) return r;
			if (ok) return 1;
		}
	}
	return 0;
}

static int pdcch_dl_grant(const uint32_t *words, int n, int start, int subframe, int *cfi,
			 uint16_t rnti, struct esp_sdr_rar_dl_grant *grant,
			 struct dl_control_crs *control);

/* The RAR: its DCI 1A, then the PDSCH; returns the MAC PDU length, 0 for none, or -errno. */
int esp_sdr_rar_from_ra_capture(const uint32_t *words, int n, int start, int subframe,
			       uint16_t rnti, uint8_t *out, size_t out_size)
{
	if (!words || n <= 0 || subframe < 0 || subframe >= 10 || rnti < 1 || rnti > 10) {
		return -EINVAL;
	}
	if (out == NULL || out_size < ESP_SDR_RAR_CODEBLOCK_BYTES) {
		return -ENOSPC;
	}
	if (start < -6000 || start > 9000) return 0;
	start = esp_sdr_dl_refine_cp(words, n, start);
	if (start < -6000 || start > 9000) return 0; /* Missing samples yield zero LLRs. */
	const uint32_t cinit = (uint32_t)rnti * 16384U + (uint32_t)subframe * 512U + (uint32_t)PCI;
	int cfi = 0;
	struct esp_sdr_rar_dl_grant grant;
	struct dl_control_crs control = {0};
	if (pdcch_dl_grant(words, n, start, subframe, &cfi, rnti, &grant, &control) != 1 ||
	    (size_t)(grant.K / 8) > out_size) {
		return 0;
	}
	if (cfi == 0) cfi = 2;
	int e = pdsch_qpsk_bits(subframe, cfi, grant.rb_start, grant.nprb);
	int ok = 0;
	/* Start with a prefix: a CRC-valid receive can finish early. */
	int prefix = 2 * (grant.K + 4);
	if (grant.rv != 0 || prefix > e) prefix = e;
	int ret = pdsch_decode(words, n, start, subframe, grant.rb_start, grant.nprb, grant.rv,
			       cfi, cinit, grant.K, prefix, out, &ok, &control);
	if (ret == 0 && !ok && prefix < e) {
		ret = pdsch_decode(words, n, start, subframe, grant.rb_start, grant.nprb,
				   grant.rv, cfi, cinit, grant.K, e, out, &ok, &control);
	}
	return ret == 0 && ok ? grant.K / 8 - (int)ESP_SDR_RAR_CRC_BYTES : 0;
}

/* PCFICH (36.211 6.7, 36.212 5.3.4): 16 QPSK REs in 4 REGs of symbol 0, 2-port SFBC, channels from the
 * symbol-0 CRS; the 32 soft bits are correlated with the three CFI codewords (*metric_out: 1 = perfect). */
static cplxf crs_interp(const cplxf* h, int off, int k)
{
	int offset = k - off;
	if (offset < 0) return h[0];
	int i = offset / 6;
	if (i >= NCRS - 1) return h[NCRS - 1];
	float a = (float)(offset - 6 * i) * (1.0f / 6.0f);
	float re = crealf(h[i]) + (crealf(h[i + 1]) - crealf(h[i])) * a;
	float im = cimagf(h[i]) + (cimagf(h[i + 1]) - cimagf(h[i])) * a;
	return CMPLXF(re, im);
}
/* Symbol lp of slot 2 sf: 0 gives ports 0 and 1, 1 gives ports 2 and 3 (same subcarrier pattern). */
static void control_channel_crs_at(struct grid_ref td, int sf, int lp, cplxf *hp0, cplxf *hp1,
				   cplxf *ref, float *sb)
{
	const unsigned shift0 = PCI % 6;
	const unsigned shift1 = (PCI + 3) % 6;
	int kp[NCRS];
	crs_ref(2 * sf, lp, 0, ref, kp, sb);
	/* Both ports use the same pilots on different subcarriers of symbol 0. */
	for (int i = 0; i < NCRS; i++) {
		cplxf rx0 = grid_ref_at(td, kp[i]);
		cplxf rx1 = grid_ref_at(td, kp[i] - shift0 + shift1);
		float a = crealf(ref[i]), b = cimagf(ref[i]);
		hp0[i] = CMPLXF(crealf(rx0) * a + cimagf(rx0) * b, cimagf(rx0) * a - crealf(rx0) * b);
		hp1[i] = CMPLXF(crealf(rx1) * a + cimagf(rx1) * b, cimagf(rx1) * a - crealf(rx1) * b);
	}
}

static void control_channel_crs_ref(struct grid_ref td, int sf, cplxf *hp0, cplxf *hp1,
				    cplxf *ref, float *sb)
{
	control_channel_crs_at(td, sf, 0, hp0, hp1, ref, sb);
}

static void control_channel_crs(const cplxf *td, int sf, cplxf *hp0, cplxf *hp1,
				cplxf *ref, float *sb)
{
	control_channel_crs_ref(float_grid(td, false), sf, hp0, hp1, ref, sb);
}

static int pcfich_from_grid(struct grid_ref td, const cplxf *hp0, const cplxf *hp1,
			    int sf, int *cfi_out, float *metric_out)
{
	const int off0 = PCI % 6, off1 = (PCI + 3) % 6;
	int ks[16], m = 0;
	const int nrb = 50, kbar = 6 * (PCI % (2 * nrb));
	for (int r = 0; r < 4; r++) {
		int k0 = (kbar + ((r * nrb) / 2) * 6) % (nrb * 12);
		for (int j = 0; j < 6; j++) {
			int k = k0 + j;
			if ((k % 6) == (off0 % 6) || (k % 6) == (off1 % 6)) continue;   /* CRS REs */
			if (m < 16) ks[m++] = k;
		}
	}
	if (m != 16) return -20;
	/* SFBC decode pairs: r0 = h0 d0 - h1 conj(d1), r1 = h0 d1 + h1 conj(d0) (scaled 1/sqrt2) */
	float soft[32];
	for (int p = 0; p < 8; p++) {
		const int a = ks[2 * p], b = ks[2 * p + 1];
		if (FOUR_PORTS)
			sfbc_fstd(grid_ref_at(td, a), grid_ref_at(td, b), hp0, hp1, a, b, p & 1, soft + 4 * p, true);
		else
			sfbc_pair_samples(grid_ref_at(td, a), grid_ref_at(td, b), hp0, hp1, a, b,
					  soft + 4 * p, true);
	}
	/* descramble: c_init = (ns/2 + 1)(2 PCI + 1) 2^9 + PCI */
	srsran_sequence_state_t st;
	srsran_sequence_state_init(&st, (uint32_t)(sf + 1) * (2u * PCI + 1u) * 512u + PCI);
	float c[32];
	srsran_sequence_state_gen_f(&st, 1.0f, c, 32);     /* +1 for bit 0, -1 for bit 1 */
	float e = 0;
	for (int i = 0; i < 32; i++) { soft[i] *= c[i]; e += fabsf(soft[i]); }
	/* CFI codewords: 1 -> 011 repeated, 2 -> 101, 3 -> 110 (32 bits) */
	static const uint8_t pat[3][3] = {{0, 1, 1}, {1, 0, 1}, {1, 1, 0}};
	float best = -1e30f; int bcfi = 0;
	for (int q = 0; q < 3; q++) {
		float cr = 0;
		for (int i = 0; i < 32; i++) cr += soft[i] * (pat[q][i % 3] ? -1.0f : 1.0f);
		if (cr > best) { best = cr; bcfi = q + 1; }
	}
	*cfi_out = bcfi; *metric_out = best / (e + 1e-9f);
	return 0;
}

static int pcfich_from_symbol(const cplxf *td, const cplxf *hp0, const cplxf *hp1,
			      int sf, int *cfi_out, float *metric_out)
{
	return pcfich_from_grid(float_grid(td, false), hp0, hp1, sf, cfi_out, metric_out);
}

int esp_sdr_pcfich(const uint32_t *words, int n, int start, int sf, int *cfi_out, float *metric_out)
{
	pusch_arena_reset();
	cplxf *td = pusch_arena_alloc(sizeof(cplxf) * NFFT);
	cplxf *hp0 = pusch_arena_alloc(sizeof(cplxf) * NCRS);
	cplxf *hp1 = pusch_arena_alloc(sizeof(cplxf) * NCRS);
	cplxf *ref = pusch_arena_alloc(sizeof(cplxf) * NCRS);
	float *sb = pusch_arena_alloc(sizeof(float) * (2 * MAXPRB + 2 * NCRS + 8));
	if (!td || !hp0 || !hp1 || !ref || !sb) return -13;
	demod_symbol(words, n, start, 0, td);
	control_channel_crs(td, sf, hp0, hp1, ref, sb);
	return pcfich_from_symbol(td, hp0, hp1, sf, cfi_out, metric_out);
}

/* PBCH / MIB (36.211 6.6, 36.212 5.3.1): subframe 0, symbols 7..10, the 72 central subcarriers (7 and 8 skip
 * the 4-port CRS REs); 240 QPSK REs, 2-port SFBC, descrambled with one of 4 frame segments, rate-dematched
 * 480 -> 3 x 40, tail-biting Viterbi (K = 7, 133/171/165), CRC16 masked by the port count. The passing segment
 * gives the SFN's 2 LSBs. */
static const uint8_t CONV_PERM[32] = {1,17,9,25,5,21,13,29,3,19,11,27,7,23,15,31,
				      0,16,8,24,4,20,12,28,2,18,10,26,6,22,14,30};
static int parity7(unsigned v) { v &= 0x7F; v ^= v >> 4; v ^= v >> 2; v ^= v >> 1; return v & 1; }

/* The sign of each received value (generator g) in the branch metric of butterfly j (states 2 j, 2 j + 1), for pie_vit_core(). */
#define VIT_SIGN(j, g) (__builtin_parity(2 * (j) & (g)) ? -1 : 1)
#define VIT_SIGN8(j, g) {VIT_SIGN(j, g), VIT_SIGN(j + 1, g), VIT_SIGN(j + 2, g), VIT_SIGN(j + 3, g), \
			 VIT_SIGN(j + 4, g), VIT_SIGN(j + 5, g), VIT_SIGN(j + 6, g), VIT_SIGN(j + 7, g)}
#define VIT_SIGN24(j) {VIT_SIGN8(j, 0133), VIT_SIGN8(j, 0171), VIT_SIGN8(j, 0165)}
const int16_t pie_vit_sign[4][3][8] __attribute__((aligned(16))) = {VIT_SIGN24(0), VIT_SIGN24(8), VIT_SIGN24(16), VIT_SIGN24(24)};

static unsigned viterbi_best_state(const int16_t *score)
{
	unsigned state = 0;
	for (unsigned i = 1; i < 64; i++) {
		if (score[i] > score[state]) {
			state = i;
		}
	}
	return state;
}

/* From the state after step end - 1 back to the one before step first. */
static unsigned viterbi_traceback(const uint8_t *trace, int first, int end, unsigned state, uint8_t *out)
{
	for (int t = end - 1; t >= first; t--) {
		if (out) {
			out[t - first] = state >> 5;
		}
		state = ((state << 1) & 63U) | ((trace[(t >> 3) * 64 + (int)state] >> (t & 7)) & 1U);
	}
	return state;
}

#ifndef __XTENSA__
/* The host's model of pie_vit.S: butterfly j takes old states 2 j, 2 j + 1 to new states j, j + 32. */
static int vit_sat(int v) { return v > 32767 ? 32767 : v < -32768 ? -32768 : v; }
void pie_vit_core(int16_t *m, const int16_t *y, int steps, uint8_t *trace, const int16_t *sign, int16_t *tmp)
{
	for (int s = 0; s < steps; s++, y += 3, trace += 64) {
		const int16_t *in = s & 1 ? tmp : m;
		int16_t *to = s & 1 ? m : tmp;
		for (int j = 0; j < 32; j++) {
			const int16_t *g = sign + 24 * (j / 8) + j % 8;
			const int bm = vit_sat(vit_sat(y[0] * g[0] + y[1] * g[8]) + y[2] * g[16]);
			const int low = vit_sat(in[2 * j] + bm), low_odd = vit_sat(in[2 * j + 1] - bm);
			const int high = vit_sat(in[2 * j] - bm), high_odd = vit_sat(in[2 * j + 1] + bm);
			trace[(j / 16) * 32 + j % 16] = low_odd > low ? 0xff : 0;
			trace[(j / 16) * 32 + j % 16 + 16] = high_odd > high ? 0xff : 0;
			to[j] = (int16_t)(low_odd > low ? low_odd : low);
			to[j + 32] = (int16_t)(high_odd > high ? high_odd : high);
		}
	}
}
void pie_vit_pack(const uint32_t steps[8][16], uint32_t trace[16])
{
	for (int i = 0; i < 16; i++) {
		uint32_t bits = 0;
		for (int t = 7; t >= 0; t--) bits = bits << 1 | (steps[t][i] & 0x01010101U);
		trace[(i & 3) | (i & 4) << 1 | (i & 8) >> 1] = bits;
	}
}
#endif

/* tb_viterbi()'s trace memory for n bits, in uint64_t: 64 bytes for each 8 of its 3 n steps, 16-byte aligned. */
#define VIT_TRACE(n) ((3 * (n) + 7) / 8 * 8)

/* Positive LLR = coded bit 0. A best path with equal start and end states solves the tail-biting constraint;
 * else continue wrap-around and take the middle traversal. The add-compare-select runs on the vector unit: soft
 * values within +-384, so that the int16 metrics, rebased every 16 steps, never saturate (their spread is 36 times
 * that at most, 16 steps add 48 times). An equal pair keeps the even old state. */
static bool tb_viterbi(const float *llr, int nbits, uint8_t *out, uint64_t *tb, bool try_first,
		       const volatile bool *stop)
{
	int16_t soft[3 * (59 + 7)]; /* up to the 59-bit DCI 2 word with CRC (dl_crnti.c), its first 7 steps again */
	float peak = 1e-12f;
	for (int i = 0; i < 3 * nbits; i++) {
		float magnitude = fabsf(llr[i]);
		if (magnitude > peak) {
			peak = magnitude;
		}
	}
	float scale = 384.0f / peak;
	for (int i = 0; i < 3 * nbits; i++) {
		soft[i] = (int16_t)(llr[i] * scale);
	}
	memcpy(soft + 3 * nbits, soft, 3 * 7 * sizeof(*soft));

	int16_t metric[64] __attribute__((aligned(16))) = {0}, tmp[96] __attribute__((aligned(16)));
	uint32_t steps[8][16] __attribute__((aligned(16)));
	uint8_t *trace = (uint8_t *)tb;
	for (int t = 0, end = try_first ? nbits : 3 * nbits;;) {
		/* The other core found the grant: abandon this candidate. */
		if (stop && *stop) return false;
		/* Up to the next multiple of 8, or to end; an odd end takes one step more, then tmp holds the metrics at end. */
		const int left = (end - t + 1) & ~1, n = 8 - (t & 7) < left ? 8 - (t & 7) : left;
		pie_vit_core(metric, soft + 3 * (t % nbits), n, (uint8_t *)steps[t & 7], pie_vit_sign[0][0], tmp);
		pie_vit_pack(steps, (uint32_t *)(trace + (t >> 3) * 64));
		t += n;
		if ((t & 15) == 0) {
			const int16_t base = metric[0];
			for (int i = 0; i < 64; i++) metric[i] = (int16_t)(metric[i] - base);
		}
		if (t < end) continue;
		unsigned last = viterbi_best_state(end & 1 ? tmp : metric);
		if (end == 3 * nbits) {
			last = viterbi_traceback(trace, 2 * nbits, end, last, NULL);
			(void)viterbi_traceback(trace, nbits, 2 * nbits, last, out);
			return true;
		}
		if (viterbi_traceback(trace, 0, nbits, last, out) == last) return true;
		end = 3 * nbits;
	}
}

/* SFBC matched filter of one RE pair, given each port's channel summed over the pair. */
static inline void sfbc_soft(cplxf r0, cplxf r1, cplxf x, cplxf y, float soft[4], bool normalize)
{
	float xr = crealf(x), xi = cimagf(x), yr = crealf(y), yi = cimagf(y);
	float ar = crealf(r0), ai = cimagf(r0), br = crealf(r1), bi = cimagf(r1);
	/* Unnormalized outputs weight the soft bits by channel gain for the rate dematcher. */
	soft[0] = xr * ar + xi * ai + yr * br + yi * bi;
	soft[1] = xr * ai - xi * ar + yi * br - yr * bi;
	soft[2] = xr * br + xi * bi - yr * ar - yi * ai;
	soft[3] = xr * bi - xi * br - yi * ar + yr * ai;
	if (normalize) {
		float power = xr * xr + xi * xi + yr * yr + yi * yi;
		float gain = power > 1e-9f ? 2.0f / power : 0.0f;
		for (int i = 0; i < 4; i++) {
			soft[i] *= gain;
		}
	}
}

static inline void sfbc_pair_samples(cplxf r0, cplxf r1, const cplxf *h0, const cplxf *h1,
				     int a, int b, float soft[4], bool normalize)
{
	cplxf x = crs_interp(h0, PCI % 6, a) + crs_interp(h0, PCI % 6, b);
	cplxf y = crs_interp(h1, (PCI + 3) % 6, a) + crs_interp(h1, (PCI + 3) % 6, b);
	sfbc_soft(r0, r1, x, y, soft, normalize);
}

/* 4 ports, SFBC-FSTD (36.211 6.3.4.3): of each 4 REs the first pair is on ports 0/2, the second on 1/3. Ports 2
 * and 3 sit on ports 0 and 1's subcarriers in symbol 1 (g_h2, g_h3). */
static inline void sfbc_fstd(cplxf r0, cplxf r1, const cplxf *h0, const cplxf *h1, int a, int b, bool odd,
			     float soft[4], bool normalize)
{
	const int off = odd ? (PCI + 3) % 6 : PCI % 6;
	const cplxf *hx = odd ? h1 : h0, *hy = odd ? g_h3 : g_h2;
	sfbc_soft(r0, r1, crs_interp(hx, off, a) + crs_interp(hx, off, b),
		  crs_interp(hy, off, a) + crs_interp(hy, off, b), soft, normalize);
}

static inline void sfbc_pair(const cplxf *fft, const cplxf *h0, const cplxf *h1,
			     int a, int b, float soft[4], bool normalize)
{
	sfbc_pair_samples(grid_at(fft, a), grid_at(fft, b), h0, h1, a, b, soft, normalize);
}

/* The four data REs of the REG starting at `first`; symbol 0 (and 1 with 4 ports) skips its two CRS REs. */
static inline void pdcch_reg_res(int first, int symbol, int k[4])
{
	if (symbol != 0 && !(FOUR_PORTS && symbol == 1)) {
		for (int i = 0; i < 4; i++) k[i] = first + i;
		return;
	}
	int count = 0, phase = first % 3;
	const int crs = PCI % 3;
	for (int i = first; i < first + 6; i++) {
		if (phase != crs) k[count++] = i;
		if (++phase == 3) phase = 0;
	}
}

static const float crs_sixths[6] = {
	0.0f * (1.0f / 6.0f), 1.0f * (1.0f / 6.0f), 2.0f * (1.0f / 6.0f),
	3.0f * (1.0f / 6.0f), 4.0f * (1.0f / 6.0f), 5.0f * (1.0f / 6.0f),
};

/* crs_interp() at the four REs of one REG, finding the CRS segment once (bit-identical). */
static inline void crs_interp_reg(const cplxf *h, int off, const int k[4], cplxf out[4])
{
	const int base = k[0] - off;
	if (base < 0 || k[3] - off >= 6 * (NCRS - 1)) {
		for (int m = 0; m < 4; m++) out[m] = crs_interp(h, off, k[m]);
		return;
	}
	/* base / 6 for 0 <= base < 6 * NCRS (exact up to 2^15). */
	const int segment = (int)(((unsigned)base * 43691U) >> 18);
	const int j0 = base - 6 * segment;
	for (int m = 0; m < 4; m++) {
		int i = segment, j = j0 + (k[m] - k[0]); /* a REG spans <= 6 REs: at most one wrap */
		if (j >= 6) {
			i++;
			j -= 6;
		}
		const float a = crs_sixths[j];
		float re = crealf(h[i]) + (crealf(h[i + 1]) - crealf(h[i])) * a;
		float im = cimagf(h[i]) + (cimagf(h[i + 1]) - cimagf(h[i])) * a;
		out[m] = CMPLXF(re, im);
	}
}

static inline void pdcch_reg_soft(const cplxf r[4], const int k[4], const cplxf *h0,
				  const cplxf *h1, float soft[8], bool normalize)
{
	if (FOUR_PORTS) {
		sfbc_fstd(r[0], r[1], h0, h1, k[0], k[1], false, soft, normalize);
		sfbc_fstd(r[2], r[3], h0, h1, k[2], k[3], true, soft + 4, normalize);
		return;
	}
	cplxf g0[4], g1[4];
	crs_interp_reg(h0, PCI % 6, k, g0);
	crs_interp_reg(h1, (PCI + 3) % 6, k, g1);
	sfbc_soft(r[0], r[1], g0[0] + g0[1], g1[0] + g1[1], soft, normalize);
	sfbc_soft(r[2], r[3], g0[2] + g0[3], g1[2] + g1[3], soft + 4, normalize);
}

static void pdcch_reg_llr(const cplxf *fft, const cplxf *h0, const cplxf *h1,
			  int first, int symbol, float soft[8], bool normalize, bool compact)
{
	int k[4];
	cplxf r[4];
	pdcch_reg_res(first, symbol, k);
	for (int m = 0; m < 4; m++) r[m] = compact ? fft[k[m]] : grid_at(fft, k[m]);
	pdcch_reg_soft(r, k, h0, h1, soft, normalize);
}

/* Control-region FFT grids: first holds symbol 0 then later ones; second (if set) symbol 1 from CPU1. */
struct ul_control_grid {
	cplxf *first;
	cplxf *second;
	/* Instead of first/second: demod_fast16 grids (dl_crnti.c); second16 is CPU1's symbol 1. */
	int16_t *first16;
	int16_t *second16;
	bool pending;
	size_t second_mark;   /* arena mark before `second`, if it may be compacted in place */
	uint32_t deadline;    /* sdr_cycles32() limit for the soft search, 0 for none */
};

static inline struct grid_ref control_first(const struct ul_control_grid *grid)
{
	return grid->first16 ? (struct grid_ref){.s = grid->first16} : float_grid(grid->first, false);
}

static void control_join(struct ul_control_grid *grid)
{
	if (grid->pending) {
		sdr_phy_worker_join();
		grid->pending = false;
	}
}

/* Shared PDCCH front end (UL DCI 0 and C-RNTI DL search): per control symbol only the data REs of each wanted REG
 * are copied into its slot; pdcch_cce_soft() makes one CCE's equalised, descrambled soft bits on demand. */
enum { pdcch_max_cce = sizeof(cell_pdcch_regs[0]) / sizeof(cell_pdcch_regs[0][0]) / 9 };
_Static_assert(pdcch_max_cce <= 64, "CCE masks are 64 bits");

struct pdcch_front {
	const struct dl_control_crs *control;
	const uint16_t *regs;
	float *soft;          /* 72 per CCE: raw REs until materialised, then soft bits */
	int cfi, nregs, ncce;
	uint64_t wanted;      /* CCEs whose REs are gathered */
	uint64_t done;        /* CCEs materialised */
	float energy[pdcch_max_cce];  /* sum |soft| per CCE, before descrambling */
	srsran_sequence_state_t scramble[pdcch_max_cce];  /* sequence state at 72 * cce */
};

static void pdcch_front_init(struct pdcch_front *front, const struct dl_control_crs *control,
			     int subframe, int cfi, uint64_t wanted)
{
	*front = (struct pdcch_front){
		.control = control, .cfi = cfi, .regs = cell_pdcch_regs[cfi - 1],
		.nregs = cell_pdcch_nregs[cfi - 1],
	};
	front->ncce = front->nregs / 9;
	front->wanted = wanted & (front->ncce == 64 ? ~0ULL : (1ULL << front->ncce) - 1ULL);
	srsran_sequence_state_t seq;
	srsran_sequence_state_init(&seq, (uint32_t)subframe * 512U + PCI);
	for (int cce = 0; cce < front->ncce; cce++) {
		front->scramble[cce] = seq;
		srsran_sequence_state_advance(&seq, 72);
	}
}

static void pdcch_front_gather_ref(struct pdcch_front *front, struct grid_ref grid, int symbol)
{
	for (int i = 0; i < front->nregs; i++) {
		if (front->regs[i] / NUSED != symbol || !((front->wanted >> (i / 9)) & 1U)) continue;
		int k[4];
		pdcch_reg_res(front->regs[i] % NUSED, symbol, k);
		float *raw = front->soft + 8 * i;
		for (int m = 0; m < 4; m++) {
			cplxf v = grid_ref_at(grid, k[m]);
			raw[2 * m] = crealf(v);
			raw[2 * m + 1] = cimagf(v);
		}
	}
}

static void pdcch_front_gather(struct pdcch_front *front, const cplxf *grid, int symbol,
			       bool compact)
{
	pdcch_front_gather_ref(front, float_grid(grid, compact), symbol);
}

/* Equalise, measure and descramble one gathered CCE (once); an ungathered CCE reads as empty. */
static void pdcch_cce_soft(struct pdcch_front *front, int cce)
{
	const uint64_t bit = 1ULL << cce;
	if (front->done & bit) return;
	front->done |= bit;
	float *soft = front->soft + 72 * cce;
	if (!(front->wanted & bit)) {
		memset(soft, 0, 72 * sizeof(*soft));
		front->energy[cce] = 0.0f;
		return;
	}
	const cplxf *h0 = front->control->h0, *h1 = front->control->h1;
	for (int r = 0; r < 9; r++) {
		const int reg = front->regs[9 * cce + r];
		float *slot = soft + 8 * r;
		int k[4];
		cplxf raw[4];
		pdcch_reg_res(reg % NUSED, reg / NUSED, k);
		for (int m = 0; m < 4; m++) raw[m] = CMPLXF(slot[2 * m], slot[2 * m + 1]);
		pdcch_reg_soft(raw, k, h0, h1, slot, true);
	}
	float energy = 0.0f;
	for (int i = 0; i < 72; i++) energy += fabsf(soft[i]);
	front->energy[cce] = energy;
	srsran_sequence_state_t seq = front->scramble[cce];
	srsran_sequence_state_apply_f(&seq, soft, soft, 72);
}

static void pdcch_front_materialise(struct pdcch_front *front)
{
	for (int cce = 0; cce < front->ncce; cce++) pdcch_cce_soft(front, cce);
}

/* Allocate the soft bits and gather every control symbol; with grid->second_mark set, a failed allocation
 * reclaims grid->second's guard bins and retries. */
static int pdcch_front_run(struct pdcch_front *front, const uint32_t *words, int n, int start,
			   struct ul_control_grid *grid)
{
	front->soft = pusch_arena_alloc(sizeof(float) * front->nregs * 8);
	bool compact_second = !front->soft && grid->second && grid->second_mark;
	if (compact_second) {
		control_join(grid);
		memmove(grid->second + NUSED / 2, grid->second + NUSED / 2 + 1, NUSED / 2 * sizeof(*grid->second));
		pusch_arena_rewind(ROUND_UP(grid->second_mark, 16U) + NUSED * sizeof(*grid->second));
		front->soft = pusch_arena_alloc(sizeof(float) * front->nregs * 8);
	}
	if (!front->soft) return -ENOMEM;
	for (int symbol = 0; symbol < front->cfi; symbol++) {
		if (grid->first16) {
			int16_t *fft = grid->first16;
			if (symbol == 1 && grid->second16) {
				control_join(grid);
				fft = grid->second16;
			} else if (symbol > 0) {
				demod_fast16(words, n, start, symbol, fft);
			}
			pdcch_front_gather_ref(front, (struct grid_ref){.s = fft}, symbol);
			continue;
		}
		cplxf *fft = grid->first;
		if (symbol == 1 && grid->second) {
			control_join(grid);
			fft = grid->second;
		} else if (symbol > 0) {
			demod_symbol(words, n, start, symbol, fft);
		}
		pdcch_front_gather(front, fft, symbol, compact_second && symbol == 1);
	}
	return 0;
}

static int cell_ul_dci_from_grid(const uint32_t *words, int n, int start, int subframe,
				    uint16_t rnti, struct ul_control_grid *grid,
				    const struct dl_control_crs *control,
				    struct esp_sdr_ul_grant *grant);

static __attribute__((noipa)) /* keeps the measured code */ int phich_from_capture(const uint32_t *words, int n, int start, int subframe,
			      unsigned rb_start, float *correlation, uint16_t rnti, int *adaptive,
			      struct esp_sdr_ul_grant *grant)
{
	if (adaptive) *adaptive = 0;
	if (PCI != CELL_TAB_PCI || subframe < 0 || subframe >= 10 || rb_start >= 50) {
		return -EINVAL;
	}

	pusch_arena_reset();
	cplxf *fft = pusch_arena_alloc(sizeof(cplxf) * NFFT);
	cplxf *ref = pusch_arena_alloc(sizeof(cplxf) * NCRS);
	float *scratch = pusch_arena_alloc(sizeof(float) * (2 * MAXPRB + 2 * NCRS + 8));
	struct dl_control_crs control;
	if (!fft || !ref || !scratch) {
		return -ENOMEM;
	}
	demod_symbol(words, n, start, 0, fft);
	control_channel_crs(fft, subframe, control.h0, control.h1, ref, scratch);

	float descramble[12];
	srsran_sequence_state_t seq;
	srsran_sequence_state_init(&seq, (uint32_t)(subframe + 1) * (2U * PCI + 1U) * 512U + PCI);
	srsran_sequence_state_gen_f(&seq, 1.0f, descramble, 12);
	const unsigned group = rb_start % 7, sequence = (rb_start / 7) % 8;
	float projection[3] = {0};
	for (int r = 0; r < 3; r++) {
		float soft[8];
		pdcch_reg_llr(fft, control.h0, control.h1, cell_phich_regs[group][r], 0, soft, true, false);
		for (unsigned i = 0; i < 4; i++) {
			float re = soft[2 * i], im = soft[2 * i + 1];
			float v = (sequence & 4) ? im - re : re + im;
			if (parity7(sequence & i)) v = -v;
			projection[r] += v * descramble[4 * r + i];
		}
	}
	float mean = (projection[0] + projection[1] + projection[2]) * (1.0f / 12.0f);
	if (correlation) *correlation = mean;
	int ack = mean < 0.0f;
	if (fabsf(mean) < 0.45f ||
	    mean * projection[0] <= 0.0f || mean * projection[1] <= 0.0f ||
	    mean * projection[2] <= 0.0f) {
		ack = -ENOMSG;
	}
	if (adaptive && (grant || ack == 0)) {
		struct ul_control_grid grid = {.first = fft};
		*adaptive = cell_ul_dci_from_grid(words, n, start, subframe, rnti, &grid,
						      &control, grant);
	}
	return ack;
}

int esp_sdr_phich_ack(const uint32_t *words, int n, int start, int subframe,
		      unsigned rb_start, float *correlation)
{
	return phich_from_capture(words, n, start, subframe, rb_start, correlation, 0, NULL, NULL);
}

static unsigned dci_field(const uint8_t *bits, int n)
{
	unsigned value = 0;
	for (int i = 0; i < n; i++) {
		value = (value << 1) | bits[i];
	}
	return value;
}

static unsigned dl_crc16(const uint8_t *bits, int length)
{
	unsigned crc = 0;
	for (int i = 0; i < length; i++) {
		unsigned feedback = ((crc >> 15) & 1U) ^ bits[i];
		crc = ((crc << 1) & 0xffffU) ^ (feedback ? 0x1021U : 0);
	}
	return crc;
}

enum {
	dci_payload_bits = CELL_DCI_1A_BITS,
	dci_bits = dci_payload_bits + 16,
	dci_coded_bits = 3 * dci_bits,
};

static void pdcch_rate_map(uint8_t map[dci_coded_bits])
{
	enum { rows = (dci_bits + 31) / 32, dummies = rows * 32 - dci_bits };
	int used = 0;
	for (int stream = 0; stream < 3; stream++) {
		for (int col = 0; col < 32; col++) {
			for (int row = 0; row < rows; row++) {
				int bit = row * 32 + CONV_PERM[col] - dummies;
				if (bit >= 0) {
					map[used++] = 3 * bit + stream;
				}
			}
		}
	}
}

static uint64_t dci_circular_xor(uint64_t word, uint64_t taps)
{
	const uint64_t mask = (1ULL << dci_bits) - 1;
	uint64_t result = 0;

	while (taps != 0) {
		unsigned shift = (unsigned)__builtin_ctzll(taps);
		result ^= (word << shift) | (word >> (dci_bits - shift));
		taps &= taps - 1;
	}
	return result & mask;
}

/* A tail-biting convolution is circular: invert the second polynomial and verify the whole hard codeword before
 * skipping the soft decoder. */
static bool pdcch_exact_codeword(const float llr[dci_coded_bits], uint8_t bits[dci_bits])
{
	_Static_assert(dci_bits == 43, "Update the circular generator inverse for this DCI length");
	uint64_t streams[3] = {0};
	for (unsigned i = 0; i < dci_bits; i++) {
		for (unsigned stream = 0; stream < 3; stream++) {
			streams[stream] |= (uint64_t)(llr[3 * i + stream] < 0.0f) << i;
		}
	}
	/* A left rotation delays a stream (newest bit is tap zero); masks 0133, 0171, 0165 reversed.
	 * 0x286950d2a1a = inverse of 0x4f modulo x^43 + 1 in GF(2). */
	uint64_t decoded = dci_circular_xor(streams[1], 0x286950d2a1aULL);
	if (dci_circular_xor(decoded, 0x6dU) != streams[0] ||
	    dci_circular_xor(decoded, 0x4fU) != streams[1] ||
	    dci_circular_xor(decoded, 0x57U) != streams[2]) {
		return false;
	}
	for (unsigned i = 0; i < dci_bits; i++) {
		bits[i] = (decoded >> i) & 1U;
	}
	return true;
}

static bool pdcch_exact_punctured(const float *candidate, const uint8_t map[dci_coded_bits],
				   uint8_t bits[dci_bits])
{
	/* One CCE holds all 43 bits of the first stream and 29 of the second: invert 0x6d mod x^43 + 1 and check them. */
	uint64_t first = 0;
	for (unsigned i = 0; i < dci_bits; i++) {
		first |= (uint64_t)(candidate[i] < 0.0f) << (map[i] / 3U);
	}
	uint64_t decoded = dci_circular_xor(first, 0x7a0e12365aeULL);
	uint64_t second = dci_circular_xor(decoded, 0x4fU);
	for (unsigned i = dci_bits; i < 72; i++) {
		if (((second >> (map[i] / 3U)) & 1U) != (candidate[i] < 0.0f)) return false;
	}
	for (unsigned i = 0; i < dci_bits; i++) bits[i] = (decoded >> i) & 1U;
	return true;
}

/* Rate dematching of one candidate: aggregation * 72 soft bits summed into 129 coded bits. */
static void pdcch_combine(const float *candidate, int aggregation, const uint8_t map[dci_coded_bits],
			  float llr[dci_coded_bits])
{
	memset(llr, 0, sizeof(float) * dci_coded_bits);
	int index = 0;
	for (int i = 0; i < aggregation * 72; i++) {
		llr[map[index]] += candidate[i];
		if (++index == dci_coded_bits) index = 0;
	}
}

static bool pdcch_candidate(const float *candidate, int aggregation,
			    const uint8_t map[dci_coded_bits], uint16_t rnti, uint8_t bits[dci_bits],
			    bool exact_only, const volatile bool *stop)
{
	float llr[dci_coded_bits];
	pdcch_combine(candidate, aggregation, map, llr);
	bool exact = aggregation == 1 ? pdcch_exact_punctured(candidate, map, bits) :
					pdcch_exact_codeword(llr, bits);
	if (!exact) {
		if (exact_only) return false;
		uint64_t trace[VIT_TRACE(dci_bits)] __attribute__((aligned(16)));
		if (!tb_viterbi(llr, dci_bits, bits, trace, true, stop)) return false;
	}
	unsigned expected = dl_crc16(bits, dci_payload_bits);
	unsigned received = dci_field(bits + dci_payload_bits, 16);
	return (expected ^ received) == rnti;
}

static bool common_dl_rnti(uint16_t rnti)
{
	return (rnti >= 1 && rnti <= 10) || rnti == 0xffff;
}

static bool decode_localized_1a(const uint8_t bits[dci_bits], bool common, int cce,
			       struct esp_sdr_rar_dl_grant *grant)
{
	uint32_t rb, length;

	if (bits[0] != 1 || bits[1] != 0 ||
	    riv_to_rb(dci_field(bits + 2, 11), 50, &rb, &length) != 0) {
		return false;
	}
	unsigned mcs = dci_field(bits + 13, 5);

	if (!common && srsran_ra_dl_mod_from_mcs(mcs, false) != SRSRAN_MOD_QPSK) {
		return false;
	}
	int tbs_index = common ? (int)mcs : srsran_ra_tbs_idx_from_mcs(mcs, false, false);
	int tbs = tbs_index >= 0 ?
		srsran_ra_tbs_from_idx(tbs_index, common ? 2 + bits[25] : length) : -1;

	if (tbs <= 0) {
		return false;
	}
	*grant = (struct esp_sdr_rar_dl_grant){
		.rb_start = rb, .nprb = length, .K = tbs + 24,
		.rv = dci_field(bits + 22, 2), .cce = cce,
	};
	return true;
}

enum { ul_dci_max_candidates = 6 + 6 + (2 + 16 / 4) + (2 + 16 / 8) };

struct pdcch_location {
	uint8_t cce;
	uint8_t aggregation;
};

static float pdcch_repetition_score(const float *soft, unsigned aggregation)
{
	int compared = (int)aggregation * 72 - dci_coded_bits;
	float dot = 0.0f;
	float power = 0.0f;

	for (int i = 0; i < compared; i++) {
		float a = soft[i];
		float b = soft[i + dci_coded_bits];

		dot += a * b;
		power += a * a + b * b;
	}
	return power > 0.0f ? (2.0f * dot) / power : 0.0f;
}

static bool pdcch_try_dl(const float *soft, const uint8_t *map, uint16_t rnti,
			 const struct pdcch_location *location, struct esp_sdr_rar_dl_grant *grant)
{
	uint8_t bits[dci_bits];
	return pdcch_candidate(soft + location->cce * 72, location->aggregation, map, rnti, bits, false, NULL) &&
	       decode_localized_1a(bits, common_dl_rnti(rnti), location->cce, grant);
}

static int pdcch_find_dl(const float *soft, const struct pdcch_location *locations, unsigned count,
			uint16_t rnti, struct esp_sdr_rar_dl_grant *grant)
{
	uint8_t map[dci_coded_bits];
	pdcch_rate_map(map);
	unsigned best = count;
	float best_score = 0.55f;

	/* A coherent repetition marks a likely occupied allocation; the rest stay for the CRC-checked fallback. */
	for (unsigned i = 0; i < count; i++) {
		float score = pdcch_repetition_score(soft + locations[i].cce * 72,
						     locations[i].aggregation);
		if (score > best_score) {
			best = i;
			best_score = score;
		}
	}
	if (best < count && pdcch_try_dl(soft, map, rnti, &locations[best], grant)) {
		return 1;
	}
	for (unsigned i = 0; i < count; i++) {
		if (i != best && pdcch_try_dl(soft, map, rnti, &locations[i], grant)) {
			return 1;
		}
	}
	return 0;
}

static int pdcch_decode_common(const float *soft, int nof_regs, uint16_t rnti,
			      struct esp_sdr_rar_dl_grant *grant)
{
	struct pdcch_location locations[16 / 4 + 16 / 8];
	unsigned count = 0;
	int ncce = nof_regs / 9;
	if (ncce > 16) ncce = 16;
	for (int aggregation = 4; aggregation <= 8; aggregation *= 2) {
		for (int cce = 0; cce + aggregation <= ncce; cce += aggregation) {
			locations[count++] = (struct pdcch_location){cce, aggregation};
		}
	}
	return pdcch_find_dl(soft, locations, count, rnti, grant);
}

/* UE-specific and common search space merged, L1 to L8; ue (may be NULL): bit i set for a UE-specific
 * candidate (36.213 9.1.1). */
static unsigned ul_dci_search_space(int ncce, uint32_t y,
				    struct pdcch_location locations[ul_dci_max_candidates])
{
	unsigned count = 0;
	static const uint8_t candidates[4] = {6, 6, 2, 2};
	for (int level = 0; level < 4; level++) {
		const int aggregation = 1 << level;
		const int groups = ncce / aggregation;
		if (groups == 0) continue;
		uint64_t selected = 0;
		for (unsigned i = 0; i < candidates[level]; i++) {
			selected |= 1ULL << ((y + i) % (unsigned)groups);
		}
		if (level >= 2) {
			int common = (ncce < 16 ? ncce : 16) / aggregation;
			selected |= (1ULL << common) - 1ULL;
		}
		for (int group = 0; group < groups; group++) {
			if ((selected & (1ULL << group)) == 0) continue;
			locations[count++] = (struct pdcch_location){group * aggregation, aggregation};
		}
	}
	return count;
}

/* Occupancy and repetition gates of one candidate; with a front end each CCE is materialised on demand. */
static bool ul_dci_gate(struct pdcch_front *front, const float *soft, const float *energy,
			const struct pdcch_location *location)
{
	const int cce = location->cce, aggregation = location->aggregation;
	for (int i = 0; i < aggregation; i++) {
		if (front) pdcch_cce_soft(front, cce + i);
		/* A PDCCH occupies every CCE in its aggregation. */
		if (energy[cce + i] < 0.14f * 72.0f) return false;
	}

	/* After descrambling the rate matcher repeats the 129 coded bits: reject unrelated traffic. */
	const float *candidate = soft + cce * 72;
	int repeats = aggregation * 72 - dci_coded_bits;
	int agree = 0;
	for (int i = 0; i < repeats; i++) {
		agree += candidate[i] * candidate[i + dci_coded_bits] >= 0.0f;
	}
	return !(repeats > 0 && 3 * agree < 2 * repeats);
}

static unsigned ul_dci_locations(const float *soft, const float *energy, int ncce, uint32_t y,
				  struct pdcch_location locations[ul_dci_max_candidates])
{
	unsigned count = 0, all = ul_dci_search_space(ncce, y, locations);
	for (unsigned i = 0; i < all; i++) {
		if (ul_dci_gate(NULL, soft, energy, &locations[i])) locations[count++] = locations[i];
	}
	return count;
}

static int pdcch_decode_msg4(const float *soft, int nof_regs, int subframe, uint16_t rnti,
			    struct esp_sdr_rar_dl_grant *grant)
{
	const int ncce = nof_regs / 9;
	float energy[sizeof(cell_pdcch_regs[0]) / sizeof(cell_pdcch_regs[0][0]) / 9] = {0};
	uint32_t y = rnti;
	struct pdcch_location locations[ul_dci_max_candidates];

	for (int cce = 0; cce < ncce; cce++) {
		for (int i = 0; i < 72; i++) {
			energy[cce] += fabsf(soft[cce * 72 + i]);
		}
	}
	for (int sf = 0; sf <= subframe; sf++) {
		y = (39827U * y) % 65537U;
	}
	unsigned count = ul_dci_locations(soft, energy, ncce, y, locations);
	return pdcch_find_dl(soft, locations, count, rnti, grant);
}

struct ul_dci_search {
	const float *soft;
	const uint8_t *rate_map;
	uint16_t rnti;
	const struct pdcch_location *locations;
	unsigned count;
	uint32_t deadline;    /* sdr_cycles32() limit, 0 for none */
	/* Set by the core that finds the grant. Internal SRAM is uncached. */
	volatile bool found;
	volatile bool expired;
};

/* The last C-RNTI grant's aggregation: searched first (the scheduler keeps it on a steady channel). */
static uint8_t ul_dci_last_aggregation;

static bool ul_dci_try(struct ul_dci_search *search, const struct pdcch_location *location,
		       struct esp_sdr_ul_grant *grant, bool exact_only)
{
	uint8_t bits[dci_bits];
	if (!pdcch_candidate(search->soft + 72 * location->cce, location->aggregation,
			     search->rate_map, search->rnti, bits, exact_only, &search->found) ||
	    bits[0] != 0) {
		return false;
	}
	if (grant) {
		unsigned hop_bits = bits[1] ? 2 : 0;
		*grant = (struct esp_sdr_ul_grant){
			.cce = location->cce, .aggregation = location->aggregation,
			.hopping = bits[1],
			.riv = dci_field(bits + 2 + hop_bits, 11 - hop_bits),
			.mcs = dci_field(bits + 13, 5), .ndi = bits[18],
			.tpc = dci_field(bits + 19, 2), .dmrs = dci_field(bits + 21, 3),
			.cqi = bits[24],
		};
	}
	return true;
}

static int ul_dci_find(struct ul_dci_search *search, unsigned first, unsigned stride,
		       struct esp_sdr_ul_grant *grant)
{
	for (unsigned i = first; i < search->count && !search->found; i += stride) {
		/* Bound a miss (up to three Viterbi passes per candidate); only CPU0 reads the clock, the other core stops on the
		 * flag. */
		if (first == 0 && search->deadline != 0 &&
		    (int32_t)(sdr_cycles32() - search->deadline) >= 0) {
			search->expired = true;
		}
		if (search->expired) return 0;
		if (ul_dci_try(search, &search->locations[i], grant, false)) {
			search->found = true;
			ul_dci_last_aggregation = search->locations[i].aggregation;
			return 1;
		}
	}
	return 0;
}

struct ul_dci_worker_job {
	struct ul_dci_search *search;
	struct esp_sdr_ul_grant grant;
	int found;
};

static void ul_dci_find_odd(void *arg)
{
	struct ul_dci_worker_job *job = arg;
	job->found = ul_dci_find(job->search, 1, 2, &job->grant);
}

static __attribute__((noinline, noclone)) /* keeps the measured code */ int cell_ul_dci_from_grid(const uint32_t *words, int n, int start, int subframe,
				    uint16_t rnti, struct ul_control_grid *grid,
				    const struct dl_control_crs *control,
				    struct esp_sdr_ul_grant *grant)
{
	int cfi;
	float quality;
	int pcfich = pcfich_from_grid(control_first(grid), control->h0, control->h1, subframe, &cfi,
				      &quality);
	if (pcfich != 0 || quality < 0.75f) {
		return -ENOMSG;
	}
	int symbol_start[NSYM];
	sym_offsets(symbol_start);
	int end = start + symbol_start[cfi - 1] + NFFT;
	if (start + symbol_start[0] < 0 || end * RS_DOWN > (n - 1) * RS_UP) {
		return -ENODATA;
	}

	/* The search space first: only its CCEs are gathered, each equalised when a gate reaches it. */
	const int ncce = cell_pdcch_nregs[cfi - 1] / 9;
	uint32_t y = rnti;
	for (int sf = 0; sf <= subframe; sf++) y = (39827U * y) % 65537U;
	struct pdcch_location space[ul_dci_max_candidates];
	const unsigned nspace = ul_dci_search_space(ncce, y, space);
	uint64_t wanted = 0;
	for (unsigned i = 0; i < nspace; i++) {
		wanted |= ((1ULL << space[i].aggregation) - 1ULL) << space[i].cce;
	}
	struct pdcch_front front;
	pdcch_front_init(&front, control, subframe, cfi, wanted);
	int ret = pdcch_front_run(&front, words, n, start, grid);
	if (ret) return ret;

	uint8_t rate_map[dci_coded_bits];
	pdcch_rate_map(rate_map);
	struct pdcch_location locations[ul_dci_max_candidates];
	struct ul_dci_search search = {
		.soft = front.soft,
		.rate_map = rate_map,
		.rnti = rnti,
		.locations = locations,
		.deadline = grid->deadline,
	};
	/* Clean codewords at all levels before the soft search: L8 first, highest CCE first, so a DCI decodable from its
	 * first CCEs reports its full aggregation. */
	uint32_t passed = 0;
	_Static_assert(ul_dci_max_candidates <= 32, "gate mask");
	int exact = 0;
	for (unsigned i = nspace; i > 0 && !exact; i--) {
		if (!ul_dci_gate(&front, front.soft, front.energy, &space[i - 1])) continue;
		passed |= 1U << (i - 1);
		if (ul_dci_try(&search, &space[i - 1], grant, true)) {
			ul_dci_last_aggregation = space[i - 1].aggregation;
			exact = 1;
		}
	}
	if (exact) return 1;
	/* Soft search over the passed candidates, the last grant's aggregation first on both cores. */
	int found = 0;
	for (unsigned pass = 0; pass < 2; pass++) {
		for (unsigned i = 0; i < nspace; i++) {
			if (!(passed & (1U << i))) continue;
			if (ul_dci_last_aggregation != 0 &&
			    (space[i].aggregation == ul_dci_last_aggregation) != (pass == 0)) continue;
			if (ul_dci_last_aggregation == 0 && pass == 1) continue;
			locations[search.count++] = space[i];
		}
	}
	/* Both workers share the read-only LLRs; the Msg3 renderer may still own CPU1. */
	struct ul_dci_worker_job job = { .search = &search };
	control_join(grid);
	if (search.count > 1 && sdr_phy_worker_submit_if_idle(ul_dci_find_odd, &job)) {
		found = ul_dci_find(&search, 0, 2, grant);
		sdr_phy_worker_join();
		if (!found && job.found && grant) *grant = job.grant;
		found = found || job.found;
	} else
	{
		found = ul_dci_find(&search, 0, 1, grant);
	}
	return found ? 1 : search.expired ? -ETIMEDOUT : 0;
}

struct ul_control_fft_job {
	const uint32_t *words;
	int count, start;
	void *grid;
};

static void demod_second_control_symbol(void *arg)
{
	const struct ul_control_fft_job *job = arg;
	demod_symbol(job->words, job->count, job->start, 1, job->grid);
}

int esp_sdr_ul_grant_from_capture_until(const uint32_t *words, int n, int start, int subframe,
					uint16_t rnti, struct esp_sdr_ul_grant *grant,
					uint32_t deadline)
{
	if (PCI != CELL_TAB_PCI || subframe < 0 || subframe >= 10) return -EINVAL;

	const size_t grid_bytes = sizeof(cplxf) * NFFT;
	pusch_arena_reset();
	cplxf *fft = pusch_arena_alloc(grid_bytes);
	cplxf *ref = pusch_arena_alloc(sizeof(cplxf) * NCRS);
	float *scratch = pusch_arena_alloc(sizeof(float) * (2 * MAXPRB + 2 * NCRS + 8));
	struct dl_control_crs control;
	if (!fft || !ref || !scratch) return -ENOMEM;

	struct ul_control_grid grid = {.first = fft, .deadline = deadline};
	const size_t mark = pusch_arena_mark();
	cplxf *second = pusch_arena_alloc(grid_bytes);
	struct ul_control_fft_job job = {.words = words, .count = n, .start = start, .grid = second};
	grid.pending = second && sdr_phy_worker_start() == 0 &&
		       sdr_phy_worker_submit_if_idle(demod_second_control_symbol, &job);
	if (!grid.pending) {
		pusch_arena_rewind(mark);
	} else {
		grid.second = second;
		grid.second_mark = mark;
	}
	demod_symbol(words, n, start, 0, fft);
	control_channel_crs(fft, subframe, control.h0, control.h1, ref, scratch);
	control_join(&grid);
	int ret = cell_ul_dci_from_grid(words, n, start, subframe, rnti, &grid, &control, grant);
	/* An early return (PCFICH, no data, no memory) may leave CPU1 writing the arena. */
	control_join(&grid);
	return ret;
}

int esp_sdr_ul_grant_from_capture(const uint32_t *words, int n, int start, int subframe,
				  uint16_t rnti, struct esp_sdr_ul_grant *grant)
{
	return esp_sdr_ul_grant_from_capture_until(words, n, start, subframe, rnti, grant, 0);
}

struct pdsch_fft_job {
	const uint32_t *words;
	int n, start, symbol;
	cplxf *grid[2];
};

#if CONFIG_LTE_PHY_ANY_CELL
static bool submit_prefetch_fft(struct pdsch_fft_job *job, bool common)
{
	(void)job;
	(void)common;
	return false; /* receive-only builds: no transmit banks to hold the FFTs; the decode makes them itself */
}
#else
static void pdsch_prefetch_fft(void *argument)
{
	const struct pdsch_fft_job *job = argument;

	for (unsigned i = 0; i < 2; i++) {
		demod_symbol(job->words, job->n, job->start, job->symbol + (int)i,
				  job->grid[i]);
	}
}

static bool submit_prefetch_fft(struct pdsch_fft_job *job, bool common)
{
	if (sdr_phy_worker_start() != 0) return false;
	size_t len1, len2;
	uint32_t *bank1 = phy_spare_bank(1, &len1);
	uint32_t *bank2 = phy_spare_bank(2, &len2);
	const uint32_t *words = job->words;
	size_t n = job->n;
	bool queued_rar = common &&
		((bank1 && len1 >= 2 * NFFT + n && words == bank1 + len1 - n) ||
		 (bank2 && len2 >= 2 * NFFT + n && words == bank2 + len2 - n));
	if (bank1 && bank2 && (words == esp_sdr_rx_burst_words() || queued_rar) &&
	    len1 >= 2 * NFFT && len2 >= 2 * NFFT) {
		job->grid[0] = (cplxf *)bank1;
		job->grid[1] = (cplxf *)bank2;
	} else if (bank1 && bank2 && words == bank2 && len1 >= 4 * NFFT) {
		job->grid[0] = (cplxf *)bank1;
		job->grid[1] = job->grid[0] + NFFT;
	}
	return job->grid[1] && sdr_phy_worker_submit_if_idle(pdsch_prefetch_fft, job);
}
#endif

static void collect_prefetch_fft(const struct pdsch_fft_job *job, struct dl_control_crs *control)
{
	sdr_phy_worker_join();
	control->data[0] = job->grid[0];
	control->data[1] = job->grid[1];
	control->first_cached_symbol = job->symbol;
}

/* Common search (RA/SI-RNTI) or the Temp C-RNTI's; the likely PDSCH symbols' FFTs go to CPU1 meanwhile. */
static int pdcch_dl_grant(const uint32_t *words, int n, int start, int subframe, int *cfi,
			 uint16_t rnti, struct esp_sdr_rar_dl_grant *grant,
			 struct dl_control_crs *control)
{
	if (PCI != CELL_TAB_PCI || subframe < 0 || subframe >= 10) { /* the REG tables are for this cell */
		return 0;
	}
	pusch_arena_reset();
	cplxf *fft = pusch_arena_alloc(sizeof(cplxf) * NFFT);
	cplxf *h0 = control->h0;
	cplxf *h1 = control->h1;
	cplxf *ref = pusch_arena_alloc(sizeof(cplxf) * NCRS);
	float *buf = pusch_arena_alloc(sizeof(float) * (2 * MAXPRB + 2 * NCRS + 8));
	if (!fft || !ref || !buf) {
		return -ENOMEM;
	}

	bool common = common_dl_rnti(rnti);
	/* Start the two likely data symbols while CPU0 decodes PCFICH (still valid if the CFI changes). */
	struct pdsch_fft_job job = {.words = words, .n = n, .start = start, .symbol = 2};
	bool early_rar = common && rnti != 0xffff;
	bool submitted = early_rar && submit_prefetch_fft(&job, common);
	if (FOUR_PORTS) { /* ports 2 and 3 first: their CRS are in symbol 1 */
		demod_symbol(words, n, start, 1, fft);
		control_channel_crs_at(float_grid(fft, false), subframe, 1, g_h2, g_h3, ref, buf);
	}
	demod_symbol(words, n, start, 0, fft);
	control_channel_crs(fft, subframe, h0, h1, ref, buf);
	if (*cfi == 0) {
		float metric;
		(void)pcfich_from_symbol(fft, h0, h1, subframe, cfi, &metric);
	}
	const int control_symbols = *cfi == 0 ? 2 : *cfi;
	int nregs = cell_pdcch_nregs[control_symbols - 1];
	if (common && nregs > 16 * 9) nregs = 16 * 9;
	const uint16_t *regs = cell_pdcch_regs[control_symbols - 1];
	float *soft = pusch_arena_alloc(sizeof(float) * nregs * 8);
	if (!soft) {
		if (submitted) sdr_phy_worker_join();
		return -ENOMEM;
	}
	if (!early_rar) {
		job.symbol = control_symbols;
		submitted = submit_prefetch_fft(&job, common);
	}
	for (int symbol = 0; symbol < control_symbols; symbol++) {
		const cplxf *grid = fft;
		if (submitted && symbol == job.symbol) {
			collect_prefetch_fft(&job, control);
			submitted = false;
			grid = control->data[0];
		}
		if (symbol != 0 && grid == fft) {
			demod_symbol(words, n, start, symbol, fft);
		}
		for (int i = 0; i < nregs; i++) {
			if (regs[i] / NUSED == symbol) {
				pdcch_reg_llr(grid, h0, h1, regs[i] % NUSED, symbol, soft + 8 * i,
						      !common, false);
			}
		}
	}

	srsran_sequence_state_t seq;
	srsran_sequence_state_init(&seq, subframe * 512U + PCI);
	float scr[72];
	for (int cce = 0; cce < nregs / 9; cce++) {
		srsran_sequence_state_gen_f(&seq, 1.0f, scr, 72);
		for (int i = 0; i < 72; i++) {
			soft[cce * 72 + i] *= scr[i];
		}
	}
	int ret = common ? pdcch_decode_common(soft, nregs, rnti, grant) :
			      pdcch_decode_msg4(soft, nregs, subframe, rnti, grant);
	if (submitted) collect_prefetch_fft(&job, control);
	return ret;
}

DL_COLD int esp_sdr_si_from_capture(const uint32_t *words, int n, int start, int sf,
			   uint8_t *out, size_t capacity)
{
	if (!words || !out || n <= 0 || sf < 0 || sf > 9) return -EINVAL;
	const uint16_t rnti = 0xffff;
	struct dl_control_crs control = {0};
	struct esp_sdr_rar_dl_grant grant;
	int cfi = 0;
	int ret = pdcch_dl_grant(words, n, start, sf, &cfi, rnti, &grant, &control);
	if (ret != 1 || !cfi) return ret < 0 ? ret : 0;
	if ((size_t)(grant.K / 8) > capacity) return -ENOSPC;
	uint32_t cinit = (uint32_t)rnti * 16384U + (uint32_t)sf * 512U + (uint32_t)PCI;
	int bits = pdsch_qpsk_bits(sf, cfi, grant.rb_start, grant.nprb);
	int crc = 0;
	ret = pdsch_decode(words, n, start, sf, grant.rb_start, grant.nprb, grant.rv,
			   cfi, cinit, grant.K, bits, out, &crc, &control);
	return ret < 0 ? ret : crc ? grant.K / 8 - ESP_SDR_RAR_CRC_BYTES : 0;
}

static struct pusch_workspace msg4_turbo_workspace(const uint32_t *words)
{
	/* Keep two cached FFTs at the start of one bank for a full decode after a failed prefix decode. */
	const size_t reserved = 4 * NFFT;
	for (int i = 1; i <= 2; i++) {
		size_t count;
		uint32_t *bank = phy_spare_bank(i, &count);
		if (!bank || count <= reserved) continue;
		uintptr_t difference = (uintptr_t)words - (uintptr_t)bank;
		if (difference < count * sizeof(*bank)) continue;
		return (struct pusch_workspace){
			.data = (uint8_t *)(bank + reserved),
			.capacity = (count - reserved) * sizeof(*bank),
		};
	}
	return (struct pusch_workspace){0};
}

int esp_sdr_msg4_from_capture(const uint32_t *words, int n, int start, int subframe, uint16_t rnti,
			      uint8_t *out, size_t out_size, int *grant_cce)
{
	*grant_cce = -1;
	if (rnti < 0x000b || rnti > 0xfff3 || start < -6000 || start > 9000) {
		return -EINVAL;
	}
	struct dl_control_crs control = {0};
	struct esp_sdr_rar_dl_grant grant;
	int cfi = 0;
	int rc = pdcch_dl_grant(words, n, start, subframe, &cfi, rnti, &grant, &control);
	if (rc != 1 || cfi == 0) {
		return rc < 0 ? rc : 0;
	}
	*grant_cce = grant.cce;
	if ((size_t)(grant.K / 8) > out_size) {
		return -ENOSPC;
	}
	if (grant.K / 8 > 48) control.turbo_workspace = msg4_turbo_workspace(words);
	uint32_t cinit = (uint32_t)rnti * 16384U + (uint32_t)subframe * 512U + (uint32_t)PCI;
	int bits = pdsch_qpsk_bits(subframe, cfi, grant.rb_start, grant.nprb);
	int prefix = 2 * (grant.K + 4);
	int data_bits = grant.rv == 0 && prefix < bits ? prefix : bits;
	int crc = 0;

	/* At RV 0 the first symbols often suffice for the CRC; the full decode stays for weak receptions. */
	rc = pdsch_decode(words, n, start, subframe, grant.rb_start, grant.nprb, grant.rv, cfi,
			  cinit, grant.K, data_bits, out, &crc, &control);
	if (rc == 0 && !crc && data_bits < bits) {
		data_bits = bits;
		rc = pdsch_decode(words, n, start, subframe, grant.rb_start, grant.nprb, grant.rv, cfi,
				  cinit, grant.K, data_bits, out, &crc, &control);
	}
	return rc < 0 ? rc : crc ? grant.K / 8 - ESP_SDR_RAR_CRC_BYTES : 0;
}

enum mib_mode { MIB_NORMAL, MIB_FSTD, MIB_SMOOTH };

#if CONFIG_LTE_PHY_ANY_CELL
/* Weak four-port retry: triangular average (rms ~7 pilot spacings), evaluated
 * only at the knots needed to interpolate the central six RB. Reuse ref. */
static void mib_smooth(cplxf *h, cplxf *tmp)
{
	const int first = (NCRS - 12) / 2 - 1, last = (NCRS + 12) / 2;
	for (int i = first; i <= last; i++) {
		cplxf sum = 17.0f * h[i];
		for (int d = 1; d < 17; d++) sum += (17 - d) * (h[i - d] + h[i + d]);
		tmp[i] = sum * (1.0f / (17 * 17));
	}
	for (int i = first; i <= last; i++) h[i] = tmp[i];
}

static bool mib_has_pilots(int n, int start)
{
	int off[NSYM];
	sym_offsets(off);
	/* The last interpolated output consumes a right neighbour too. */
	int64_t last = (int64_t)start + off[11] + NFFT - 1;
	return start >= -off[7] && last * RS_DOWN / RS_UP + 1 < n;
}
#endif

static DL_COLD int mib_decode_once(const uint32_t* words, int n, int start, struct esp_sdr_mib* mib,
				  enum mib_mode mode)
{
	memset(mib, 0, sizeof(*mib));
	pusch_arena_reset();
	cplxf* td = pusch_arena_alloc(sizeof(cplxf) * NFFT);
	cplxf* hp0 = pusch_arena_alloc(sizeof(cplxf) * NCRS);
	cplxf* hp1 = pusch_arena_alloc(sizeof(cplxf) * NCRS);
	cplxf* ref = pusch_arena_alloc(sizeof(cplxf) * NCRS);
	float* sb = pusch_arena_alloc(sizeof(float) * (2 * MAXPRB + 2 * NCRS + 8));
	float* soft = pusch_arena_alloc(sizeof(float) * 480);
	if (!td || !hp0 || !hp1 || !ref || !sb || !soft) return -13;
	int kp[NCRS];
#if CONFIG_LTE_PHY_ANY_CELL
	cplxf *hp2 = pusch_arena_alloc(sizeof(cplxf) * NCRS), *hp3 = pusch_arena_alloc(sizeof(cplxf) * NCRS);
	if (!hp2 || !hp3) return -13;
	int off2 = 0, off3 = 0;
	if (mode != MIB_NORMAL) {
		demod_symbol(words, n, start, 8, td);
		crs_ref(1, 1, 1, ref, kp, sb);
		off2 = kp[0];
		for (int i = 0; i < NCRS; i++) hp2[i] = grid_at(td, kp[i]) * conjf(ref[i]);
		crs_ref(1, 1, 0, ref, kp, sb);
		off3 = kp[0];
		for (int i = 0; i < NCRS; i++) hp3[i] = grid_at(td, kp[i]) * conjf(ref[i]);
	}
#endif
	demod_symbol(words, n, start, 7, td);
	crs_ref(1, 0, 0, ref, kp, sb);
	int off0 = kp[0];
	for (int i = 0; i < NCRS; i++) hp0[i] = grid_at(td, kp[i]) * conjf(ref[i]);
	crs_ref(1, 0, 1, ref, kp, sb);
	int off1 = kp[0];
	for (int i = 0; i < NCRS; i++) hp1[i] = grid_at(td, kp[i]) * conjf(ref[i]);
#if CONFIG_LTE_PHY_ANY_CELL
	if (mode == MIB_SMOOTH) {
		demod_symbol(words, n, start, 11, td);
		for (int port = 0; port < 2; port++) {
			/* Slot symbol 4 swaps the combs. Align to symbol 0 before averaging. */
			crs_ref(1, 4, 1 - port, ref, kp, sb);
			for (int i = 0; i < NCRS; i++) ref[i] = grid_at(td, kp[i]) * conjf(ref[i]);
			cplxf *h = port ? hp1 : hp0;
			int off = port ? off1 : off0;
			for (int i = 0; i < NCRS; i++) h[i] = 0.5f * (h[i] + crs_interp(ref, kp[0], 6 * i + off));
			mib_smooth(h, ref);
		}
		mib_smooth(hp2, ref);
		mib_smooth(hp3, ref);
		demod_symbol(words, n, start, 7, td);
	}
#endif
	int m = 0;
	const int vs3 = (PCI % 6) % 3;
	for (int l = 7; l <= 10; l++) {
		if (l != 7) demod_symbol(words, n, start, l, td);
		int ks[72], c = 0;
		for (int k = 264; k < 336; k++) {
			if ((l == 7 || l == 8) && (k % 3) == vs3) continue;
			ks[c++] = k;
		}
		for (int p = 0; p + 1 < c; p += 2) {
			int ka = ks[p], kb = ks[p + 1];
			cplxf r0 = grid_at(td, ka), r1 = grid_at(td, kb);
			cplxf h0 = 0.5f * (crs_interp(hp0, off0, ka) + crs_interp(hp0, off0, kb));
			cplxf h1 = 0.5f * (crs_interp(hp1, off1, ka) + crs_interp(hp1, off1, kb));
#if CONFIG_LTE_PHY_ANY_CELL
			if (mode != MIB_NORMAL && (p / 2) % 2 == 0) {	/* ports 0 and 2 */
				h1 = 0.5f * (crs_interp(hp2, off2, ka) + crs_interp(hp2, off2, kb));
			} else if (mode != MIB_NORMAL) {		/* ports 1 and 3 */
				h0 = h1;
				h1 = 0.5f * (crs_interp(hp3, off3, ka) + crs_interp(hp3, off3, kb));
			}
#endif
			/* Keep matched-filter reliability on the retry; don't amplify fades. */
			float nn = mode == MIB_SMOOTH ? 1.0f : crealf(h0 * conjf(h0) + h1 * conjf(h1)) + 1e-9f;
			cplxf d0 = (conjf(h0) * r0 + h1 * conjf(r1)) / nn;
			cplxf d1 = (conjf(h0) * r1 - h1 * conjf(r0)) / nn;
			if (m + 4 <= 480) {
				soft[m++] = crealf(d0); soft[m++] = cimagf(d0);
				soft[m++] = crealf(d1); soft[m++] = cimagf(d1);
			}
		}
	}
	if (m != 480) return -21;
	/* FFT buffers done: move soft to the arena start and decode from there */
	pusch_arena_reset();
	float* soft2 = pusch_arena_alloc(sizeof(float) * 480);
	if (soft2 != soft) memmove(soft2, soft, sizeof(float) * 480);
	soft = soft2;
	float* seq = pusch_arena_alloc(sizeof(float) * 480);
	float* acc = pusch_arena_alloc(sizeof(float) * 120);
	float* pm = pusch_arena_alloc(sizeof(float) * 64);
	uint64_t* tb = pusch_arena_alloc(sizeof(uint64_t) * VIT_TRACE(40));
	if (!seq || !acc || !pm || !tb) return -13;
	srsran_sequence_state_t st;
	srsran_sequence_state_init(&st, PCI);
	int wmap[120], nw = 0;
	for (int j = 0; j < 3; j++) {
		for (int col = 0; col < 32; col++) {
			for (int row = 0; row < 2; row++) {
				int idx = row * 32 + CONV_PERM[col] - 24;   /* 24 dummies first */
				if (idx >= 0) wmap[nw++] = 3 * idx + j;
			}
		}
	}
	float llr[120];
	uint8_t bits[40];
	float energy = 0;
	if (mode == MIB_SMOOTH)
		for (int e = 0; e < 480; e++) energy += soft[e] * soft[e];
	for (int seg = 0; seg < 4; seg++) {
		srsran_sequence_state_gen_f(&st, 1.0f, seq, 480);       /* segment seg of the 1920 */
		for (int i = 0; i < 120; i++) acc[i] = 0;
		for (int e = 0; e < 480; e++) acc[e % 120] += soft[e] * seq[e];
		if (mode == MIB_SMOOTH) {
			/* Repeated bits add coherently (4x energy vs 1x for noise).
			 * Require a margin above noise and reject silence before Viterbi. */
			float combined = 0;
			for (int i = 0; i < 120; i++) combined += acc[i] * acc[i];
			if (!(combined > 1.25f * energy)) continue;
		}
		for (int i = 0; i < 120; i++) llr[wmap[i]] = acc[i];
		(void)tb_viterbi(llr, 40, bits, tb, false, NULL);
		unsigned crc = dl_crc16(bits, 24);
		unsigned rx = 0;
		for (int i = 0; i < 16; i++) rx = (rx << 1) | bits[24 + i];
		static const unsigned mask[3] = {0x0000u, 0xFFFFu, 0x5555u};
		static const int ports[3] = {1, 2, 4};
		for (int q = 0; q < 3; q++) {
			if ((crc ^ mask[q]) == rx) {
				unsigned v = 0;
				for (int i = 0; i < 24; i++) v = (v << 1) | bits[i];
				int degenerate = (v == 0);
				if (degenerate) continue;
				static const int bw[6] = {6, 15, 25, 50, 75, 100};
				int b3 = (int)(v >> 21) & 7;
				mib->nprb = b3 < 6 ? bw[b3] : -1;
				mib->phich_ext = (int)(v >> 20) & 1;
				mib->phich_res = (int)(v >> 18) & 3;
				mib->sfn = (int)(((v >> 10) & 0xFF) << 2) | seg;
				mib->ports = ports[q];
				mib->ok = 1;
				return 1;
			}
		}
	}
	return 0;
}

DL_COLD int esp_sdr_mib_decode(const uint32_t* words, int n, int start, struct esp_sdr_mib* mib)
{
	int ret = mib_decode_once(words, n, start, mib, MIB_NORMAL);
#if CONFIG_LTE_PHY_ANY_CELL
	/* SFBC-FSTD (36.211 6.3.4.3): pairs alternate between ports 0/2 and 1/3.
	 * Preserve both legacy attempts; only retry with the later pilots on a miss. */
	for (int mode = MIB_FSTD; !ret && mode <= MIB_SMOOTH; mode++) {
		if (mode == MIB_SMOOTH && !mib_has_pilots(n, start)) break;
		ret = mib_decode_once(words, n, start, mib, mode);
		if (ret == 1 && (mib->ports != 4 || (mode == MIB_SMOOTH && mib->nprb < 0))) {
			memset(mib, 0, sizeof(*mib));
			ret = 0;
		}
	}
#endif
	return ret;
}

/* C-RNTI DCI 1A/2 and TM4 PDSCH: shares the static helpers above. */
#define DL_RAR_INTERNAL 1
