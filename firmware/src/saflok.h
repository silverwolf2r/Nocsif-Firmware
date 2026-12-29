/*
 * NocSif — Saflok / dormakaba MIFARE Classic 1K "basic access" decoder.
 *
 * Port of the Momentum-Firmware "Saflok" supported-card plugin
 * (Next-Flip/Momentum-Firmware applications/main/nfc/plugins/supported_cards/saflok.c).
 * Original attribution (preserved per upstream license):
 *   KDF: reverse-engineered & published by Jaden Wu (https://gitee.com/jadenwu/Saflok_KDF).
 *   Decryption/parsing: published by Shuoyue Wang (https://gitee.com/wangshuoyue/unsaflok),
 *     inspired by Lennert Wouters & Ian Carroll's DEF CON 32 talk.
 *   Flipper plugin: @noproto (KDF) and @Torron (parser), with @xtruan, @zacharyweiss,
 *     @evilmog and kara (@Arkwin).
 *
 * This is the PURE decoder only (no RF): the UID->sector-key derivation, the 17-byte
 * basic-access decrypt/unshuffle, the checksum, and the field parse. The RF side (reading
 * sector 0 with the derived key) lives in nfc.cpp. Owner's own cards, authorized testing.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NOCSIF_SAFLOK_UID_LEN   4
#define NOCSIF_SAFLOK_KEY_LEN   6
#define NOCSIF_SAFLOK_BA_LEN    17   /* "basic access" record: sector-0 block 1 (16B) + block 2 byte 0 */

/* The known fixed Saflok sector-1 Key A — the dictionary hit that flags a Saflok card. */
extern const uint8_t NOCSIF_SAFLOK_SECTOR1_KEYA[NOCSIF_SAFLOK_KEY_LEN];

/* Derive the per-card Saflok sector key (Key A for the KDF-keyed sectors, incl. sector 0) from the
 * 4-byte UID. Deterministic; no RF. */
void nocsif_saflok_key(const uint8_t uid[NOCSIF_SAFLOK_UID_LEN], uint8_t key[NOCSIF_SAFLOK_KEY_LEN]);

/* Decrypt + unshuffle the 17-byte basic-access record in place-safe form (in != out ok). */
void nocsif_saflok_decrypt(const uint8_t in[NOCSIF_SAFLOK_BA_LEN], uint8_t out[NOCSIF_SAFLOK_BA_LEN]);

/* True if the decoded record's trailing checksum byte matches the computed one. */
bool nocsif_saflok_checksum_ok(const uint8_t decoded[NOCSIF_SAFLOK_BA_LEN]);

/* Parsed Saflok fields (from an already-decrypted 17-byte record). Strings are NUL-terminated. */
typedef struct {
    uint16_t    property;            /* Property Number                                */
    uint8_t     key_level;           /* 1..16                                          */
    const char *key_level_name;      /* flash-const label, never NULL                  */
    uint8_t     key_id;              /* Key ID                                         */
    uint16_t    key_record;          /* Key Record                                     */
    uint16_t    seq_combo;           /* Seq. & Combination                             */
    uint16_t    pass_level;          /* Pass Level                                     */
    bool        opening_key;         /* Opening Key                                    */
    bool        override_deadbolt;   /* Override Deadbolt                              */
    bool        led_warning;         /* LED Exp. Warning                              */
    char        restricted[40];      /* Restricted Weekday (human string)              */
    uint16_t    start_year; uint8_t start_mon, start_day, start_hour, start_min;  /* Valid Start   */
    uint16_t    exp_year;   uint8_t exp_mon,   exp_day,   exp_hour,   exp_min;    /* Expiration    */
    bool        checksum_valid;      /* checksum byte matched                          */
} nocsif_saflok_t;

/* Parse the decrypted 17-byte record into the field struct. */
void nocsif_saflok_parse(const uint8_t decoded[NOCSIF_SAFLOK_BA_LEN], nocsif_saflok_t *out);

#ifdef __cplusplus
}
#endif
