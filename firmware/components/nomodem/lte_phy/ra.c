// SPDX-FileCopyrightText: Copyright (C) 2013-2026 Software Radio Systems Limited
// SPDX-License-Identifier: AGPL-3.0-or-later

#include "srsran.h"
#include <strings.h>

#include "tbs_tables.h"

/* TS 36.213 tables 7.1.7.1-1 and 8.6.1-1. use_tbs_index_alt (table 7.1.7.1-1A, 256QAM): not built. */
int srsran_ra_tbs_idx_from_mcs(uint32_t mcs, bool use_tbs_index_alt, bool is_ul)
{
  if (use_tbs_index_alt || mcs >= 29) return SRSRAN_ERROR;
  return is_ul ? ul_mcs_tbs_idx_table[mcs] : dl_mcs_tbs_idx_table[mcs];
}

srsran_mod_t srsran_ra_dl_mod_from_mcs(uint32_t mcs, bool use_tbs_index_alt)
{
  (void)use_tbs_index_alt;
  return mcs < 10 || mcs == 29 ? SRSRAN_MOD_QPSK : mcs < 17 || mcs == 30 ? SRSRAN_MOD_16QAM : SRSRAN_MOD_64QAM;
}

/* TS 36.213 table 7.1.7.2.1-1 */
int srsran_ra_tbs_from_idx(uint32_t tbs_idx, uint32_t n_prb)
{
  if (tbs_idx < sizeof(tbs_table) / sizeof(tbs_table[0]) && n_prb > 0 && n_prb <= 110) {
    return tbs_table[tbs_idx][n_prb - 1];
  } else {
    return SRSRAN_ERROR;
  }
}
