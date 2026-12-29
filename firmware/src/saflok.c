/*
 * NocSif — Saflok / dormakaba MIFARE Classic 1K "basic access" decoder.  See saflok.h.
 *
 * Ported from the Momentum-Firmware "Saflok" supported-card plugin
 * (Next-Flip/Momentum-Firmware applications/main/nfc/plugins/supported_cards/saflok.c).
 * Attribution (preserved per upstream license):
 *   KDF from: https://gitee.com/jadenwu/Saflok_KDF — reverse-engineered & published by Jaden Wu.
 *   Decryption/parsing from: https://gitee.com/wangshuoyue/unsaflok — published by Shuoyue Wang,
 *     inspired by Lennert Wouters & Ian Carroll's DEF CON 32 talk
 *     (https://defcon.org/html/defcon-32/dc-32-speakers.html).
 *   Flipper KDF plugin by @noproto; FZ parser by @Torron, with @xtruan, @zacharyweiss,
 *     @evilmog and kara (@Arkwin).
 *
 * The algorithm (magic table, KDF, decrypt LUT + unshuffle, field layout) is lifted verbatim; only
 * the I/O surface is adapted to NocSif (no FuriString, fields into a struct). Owner's own keys.
 */
#include "saflok.h"

#include <stdio.h>
#include <string.h>

#define SAFLOK_MAGIC_TABLE_SIZE 192
#define SAFLOK_YEAR_OFFSET      1980

const uint8_t NOCSIF_SAFLOK_SECTOR1_KEYA[NOCSIF_SAFLOK_KEY_LEN] = { 0x2A,0x2C,0x13,0xCC,0x24,0x2A };

static const char *const saflok_key_level_names[16] = {
    "Guest Key", "Connectors", "Suite", "Limited Use", "Failsafe", "Inhibit",
    "Pool/Meeting Master", "Housekeeping", "Floor Key", "Section Key", "Rooms Master",
    "Grand Master", "Emergency", "Electronic Lockout",
    "Secondary Programming Key (SPK)", "Primary Programming Key (PPK)",
};

static const char *const saflok_weekdays[7] =
    { "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday", "Sunday" };

void nocsif_saflok_key(const uint8_t uid[NOCSIF_SAFLOK_UID_LEN], uint8_t key[NOCSIF_SAFLOK_KEY_LEN])
{
    static const uint8_t magic_table[SAFLOK_MAGIC_TABLE_SIZE] = {
        0x00, 0x00, 0xAA, 0x00, 0x00, 0x00, 0xF0, 0x57, 0xB3, 0x9E, 0xE3, 0xD8, 0x00, 0x00, 0xAA,
        0x00, 0x00, 0x00, 0x96, 0x9D, 0x95, 0x4A, 0xC1, 0x57, 0x00, 0x00, 0xAA, 0x00, 0x00, 0x00,
        0x8F, 0x43, 0x58, 0x0D, 0x2C, 0x9D, 0x00, 0x00, 0xAA, 0x00, 0x00, 0x00, 0xFF, 0xCC, 0xE0,
        0x05, 0x0C, 0x43, 0x00, 0x00, 0xAA, 0x00, 0x00, 0x00, 0x34, 0x1B, 0x15, 0xA6, 0x90, 0xCC,
        0x00, 0x00, 0xAA, 0x00, 0x00, 0x00, 0x89, 0x58, 0x56, 0x12, 0xE7, 0x1B, 0x00, 0x00, 0xAA,
        0x00, 0x00, 0x00, 0xBB, 0x74, 0xB0, 0x95, 0x36, 0x58, 0x00, 0x00, 0xAA, 0x00, 0x00, 0x00,
        0xFB, 0x97, 0xF8, 0x4B, 0x5B, 0x74, 0x00, 0x00, 0xAA, 0x00, 0x00, 0x00, 0xC9, 0xD1, 0x88,
        0x35, 0x9F, 0x92, 0x00, 0x00, 0xAA, 0x00, 0x00, 0x00, 0x8F, 0x92, 0xE9, 0x7F, 0x58, 0x97,
        0x00, 0x00, 0xAA, 0x00, 0x00, 0x00, 0x16, 0x6C, 0xA2, 0xB0, 0x9F, 0xD1, 0x00, 0x00, 0xAA,
        0x00, 0x00, 0x00, 0x27, 0xDD, 0x93, 0x10, 0x1C, 0x6C, 0x00, 0x00, 0xAA, 0x00, 0x00, 0x00,
        0xDA, 0x3E, 0x3F, 0xD6, 0x49, 0xDD, 0x00, 0x00, 0xAA, 0x00, 0x00, 0x00, 0x58, 0xDD, 0xED,
        0x07, 0x8E, 0x3E, 0x00, 0x00, 0xAA, 0x00, 0x00, 0x00, 0x5C, 0xD0, 0x05, 0xCF, 0xD9, 0x07,
        0x00, 0x00, 0xAA, 0x00, 0x00, 0x00, 0x11, 0x8D, 0xD0, 0x01, 0x87, 0xD0 };

    uint8_t magic_byte     = (uint8_t)((uid[3] >> 4) + (uid[2] >> 4) + (uid[0] & 0x0F));
    int     magickal_index = (magic_byte & 0x0F) * 12 + 11;

    uint8_t temp_key[NOCSIF_SAFLOK_KEY_LEN] = { magic_byte, uid[0], uid[1], uid[2], uid[3], magic_byte };
    uint8_t carry_sum = 0;

    for (int i = NOCSIF_SAFLOK_KEY_LEN - 1; i >= 0 && magickal_index >= 0; i--, magickal_index--) {
        uint16_t keysum = (uint16_t)temp_key[i] + magic_table[magickal_index] + carry_sum;
        temp_key[i] = (uint8_t)(keysum & 0xFF);
        carry_sum   = (uint8_t)(keysum >> 8);
    }

    memcpy(key, temp_key, NOCSIF_SAFLOK_KEY_LEN);
}

/* Saflok decrypt lookup table. */
static const uint8_t saflok_decode_lut[256] = {
    0xEA, 0x0D, 0xD9, 0x74, 0x4E, 0x28, 0xFD, 0xBA, 0x7B, 0x98, 0x87, 0x78, 0xDD, 0x8D, 0xB5,
    0x1A, 0x0E, 0x30, 0xF3, 0x2F, 0x6A, 0x3B, 0xAC, 0x09, 0xB9, 0x20, 0x6E, 0x5B, 0x2B, 0xB6,
    0x21, 0xAA, 0x17, 0x44, 0x5A, 0x54, 0x57, 0xBE, 0x0A, 0x52, 0x67, 0xC9, 0x50, 0x35, 0xF5,
    0x41, 0xA0, 0x94, 0x60, 0xFE, 0x24, 0xA2, 0x36, 0xEF, 0x1E, 0x6B, 0xF7, 0x9C, 0x69, 0xDA,
    0x9B, 0x6F, 0xAD, 0xD8, 0xFB, 0x97, 0x62, 0x5F, 0x1F, 0x38, 0xC2, 0xD7, 0x71, 0x31, 0xF0,
    0x13, 0xEE, 0x0F, 0xA3, 0xA7, 0x1C, 0xD5, 0x11, 0x4C, 0x45, 0x2C, 0x04, 0xDB, 0xA6, 0x2E,
    0xF8, 0x64, 0x9A, 0xB8, 0x53, 0x66, 0xDC, 0x7A, 0x5D, 0x03, 0x07, 0x80, 0x37, 0xFF, 0xFC,
    0x06, 0xBC, 0x26, 0xC0, 0x95, 0x4A, 0xF1, 0x51, 0x2D, 0x22, 0x18, 0x01, 0x79, 0x5E, 0x76,
    0x1D, 0x7F, 0x14, 0xE3, 0x9E, 0x8A, 0xBB, 0x34, 0xBF, 0xF4, 0xAB, 0x48, 0x63, 0x55, 0x3E,
    0x56, 0x8C, 0xD1, 0x12, 0xED, 0xC3, 0x49, 0x8E, 0x92, 0x9D, 0xCA, 0xB1, 0xE5, 0xCE, 0x4D,
    0x3F, 0xFA, 0x73, 0x05, 0xE0, 0x4B, 0x93, 0xB2, 0xCB, 0x08, 0xE1, 0x96, 0x19, 0x3D, 0x83,
    0x39, 0x75, 0xEC, 0xD6, 0x3C, 0xD0, 0x70, 0x81, 0x16, 0x29, 0x15, 0x6C, 0xC7, 0xE7, 0xE2,
    0xF6, 0xB7, 0xE8, 0x25, 0x6D, 0x3A, 0xE6, 0xC8, 0x99, 0x46, 0xB0, 0x85, 0x02, 0x61, 0x1B,
    0x8B, 0xB3, 0x9F, 0x0B, 0x2A, 0xA8, 0x77, 0x10, 0xC1, 0x88, 0xCC, 0xA4, 0xDE, 0x43, 0x58,
    0x23, 0xB4, 0xA1, 0xA5, 0x5C, 0xAE, 0xA9, 0x7E, 0x42, 0x40, 0x90, 0xD2, 0xE9, 0x84, 0xCF,
    0xE4, 0xEB, 0x47, 0x4F, 0x82, 0xD4, 0xC5, 0x8F, 0xCD, 0xD3, 0x86, 0x00, 0x59, 0xDF, 0xF2,
    0x0C, 0x7C, 0xC6, 0xBD, 0xF9, 0x7D, 0xC4, 0x91, 0x27, 0x89, 0x32, 0x72, 0x33, 0x65, 0x68,
    0xAF };

void nocsif_saflok_decrypt(const uint8_t in[NOCSIF_SAFLOK_BA_LEN], uint8_t out[NOCSIF_SAFLOK_BA_LEN])
{
    const int length = NOCSIF_SAFLOK_BA_LEN;
    int i, num, num2, num3, num4, b = 0, b2 = 0;

    for (i = 0; i < length; i++) {
        num = (int)saflok_decode_lut[in[i]] - (i + 1);
        if (num < 0) { num += 256; }
        out[i] = (uint8_t)num;
    }

    if (length == 17) {
        b  = out[10];
        b2 = b & 1;
    }

    for (num2 = length; num2 > 0; num2--) {
        b = out[num2 - 1];
        for (num3 = 8; num3 > 0; num3--) {
            num4 = num2 + num3;
            if (num4 > length) { num4 -= length; }
            int b3 = out[num4 - 1];
            int b4 = (b3 & 0x80) >> 7;
            b3 = ((b3 << 1) & 0xFF) | b2;
            b2 = (b & 0x80) >> 7;
            b  = ((b << 1) & 0xFF) | b4;
            out[num4 - 1] = (uint8_t)b3;
        }
        out[num2 - 1] = (uint8_t)b;
    }
}

static uint8_t saflok_calc_checksum(const uint8_t data[NOCSIF_SAFLOK_BA_LEN])
{
    int sum = 0;
    for (int i = 0; i < NOCSIF_SAFLOK_BA_LEN - 1; i++) { sum += data[i]; }
    sum = 255 - (sum & 0xFF);
    return (uint8_t)(sum & 0xFF);
}

bool nocsif_saflok_checksum_ok(const uint8_t decoded[NOCSIF_SAFLOK_BA_LEN])
{
    return saflok_calc_checksum(decoded) == decoded[16];
}

void nocsif_saflok_parse(const uint8_t d[NOCSIF_SAFLOK_BA_LEN], nocsif_saflok_t *out)
{
    memset(out, 0, sizeof *out);

    /* Byte 0: key level (high nibble) + LED warning bit. */
    uint8_t lvl_idx   = (uint8_t)((d[0] & 0xF0) >> 4);           /* 0..15                     */
    out->key_level      = (uint8_t)(lvl_idx + 1);                /* displayed level_num 1..16 */
    out->key_level_name = saflok_key_level_names[lvl_idx & 0x0F];
    out->led_warning    = (d[0] & 0x08) >> 3;

    /* Byte 1: Key ID. */
    out->key_id = d[1];

    /* Bytes 2-3: Key Record + Opening-Key flag. */
    out->opening_key = (d[2] & 0x80) >> 7;
    out->key_record  = (uint16_t)(((d[2] & 0x7F) << 8) | d[3]);

    /* Bytes 4-5: Pass Level. */
    out->pass_level = (uint16_t)(((d[4] & 0xFF) << 8) | d[5]);

    /* Bytes 5-6: Encrypt sequence + Combination. */
    out->seq_combo = (uint16_t)(((d[5] & 0x0F) << 8) | d[6]);

    /* Bytes 14-15: Property number (+ high nibble of creation year in byte 14). */
    uint8_t creation_year_bits = (uint8_t)(d[14] & 0xF0);
    out->property = (uint16_t)(((d[14] & 0x0F) << 8) | d[15]);

    /* Byte 7: Override deadbolt + restricted-weekday bitmap. */
    out->override_deadbolt = (d[7] & 0x80) >> 7;
    uint8_t restricted = d[7] & 0x7F;
    if (restricted == 0x7Cu /* 0b01111100 */) {
        snprintf(out->restricted, sizeof out->restricted, "weekdays");
    } else if (restricted == 0x03u /* 0b00000011 */) {
        snprintf(out->restricted, sizeof out->restricted, "weekends");
    } else if (restricted == 0) {
        snprintf(out->restricted, sizeof out->restricted, "none");
    } else {
        size_t p = 0; int n = 0;
        for (int i = 0; i < 7; i++) {
            if (restricted & (0x40u >> i)) {
                p += (size_t)snprintf(out->restricted + p, sizeof out->restricted - p,
                                      "%s%s", (n > 0) ? ", " : "", saflok_weekdays[i]);
                n++;
                if (p >= sizeof out->restricted) { break; }
            }
        }
    }

    /* Bytes 8-10: expiry interval. */
    uint16_t interval_year  = (d[8] >> 4);
    uint8_t  interval_month = d[8] & 0x0F;
    uint8_t  interval_day   = (d[9] >> 3) & 0x1F;
    uint8_t  interval_hour  = (uint8_t)(((d[9] & 0x07) << 2) | (d[10] >> 6));
    uint8_t  interval_min   = d[10] & 0x3F;

    /* Bytes 11-13: creation date (since 1980). */
    out->start_year = (uint16_t)((creation_year_bits | ((d[11] & 0xF0) >> 4)) + SAFLOK_YEAR_OFFSET);
    out->start_mon  = d[11] & 0x0F;
    out->start_day  = (d[12] >> 3) & 0x1F;
    out->start_hour = (uint8_t)(((d[12] & 0x07) << 2) | (d[13] >> 6));
    out->start_min  = d[13] & 0x3F;

    /* Expiry = creation + interval, with month/day rollover (ported verbatim). */
    uint16_t ey = (uint16_t)(out->start_year + interval_year);
    uint8_t  em = (uint8_t)(out->start_mon + interval_month);
    uint8_t  ed = (uint8_t)(out->start_day + interval_day);
    while (em > 12) { em -= 12; ey++; }
    if (em == 0) { em = 1; }   /* a corrupt/blank record can decode to month 0; keep the index in range */
    static const uint8_t days_in_month[] = { 31,28,31,30,31,30,31,31,30,31,30,31 };
    for (;;) {
        uint8_t max_days = days_in_month[(em - 1) % 12];
        if (em == 2 && (ey % 4 == 0 && (ey % 100 != 0 || ey % 400 == 0))) { max_days = 29; }
        if (ed <= max_days) { break; }
        ed = (uint8_t)(ed - max_days);
        em++;
        if (em > 12) { em = 1; ey++; }
    }
    out->exp_year = ey; out->exp_mon = em; out->exp_day = ed;
    out->exp_hour = interval_hour; out->exp_min = interval_min;

    out->checksum_valid = nocsif_saflok_checksum_ok(d);
}
