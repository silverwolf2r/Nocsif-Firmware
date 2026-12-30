// SPDX-FileCopyrightText: Copyright (C) 2013-2026 Software Radio Systems Limited
// SPDX-License-Identifier: AGPL-3.0-or-later

#include "srsran.h"

static void gen_crc_table(srsran_crc_t* h)
{
  uint32_t pad        = (h->order < 8) ? (8 - h->order) : 0;
  uint32_t ord        = h->order + pad - 8;
  uint32_t polynom    = h->polynom << pad;
  uint32_t crchighbit = h->crchighbit << pad;

  for (uint32_t i = 0; i < 256; i++) {
    uint64_t crc = ((uint64_t)i) << ord;
    for (uint32_t j = 0; j < 8; j++) {
      bool bit = crc & crchighbit;
      crc <<= 1U;
      if (bit) {
        crc ^= polynom;
      }
    }
    h->table[i] = (crc >> pad) & h->crcmask;
  }
}

static uint64_t reversecrcbit(uint32_t crc, int nbits, srsran_crc_t* h)
{
  uint64_t m, rmask = 0x1;

  for (m = 0; m < nbits; m++) {
    if ((rmask & crc) == 0x01)
      crc = (crc ^ h->polynom) >> 1;
    else
      crc = crc >> 1;
  }
  return (crc & h->crcmask);
}

int srsran_crc_init(srsran_crc_t* h, uint32_t crc_poly, int crc_order)
{
  h->polynom = crc_poly;
  h->order   = crc_order;
  h->crcinit = 0x00000000;

  h->crcmask    = ((((uint64_t)1 << (h->order - 1)) - 1) << 1) | 1;
  h->crchighbit = (uint64_t)1 << (h->order - 1);

  gen_crc_table(h);

  return 0;
}

uint32_t srsran_crc_checksum(srsran_crc_t* h, uint8_t* data, int len)
{
  int      i, k, len8, res8, a = 0;
  uint32_t crc = 0;
  uint8_t* pter;

  h->crcinit = 0;

  len8 = (len >> 3);
  res8 = (len - (len8 << 3));
  if (res8 > 0) {
    a = 1;
  }

  for (i = 0; i < len8 + a; i++) {
    pter = (uint8_t*)(data + 8 * i);
    uint8_t byte;
    if (i == len8) {
      byte = 0x00;
      for (k = 0; k < res8; k++) {
        byte |= ((uint8_t) * (pter + k)) << (7 - k);
      }
    } else {
      byte = (uint8_t)(srsran_bit_pack(&pter, 8) & 0xFF);
    }
    srsran_crc_checksum_put_byte(h, byte);
  }
  crc = (uint32_t)srsran_crc_checksum_get(h);

  if (a == 1) {
    crc = reversecrcbit(crc, 8 - res8, h);
  }

  return crc;
}

// len is multiple of 8
uint32_t srsran_crc_checksum_byte(srsran_crc_t* h, const uint8_t* data, int len)
{
  int      i;
  uint32_t crc = 0;

  h->crcinit = 0;

  for (i = 0; i < len / 8; i++) {
    srsran_crc_checksum_put_byte(h, data[i]);
  }
  crc = (uint32_t)srsran_crc_checksum_get(h);

  return crc;
}

/* Append order checksum bits; data must hold len + order bytes. */
uint32_t srsran_crc_attach(srsran_crc_t* h, uint8_t* data, int len)
{
  uint32_t checksum = srsran_crc_checksum(h, data, len);

  uint8_t* ptr = &data[len];
  srsran_bit_unpack(checksum, &ptr, h->order);
  return checksum;
}
