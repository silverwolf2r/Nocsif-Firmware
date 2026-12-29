/*
 * NocSif — MIFARE Ultralight / NTAG21x parallel path (UL).
 *
 * A protocol family entirely separate from MIFARE Classic: no CRYPTO1, no sector trailers. The
 * Ultralight / NTAG line is ISO14443-3A Type-2, addressed as 4-byte pages, read with READ (0x30)
 * and, on the EV1 / NTAG21x variants, protected by an OPTIONAL 32-bit password checked with
 * PWD_AUTH (0x1B) — which answers a 16-bit PACK on success. That password is a tiny keyspace
 * (dictionary of defaults, and a bounded incremental walk), and the one-way structures (the OTP
 * page, the monotonic counters, the lock / config pages) are vulnerable to an EEPROM tear-off:
 * interrupting a WRITE (0xA2) mid-program can leave a cell half-written, rolling a one-way value
 * back or clearing a protection bit.
 *
 * This module holds that logic, hardware-agnostic: every bus access and the tear primitive arrive
 * through a caller-supplied ops vtable (nocsif_ul_ops_t), so the file is self-contained and
 * host-testable, and nfc.cpp (the ST25R3916 / RFAL worker) supplies the real implementations.
 *
 * Command set + geometry VERIFIED against the live sources (not just the datasheets):
 *   - Proxmark3 (RfidResearchGroup/Iceman) include/protocols.h — opcodes MIFARE_ULEV1_* / MIFARE_ULC_*:
 *     READ 0x30, FAST_READ 0x3A, WRITE 0xA2, COMP_WRITE 0xA0, GET_VERSION 0x60, PWD_AUTH(AUTH) 0x1B,
 *     READ_CNT 0x39, READ_SIG 0x3C, ULC AUTH 0x1A/0xAF, INCR_CNT 0xA5, CHECK_TEARING 0x3E.
 *   - Momentum/Flipper lib/nfc/protocols/mf_ultralight — PWD_AUTH is 0x1B, password 4 B, PACK 2 B;
 *     ACK 0x0A / NAK 0x00; and the per-type page table from which the config/PWD/PACK layout below is
 *     taken (config_page = CFG0, pwd_page = CFG0+2, pack_page = CFG0+3).
 *   - Quarkslab EEPROM tear-off research for attack (b).
 *
 * SCOPE: this is reader-side work on the operator's OWN tags (owned-hardware, authorized testing).
 * Wording is deliberately neutral / device-class.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- host primitives (supplied by nfc.cpp; nfc_ul.c never touches hardware directly) ---------- */
typedef struct nocsif_ul_ops_s {
    void *ctx;   /* opaque; passed back to every callback (nfc.cpp uses the activated rfalNfcDevice) */

    /* One ISO14443-3A reader transceive with standard framing (CRC + parity auto, both stripped on
     * receive): send tx[0..txlen), receive up to rxcap bytes into rx, set *rxout to the byte count.
     * Returns 0 on a received frame; non-zero on a NAK / timeout / bus error. The tag must already be
     * activated (SELECTed) when this is called. */
    int (*xcvr)(void *ctx, const uint8_t *tx, uint16_t txlen,
                uint8_t *rx, uint16_t rxcap, uint16_t *rxout);

    /* Re-activate the tag from IDLE: power-cycle the RF field, then WUPA + SELECT the same UID. Needed
     * after a PWD_AUTH miss (the card NAKs and HALTs) and after a tear (the field was cut). Returns 0
     * when the tag is SELECTed again, non-zero if it did not answer. */
    int (*reselect)(void *ctx);

    /* Tear primitive (HW-specific): transmit a T2T WRITE (0xA2 <page> <data[4]>) and then cut the RF
     * field `tear_us` microseconds after the command is fully on the air, WITHOUT completing the
     * card's EEPROM program. *acked (when non-NULL) is set to 1 if an ACK was observed before the cut,
     * 0 if none was, -1 if the transmit itself failed. Returns 0 if the command went out. The field is
     * left OFF on return (the caller reselects). */
    int (*tear_write)(void *ctx, uint8_t page, const uint8_t data[4], uint32_t tear_us, int *acked);

    /* Optional neutral one-line logger for progress / verdicts (may be NULL). */
    void (*logf)(void *ctx, const char *line);
} nocsif_ul_ops_t;

/* ---- family identification (GET_VERSION / SAK) ------------------------------------------------ */
typedef enum {
    NOCSIF_UL_UNKNOWN = 0,
    NOCSIF_UL_ULTRALIGHT,       /* MF0ICU1 — plain Ultralight (no GET_VERSION, no password)         */
    NOCSIF_UL_ULTRALIGHT_C,     /* MF0ICU2 — Ultralight-C (3DES AUTHENTICATE, no GET_VERSION)        */
    NOCSIF_UL_ULTRALIGHT_EV1,   /* MF0UL11 / MF0UL21 — EV1 (GET_VERSION, PWD_AUTH, counters)         */
    NOCSIF_UL_NTAG21X,          /* NTAG213 / 215 / 216 (GET_VERSION, PWD_AUTH, counter, signature)   */
    NOCSIF_UL_NTAG_OTHER,       /* NXP Type-2 that answered GET_VERSION but is not one of the above  */
} nocsif_ul_kind_t;

typedef struct {
    nocsif_ul_kind_t kind;
    char     model[40];       /* human model, e.g. "NTAG215" / "MIFARE Ultralight EV1 (MF0UL21)"     */
    uint16_t total_pages;     /* total pages incl. config / lock (best-effort full memory)            */
    uint16_t user_pages;      /* user data pages                                                      */
    uint16_t user_bytes;      /* user memory in bytes (user_pages * 4)                                */
    uint8_t  cfg_page;        /* first CONFIG page (holds AUTH0 / ACCESS); 0 if the family has none   */
    uint8_t  pwd_page;        /* page the 32-bit PWD occupies (write-only on the tag); 0 if none      */
    bool     supports_pwd;    /* PWD_AUTH (0x1B) capable (EV1 / NTAG21x)                               */
    uint8_t  version[8];      /* raw GET_VERSION reply (version_len bytes)                            */
    uint8_t  version_len;
} nocsif_ul_ident_t;

/* True if a SAK (SEL_RES) marks an ISO14443-3A Type-2 tag (bit 3 clear and not ISO-DEP/Type-4) — the
 * UL / NTAG family. The Classic family (bit 3 set) and Type-4 (bit 5 set) return false. */
bool nocsif_ul_sak_is_t2t(uint8_t sak);

/* Identify the UL family of the already-SELECTed tag: issue GET_VERSION (0x60) over ops->xcvr and fill
 * `ident` with the model + geometry + config / password pages. A plain Ultralight / Ultralight-C NAKs
 * GET_VERSION (and may HALT) — that is reported as UNKNOWN/ULTRALIGHT with the Ultralight default
 * geometry, not an error. Always returns 0 (the result is in `ident`). Does not read user pages. */
int nocsif_ul_identify(const nocsif_ul_ops_t *ops, nocsif_ul_ident_t *ident);

/* Full page dump: READ (0x30) pages [0, ident->total_pages), 4 pages (16 B) per command, appended into
 * buf (up to cap bytes). Stops at the first page that NAKs / times out — the normal locked-page or
 * end-of-memory signal. *pages_read (when non-NULL) receives the page count actually read. Returns the
 * byte count written to buf. The tag must be SELECTed. */
size_t nocsif_ul_dump(const nocsif_ul_ops_t *ops, const nocsif_ul_ident_t *ident,
                      uint8_t *buf, size_t cap, uint16_t *pages_read);

/* ---- attack (a): PWD_AUTH 32-bit password recovery -------------------------------------------- */
typedef enum {
    NOCSIF_UL_PWD_DICT = 0,   /* walk the built-in default-password list (fast, a few entries)        */
    NOCSIF_UL_PWD_BRUTE,      /* walk a bounded incremental range [brute_start, brute_start+count)    */
} nocsif_ul_pwd_mode_t;

typedef struct {
    bool     found;           /* a password was accepted (the card answered a PACK, not a NAK)         */
    uint8_t  pwd[4];          /* the recovered 32-bit password, in transmit order (MSB first)          */
    uint8_t  pack[2];         /* the 16-bit PACK the tag returned on the accepted password             */
    uint32_t tried;           /* candidates attempted this run                                         */
    uint32_t budget;          /* candidate cap applied this run                                        */
    bool     aborted;         /* run stopped by the wall-time budget or a cancel before a hit          */
    bool     protection_off;  /* AUTH0 is beyond the last page — the tag is not password-protected     */
    char     msg[80];         /* neutral one-line verdict                                              */
} nocsif_ul_pwd_result_t;

/* The number of entries in the built-in default-password dictionary (so a UI / log can size it). */
uint32_t nocsif_ul_pwd_dict_count(void);

/* Run the PWD_AUTH recovery against the SELECTed tag. DICT walks the built-in default list; BRUTE walks
 * [brute_start, brute_start+brute_count) as a big-endian 32-bit counter (brute_count is clamped to a
 * hard internal cap). Each candidate reselects first (a wrong PWD NAKs + HALTs the card). `cancel`
 * (may be NULL) is polled between candidates — return non-zero to stop early (interruptible). On the
 * first accepted candidate the PWD + PACK are captured and the walk stops. Never writes to the tag.
 * Returns 0 if the run completed (found or exhausted), non-zero on a setup error. */
int nocsif_ul_pwd_attack(const nocsif_ul_ops_t *ops, nocsif_ul_pwd_mode_t mode,
                         uint32_t brute_start, uint32_t brute_count,
                         int (*cancel)(void *), void *cancel_ctx,
                         nocsif_ul_pwd_result_t *out);

/* Hard caps the BRUTE walk is clamped to (exposed so the caller can report / size its request). Kept
 * small on purpose: each candidate power-cycles the field (~15 ms) under the shared-SPI lock, so the
 * whole bounded run stays well inside a sane lock-hold / the task-WDT. A real 32-bit brute is
 * infeasible on this radio — this is a bounded, interruptible sweep, not an exhaustive search. */
#define NOCSIF_UL_BRUTE_MAX   1024u    /* most candidates a single bounded brute run will attempt       */

/* ---- attack (b): EEPROM tear-off (write-interrupt) -------------------------------------------- */
typedef struct {
    uint8_t  page;            /* the page the torn WRITE targeted                                      */
    uint8_t  wrdata[4];       /* the 4 bytes the torn WRITE carried                                    */
    uint8_t  before[4];       /* the page contents read before the first tear cycle                    */
    uint8_t  after[4];        /* the page contents read after the last tear cycle                      */
    uint32_t tear_us;         /* the tear delay used (µs after the command before the field is cut)     */
    uint32_t cycles;          /* tear cycles performed                                                 */
    bool     before_valid;    /* the before-read succeeded                                             */
    bool     after_valid;     /* the after-read succeeded                                              */
    bool     changed;         /* after != before — the one-way page moved (tear landed in the window)  */
    bool     matched_write;   /* after == wrdata — the WRITE completed fully (tear was too late)        */
    char     msg[96];         /* neutral one-line verdict                                              */
} nocsif_ul_tear_result_t;

/* Perform up to `cycles` tear-off WRITE cycles against `page` carrying `wrdata`, cutting the RF field
 * `tear_us` microseconds after each WRITE command (ops->tear_write). Reads `page` once before and once
 * after and reports whether it moved. This TARGETS the one-way structures of the family — the OTP page
 * (write-once bits), the monotonic counter pages, and the lock / config pages (AUTH0 / ACCESS) — where
 * a half-completed EEPROM program can roll a value back or clear a protection bit. The tear delay is
 * the parameter to sweep: too short cuts before the cell changes, too long lets the WRITE finish.
 * Bounded and non-looping. `cancel` (may be NULL) stops it early. Returns 0 on completion.
 *
 * NOTE on the UL-EV1 monotonic counters: those three 24-bit counters increment via INCR_CNT (0xA5),
 * not WRITE (0xA2), and expose a tear flag over CHECK_TEARING (0x3E). This routine tears the WRITE
 * path — which covers the OTP page and the lock / config pages (the one-way structures reachable by
 * WRITE). Tearing the INCR_CNT path for a counter rollback is the documented extension (a second tear
 * primitive on the ops vtable); it is intentionally out of scope for this first increment. */
int nocsif_ul_tearoff(const nocsif_ul_ops_t *ops, uint8_t page, const uint8_t wrdata[4],
                      uint32_t tear_us, uint32_t cycles,
                      int (*cancel)(void *), void *cancel_ctx,
                      nocsif_ul_tear_result_t *out);

#ifdef __cplusplus
}
#endif
