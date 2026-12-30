/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* The control region of one 20 MHz subframe: CRS, PCFICH, PHICH, then the PDCCH search (formats 0/1A, and 2 in
 * the UE space) with tail-biting Viterbi; only candidates whose CCEs all carry power are decoded. */
#include <errno.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "sdr_os.h"

#include "srsran.h"

#include "esp_sdr/dl_decode.h"
#include "lte_phy_internal.h"
#include "lte20_priv.h"

enum {
	dci2_bits = 51,                   /* format 2 at 100 PRB, two ports */
	dci_max = dci2_bits + 16,
	coded_max = 3 * dci_max,          /* 201 */
	cce_bits = 72,
	max_cce = L20_PDCCH_BITS / cce_bits,
};

/* REG entries 12 nprb * symbol + k0. The PDCCH lists of CFI 1, 2, 3 share one buffer (at most 189, 486, 783 at 100 PRB). */
enum { regs1 = 200, regs2 = 500, regs3 = 800 };
static uint16_t phich_regs[50][3]; /* 25 groups at 100 PRB, Ng = 2; twice that in a TDD subframe with m_i = 2 */
#if CONFIG_LTE_PHY_ANY_CELL
struct lte_regs l20_regs = {.phich = phich_regs, .cap = regs3}; /* pdcch: lte20_cell_set() */
#else
static uint16_t pdcch_regs[regs1 + regs2 + regs3];
struct lte_regs l20_regs = {.phich = phich_regs, .pdcch = {pdcch_regs, pdcch_regs + regs1, pdcch_regs + regs1 + regs2},
			    .cap = regs3};
#endif
/* DCI 0/1A bits: 28 at 100 PRB, 27 at 75 (none of 36.212's ambiguous sizes). TDD: 3 more (HARQ process 4 bits, not
 * 3, and the 2-bit DAI; reserved for SI-RNTI but sent): 31 and 30, not ambiguous either. */
#define dci_bits (15 + L20_RIV_BITS + (l20_tdd ? 3 : 0))

bool l20_tdd;

#if CONFIG_LTE_PHY_ANY_CELL
static struct {
	int pci, phich_res;
	bool phich_ext;
} l20_cell_args;

int lte20_cell_set_tdd(bool tdd, int phich_m)
{
	if (l20_regs.pdcch[0] == NULL || (!tdd && phich_m != 1)) return -EINVAL;
	if (lte_regs_make_m(l20_cell_args.pci, l20_nprb, l20_cell_args.phich_res, l20_cell_args.phich_ext, phich_m,
			    &l20_regs) != 0)
		return -EINVAL;
	l20_tdd = tdd;
	return 0;
}

int lte20_cell_set(int pci, int ports, int phich_res, bool phich_ext, int nprb)
{
	l20_tdd = false;
	if (nprb != 75 && nprb != 100) return -ENOTSUP;
	const int ret = lte20_init(); /* the bin map follows the width */

	if (ret != 0) return ret;
	if (l20_regs.pdcch[0] == NULL) {
		uint16_t *const r = l20_alloc((regs1 + regs2 + regs3) * sizeof(*r));

		if (r == NULL) return -ENOMEM;
		l20_regs.pdcch[0] = r, l20_regs.pdcch[1] = r + regs1, l20_regs.pdcch[2] = r + regs1 + regs2;
	}
	l20_regs.ports = (uint8_t)ports;
	if (lte_regs_make(pci, nprb, phich_res, phich_ext, &l20_regs) != 0) return -EINVAL;
	l20_cell_args.pci = pci, l20_cell_args.phich_res = phich_res, l20_cell_args.phich_ext = phich_ext;
	l20_nprb = nprb;
	l20_bins();
	lte20_carrier.pci = (uint16_t)pci;
	return 0;
}
#endif

/* REs of a REG */

/* The 4 data REs of the REG at table entry reg (symbol * 1200 + k0); symbol 0 (and 1 with 4 ports) skips its two
 * CRS REs. */
static inline int reg_res(unsigned reg, int k[4])
{
	const int symbol = (int)(reg / L20_NSC), k0 = (int)(reg % L20_NSC);

	if (symbol == 0 || (L20_FOUR && symbol == 1)) {
		int n = 0;

		for (int j = 0; j < 6; j++) {
			if ((k0 + j) % 3 != L20_VSHIFT % 3) k[n++] = k0 + j;
		}
	} else {
		for (int j = 0; j < 4; j++) k[j] = k0 + j;
	}
	return symbol;
}

static void reg_soft(const struct l20_control_state *cs, unsigned reg, float soft[8])
{
	int k[4];
	const int symbol = reg_res(reg, k);
	const int16_t *buf = l20.fft[symbol];

	if (symbol == 2 && cs->erased2) {
		memset(soft, 0, 8 * sizeof(float));
		return;
	}
	const cf rot = conjf(cs->rot[symbol]); /* on the channel instead of the two REs */

	for (int p = 0; p < 2; p++) {
		const int a = k[2 * p], b = k[2 * p + 1];
		cf h0 = l20_h(cs->h0, cs->first0, a) * rot, h1 = l20_h(cs->h1, cs->first1, a) * rot;

#if CONFIG_LTE_PHY_ANY_CELL
		/* 4 ports, SFBC-FSTD (36.211 6.3.4.3): the first pair on ports 0/2, the second on 1/3. */
		if (L20_FOUR) {
			if (p == 0) h1 = l20_h(cs->h2, cs->first2, a) * rot;
			else h0 = h1, h1 = l20_h(cs->h3, cs->first3, a) * rot;
		}
#endif
		l20_sfbc(l20_at(buf, a), l20_at(buf, b), h0, h1, h0, h1, soft + 4 * p);
	}
}

/* PCFICH */

static int pcfich(const struct l20_control_state *cs, unsigned sf, float *quality)
{
	/* 36.212 5.3.4: the 32-bit code words of CFI 1, 2, 3. */
	static const uint32_t code[3] = {0x6DB6DB6DU, 0xB6DB6DB6U, 0xDB6DB6DBU};
	float soft[32], scramble[32], total = 0, best = 0;
	srsran_sequence_state_t state;
	int cfi = 0;

	for (int r = 0; r < 4; r++) reg_soft(cs, l20_regs.pcfich[r], soft + 8 * r);
	srsran_sequence_state_init(&state, ((sf + 1U) * (2U * LTE20_PCI + 1U) << 9) + LTE20_PCI);
	srsran_sequence_state_gen_f(&state, 1.0f, scramble, 32);
	for (int i = 0; i < 32; i++) {
		soft[i] *= scramble[i];
		total += fabsf(soft[i]);
	}
	for (int c = 0; c < 3; c++) {
		float sum = 0;

		for (int i = 0; i < 32; i++) sum += (code[c] >> (31 - i)) & 1U ? -soft[i] : soft[i];
		if (sum > best) {
			best = sum;
			cfi = c + 1;
		}
	}
	*quality = total > 0.0f ? best / total : 0.0f;
	return cfi;
}

/* PHICH */

static int phich(const struct l20_control_state *cs, unsigned sf, unsigned prb, unsigned dmrs)
{
	/* 36.211 6.9: group and sequence from the PUSCH's lowest PRB and DMRS shift (FDD). */
	if (l20_regs.phich_groups == 0) return -1; /* a TDD subframe without PHICH (m_i = 0) */
	const unsigned groups = l20_regs.phich_groups, group = (prb + dmrs) % groups;
	const unsigned seq = (prb / groups + dmrs) % 8U;
	static const int8_t walsh[4][4] = {{1, 1, 1, 1}, {1, -1, 1, -1}, {1, 1, -1, -1}, {1, -1, -1, 1}};
	float soft[24], scramble[12], sum = 0;
	srsran_sequence_state_t state;

	for (int r = 0; r < 3; r++) reg_soft(cs, l20_regs.phich[group][r], soft + 8 * r);
	srsran_sequence_state_init(&state, ((sf + 1U) * (2U * LTE20_PCI + 1U) << 9) + LTE20_PCI);
	srsran_sequence_state_gen_f(&state, 1.0f, scramble, 12);
	/* Symbol i = z * w[i % 4] * (1 - 2 c[i]); z = (1 + j) (ACK: -(1 + j)); sequences 4..7 carry j w. */
	for (int i = 0; i < 12; i++) {
		const float re = soft[2 * i], im = soft[2 * i + 1];
		const float w = (float)walsh[seq % 4U][i % 4] * scramble[i];
		/* The projection on (1 + j) w, or on j (1 + j) w = (-1 + j) w. */
		sum += (seq < 4U ? re + im : im - re) * w;
	}
	/* HI 1 (ACK) is sent as bits 111: BPSK -1. */
	return sum < 0.0f ? 1 : 0;
}

/* Rate matching of the tail-biting code (36.212 5.1.4.2) */

/* order[i]: the decoder input index (3 position + stream) of the i-th transmitted bit, i < 3 d. */
static void rate_order(int d, uint8_t *order)
{
	static const uint8_t perm[32] = {1, 17, 9, 25, 5, 21, 13, 29, 3, 19, 11, 27, 7, 23, 15, 31,
					 0, 16, 8, 24, 4, 20, 12, 28, 2, 18, 10, 26, 6, 22, 14, 30};
	const int rows = (d + 31) / 32, dummy = rows * 32 - d;
	int n = 0;

	for (int s = 0; s < 3; s++) {
		for (int c = 0; c < 32; c++) {
			for (int r = 0; r < rows; r++) {
				const int at = r * 32 + perm[c] - dummy;

				if (at >= 0) order[n++] = (uint8_t)(3 * at + s);
			}
		}
	}
}

/* Tail-biting Viterbi: rate 1/3, constraint length 7, generators 133, 171, 165 */

static uint8_t vit_out[64]; /* the 3 coded bits of (state, input 0); input 1 flips all three */

static void vit_init(void)
{
	static const uint8_t gen[3] = {0133, 0171, 0165};

	if (vit_out[1] != 0) return;
	for (unsigned s = 0; s < 64; s++) {
		unsigned out = 0;

		for (int g = 0; g < 3; g++) out = (out << 1) | (unsigned)__builtin_parity(s & gen[g]);
		vit_out[s] = (uint8_t)out;
	}
}

/* The longest word (format 2, 67 bits) runs one more step at the end: the kernel takes even counts. */
enum { vit_wrap = 24, vit_steps = dci_max + 2 * vit_wrap + 1 };
_Static_assert(vit_steps * 64 <= L20_TRACE_BYTES && vit_steps % 2 == 0, "trace memory");

/* soft[3 d]: positive = bit 0, within +-250. The circular code is decoded over its last vit_wrap bits, all of
 * it, and its first vit_wrap again; the middle is kept. */
static __attribute__((noinline)) void viterbi(const int16_t *soft, int d, uint8_t *bits, uint8_t *trace)
{
	int16_t metric[64] __attribute__((aligned(16))) = {0};
	int16_t tmp[96] __attribute__((aligned(16)));
	int16_t y[3 * vit_steps];
	const int steps = d + 2 * vit_wrap + (d & 1);

	vit_init();
	for (int step = 0, at = d - vit_wrap; step < steps; step++) {
		memcpy(y + 3 * step, soft + 3 * at, 3 * sizeof(int16_t));
		if (++at == d) at = 0;
	}
	for (int done = 0; done < steps;) {
		const int n = MIN(16, steps - done);

		pie_vit_core(metric, y + 3 * done, n, trace + 64 * done, pie_vit_sign[0][0], tmp);
		done += n;
		const int16_t base = metric[0];

		for (int n2 = 0; n2 < 64; n2++) metric[n2] = (int16_t)(metric[n2] - base);
	}
	unsigned state = 0;

	for (unsigned n = 1; n < 64; n++) {
		if (metric[n] > metric[state]) state = n;
	}
	for (int step = steps - 1; step >= vit_wrap; step--) {
		const unsigned j = state & 31U;

		if (step < vit_wrap + d) bits[step - vit_wrap] = (uint8_t)(state >> 5);
		state = (j << 1) | (trace[64 * step + (j >> 4) * 32 + (state >> 5) * 16 + (j & 15U)] & 1U);
	}
}

static void tbcc_encode(const uint8_t *bits, int d, uint8_t *coded)
{
	unsigned state = 0;

	vit_init();
	for (int i = d - 6; i < d; i++) state = (state >> 1) | ((unsigned)bits[i] << 5);
	for (int i = 0; i < d; i++) {
		const unsigned c = (vit_out[state] & 7U) ^ (bits[i] ? 7U : 0U);

		coded[3 * i] = (uint8_t)(c >> 2);
		coded[3 * i + 1] = (uint8_t)((c >> 1) & 1U);
		coded[3 * i + 2] = (uint8_t)(c & 1U);
		state = (state >> 1) | ((unsigned)bits[i] << 5);
	}
}

static unsigned crc16(const uint8_t *bits, int n)
{
	unsigned crc = 0;

	for (int i = 0; i < n; i++) crc = ((crc << 1) ^ ((((crc >> 15) ^ bits[i]) & 1U) ? 0x1021U : 0U)) & 0xffffU;
	return crc;
}

static unsigned field(const uint8_t *bits, int n)
{
	unsigned v = 0;

	for (int i = 0; i < n; i++) v = (v << 1) | bits[i];
	return v;
}

/* The search */

struct search {
	const struct l20_control_state *cs;
	const uint16_t *regs;
	int ncce;
	uint8_t have[max_cce];           /* 1: soft bits gathered */
	float energy[max_cce];
	int8_t (*soft)[cce_bits];        /* per CCE, descrambled; a full-power bit is about 24 */
	const uint8_t *scramble;         /* the PDCCH scrambling sequence, packed, first bit = MSB */
	float scale, floor;
	uint8_t order[2][coded_max];     /* formats 0/1A, format 2 */
};

static void cce_gather(struct search *s, int cce)
{
	float soft[cce_bits], e = 0;
	const int c0 = cce * cce_bits;
	int present = 9;

	for (int r = 0; r < 9; r++) {
		const unsigned reg = s->regs[cce * 9 + r];

		reg_soft(s->cs, reg, soft + 8 * r);
		present -= s->cs->erased2 && reg / L20_NSC == 2U;
	}
	for (int i = 0; i < cce_bits; i++) {
		const float v = soft[i] * s->scale;

		e += fabsf(v);
		const int at = c0 + i;

		s->soft[cce][i] = (int8_t)CLAMP((s->scramble[at >> 3] >> (7 - (at & 7))) & 1U ? -v : v, -100.0f, 100.0f);
	}
	/* The mean over received REGs (an erased REG says nothing about the CCE's power). */
	s->energy[cce] = present > 0 ? e / (float)(8 * present) : 0.0f;
	s->have[cce] = 1;
}

/* Does the candidate carry power? Gathers its CCEs' soft bits (this core only). */
static bool powered(struct search *s, int cce, int level)
{
	if (cce + level > s->ncce) return false;
	for (int c = cce; c < cce + level; c++) {
		if (!s->have[c]) cce_gather(s, c);
		if (s->energy[c] < s->floor) return false;
	}
	return true;
}

/* Decode a powered candidate as nbits + 16 (either core): true with bits[] and *rnti = the CRC mask. */
static bool decode(const struct search *s, int cce, int level, int nbits, uint8_t bits[dci_max], uint16_t *rnti,
		   uint8_t *trace)
{
	int16_t acc[coded_max] = {0};
	uint8_t coded[coded_max];
	const uint8_t *order = s->order[nbits != dci_bits];
	const int d = nbits + 16, e = level * cce_bits, coded_bits = 3 * d;
	int32_t agree = 0, total = 0;

	for (int k = 0, at = 0; k < e; k++) {
		acc[order[at]] = (int16_t)(acc[order[at]] + s->soft[cce + k / cce_bits][k % cce_bits]);
		if (++at == coded_bits) at = 0;
	}
	if (level == 8) {
		for (int i = 0; i < coded_bits; i++) acc[i] = (int16_t)(acc[i] / 2);
	}
	viterbi(acc, d, bits, trace);
	tbcc_encode(bits, d, coded);
	for (int i = 0; i < coded_bits; i++) {
		agree += coded[i] ? -acc[i] : acc[i];
		total += acc[i] < 0 ? -acc[i] : acc[i];
	}
	if (total == 0 || agree * 10 < total * 6) return false;
	*rnti = (uint16_t)(crc16(bits, nbits) ^ field(bits + nbits, 16));
	return true;
}

static bool common_rnti(uint16_t rnti)
{
	return rnti == 0xffffU || rnti == 0xfffeU || (rnti >= 1U && rnti <= 10U);
}

extern int srsran_ra_tbs_from_idx(uint32_t tbs_idx, uint32_t n_prb);
extern int srsran_ra_tbs_idx_from_mcs(uint32_t mcs, bool use_tbs_index_alt, bool is_ul);

/* Localized type 2 RIV at the cell's width. */
static void prb_set(struct lte20_dl_grant *g, unsigned prb)
{
	if (prb < (unsigned)L20_NPRB) g->prb[prb / 32U] |= 1U << (prb % 32U);
}

static bool prb_done(struct lte20_dl_grant *g)
{
	unsigned n = 0;

	for (unsigned p = (unsigned)L20_NPRB; p-- > 0;) {
		if (g->prb[p / 32U] & (1U << (p % 32U))) {
			g->rb_start = (uint8_t)p;
			n++;
		}
	}
	g->nprb = (uint8_t)n;
	return n > 0;
}

/* Modulation and block size of a C-RNTI block (36.213 7.1.7): false for a reserved combination. */
static bool mcs_tbs(struct lte20_dl_grant *g)
{
	g->modulation = g->mcs <= 9U || g->mcs == 29U ? 2 : (g->mcs <= 16U || g->mcs == 30U ? 4 : 6);
	g->tbs = 0;
	if (g->mcs <= 28U) {
		const int idx = srsran_ra_tbs_idx_from_mcs(g->mcs, false, false);
		const int tbs = idx >= 0 ? srsran_ra_tbs_from_idx((uint32_t)idx, g->nprb) : -1;

		if (tbs <= 0 || tbs > 0xffff) return false;
		g->tbs = (uint16_t)tbs;
	}
	return true;
}

/* 36.212 5.3.3.1.3: a PDCCH order (format 1A, localized, RIV all ones): preamble index 6, PRACH mask index 4. */
static bool parse_order(const uint8_t *b, struct lte20_control *out)
{
	if (b[0] != 1U || b[1] != 0U || field(b + 2, L20_RIV_BITS) != (1U << L20_RIV_BITS) - 1U) return false;
	out->order = true;
	return true;
}

/* 36.212 5.3.3.1.3 at the cell's width (75 or 100 PRB). TDD: the HARQ process has 4 bits (r below moves NDI, RV and
 * TPC one on) and the DAI follows the TPC. */
static bool parse_1a(const uint8_t *b, uint16_t rnti, struct lte20_dl_grant *g)
{
	uint32_t start, len;
	const int t = l20_tdd ? 1 : 0, r = L20_RIV_BITS + t;

	if (b[0] != 1U || b[1] != 0U) {
		return false; /* format 0, or distributed */
	}
	memset(g, 0, sizeof(*g));
	if (riv_to_rb(field(b + 2, L20_RIV_BITS), (uint32_t)L20_NPRB, &start, &len)) return false;
	for (unsigned p = start; p < start + len; p++) prb_set(g, p);
	(void)prb_done(g);
	g->rnti = rnti;
	g->mcs = (uint8_t)field(b + 2 + L20_RIV_BITS, 5);
	g->harq = (uint8_t)field(b + 7 + L20_RIV_BITS, 3 + t);
	g->ndi = b[10 + r];
	g->rv = (uint8_t)field(b + 11 + r, 2);
	if (common_rnti(rnti)) {
		/* QPSK; TBS column 2 or 3 by the TPC field's last bit; I_TBS is the MCS. */
		const int tbs = g->mcs <= 26U ? srsran_ra_tbs_from_idx(g->mcs, b[14 + r] ? 3 : 2) : -1;

		g->modulation = 2;
		if (tbs <= 0) return false;
		g->tbs = (uint16_t)tbs;
		return true;
	}
	return mcs_tbs(g);
}

/* 36.212 5.3.3.1.5 at 100 PRB, FDD, two ports: header, 25 allocation bits, TPC 2, HARQ 3, swap, 2 x (MCS 5, NDI,
 * RV 2), precoding 3. */
uint8_t lte20_pmi_seen, lte20_pmi_sent;

static bool parse_2(const uint8_t *b, uint16_t rnti, struct lte20_dl_grant *g)
{
	enum { P = 4, groups = LTE20_NPRB / P, type1_bits = groups - 3 };
	const bool on[2] = {!(field(b + 32, 5) == 0U && field(b + 38, 2) == 1U),
			    !(field(b + 40, 5) == 0U && field(b + 46, 2) == 1U)};
	const int tb = on[0] ? 0 : 1;

	memset(g, 0, sizeof(*g));
	if (b[0] == 0U) {
		for (unsigned i = 0; i < groups; i++) {
			for (unsigned j = 0; b[1 + i] && j < P; j++) prb_set(g, i * P + j);
		}
	} else {
		/* 36.213 7.1.6.2: subset p holds every P-th group; the shift moves the 22-bit window to its end. */
		const unsigned p = field(b + 1, 2);
		const unsigned subset = p == 0U ? 28U : 24U; /* PRBs of the subset at 100 PRB */
		const unsigned shift = b[3] ? subset - type1_bits : 0U;

		for (unsigned i = 0; i < type1_bits; i++) {
			if (b[4 + i]) prb_set(g, ((i + shift) / P) * P * P + p * P + (i + shift) % P);
		}
	}
	if (!prb_done(g) || (!on[0] && !on[1])) return false;
	g->rnti = rnti;
	g->harq = (uint8_t)field(b + 28, 3);
	g->mcs = (uint8_t)field(b + 32 + 8 * tb, 5);
	g->ndi = b[37 + 8 * tb];
	g->rv = (uint8_t)field(b + 38 + 8 * tb, 2);
	g->precoding = (uint8_t)field(b + 48, 3);
	if (g->precoding == 5U) g->precoding = (uint8_t)(1U + lte20_pmi_sent);
	if (g->precoding >= 1U && g->precoding <= 4U) lte20_pmi_seen = (uint8_t)(g->precoding - 1U);
	g->unsupported = (on[0] && on[1]) || g->precoding > 4U;
	return mcs_tbs(g);
}

/* 36.212 5.3.3.1.1. */
static bool parse_0(const uint8_t *b, struct lte20_ul_grant *g)
{
	if (b[0] != 0U) return false;
	memset(g, 0, sizeof(*g));
	g->hopping = b[1];
	uint32_t rb, nprb;
	if (riv_to_rb(field(b + 2, 13), LTE20_NPRB, &rb, &nprb)) return false;
	g->rb_start = (uint8_t)rb;
	g->nprb = (uint8_t)nprb;
	g->mcs = (uint8_t)field(b + 15, 5);
	g->ndi = b[20];
	g->dmrs = (uint8_t)field(b + 23, 3);
	g->cqi = b[26];
	return true;
}

struct dci2_job {
	const struct search *s;
	uint8_t *trace;
	int cce, level;
	bool busy, ok;
	uint16_t rnti;
	uint8_t bits[dci_max];
};

static void dci2_run(void *arg)
{
	struct dci2_job *j = arg;

	j->ok = decode(j->s, j->cce, j->level, dci2_bits, j->bits, &j->rnti, j->trace);
}

static void dci2_take(struct dci2_job *j, const struct lte20_request *req, struct lte20_control *out)
{
	if (!j->busy) return;
	l20_job_wait();
	j->busy = false;
	if (j->ok && j->rnti == req->rnti && !out->dl_found) out->dl_found = parse_2(j->bits, j->rnti, &out->dl);
}

int lte20_control(const struct esp_sdr_rx_span *span, int start, unsigned sf,
		  const struct lte20_request *req, struct lte20_control *out)
{
	struct l20_control_state *cs = &l20_cs;
	int ret = lte20_init();

	memset(out, 0, sizeof(*out));
	out->phich = -1;
	cs->valid = false;
	if (ret != 0 || sf > 9U || req == NULL) return ret != 0 ? ret : -EINVAL;
	cs->shift = l20_shift(span, start);
	cs->start = start;
	cs->sf = sf;
	cs->erased2 = false;
	for (int l = 0; l < 3; l++) cs->rot[l] = cexpf(-I * l20_cfo_turn(l));
	/* Symbol 0's FFT on the other core while this one resamples symbol 1, then symbol 1's FFT during CRS/PCFICH. */
	const bool both = (req->want & (LTE20_WANT_DL | LTE20_WANT_UL)) != 0U;
	bool have1 = false, joined1 = false; /* symbol 1 resampled; its FFT already waited for */

	if (!l20_resample(span, start, 0, cs->shift, l20.fft[0])) return -ENODATA;
	l20_fft_start(l20.fft[0]);
	if (both) have1 = l20_resample(span, start, 1, cs->shift, l20.fft[1]);
	l20_job_wait();
	if (have1) l20_fft_start(l20.fft[1]);
	l20_crs(l20.fft[0], 2U * sf, 0, 0, cs->h0, &cs->first0);
	l20_crs(l20.fft[0], 2U * sf, 0, 1, cs->h1, &cs->first1);
	{
		/* SNR from neighbouring pilots, the mean phase step (timing) taken out. */
		cf turn = 0;
		float sig = 0, noise = 0;

		for (int m = 0; m + 1 < L20_NCRS; m++) turn += cs->h0[m + 1] * conjf(cs->h0[m]);
		turn = cabsf(turn) > 0.0f ? conjf(turn) / cabsf(turn) : 1.0f;
		for (int m = 0; m + 1 < L20_NCRS; m++) {
			const cf dlt = cs->h0[m + 1] * turn - cs->h0[m];

			noise += crealf(dlt * conjf(dlt)) * 0.5f;
			sig += crealf(cs->h0[m] * conjf(cs->h0[m]));
		}
		out->snr_db = sig > noise && noise > 0.0f ? 10.0f * log10f((sig - noise) / noise) : 0.0f;
	}
	l20_crs_smooth(cs->h0);
	l20_crs_smooth(cs->h1);
#if CONFIG_LTE_PHY_ANY_CELL
	if (L20_FOUR) { /* ports 2 and 3 from symbol 1, before the PCFICH that also uses them */
		if (!have1) return -ENODATA;
		l20_job_wait();
		l20_crs(l20.fft[1], 2U * sf, 1, 2, cs->h2, &cs->first2);
		l20_crs(l20.fft[1], 2U * sf, 1, 3, cs->h3, &cs->first3);
		for (int m = 0; m < L20_NCRS; m++) cs->h2[m] *= cs->rot[1], cs->h3[m] *= cs->rot[1];
		l20_crs_smooth(cs->h2);
		l20_crs_smooth(cs->h3);
		joined1 = true;
		have1 = true;
	}
#endif

	const int cfi = pcfich(cs, sf, &out->pcfich_quality);

	if (cfi == 0 || out->pcfich_quality < 0.3f) {
		if (have1 && !joined1) l20_job_wait();
		return -EIO;
	}
	out->cfi = (uint8_t)cfi;
	cs->valid = true;
	if (req->want & LTE20_WANT_PHICH) {
		out->phich = (int8_t)phich(cs, sf, req->phich_prb, req->phich_dmrs);
	}
	if (!both) return 0;
	/* CFI 3 in a two-symbol capture: symbol 2's REGs are erasures (most candidates of 2+ CCEs survive).
	 * Symbol 2 is resampled while symbol 1's FFT runs on the other core. */
	const bool have2 = cfi == 3 && l20_resample(span, start, 2, cs->shift, l20.fft[2]);

	cs->erased2 = cfi == 3 && !have2;
	if (have1 && !joined1) l20_job_wait();
	if (cfi >= 2 && !have1) return -ENODATA;
	if (have2) l20_fft_start(l20.fft[2]);

	/* The search; soft bits (6 KB) and scrambling sequence in lte20_init's memory. */
	struct search search, *s = &search;
	/* At most max_cce (87: CFI 3 at Ng 1/6). A TDD subframe without PHICH (m_i = 0) has 88 at CFI 3; the last one is
	 * left out, outside the common space (CCEs 0-15) that SIB1 uses. */
	const int ncce = MIN(l20_regs.nregs[cfi - 1] / 9, max_cce);

	memset(s, 0, sizeof(*s));
	s->cs = cs;
	s->regs = l20_regs.pdcch[cfi - 1];
	s->ncce = ncce;
	s->soft = (int8_t (*)[cce_bits])l20.soft;
	s->scramble = l20.scramble;
	memset(l20.scramble, 0, (size_t)ncce * cce_bits / 8U);
	srsran_sequence_apply_packed(l20.scramble, l20.scramble, (uint32_t)(ncce * cce_bits), (sf << 9) + LTE20_PCI);
	{
		float p = 0;

		for (int m = 0; m < L20_NCRS; m += 4) {
			p += crealf(cs->h0[m] * conjf(cs->h0[m])) + crealf(cs->h1[m] * conjf(cs->h1[m]));
		}
		p /= (float)(L20_NCRS / 4);
		s->scale = p > 0.0f ? 64.0f / p : 1.0f;
		s->floor = 6.0f; /* a full-power bit is about 24 */
	}
	rate_order(dci_bits + 16, s->order[0]);
	rate_order(dci2_bits + 16, s->order[1]);
	if (have2) l20_job_wait();

	/* Candidates: common space, then the C-RNTI UE space (36.213 9.1.1). */
	struct { uint8_t cce, level; bool ue; } list[6 + 22] = {0};
	int n = 0;
	const bool common_only = common_rnti(req->rnti);
	const bool want_dl = (req->want & LTE20_WANT_DL) != 0U, want_ul = (req->want & LTE20_WANT_UL) != 0U;

	/* LTE20_WANT_FAST: UE space first, widest first (a wide DCI's start also decodes as a narrower one). */
	const bool fast = (req->want & LTE20_WANT_FAST) != 0U && !common_only;

	for (int pass = 0; pass < 2; pass++) {
		if ((pass == 0) != fast) {
			for (int c = 0; c + 4 <= MIN(16, ncce); c += 4) {
				list[n].cce = (uint8_t)c;
				list[n++].level = 4;
			}
			for (int c = 0; c + 8 <= MIN(16, ncce); c += 8) {
				list[n].cce = (uint8_t)c;
				list[n++].level = 8;
			}
		} else if (!common_only) {
			uint32_t y = req->rnti;

			for (unsigned k = 0; k <= sf; k++) y = (39827U * y) % 65537U;
			for (int i = 0; i < 4; i++) {
				const int level = fast ? 8 >> i : 1 << i, m_count = level <= 2 ? 6 : 2, positions = ncce / level;

				for (int m = 0; m < m_count && positions > 0; m++) {
					list[n].cce = (uint8_t)(level * (int)((y + (uint32_t)m) % (uint32_t)positions));
					list[n].ue = true;
					list[n++].level = (uint8_t)level;
				}
			}
		}
	}
	/* Format 2 decodes run on the other core (own Viterbi memory) while this core does the rest; one in flight. */
	struct dci2_job job = {.s = s};
	const size_t mark = pusch_arena_mark();

	job.trace = pusch_arena_alloc(L20_TRACE_BYTES); /* NULL (no arena): format 2 decoded here, after 0/1A */
	for (int i = 0; i < n && !(out->dl_found >= want_dl && out->ul_found >= want_ul); i++) {
		uint8_t bits[dci_max];
		uint16_t rnti;

		if (!powered(s, list[i].cce, list[i].level)) continue;
		const bool two = list[i].ue && want_dl && !out->dl_found;

		if (two && job.trace != NULL) {
			dci2_take(&job, req, out);
			if (!out->dl_found) {
				job.cce = list[i].cce;
				job.level = list[i].level;
				job.busy = true;
				l20_job_start(dci2_run, &job);
			}
		}
		/* Formats 0 and 1A share a size; format 2 is UE space only. */
		if (decode(s, list[i].cce, list[i].level, dci_bits, bits, &rnti, l20.trace)) {
			if (rnti == req->rnti && want_dl && !common_only && parse_order(bits, out)) {
			} else if (rnti == req->rnti && want_dl && !out->dl_found &&
				   parse_1a(bits, rnti, &out->dl)) {
				out->dl_found = true;
			} else if (rnti == req->rnti && want_ul && !out->ul_found && !common_only &&
				   parse_0(bits, &out->ul)) {
				out->ul_found = true;
			}
		}
		if (two && job.trace == NULL && !out->dl_found &&
		    decode(s, list[i].cce, list[i].level, dci2_bits, bits, &rnti, l20.trace)) {
			if (rnti == req->rnti && parse_2(bits, rnti, &out->dl)) {
				out->dl_found = true;
			}
		}
	}
	dci2_take(&job, req, out);
	pusch_arena_rewind(mark);
	return 0;
}
