/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Shared by the receive sources of lte20 (front end, control, PDSCH). */
#ifndef LTE20_PRIV_H_
#define LTE20_PRIV_H_

#include <complex.h>

#include "lte20.h"

typedef float complex cf;

#define L20_NFFT 2048
/* The cell's PRBs: 100, or 75 or 100 from lte20_cell_set() (any-cell builds); subcarriers and CRS per port and
 * symbol follow. Arrays take the 100 PRB maximum. */
#if CONFIG_LTE_PHY_ANY_CELL
extern int l20_nprb;
#define L20_NPRB l20_nprb
#else
#define L20_NPRB LTE20_NPRB
#endif
#define L20_NSC (12 * L20_NPRB)
#define L20_NCRS (2 * L20_NPRB)
#define L20_NSC_MAX (12 * LTE20_NPRB)
#define L20_NCRS_MAX (2 * LTE20_NPRB)
/* Bits of a localized allocation (RIV), ceil(log2(N (N + 1) / 2)): 13 at 100 PRB, 12 at 75; DCI 0/1A: 15 more. */
#define L20_RIV_BITS (L20_NPRB > 90 ? 13 : 12)
#define L20_UP 96             /* 30.72 = 40 * 96 / 125 */
#define L20_DOWN 125
#define L20_ADV 12            /* FFT window start, 30.72 MS/s samples inside the cyclic prefix */
#define L20_VSHIFT (LTE20_PCI % 6)
#if CONFIG_LTE_PHY_ANY_CELL
#define L20_FOUR (l20_regs.ports == 4) /* lte20_cell_set() */
#else
#define L20_FOUR 0
#endif
#define L20_BUFS 3

/* The subframe start nearest to nominal within +-radius, by the CPs of symbols 0 and 4 (1 and 2 in a control
 * capture); *cfo_hz (may be NULL): their fractional CFO. Returns nominal when no CP peak was found (*locked false). */
int lte20_refine(const struct esp_sdr_rx_span *span, int nominal, int radius, bool *locked,
		 float *cfo_hz);

/* Work memory (lte20_init): FFT buffers (int16 re/im, 16-byte aligned), twiddles, and the bin of used subcarrier
 * i (0..1199, lowest first) after the FFT. */
struct l20_mem {
	int16_t *fft[L20_BUFS];
	uint16_t *bin;
	int8_t *soft;      /* PDCCH soft bits, 87 CCEs of 72 */
	uint8_t *scramble; /* PDCCH scrambling bits, packed */
	uint8_t *trace;    /* Viterbi decisions, 16-byte aligned */
	/* Resampler tables in RAM: the vector kernel's flash loads fault when both cores run it. */
	const int16_t *rs_groups;
	const int32_t *rs_step;
};
#define L20_TRACE_BYTES (116 * 64)
/* Work memory of the any-cell builds (the scanner, short of internal RAM): PSRAM when the board has it, else
 * internal; other builds internal only. 16-byte aligned; free with free(). */
void *l20_alloc(size_t n);
#define L20_PDCCH_BITS (87 * 72) /* 87 CCEs: CFI 3 at Ng 1/6 */
extern struct l20_mem l20;
/* The cell's REG tables (lte_regs_make), made by lte20_rx_sync() or lte20_cell_set() from the PCI and the MIB. */
extern struct lte_regs l20_regs;
/* A TDD cell (lte20_cell_set_tdd()): DCI 0/1A sizes and fields, the subframes' PSS/SSS REs. */
extern bool l20_tdd;

/* Input samples per subframe offset: symbol l's useful part starts at this 30.72 MS/s sample. */
static inline int l20_symbol_offset(int l)
{
	return (l / 7) * 15360 + 160 + (l % 7) * 2192;
}

/* Last 40 MS/s sample (exclusive) that symbol l's FFT window needs, from the subframe start. */
static inline int l20_symbol_end(int l)
{
	return ((l20_symbol_offset(l) - L20_ADV + L20_NFFT) * L20_DOWN) / L20_UP + 8;
}

/* The 2048 FFT-window samples of symbol l into buf (shift: l20_shift()). False when the capture lacks it. */
bool l20_resample(const struct esp_sdr_rx_span *span, int start, int l, int shift, int16_t *buf);
/* The FFT, or any job, on the other core; one at a time. */
void l20_fft_start(int16_t *buf);
void l20_job_start(void (*fn)(void *), void *arg);
void l20_job_wait(void);
/* A run of symbols: each resampled here while the previous one's FFT runs on the other core. l20_stream_next()
 * gives the next grid (valid until the call after next), NULL at the end or when missing. */
struct l20_stream {
	const struct esp_sdr_rx_span *span;
	int start, shift;
	const uint8_t *list;
	int count, next;
	bool running;
};
void l20_stream_open(struct l20_stream *s, const struct esp_sdr_rx_span *span, int start, int shift,
		     const uint8_t *list, int count);
const int16_t *l20_stream_next(struct l20_stream *s);
void l20_stream_close(struct l20_stream *s);
/* A left shift that brings the capture's samples near full scale (block scaling). */
int l20_shift(const struct esp_sdr_rx_span *span, int start);

static inline cf l20_at(const int16_t *buf, int sc)
{
	const int16_t *p = buf + 2 * l20.bin[sc];

	return (float)p[0] + (float)p[1] * I;
}

/* The subcarrier-to-bin map for L20_NSC (lte20_init, lte20_cell_set). */
void l20_bins(void);

/* CRS of one port in symbol l of slot ns (ports 0/1: l 0 or 4; ports 2/3: l 1): pilot m at subcarrier 6 m + *first, h[m] = y conj(r). */
void l20_crs(const int16_t *buf, unsigned ns, unsigned l, unsigned port, cf *h, int *first);
/* Smooth pilot estimates in place (3 taps). */
void l20_crs_smooth(cf *h);
/* The channel of a port at subcarrier k from its pilots (first as l20_crs gave it). */
static inline cf l20_h(const cf *h, int first, int k)
{
	const int d = k - first;

	if (d <= 0) return h[0];
	const int m = (d * 43691) >> 18, r = d - m * 6; /* d / 6 for d < 1200 */

	if (m >= L20_NCRS - 1) return h[L20_NCRS - 1];
	return h[m] + (h[m + 1] - h[m]) * ((float)r * (1.0f / 6.0f));
}

/* Transmit diversity: an RE pair (a, b) as 4 soft bits (positive = bit 0), maximum-ratio weighted. */
static inline void l20_sfbc(cf ra, cf rb, cf h0a, cf h1a, cf h0b, cf h1b, float soft[4])
{
	cf x0 = conjf(h0a) * ra + h1b * conjf(rb);
	cf x1 = conjf(h0b) * rb - h1a * conjf(ra);

	soft[0] = crealf(x0);
	soft[1] = cimagf(x0);
	soft[2] = crealf(x1);
	soft[3] = cimagf(x1);
}

/* What lte20_control() leaves for lte20_pdsch() on the same capture. */
struct l20_control_state {
	cf h0[L20_NCRS_MAX], h1[L20_NCRS_MAX]; /* symbol 0, smoothed */
	int first0, first1;
#if CONFIG_LTE_PHY_ANY_CELL
	cf *h2, *h3; /* 4 ports (L20_NCRS_MAX each, lte20_init): symbol 1's, turned back to symbol 0's phase, smoothed */
	int first2, first3;
#endif
	int shift;
	int start;
	unsigned sf;
	bool valid;
	bool erased2; /* CFI 3 from a two-symbol capture: symbol 2's REGs read as erasures (soft bits 0) */
	cf rot[3]; /* turns symbols 0..2 back by the CFO (against symbol 0) */
};
extern float l20_cfo_hz; /* the downlink CFO (Hz) taken out per symbol; set by lte20_rx_capture() */
/* The phase the CFO adds from symbol 0 to symbol l, radians. */
static inline float l20_cfo_turn(int l)
{
	return l20_cfo_hz * (float)(l20_symbol_offset(l) - l20_symbol_offset(0)) * (float)(2.0 * M_PI / 30720000.0);
}
#if CONFIG_LTE_PHY_ANY_CELL /* the scanner is short of internal RAM: in lte20_init()'s memory */
extern struct l20_control_state *l20_cs_mem;
#define l20_cs (*l20_cs_mem)
#else
extern struct l20_control_state l20_cs;
#endif

/* HARQ soft combining: the time in subframes (sf_abs), and the age check freeing a held block 40 ms after its
 * failure. */
extern uint32_t l20_now;
void l20_harq_age(uint32_t now);

#endif /* LTE20_PRIV_H_ */
