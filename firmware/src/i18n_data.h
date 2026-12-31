/* Layout of the generated i18n_data.c (firmware/i18n/i18n.py). Only i18n.c reads it. */
#pragma once

#include <stdint.h>
#include "i18n.h"

typedef struct {
    nocsif_lang_t   lang;
    const uint8_t  *z;          /* zlib stream: one NUL-terminated text per key, in key order; empty = not translated */
    uint32_t        z_len;
    uint32_t        raw_len;
} nocsif_i18n_pack_t;

extern const uint32_t           nocsif_i18n_keys[];     /* FNV-1a of each English text, ascending */
extern const uint32_t           nocsif_i18n_key_n;
extern const uint32_t           nocsif_i18n_raw_max;    /* the largest raw_len */
extern const nocsif_i18n_pack_t nocsif_i18n_packs[];
extern const uint32_t           nocsif_i18n_pack_n;
