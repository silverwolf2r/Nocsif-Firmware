/*
 * NocSif — mfkey32 sector-key recovery (NFC TL2 / P3).
 *
 * Recovers a MIFARE Classic sector key from a reader's CRYPTO1 authentication to the operator's
 * OWN emulated card (authorized testing on owned hardware). CRYPTO1 is broken reader-side, so a
 * reader that authenticates to our emulated card leaks the sector key: from the (chosen) tag nonce
 * `nt` and two observed encrypted reader responses {nr}{ar} to the same key, the LFSR state — and
 * thus the 48-bit key — is recoverable on-device. This works even against hardened-nonce cards
 * because the weakness is in the READER's exchange, not the card's nonce generator.
 *
 * Self-contained compact crapto1 (the classic bla/Nethemba recovery, matching the forward cipher
 * already in rfal_mf1.cpp). Pure computation — NO hardware/flash/SPI access — so it is safe to run
 * from any task (it does not have the SPI3/flash restrictions the NFC worker's I/O path has). The
 * meet-in-the-middle scratch (~a few MB of half-state tables) is PSRAM-backed and freed per solve;
 * the caller's stack stays tiny. See docs/NFC-CHECKLIST.md (TL2) and docs/research/mfkey32.md.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Progress / keep-alive callback invoked periodically during a solve (every ~chunk of work), so a
 * long (multi-second) recovery on a WDT-watched task can yield / feed the idle task and the UI can
 * show life. `permille` is a coarse 0..1000 progress estimate. May be NULL. */
typedef void (*nocsif_mfkey_progress_cb)(void *ctx, int permille);

typedef enum {
    NOCSIF_MFKEY_OK = 0,        /* exactly one key recovered -> key_out valid            */
    NOCSIF_MFKEY_NO_SOLUTION,   /* ran, but no unique key (capture another pair)         */
    NOCSIF_MFKEY_NO_MEMORY,     /* could not allocate the PSRAM recovery scratch         */
    NOCSIF_MFKEY_BAD_PARAM,     /* NULL out / too few pairs / degenerate input           */
} nocsif_mfkey_result_t;

/* One observed reader response: the encrypted reader nonce {nr} and answer {ar}, big-endian u32,
 * exactly as seen on the wire after the reader authenticated to our emulated card. */
typedef struct { uint32_t nr, ar; } nocsif_mfkey_pair_t;

#define NOCSIF_MFKEY_MIN_PAIRS 2
#define NOCSIF_MFKEY_MAX_PAIRS 4

/* mfkey32 recovery of the 6-byte sector key from one tag nonce `nt` (which the emulator chose and
 * replied with) and `n_pairs` encrypted reader responses captured to the SAME key/sector (all with
 * that same `nt`). `uid` is the 4-byte emulated UID as a u32 (byte0<<24 ... byte3). Needs >= 2 pairs
 * (classic mfkey32); a 3rd/4th pair removes the rare 2-pair key ambiguity. On NOCSIF_MFKEY_OK,
 * key_out[0..5] holds the key MSB-first. Blocks for the solve (~a few seconds on-watch); feed
 * `progress` so a watchdog-watched caller can yield. */
nocsif_mfkey_result_t nocsif_mfkey32_solve(uint32_t uid, uint32_t nt,
                                           const nocsif_mfkey_pair_t *pairs, int n_pairs,
                                           uint8_t key_out[6],
                                           nocsif_mfkey_progress_cb progress, void *ctx);

/* On-device correctness proof (P3): runs the recovery against a baked-in known-answer vector and
 * returns true iff it recovers the expected key. No hardware, no capture needed — this is how the
 * solver is validated on the watch independently of a live reader. Logs the outcome. `progress` is
 * the same keep-alive callback nocsif_mfkey32_solve takes: pass the worker's WDT-feeding callback
 * when running on a watchdog-watched task (the solve is multi-second), or NULL off-device. */
bool nocsif_mfkey32_selftest(nocsif_mfkey_progress_cb progress, void *ctx);

/* ---- Nested / static-nested sector-key recovery (NFC TL3 / TL4) -----------------------------
 *
 * Once ONE sector key is known, the remaining keys of the SAME card fall to the nested attack. While
 * authenticated to the known sector (an encrypted session), a nested AUTH to a target sector makes the
 * card send its tag nonce ENCRYPTED under the unknown target key. The reader observes the encrypted
 * nonce `nt_enc` plus its 4 raw parity bits; the PLAINTEXT nonce `nt` is recoverable because the card's
 * 16-bit nonce PRNG is predictable:
 *   - classic nested (TL3): nt = prngSuccessor(reference_nonce, distance), the distance calibrated from
 *     a known sector (the weak free-running PRNG);
 *   - static nested (TL4): the card's nonce is fixed, so `nt` is that constant (distance 0).
 * In both cases `ks1 = nt_enc ^ nt` is 32 bits of CRYPTO1 keystream produced from the target key, and
 * the same crapto1 recovery that backs mfkey32 inverts it. One nonce under-determines the 48-bit key
 * (~2^16 candidates); two or more nonces with DISTINCT plaintext values (classic: different reference
 * nonces; static: the card's two static values) intersect to the unique key. This is pure computation —
 * the on-device RF nested exchange lives in rfal_mf1.cpp; honest timing limits are in
 * docs/research/mfkey32.md / docs/research/nested.md. See docs/NFC-CHECKLIST.md (TL3 / TL4). */

/* One captured nested authentication to a target sector. */
typedef struct {
    uint32_t nt;       /* predicted/known PLAINTEXT tag nonce (classic: suc(ref,dist); static: the const) */
    uint32_t nt_enc;   /* observed ENCRYPTED tag nonce, big-endian u32 (as sent by the card)             */
    uint8_t  par[4];   /* the 4 raw parity bits received with the encrypted nonce bytes                  */
} nocsif_nested_nonce_t;

#define NOCSIF_NESTED_MIN_NONCES 2
#define NOCSIF_NESTED_MAX_NONCES 4

/* Recover the 6-byte target sector key from `n` nested nonces captured to the SAME target key on a card
 * with the 4-byte `uid` (byte0<<24 ... byte3). Needs >= 2 nonces with DISTINCT plaintext values to pin
 * the key uniquely; identical/too-few nonces return NOCSIF_MFKEY_NO_SOLUTION (capture another distinct
 * nonce). On NOCSIF_MFKEY_OK, key_out[0..5] holds the key MSB-first. Blocks for the solve (~a few
 * seconds on-watch, PSRAM scratch freed per solve); feed `progress` so a watchdog-watched caller yields.
 * Pure computation — no hardware/flash/SPI; safe on any task including the NFC worker. */
nocsif_mfkey_result_t nocsif_nested_solve(uint32_t uid,
                                          const nocsif_nested_nonce_t *nonces, int n,
                                          uint8_t key_out[6],
                                          nocsif_mfkey_progress_cb progress, void *ctx);

/* On-device correctness proof (TL3/TL4): runs nocsif_nested_solve against a baked-in known-answer
 * vector (two distinct nonces generated by the forward cipher) and returns true iff it recovers the
 * expected key. No hardware/card needed — how the nested solver is validated on the watch. Logs it.
 * `progress` is the solver's keep-alive callback: pass the worker's WDT-feeding callback on a
 * watchdog-watched task (the solve is multi-second), or NULL off-device. */
bool nocsif_nested_selftest(nocsif_mfkey_progress_cb progress, void *ctx);

/* True when the PSRAM meet-in-the-middle recovery scratch (~5.8 MB, two half-tables) can be allocated
 * right now; false when free PSRAM is below the floor. Both the self-test and every real recovery need
 * it, so a false here means "free up memory and retry", not a broken solver. Always true on the host
 * test build. */
bool nocsif_mfkey_scratch_ready(void);

#ifdef __cplusplus
}
#endif
