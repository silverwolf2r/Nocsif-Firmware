/*
 * NocSif — Fudan FM11RF08S / FM11RF08 backdoor-auth dump + attempted key recovery.
 *
 * The 2024 Quarkslab research (eprint.iacr.org/2024/1275) showed that several Chinese
 * MIFARE Classic clones (Fudan FM11RF08, FM11RF08S, FM11RF32) accept a UNIVERSAL backdoor
 * key via a NON-STANDARD auth opcode. That key opens every sector of every card of the
 * family, allowing a complete read without recovering the real per-sector keys. The
 * FM11RF08S additionally has a static encrypted nonce, so the real keys can be recovered
 * via the existing static-nested solver using the backdoor as the calibration oracle.
 *
 * Constants taken verbatim from Flipper Momentum
 *   lib/nfc/protocols/mf_classic/mf_classic.h           (opcodes 0x64 / 0x65)
 *   lib/nfc/protocols/mf_classic/mf_classic_poller.c    (mf_classic_backdoor_keys[])
 *
 * On-watch scope (owned-hardware / authorized device-class testing):
 *   DETECT  — trial the 3 published backdoor keys with the backdoor-A opcode (0x64);
 *   DUMP    — if a backdoor key works, dump every sector via the backdoor (no real-key
 *             recovery required); the image lands in the shared nfc.cpp dump buffer;
 *   RECOVER — best-effort, Auth3 (FM11RF08S) only: per sector, use the backdoor to
 *             calibrate the static plaintext nonce per block in the sector and collect
 *             encrypted nonces under the target's real key, then feed (nt, nt_enc, parity)
 *             pairs to the EXISTING nocsif_nested_solve (mfkey32.c's static path). NO new
 *             cipher math is introduced here.
 *
 * All orchestration lives in this file; RF primitives (field cycle + authenticate +
 * authenticateNested + readBlock + CRYPTO1 decode) are exposed from nfc.cpp as extern "C"
 * shims so this file stays pure C and never touches rfal_mf1.h.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    NOCSIF_FM11_NONE  = 0,   /* not a Fudan clone / no backdoor key accepted the auth opcode */
    NOCSIF_FM11_AUTH1 = 1,   /* Fudan / Infineon / NXP        A31667A8CEC1                   */
    NOCSIF_FM11_AUTH2 = 2,   /* Fudan (sometimes static enc)  518B3354E760                   */
    NOCSIF_FM11_AUTH3 = 3,   /* Fudan FM11RF08S static enc    A396EFA4E24F                   */
} nocsif_fm11_backdoor_t;

typedef struct nocsif_fm11_result_s {
    nocsif_fm11_backdoor_t backdoor;   /* which class the chip responded to (NONE = not Fudan) */
    uint8_t  key[6];                   /* the 6-byte backdoor key that opened the card         */
    uint8_t  sectors_total;            /* geometry (5 Mini / 16 1K / 40 4K) from mem_bytes      */
    uint8_t  sectors_dumped;           /* sectors whose blocks were read via the backdoor       */
    uint8_t  sectors_recovered;        /* sectors whose REAL key was recovered via static-nested*/
    uint16_t blocks_read;              /* data blocks read in total (over all sectors)          */
    uint32_t elapsed_ms;               /* wall time of the full run                              */
    char     verdict[128];             /* short device-class verdict for the readout            */
} nocsif_fm11_result_t;

/* Mirror of the RFAL CRYPTO1 session (rfalMf1CryptoState in rfal_mf1.h): two u32s. The
 * orchestration carries one of these across RF shim calls so this file stays decoupled from
 * the RFAL C++ headers. The C++ shim static_asserts that the layouts match. */
typedef struct {
    uint32_t odd;
    uint32_t even;
} nocsif_fm11_cstate_t;

/* ---- RF shims (implemented in nfc.cpp as extern "C") ------------------------------------
 *
 * All assume the shared SD/SPI3 lock is already held by the caller (do_read holds it across
 * the whole Classic path) and that an NFC-A device has been selected into the per-run
 * worker scope by classic_fm11_run before this file is entered. None allocates; none blocks
 * longer than one field cycle. They return false on protocol / timeout / bus error. */

/* Fresh select + backdoor-authenticate on `block_no` with `auth_cmd` (0x64 or 0x65) and the
 * 6-byte `key`. On success *state is filled with the live crypto session so a later
 * nested-auth or read-block can run inside it. */
bool nocsif_nfc_fm11_rf_backdoor_auth(uint8_t block_no, uint8_t auth_cmd,
                                      const uint8_t key[6],
                                      nocsif_fm11_cstate_t *state);

/* Nested-auth to `target_block` with `target_auth_cmd` inside the live `state` session. The
 * card's nested encrypted nonce + its 4 raw parity bits land in *nt_enc / par[4]. On
 * success the crypto state has moved on to the target-key session (use only to READ the
 * target block, or discard). */
bool nocsif_nfc_fm11_rf_nested_auth(nocsif_fm11_cstate_t *state,
                                    uint8_t target_block, uint8_t target_auth_cmd,
                                    uint32_t *nt_enc, uint8_t par[4]);

/* Decrypt the nested encrypted nonce `nt_enc` with `key` and `uid` to recover the plaintext
 * tag nonce (wraps RfalMf1Class::decodeNestedNonce). No RF/SPI; pure CRYPTO1 math. */
bool nocsif_nfc_fm11_rf_decode_nt(const uint8_t key[6], uint32_t uid, uint32_t nt_enc,
                                  uint32_t *nt_plain);

/* Read one 16-byte data block in the live authenticated session. */
bool nocsif_nfc_fm11_rf_read_block(nocsif_fm11_cstate_t *state, uint8_t block_no,
                                   uint8_t out[16]);

/* Write recovered-key bytes into the shared dump image's sector-trailer slot. Delegated to
 * nfc.cpp so this file never touches the module-static dump buffer directly. slot is 0 for
 * Key A, 1 for Key B. nfc.cpp also stages the key for the post-unlock auto-fold into the
 * active dictionary (K2). No-op if the dump is smaller than the trailer offset. */
void nocsif_nfc_fm11_rf_stage_key(uint8_t sector, uint8_t slot, const uint8_t key[6]);

/* Copy `len` bytes of block data into the shared dump at offset `block_no * 16`. */
void nocsif_nfc_fm11_rf_stage_block(uint8_t block_no, const uint8_t *data, uint8_t len);

/* Feed the task-WDT during a multi-second solve / long dump loop (vTaskDelay(1)). */
void nocsif_nfc_fm11_rf_yield(void);

/* ---- Entrypoint -------------------------------------------------------------------------- */

/* Drive the full FM11RF08S / FM11RF08 flow against the Classic card in the field. `uid32` is
 * the CRYPTO1 UID (last 4 UID bytes, byte0<<24 | byte1<<16 | byte2<<8 | byte3); `mem_bytes`
 * tells the dumper the geometry (4096 = 4K, 1024 = 1K, 320 = Mini). Returns the backdoor
 * class detected and writes a summary to *out. On NOCSIF_FM11_NONE the card is not a Fudan
 * clone; the caller falls back to the dictionary dump path. */
nocsif_fm11_backdoor_t nocsif_nfc_fm11_run(uint32_t uid32, uint32_t mem_bytes,
                                           nocsif_fm11_result_t *out);

#ifdef __cplusplus
}
#endif
