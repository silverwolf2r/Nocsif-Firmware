/*
 * NocSif — MIFARE Classic CRYPTO1 key-dictionary manager (NFC TL6).
 *
 * WHAT: owns the active key set the Classic dictionary attack (nfc.cpp classic_dump) and the nested /
 * autopwn anchor search try. Replaces the old fixed built-in list + the ST7 "std / extended / off"
 * toggle stub with a real, persisted manager:
 *   - a MODE (standard / extended / custom / off), persisted in the shared "nocsif" NVS namespace as
 *     one i32 (nfc.kd.mode) — one byte of the tight 24 KB partition;
 *   - a built-in STANDARD head (the published factory / MAD / NDEF / vendor / transit keys that open
 *     the vast majority of un-diversified tags) and an EXTENDED extras list, both `const` in flash
 *     (no RAM cost);
 *   - a CUSTOM operator key list, persisted as a compact NVS blob (own "nfckd" namespace, only the
 *     used keys, <= NOCSIF_KEYDICT_CUSTOM_MAX * 6 B) AND mirrored to a human-readable text file at
 *     /sd/nfc/keys/custom.dic so the owner can view / hand-edit / drop one in over USB File Share.
 *
 * ACTIVE SET (what the worker tries, in order): the CUSTOM keys first (operator keys lead, since a
 * diversified card's own key is worth trying before the generic list), then the MODE's base set:
 *   - standard : built-in STD head
 *   - extended : built-in STD head + EXTENDED extras
 *   - custom   : nothing extra (custom keys only)
 *   - off      : nothing at all (the dictionary attack is skipped — count() == 0)
 * KEPT BOUNDED on purpose: the dump is a synchronous per-sector attack that holds the SD/SPI3 lock
 * (~45 ms per key re-select), so the active set is capped well under a task-WDT budget. A giant
 * multi-thousand-key list belongs in a future chunked/async loader, NOT this synchronous path.
 *
 * WHERE IT RUNS: init + the mutations (add / remove / import / set-mode) are LVGL-task calls — NVS via
 * nocsif_flash_safe_call, SD via the sdfs claim + FAT lock, exactly like nfc_store.c. The query path
 * (mode / count / get) touches only RAM + flash-`const` and takes NO flash/SPI/SD, so the NFC worker
 * (classic_find_key) and the LVGL getters can call it freely. See docs/NFC-CHECKLIST.md (TL6).
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NOCSIF_KEYDICT_KEY_LEN     6
#define NOCSIF_KEYDICT_ULC_KEY_LEN 16      /* Ultralight-C 2K-3DES key length                         */
#define NOCSIF_KEYDICT_CUSTOM_MAX  64      /* operator custom keys (NVS blob + SD mirror)             */
#define NOCSIF_KEYDICT_DIR         "/sd/nfc/keys"
#define NOCSIF_KEYDICT_CUSTOM_FILE "custom.dic"

typedef enum {
    NOCSIF_KEYDICT_STD = 0,   /* built-in STANDARD head only                                   */
    NOCSIF_KEYDICT_EXT,       /* STANDARD head + EXTENDED extras                               */
    NOCSIF_KEYDICT_CUSTOM,    /* operator CUSTOM keys only                                     */
    NOCSIF_KEYDICT_OFF,       /* no dictionary — the dictionary attack is skipped              */
} nocsif_keydict_mode_t;

/* Load the mode + the custom-key list from NVS into the module cache (idempotent; safe to call every
 * time an NFC screen opens). Returns the active-set key count. In safe mode / with no NVS it still
 * works from the built-in sets (custom list stays empty). */
int nocsif_keydict_init(void);

/* Current mode + its label ("standard" / "extended" / "custom" / "off"). No flash — LVGL-task-safe. */
nocsif_keydict_mode_t nocsif_keydict_mode(void);
const char *nocsif_keydict_mode_str(void);

/* Persist a new mode (NVS i32) and take effect immediately for the next dictionary run. */
void nocsif_keydict_set_mode(nocsif_keydict_mode_t m);

/* ---- active-set query (NO flash/SPI/SD — safe on the NFC worker + the LVGL task) --------------- */

/* How many keys nocsif_keydict_get(0 .. count-1) will yield for the active mode (custom + base). */
int  nocsif_keydict_count(void);

/* Dictionary-on-read "scan everything" view: custom + std + ext regardless of mode (OFF -> 0). Used
 * by the automatic Classic read dump so a default key is never skipped for being out of the active
 * mode; nocsif_keydict_scan_get(0 .. scan_count-1) yields each key (custom, then std, then ext). */
int  nocsif_keydict_scan_count(void);
bool nocsif_keydict_scan_get(int i, uint8_t out[NOCSIF_KEYDICT_KEY_LEN]);

/* BIG-tier scan: custom + std + ext + the full ~2475-key KD_BIG dictionary (Momentum/Proxmark defaults),
 * same head-first ordering. For the EXPLICIT dictionary-attack / autopwn action ONLY — the per-tap auto
 * read keeps the small scan_count set so it never runs thousands of keys per tap. OFF -> 0. */
int  nocsif_keydict_scan_big_count(void);
bool nocsif_keydict_scan_big_get(int i, uint8_t out[NOCSIF_KEYDICT_KEY_LEN]);

/* Ultralight-C 2K-3DES key dictionary (16-byte keys, NOT 4-byte UL-EV1 PWDs). Flash-const, mode-
 * independent; fed one at a time into the UL-C mutual-AUTHENTICATE probe. */
int  nocsif_keydict_ulc_count(void);
bool nocsif_keydict_ulc_get(int i, uint8_t out[NOCSIF_KEYDICT_ULC_KEY_LEN]);
/* Copy active-set key `i` (0-based, across custom then the mode's base set) into out[6]. False on a
 * bad index. The order matches classic_find_key's iteration. */
bool nocsif_keydict_get(int i, uint8_t out[NOCSIF_KEYDICT_KEY_LEN]);

/* ---- manager-UI breakdown (RAM only) ---------------------------------------------------------- */
int  nocsif_keydict_custom_count(void);    /* operator custom keys currently stored             */
int  nocsif_keydict_base_count(void);      /* built-in keys the active mode contributes (0 for custom/off) */
bool nocsif_keydict_custom_get(int i, uint8_t out[NOCSIF_KEYDICT_KEY_LEN]);  /* list a custom key */

/* Fixed sizes of the built-in tiers, for the manager's "what is in the dictionary" breakdown. Pure
 * flash-`const` — LVGL-task-safe and mode-independent (unlike base_count, which tracks the active mode).
 * big = the ~2475-key recovery-only tier (scan_big); the UL-C list is nocsif_keydict_ulc_count(). */
int  nocsif_keydict_std_count(void);       /* built-in STANDARD head size                        */
int  nocsif_keydict_ext_count(void);       /* built-in EXTENDED extras size                       */
int  nocsif_keydict_big_count(void);       /* built-in BIG (Momentum/Proxmark) tier size          */

/* ---- mutations (persist NVS + rewrite the SD mirror; LVGL-task calls) -------------------------- */

/* Add one key to the custom list (deduped against the custom list AND the built-in sets, so a dup is
 * a no-op returning ESP_OK). ESP_ERR_NO_MEM when the custom list is full. */
esp_err_t nocsif_keydict_custom_add(const uint8_t key[NOCSIF_KEYDICT_KEY_LEN]);
/* Remove custom key `i` (0-based). ESP_ERR_INVALID_ARG on a bad index. */
esp_err_t nocsif_keydict_custom_remove(int i);
/* Drop every custom key. */
esp_err_t nocsif_keydict_custom_clear(void);

/* Import keys from every /sd/nfc/keys/*.dic file (one 12-hex-char key per line) into the custom list,
 * deduped + bounded to NOCSIF_KEYDICT_CUSTOM_MAX. Returns the number of NEW keys added (0 if none / no
 * card); *scanned (optional) gets the total valid keys seen across the files. One claim+lock pass. */
int nocsif_keydict_import_sd(int *scanned);

/* Replace the custom list with EXACTLY the keys in /sd/nfc/keys/custom.dic (the hand-editable mirror):
 * the file is the source of truth, so a key the owner deletes from the file is dropped (unlike
 * import_sd, which only merges NEW keys in). Deduped against the built-in sets + bounded; persists the
 * replaced list to NVS and rewrites the normalised mirror, keeping NVS + SD in sync with the owner's
 * edit. A no-op that leaves the list UNCHANGED when the card / file is absent (returns -1), so a missing
 * SD can never silently wipe the saved keys. Returns the new custom-key count (>= 0), or -1 on no card /
 * no file. *scanned (optional) gets the total valid keys seen in the file. One claim+lock pass. */
int nocsif_keydict_reload_sd(int *scanned);

/* ---- K2 — auto-fold: learn a key recovered/captured by the solvers ("backend automatic") -----------
 *
 * Fold a recovered CRYPTO1 key into the custom list so future reads try it, WITHOUT persisting yet:
 * deduped (against the built-in sets AND the custom list) and bounded to NOCSIF_KEYDICT_CUSTOM_MAX.
 * *was_new (optional) is true iff the key was newly added (false on a dup / when the list is full).
 * Persistence (NVS blob + the SD mirror) is batched: call nocsif_keydict_commit() ONCE after folding a
 * run's keys. Unlike the manual mutators, this is safe to call from the NFC worker (the custom-list
 * mutation is mutex-guarded here, and the lock-free query path the worker's dump uses is unchanged) —
 * BUT the caller must not hold the shared SD/SPI lock when it finally commits (the mirror rewrite takes
 * it). Returns ESP_OK (incl. dup) or ESP_ERR_NO_MEM when the custom list is full. */
esp_err_t nocsif_keydict_learn(const uint8_t key[NOCSIF_KEYDICT_KEY_LEN], bool *was_new);

/* Persist the custom list (NVS blob + SD mirror) iff it changed since the last commit / load. One SD
 * claim+lock pass; a no-op when nothing was learned. Call off the shared-SD-lock (LVGL task or the NFC
 * worker after it releases the read lock). */
void nocsif_keydict_commit(void);

#ifdef __cplusplus
}
#endif
