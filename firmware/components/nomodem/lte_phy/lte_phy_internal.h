/* SPDX-License-Identifier: AGPL-3.0-or-later */
#ifndef ESP_SDR_LTE_PHY_INTERNAL_H
#define ESP_SDR_LTE_PHY_INTERNAL_H

#include <complex.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef float complex cplxf;

void fft1024_fwd(float *data);
void fft1024_fwd_sc16(int16_t *data);
/* Without the reordering: bin k lies at fft_bin(k); fft1024_tones() reads whole rows of them. */
void fft1024_rev_sc16(int16_t *data);
void fft2048_rev_sc16(int16_t *data);
extern const uint16_t fft_rev5[32];	/* 32 x the 5-bit reversal */
static inline unsigned fft_bin(unsigned k) { return fft_rev5[k & 31U] | (unsigned)fft_rev5[k >> 5] >> 5; }
/* The rms of a component a receiver aims at, at most, when it takes its scale from a part of the signal: another part may be some 10 dB louder, and its peaks
 * another 12, before int16 ends. */
#define FFT_LEVEL 1250.0f
void fft_sc16(int16_t *x, int n, const int16_t *w);	/* fft_sc16.S: no complex value of x may be larger than 16383 */
void fft_peak(const int16_t *x, int pairs, int16_t ends[16]);
void fft_scale(int16_t *x, int vectors, int factor, int sar);
void fft_halves(int16_t *x, int vectors);
void fft_order(int16_t *x, int n, int bits);
void fft_product(int16_t *x, const int16_t *y, int vectors, int sar);	/* x conj(y) >> sar */
void fft1024_tones(const int16_t *x, int16_t *out, int rows, const uint16_t rev5[32]);
void fft256_fwd_sc16(int16_t *data);

/* The arena is reused between stages; a mark releases temporary work. */
int pusch_arena_init(void);	/* once, from lte_phy_mem_init(); -ENOMEM */
int dl_rar_mem(void);	/* once: what the decoder keeps between calls; -ENOMEM */
void pusch_arena_reset(void);
void *pusch_arena_alloc(uint32_t bytes);
size_t pusch_arena_mark(void);
void pusch_arena_rewind(size_t mark);

struct pusch_workspace {
  uint8_t *data;
  size_t capacity, used;
};
/* Temporarily use a caller-owned, 16-byte-aligned scratch region. */
struct pusch_workspace pusch_arena_exchange(struct pusch_workspace workspace);

/* Banks beside the capture's to work in: NocSif's build has none. */
static inline uint32_t *phy_spare_bank(int bank, size_t *words) { (void)bank; *words = 0; return NULL; }

/* PHY worker (phy_worker.c). The radio task owns one job at a time and joins before touching its buffers. The
 * worker must run on the other core than the radio task: sdr_phy_worker_start() uses core 0; with the radio
 * elsewhere call sdr_phy_worker_start_on() first. 0 or -errno; _start_on: -EBUSY when running on another core. */
int sdr_phy_worker_start(void);
int sdr_phy_worker_start_on(int core);
void sdr_phy_worker_submit(void (*fn)(void *), void *arg);
bool sdr_phy_worker_submit_if_idle(void (*fn)(void *), void *arg);
void sdr_phy_worker_join(void);
bool sdr_phy_worker_try_join(void);

/* Uplink DFT precoding (ul_precode.c), M = 12 * PRB up to 96, PRB = 2^a 3^b 5^c (36.211 5.3.3 allows no other):
 * out = DFT_M(in) / sqrt(M); M interleaved float I/Q pairs, no aliasing. Returns 0, or -1 when M is unsupported. */
int ul_precode(const float *in, float *out, int m);

/* MSB-first bit reader of the RRC and MAC parsers (system_info.c, mac_pdu.c). */
struct rrc_bits {
	const uint8_t *bytes;
	size_t bits, pos;
	bool truncated;
};

static inline unsigned rrc_read(struct rrc_bits *in, unsigned count)
{
	if (count > in->bits - in->pos) {
		in->truncated = true;
		return 0;
	}
	unsigned value = 0;
	while (count--) {
		size_t bit = in->pos++;
		value = (value << 1) | ((in->bytes[bit / 8] >> (7 - bit % 8)) & 1U);
	}
	return value;
}

/* Viterbi add-compare-select on the vector unit (pie_vit.S; the host's C model in dl_rar.c). */
void pie_vit_core(int16_t *m, const int16_t *y, int steps, uint8_t *trace, const int16_t *sign, int16_t *tmp);
extern const int16_t pie_vit_sign[4][3][8];
/* Eight steps' decisions as it writes them -> a byte a state, bit t = step t. */
void pie_vit_pack(const uint32_t steps[8][16], uint32_t trace[16]);

#endif
