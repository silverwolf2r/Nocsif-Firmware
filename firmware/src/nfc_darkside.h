/*
 * NocSif — MIFARE Classic card-only key recovery ("dark side" of the PRNG weakness).
 *
 * Recovers a FIRST sector key from a weak-PRNG MIFARE Classic card that has NO known key,
 * bootstrapping the existing nested attack from zero knowledge. The card's 16-bit nonce PRNG
 * is deterministic across power-on resets; by replaying chosen reader-auth frames with
 * controlled parity, the 4-bit encrypted NACK / silence response leaks partial keystream
 * information that constrains the LFSR state. After enough samples the solver searches a
 * reduced candidate space and rolls the state back to the 48-bit key.
 *
 * Reuses the crapto1 primitives (filter, lfsr_rollback, crypto1_word) already vendored in
 * mfkey32.c. NO CRYPTO1 cipher math is modified — only a new recovery entry point for the
 * common-prefix / NACK-parity constraint is added.
 *
 * Self-contained: pure computation (the RF collection lives in nfc.cpp). Safe on any task.
 * PSRAM-backed scratch freed per solve. See docs/NFC-CHECKLIST.md (TL16).
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Progress callback, same convention as mfkey32.h. */
typedef void (*nocsif_darkside_progress_cb)(void *ctx, int permille);

typedef enum {
    NOCSIF_DARKSIDE_OK = 0,         /* key recovered -> key_out valid                      */
    NOCSIF_DARKSIDE_NO_SOLUTION,    /* samples didn't converge to a unique key              */
    NOCSIF_DARKSIDE_NO_MEMORY,      /* PSRAM scratch allocation failed                     */
    NOCSIF_DARKSIDE_BAD_PARAM,      /* NULL output / insufficient samples                  */
    NOCSIF_DARKSIDE_HARD_PRNG,      /* card nonce is not predictable (hardened PRNG)        */
} nocsif_darkside_result_t;

/* One darkside sample: the RF layer collects one per power-cycle+auth exchange.
 *
 * The reader sends AUTH, the card replies with nt. The reader then sends 8 bytes of
 * {nr}{ar} packed with controlled parity (PAR_TX_NONE). The card's response:
 *   - 4-bit encrypted NACK = parity mismatch (the NACK keystream leaks LFSR bits)
 *   - Silence (timeout)    = parity matched but crypto answer wrong
 *
 * `nt`      — the tag nonce (plaintext, deterministic on a weak-PRNG card)
 * `nr`      — the 32-bit reader nonce we chose (bits [7:5] vary across the 8 variants)
 * `ar`      — the 32-bit reader answer we sent (can be anything — wrong key anyway)
 * `par`     — the 8 parity bits we sent with {nr}{ar} (bit i = parity of byte i)
 * `ks`      — the raw 4-bit encrypted NACK from the card (solver XORs with NAK internally)
 * `received_nack` — true if the card sent a NACK (parity error); false if silent      */
typedef struct {
    uint32_t nt;
    uint32_t nr;
    uint32_t ar;
    uint8_t  par;             /* bit i = parity bit sent for byte i of {nr||ar}          */
    uint8_t  ks;              /* raw 4-bit encrypted NACK (valid when received_nack)      */
    bool     received_nack;   /* true = got 4-bit NACK; false = silence (timeout)         */
} nocsif_darkside_sample_t;

/* A complete darkside collection for one target sector. The RF layer populates this across
 * multiple field-reset cycles: for each of 8 parity variants (keeping nr the same except
 * bits [7:5], which take values 0-7) it records whether the card NACKed and what the NACK bits
 * were. The solver needs at least one COMPLETE 8-variant set (all 8 variants NACKed); a partial set
 * can't constrain the LFSR. The candidate states from that one set are disambiguated to the unique
 * key by forward-verifying each against the card (see classic_darkside), not by set intersection. */
#define NOCSIF_DARKSIDE_VARIANTS   8    /* 2^3 parity-flip variants per attempt             */
#define NOCSIF_DARKSIDE_MAX_SETS   8    /* max independent attempts before giving up         */

typedef struct {
    uint32_t uid;                       /* card UID (4-byte, MSB-first u32)                 */
    uint8_t  block;                     /* target block number for auth                     */
    uint8_t  key_type;                  /* 0x60 = key A, 0x61 = key B                       */
    int      n_sets;                    /* how many complete 8-variant sets were collected   */
    struct {
        nocsif_darkside_sample_t s[NOCSIF_DARKSIDE_VARIANTS];
        int  n_nacks;                   /* how many of the 8 variants got a NACK            */
    } sets[NOCSIF_DARKSIDE_MAX_SETS];
} nocsif_darkside_collection_t;

/* Recover the 6-byte sector key from a darkside collection. The solver uses the NACK
 * parity oracle + encrypted NACK keystream to constrain the LFSR state via a common-prefix
 * search, then rolls back to the 48-bit key. Reuses the crapto1 primitives from mfkey32.c.
 *
 * On NOCSIF_DARKSIDE_OK, key_out[0..5] holds the key MSB-first. Blocks for the solve
 * (~seconds on-watch, PSRAM scratch freed per solve). Pure computation — no hardware/SPI.
 *
 * Returns NOCSIF_DARKSIDE_NO_SOLUTION if the samples don't converge (collect more), or
 * NOCSIF_DARKSIDE_HARD_PRNG if the nonces show a hardened PRNG. */
nocsif_darkside_result_t nocsif_darkside_solve(const nocsif_darkside_collection_t *col,
                                               uint8_t key_out[6],
                                               nocsif_darkside_progress_cb progress,
                                               void *ctx);

/* --- RF collection (fixed-nonce darkside acquisition) ---------------------------------------
 *
 * One exchange with the card: power-cycle + WUPA/SELECT + AUTH (observe the tag nonce nt), then
 * send {nr}{ar} with the 8 parity bits in `par` (bit i = parity for byte i of {nr||ar}). The card
 * answers with a 4-bit encrypted NACK iff ALL 8 parity bits decrypt correctly, else it is silent.
 *
 * The collector drives this through a callback so the whole parity-search state machine is pure and
 * host-testable (a simulated card can stand in for the RF layer). The callback:
 *   - returns false  => card/link lost, abort.
 *   - *nt_out        => the tag nonce seen this exchange (collector checks it stayed fixed).
 *   - *nack_out,*ks  => true + the raw 4-bit encrypted NACK, or false (silence/timeout).            */
typedef bool (*nocsif_darkside_send_cb)(void *ctx,
                                        uint32_t nr, uint32_t ar, uint8_t par,
                                        uint32_t *nt_out, bool *nack_out, uint8_t *ks_out);

/* Collect a darkside sample set into `col` by driving `send`. First probes that the tag nonce is
 * repeatable (fixed-nonce darkside needs it); returns NOCSIF_DARKSIDE_HARD_PRNG if it will not
 * settle. Then, for 8 nr-variants (bits [7:5]), searches the transmitted parity until the card
 * NACKs and records the NACK-producing parity + nibble. Stops at the first full 8-NACK set (enough
 * for the parity-constrained solve) or NOCSIF_DARKSIDE_MAX_SETS. Returns NOCSIF_DARKSIDE_OK only if a
 * COMPLETE 8-NACK set was captured (hand `col` to nocsif_darkside_solve); a partial-only capture
 * returns NOCSIF_DARKSIDE_NO_SOLUTION (re-collect). HARD_PRNG if the nonce won't settle; BAD_PARAM on
 * NULL args. Pure computation + callbacks — no hardware/SPI of its own. */
nocsif_darkside_result_t nocsif_darkside_collect(uint32_t uid, uint8_t block, uint8_t key_type,
                                                 nocsif_darkside_send_cb send, void *ctx,
                                                 nocsif_darkside_collection_t *col,
                                                 nocsif_darkside_progress_cb progress, void *pctx);

/* On-device known-answer self-test: exercises the solver against a baked-in test vector
 * (synthetic NACK samples generated from a known key) and returns true iff the expected
 * key is recovered. No hardware needed. Logs PASS/FAIL. */
bool nocsif_darkside_selftest(void);

#ifdef __cplusplus
}
#endif
