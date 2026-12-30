// SPDX-FileCopyrightText: Copyright (C) 2013-2026 Software Radio Systems Limited
// SPDX-License-Identifier: AGPL-3.0-or-later
/* What this project uses of srsRAN 4G's headers (https://github.com/srsran/srsRAN_4G, cc8f48a78464); the functions are in this
 * folder: sequence.c, zc_sequence.c, crc.c, cbsegm.c, tc_interl_lte.c, rm_turbo.c, ra.c, vecstub.c. */
#ifndef LTE_PHY_SRSRAN_H_
#define LTE_PHY_SRSRAN_H_
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define SRSRAN_SUCCESS 0
#define SRSRAN_ERROR -1
#define SRSRAN_ERROR_INVALID_INPUTS -2
#define SRSRAN_ERROR_OUT_OF_BOUNDS -5
typedef _Complex float cf_t;
#define SRSRAN_NRE 12
#define SRSRAN_CEIL(NUM, DEN) (((NUM) + ((DEN)-1)) / (DEN))

/* Its messages: the build answers "registered" and prints nothing (vecstub.c). */
typedef enum { LOG_LEVEL_INFO_S, LOG_LEVEL_DEBUG_S, LOG_LEVEL_ERROR_S } phy_logger_level_t;
int  get_srsran_verbose_level(void);
bool is_handler_registered(void);
void srsran_phy_log_print(phy_logger_level_t log_level, const char* format, ...);
#define INFO(_fmt, ...)                                                                                                \
  do {                                                                                                                 \
    if (get_srsran_verbose_level() >= 1 && !is_handler_registered()) {                                                 \
      fprintf(stdout, "[INFO]: " _fmt "\n", ##__VA_ARGS__);                                                            \
    } else {                                                                                                           \
      srsran_phy_log_print(LOG_LEVEL_INFO_S, _fmt, ##__VA_ARGS__);                                                     \
    }                                                                                                                  \
  } while (0)
#define ERROR(_fmt, ...)                                                                                               \
  do {                                                                                                                 \
    if (!is_handler_registered()) {                                                                                    \
      fprintf(stderr, "\e[31m%s:%d: " _fmt "\e[0m\n", __FILE__, __LINE__, ##__VA_ARGS__);                              \
    } else {                                                                                                           \
      srsran_phy_log_print(LOG_LEVEL_ERROR_S, _fmt, ##__VA_ARGS__);                                                    \
    }                                                                                                                  \
  } while (0)

/* Gold sequences (36.211 7.2). */
typedef struct {
  uint32_t x1;
  uint32_t x2;
} srsran_sequence_state_t;
void srsran_sequence_state_init(srsran_sequence_state_t* s, uint32_t seed);
void srsran_sequence_state_gen_f(srsran_sequence_state_t* s, float value, float* out, uint32_t length);
void srsran_sequence_state_apply_f(srsran_sequence_state_t* s, const float* in, float* out, uint32_t length);
void srsran_sequence_state_apply_bit(srsran_sequence_state_t* s, const uint8_t* in, uint8_t* out, uint32_t length);
void srsran_sequence_state_advance(srsran_sequence_state_t* s, uint32_t length);
void srsran_sequence_apply_bit(const uint8_t* in, uint8_t* out, uint32_t length, uint32_t seed);
void srsran_sequence_apply_packed(const uint8_t* in, uint8_t* out, uint32_t length, uint32_t seed);

/* Reference signal base sequences (36.211 5.5.1). */
#define SRSRAN_ZC_SEQUENCE_NOF_GROUPS 30
#define SRSRAN_ZC_SEQUENCE_NOF_BASE 2
int srsran_zc_sequence_generate_lte(uint32_t u, uint32_t v, float alpha, uint32_t nof_prb, cf_t* sequence);
int srsran_prime_lower_than(uint32_t n);

typedef struct {
  uint64_t table[256];
  int      polynom;
  int      order;
  uint64_t crcinit;
  uint64_t crcmask;
  uint64_t crchighbit;
  uint32_t srsran_crc_out;
} srsran_crc_t;
int      srsran_crc_init(srsran_crc_t* h, uint32_t srsran_crc_poly, int srsran_crc_order);
uint32_t srsran_crc_attach(srsran_crc_t* h, uint8_t* data, int len);
uint32_t srsran_crc_checksum(srsran_crc_t* h, uint8_t* data, int len);
uint32_t srsran_crc_checksum_byte(srsran_crc_t* h, const uint8_t* data, int len);

static inline void srsran_crc_checksum_put_byte(srsran_crc_t* h, uint8_t byte)
{
  uint64_t crc = h->crcinit;
  uint32_t idx;
  if (h->order > 8) {
    uint32_t ord = h->order - 8U;
    idx          = ((crc >> (ord)) & 0xffU) ^ byte;
  } else {
    // For CRC6 (order < 8)
    uint32_t ord = 8U - h->order;
    idx          = ((crc << (ord)) & 0xffU) ^ byte;
  }
  crc        = (crc << 8U) ^ h->table[idx];
  h->crcinit = crc;
}

static inline uint64_t srsran_crc_checksum_get(srsran_crc_t* h)
{
  return (h->crcinit & h->crcmask);
}

/* Code block segmentation (36.212 5.1.2). */
#define SRSRAN_NOF_TC_CB_SIZES 188
#define SRSRAN_TCOD_MAX_LEN_CB 6144
typedef struct {
  uint32_t F;      // Number of filler bits
  uint32_t C;      // Number of code blocks
  uint32_t K1;     // K+, the larger block size
  uint32_t K2;     // K-
  uint32_t K1_idx; // Their indices in the table of sizes
  uint32_t K2_idx;
  uint32_t C1;     // Number of blocks of each size
  uint32_t C2;
  uint32_t tbs;
  uint32_t L_tb;   // Number of CRC bits: block, code block
  uint32_t L_cb;
  uint32_t Z;
} srsran_cbsegm_t;
int srsran_cbsegm(srsran_cbsegm_t* s, uint32_t tbs);
int srsran_cbsegm_cbsize(uint32_t index);
int srsran_cbsegm_cbindex(uint32_t long_cb);

/* Turbo interleaver and rate matching (36.212 5.1.3.2.3, 5.1.4.1). */
typedef struct {
  uint16_t* forward;
  uint16_t* reverse;
  uint32_t  max_long_cb;
} srsran_tc_interl_t;
int srsran_tc_interl_LTE_gen(srsran_tc_interl_t* h, uint32_t long_cb);
int srsran_tc_interl_init(srsran_tc_interl_t* h, uint32_t max_long_cb);
#define SRSRAN_TX_NULL 100
int srsran_rm_turbo_tx(uint8_t* w_buff, uint32_t buff_len, uint8_t* input, uint32_t in_len, uint8_t* output, uint32_t out_len,
                       uint32_t rv_idx);

/* Modulation and block size of an MCS (36.213 7.1.7, 8.6). */
typedef enum { SRSRAN_MOD_BPSK = 0, SRSRAN_MOD_QPSK, SRSRAN_MOD_16QAM, SRSRAN_MOD_64QAM, SRSRAN_MOD_256QAM } srsran_mod_t;
#define SRSRAN_RA_NOF_TBS_IDX 34
int          srsran_ra_tbs_idx_from_mcs(uint32_t mcs, bool use_tbs_index_alt, bool is_ul);
srsran_mod_t srsran_ra_dl_mod_from_mcs(uint32_t mcs, bool use_tbs_index_alt);
int          srsran_ra_tbs_from_idx(uint32_t tbs_idx, uint32_t n_prb);

void     srsran_bit_unpack_vector(const uint8_t* packed, uint8_t* unpacked, int nof_bits);
uint32_t srsran_bit_pack(uint8_t** bits, int nof_bits);
void     srsran_bit_unpack(uint32_t value, uint8_t** bits, int nof_bits);

cf_t*     srsran_vec_cf_malloc(uint32_t size);
int16_t*  srsran_vec_i16_malloc(uint32_t nsamples);
uint16_t* srsran_vec_u16_malloc(uint32_t nsamples);
void      srsran_vec_sc_prod_fcc(const float* x, const cf_t h, cf_t* z, const uint32_t len);

#endif
