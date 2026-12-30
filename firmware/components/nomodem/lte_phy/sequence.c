// SPDX-FileCopyrightText: Copyright (C) 2013-2026 Software Radio Systems Limited
// SPDX-License-Identifier: AGPL-3.0-or-later

#include <stdbool.h>
#include "srsran.h"

#define SEQUENCE_SEED_LEN (31)

/* Nc (36.211 7.2) */
#define SEQUENCE_NC (1600)

/* Pseudo-random sequence generation, TS 36.211 7.2. */

/* Parallel x1/x2 bits per step (<= 28: 31 chips ahead, max register shift 3; whole bytes). */
#define SEQUENCE_PAR_BITS (24U)
#define SEQUENCE_MASK ((1U << SEQUENCE_PAR_BITS) - 1U)

static inline uint32_t sequence_gen_LTE_pr_memless_step_par_x1(uint32_t state)
{
  uint32_t f = state ^ (state >> 3U);

  f = ((f & SEQUENCE_MASK) << (SEQUENCE_SEED_LEN - SEQUENCE_PAR_BITS));

  state = (state >> SEQUENCE_PAR_BITS) ^ f;

  return state;
}

static inline uint32_t sequence_gen_LTE_pr_memless_step_x1(uint32_t state)
{
  uint32_t f = state ^ (state >> 3U);

  f = ((f & 1U) << (SEQUENCE_SEED_LEN - 1U));

  state = (state >> 1U) ^ f;

  return state;
}

static inline uint32_t sequence_gen_LTE_pr_memless_step_par_x2(uint32_t state)
{
  uint32_t f = state ^ (state >> 1U) ^ (state >> 2U) ^ (state >> 3U);

  f = ((f & SEQUENCE_MASK) << (SEQUENCE_SEED_LEN - SEQUENCE_PAR_BITS));

  state = (state >> SEQUENCE_PAR_BITS) ^ f;

  return state;
}

static inline uint32_t sequence_gen_LTE_pr_memless_step_x2(uint32_t state)
{
  uint32_t f = state ^ (state >> 1U) ^ (state >> 2U) ^ (state >> 3U);

  f = ((f & 1U) << (SEQUENCE_SEED_LEN - 1U));

  state = (state >> 1U) ^ f;

  return state;
}

/* x1 and x2 states after Nc shifts; by linearity an x2 is precomputed per seed bit. */
static uint32_t sequence_x1_init                    = 0;
static uint32_t sequence_x2_init[SEQUENCE_SEED_LEN] = {};

/* Called once from the lazy init instead of a GNU constructor. */
static void srsran_lte_pr_pregen()
{
  sequence_x1_init = 1;
  for (uint32_t n = 0; n < SEQUENCE_NC; n++) {
    sequence_x1_init = sequence_gen_LTE_pr_memless_step_x1(sequence_x1_init);
  }

  for (uint32_t i = 0; i < SEQUENCE_SEED_LEN; i++) {
    sequence_x2_init[i] = 1U << i;
    for (uint32_t n = 0; n < SEQUENCE_NC; n++) {
      sequence_x2_init[i] = sequence_gen_LTE_pr_memless_step_x2(sequence_x2_init[i]);
    }
  }
}

/* Lazy table init for every entry point (the DL code calls srsran_sequence_state_init() directly). */
static void pr_ensure_impl(void);
void esp_sdr_seq_pregen(void){ pr_ensure_impl(); }
static void pr_ensure(void){ pr_ensure_impl(); }
static void pr_ensure_impl(void)
{
  static bool done = false;
  if (!done) {
    srsran_lte_pr_pregen();
    done = true;
  }
}

static uint32_t sequence_get_x2_init(uint32_t seed)
{
  pr_ensure();
  uint32_t x2 = 0;

  for (uint32_t i = 0; i < SEQUENCE_SEED_LEN; i++) {
    if ((seed >> i) & 1U) {
      x2 ^= sequence_x2_init[i];
    }
  }

  return x2;
}

void srsran_sequence_state_init(srsran_sequence_state_t* s, uint32_t seed)
{
  s->x1 = (pr_ensure(), sequence_x1_init);
  s->x2 = sequence_get_x2_init(seed);
}

#define FLOAT_U32_XOR(DST, SRC, U32_MASK)                                                                              \
  do {                                                                                                                 \
    uint32_t temp_u32;                                                                                                 \
    memcpy(&temp_u32, &(SRC), 4);                                                                                      \
    temp_u32 ^= (U32_MASK);                                                                                            \
    memcpy(&(DST), &temp_u32, 4);                                                                                      \
  } while (false)

void srsran_sequence_state_gen_f(srsran_sequence_state_t* s, float value, float* out, uint32_t length)
{
  uint32_t i = 0;

  if (length >= SEQUENCE_PAR_BITS) {
    for (; i < length - (SEQUENCE_PAR_BITS - 1); i += SEQUENCE_PAR_BITS) {
      uint32_t c = (uint32_t)(s->x1 ^ s->x2);

      uint32_t j = 0;
      for (; j < SEQUENCE_PAR_BITS; j++) {
        FLOAT_U32_XOR(out[i + j], value, (c << (31U - j)) & 0x80000000);
      }

      s->x1 = sequence_gen_LTE_pr_memless_step_par_x1(s->x1);
      s->x2 = sequence_gen_LTE_pr_memless_step_par_x2(s->x2);
    }
  }

  for (; i < length; i++) {
    FLOAT_U32_XOR(out[i], value, (s->x1 ^ s->x2) << 31U);

    s->x1 = sequence_gen_LTE_pr_memless_step_x1(s->x1);
    s->x2 = sequence_gen_LTE_pr_memless_step_x2(s->x2);
  }
}

void srsran_sequence_state_apply_f(srsran_sequence_state_t* s, const float* in, float* out, uint32_t length)
{
  uint32_t i = 0;

  if (length >= SEQUENCE_PAR_BITS) {
    for (; i < length - (SEQUENCE_PAR_BITS - 1); i += SEQUENCE_PAR_BITS) {
      uint32_t c = (uint32_t)(s->x1 ^ s->x2);

      uint32_t j = 0;
      for (; j < SEQUENCE_PAR_BITS; j++) {
        FLOAT_U32_XOR(out[i + j], in[i + j], (c << (31U - j)) & 0x80000000);
      }

      s->x1 = sequence_gen_LTE_pr_memless_step_par_x1(s->x1);
      s->x2 = sequence_gen_LTE_pr_memless_step_par_x2(s->x2);
    }
  }

  for (; i < length; i++) {
    FLOAT_U32_XOR(out[i], in[i], (s->x1 ^ s->x2) << 31U);

    s->x1 = sequence_gen_LTE_pr_memless_step_x1(s->x1);
    s->x2 = sequence_gen_LTE_pr_memless_step_x2(s->x2);
  }
}

void srsran_sequence_state_advance(srsran_sequence_state_t* s, uint32_t length)
{
  uint32_t i = 0;
  if (length >= SEQUENCE_PAR_BITS) {
    for (; i < length - (SEQUENCE_PAR_BITS - 1); i += SEQUENCE_PAR_BITS) {
      s->x1 = sequence_gen_LTE_pr_memless_step_par_x1(s->x1);
      s->x2 = sequence_gen_LTE_pr_memless_step_par_x2(s->x2);
    }
  }

  for (; i < length; i++) {
    s->x1 = sequence_gen_LTE_pr_memless_step_x1(s->x1);
    s->x2 = sequence_gen_LTE_pr_memless_step_x2(s->x2);
  }
}

void srsran_sequence_state_apply_bit(srsran_sequence_state_t* s, const uint8_t* in, uint8_t* out, uint32_t length)
{
  uint32_t i = 0;

  if (length >= SEQUENCE_PAR_BITS) {
    for (; i < length - (SEQUENCE_PAR_BITS - 1); i += SEQUENCE_PAR_BITS) {
      uint32_t c = (uint32_t)(s->x1 ^ s->x2);

      uint32_t j = 0;
      for (; j < SEQUENCE_PAR_BITS; j++) {
        out[i + j] = in[i + j] ^ ((c >> j) & 1U);
      }

      s->x1 = sequence_gen_LTE_pr_memless_step_par_x1(s->x1);
      s->x2 = sequence_gen_LTE_pr_memless_step_par_x2(s->x2);
    }
  }

  for (; i < length; i++) {
    out[i] = in[i] ^ ((s->x1 ^ s->x2) & 1U);

    s->x1 = sequence_gen_LTE_pr_memless_step_x1(s->x1);
    s->x2 = sequence_gen_LTE_pr_memless_step_x2(s->x2);
  }
}

void srsran_sequence_apply_bit(const uint8_t* in, uint8_t* out, uint32_t length, uint32_t seed)
{
  srsran_sequence_state_t sequence_state = {};
  srsran_sequence_state_init(&sequence_state, seed);
  srsran_sequence_state_apply_bit(&sequence_state, in, out, length);
}

void srsran_sequence_apply_packed(const uint8_t* in, uint8_t* out, uint32_t length, uint32_t seed)
{
  uint32_t x1 = (pr_ensure(), sequence_x1_init);           // X1 initial state is fix
  uint32_t x2 = sequence_get_x2_init(seed); // loads x2 initial state

  /* The bits of a byte from the other end. */
#define REVERSE_4(n) (n), (n) + 128, (n) + 64, (n) + 192
#define REVERSE_16(n) REVERSE_4(n), REVERSE_4((n) + 32), REVERSE_4((n) + 16), REVERSE_4((n) + 48)
#define REVERSE_64(n) REVERSE_16(n), REVERSE_16((n) + 8), REVERSE_16((n) + 4), REVERSE_16((n) + 12)
  const uint8_t reverse_lut[256] = {REVERSE_64(0), REVERSE_64(2), REVERSE_64(1), REVERSE_64(3)};

  uint32_t i = 0;
  while (i < (length / 8 - (SEQUENCE_PAR_BITS - 1) / 8)) {
    uint32_t c = (uint32_t)(x1 ^ x2);

    for (uint32_t j = 0; j < SEQUENCE_PAR_BITS / 8; j++) {
      out[i] = in[i] ^ reverse_lut[c & 255U];
      c      = c >> 8U;
      i++;
    }

    x1 = sequence_gen_LTE_pr_memless_step_par_x1(x1);
    x2 = sequence_gen_LTE_pr_memless_step_par_x2(x2);
  }

  uint32_t c = (uint32_t)(x1 ^ x2);
  while (i < length / 8) {
    out[i] = in[i] ^ reverse_lut[c & 255U];
    c      = c >> 8U;
    i++;
  }

  uint32_t rem8 = length % 8;
  if (rem8 != 0) {
    out[i] = in[i] ^ reverse_lut[c & ((1U << rem8) - 1U) & 255U];
  }
}

// ---- Bit packing (srsRAN bit.c) ----
// SPDX-FileCopyrightText: Copyright (C) 2013-2026 Software Radio Systems Limited
// SPDX-License-Identifier: AGPL-3.0-or-later

void srsran_bit_unpack_vector(const uint8_t* packed, uint8_t* unpacked, int nof_bits)
{
  uint32_t i, nbytes;
  nbytes = nof_bits / 8;
  for (i = 0; i < nbytes; i++) {
    srsran_bit_unpack(packed[i], &unpacked, 8);
  }
  if (nof_bits % 8) {
    srsran_bit_unpack(packed[i] >> (8 - nof_bits % 8), &unpacked, nof_bits % 8);
  }
}

/* Unpack nof_bits LSBs of value in MSB order to *bits and advance *bits. */
void srsran_bit_unpack(uint32_t value, uint8_t** bits, int nof_bits)
{
  int i;

  for (i = 0; i < nof_bits; i++) {
    (*bits)[i] = (value >> (nof_bits - i - 1)) & 0x1;
  }
  *bits += nof_bits;
}

uint32_t srsran_bit_pack(uint8_t** bits, int nof_bits)
{
  int      i;
  uint32_t value = 0;

  for (i = 0; i < nof_bits; i++) {
    value |= (uint32_t)(*bits)[i] << (nof_bits - i - 1);
  }
  *bits += nof_bits;
  return value;
}
