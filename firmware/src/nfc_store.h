/*
 * NocSif — durable saved-tag store (SV16). See ui.c's Saved-Tags screens for the front/cache.
 *
 * WHAT: makes the NFC saved-tag library survive a reboot. Three layers:
 *   - a COMPACT NVS index ("nfc" namespace, one packed blob) holding just enough per tag to rebuild
 *     the list + the identity detail + the clone/emulate source (id, name, source, tech/family, UID,
 *     ATQA/SAK, geometry, writable, NDEF window, read time/GPS, dump length). The nvs partition is only
 *     24 KB and is SHARED with Wi-Fi creds / BLE bonds / passcode / settings, so the index is kept
 *     small — only USED slots are serialized, ~150 B each.
 *   - the per-tag RAW memory image at /sd/nfc/<id>.bin (the clone-grade dump; reloaded for the saved
 *     detail's memory map, SV9).
 *   - a portable text export at /sd/nfc/<id>.nfc (key=value header + hex, SV13) — the import source and
 *     the share form. A user can also drop a hand-made/other-watch .nfc in over USB File Share.
 *
 * WHERE IT RUNS: synchronous and callable from the LVGL task, exactly like netstore.c — SD I/O claims
 * the card away from File Share and holds the short FAT lock; NVS I/O goes through nocsif_flash_safe_call
 * so a PSRAM-stacked caller (taskLVGL) never trips IDF's cache-disabled SP assert. No hardware radio, no
 * long transceive — this is small-file metadata, not the RF read path.
 *
 * The UI keeps its own in-RAM list (s_nfc_saved[]) as the front/cache; these calls are how it loads at
 * init and persists every mutation. The id is the slot index (0..NOCSIF_NFC_STORE_MAX-1) and is also the
 * .bin / .nfc filename stem, stable across reboots.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "nfc.h"          /* nocsif_nfc_info_t / nocsif_nfc_family_t */

#ifdef __cplusplus
extern "C" {
#endif

#define NOCSIF_NFC_STORE_MAX       16      /* saved-tag slots (matches the old session-RAM cap)        */
#define NOCSIF_NFC_STORE_DUMP_MAX  4096    /* raw dump cap (matches nfc.cpp s_dump_cap)                */
#define NOCSIF_NFC_STORE_NAME_MAX  24      /* user name incl. NUL                                      */
#define NOCSIF_NFC_STORE_NOTE_MAX  64      /* SV5 owner note incl. NUL                                 */
#define NOCSIF_NFC_STORE_FOLDER_MAX 20     /* SV12 folder/label incl. NUL ("" = unfiled)               */
#define NOCSIF_NFC_STORE_WHEN_MAX  40      /* RTC date+clock stamp incl. NUL                           */
#define NOCSIF_NFC_STORE_DIR       "/sd/nfc"
#define NOCSIF_NFC_STORE_FNAME_MAX 64      /* a basename like "3.nfc" incl. NUL                        */
#define NOCSIF_NFC_STORE_NO_ID     0xFF    /* rec.id sentinel = "allocate a free slot"                 */

/* How a saved tag entered the library (SV15 metadata). */
typedef enum {
    NOCSIF_NFC_SRC_READ = 0,   /* saved from a live read              */
    NOCSIF_NFC_SRC_IMPORT,     /* imported from a .nfc file           */
    NOCSIF_NFC_SRC_CLONE,      /* duplicated from another saved tag   */
} nocsif_nfc_src_t;

/* One saved-tag record as the UI exchanges it with the store. `info` carries the clone-grade identity
 * (full this session; the compact subset the index persists after a reboot). The stamp + name + source
 * + emulated count are the owner-side metadata. dump_len is the byte length of /sd/nfc/<id>.bin. */
typedef struct {
    uint8_t           id;                              /* slot == filename stem; NO_ID on a fresh add  */
    char              name[NOCSIF_NFC_STORE_NAME_MAX];
    char              note[NOCSIF_NFC_STORE_NOTE_MAX];     /* SV5  owner note (may be empty)           */
    char              folder[NOCSIF_NFC_STORE_FOLDER_MAX]; /* SV12 folder/label ("" = unfiled)         */
    nocsif_nfc_info_t info;
    uint16_t          emulated;                        /* SV15 ×emulated counter                       */
    uint8_t           source;                          /* nocsif_nfc_src_t                             */
    bool              has_time;
    char              when[NOCSIF_NFC_STORE_WHEN_MAX]; /* RTC date + clock at save                     */
    bool              has_gps;
    double            lat_deg, lon_deg;                /* signed decimal degrees                       */
    uint32_t          dump_len;                        /* bytes in /sd/nfc/<id>.bin (0 = no dump)      */
} nocsif_nfc_saved_rec_t;

/* Open the NVS handle and load the compact index into the module cache. Idempotent; safe to call every
 * time the NFC app opens. Returns the number of saved entries now in the index (0 on a fresh install or
 * if NVS is unavailable — the library then behaves as the old RAM-only store). */
int nocsif_nfc_store_init(void);

/* Expand index slot `i` (0..MAX-1) into `out`. Returns false for an empty slot. No hardware access —
 * reads the module cache (safe on the LVGL task); this is the "load the list at init" primitive. */
bool nocsif_nfc_store_get(int i, nocsif_nfc_saved_rec_t *out);

/* Create or overwrite a saved tag. If rec->id is NOCSIF_NFC_STORE_NO_ID a free slot is allocated and its
 * id written back into *rec (and into *out_id when non-NULL); otherwise rec->id's slot is overwritten.
 * When `dump`/`dump_len` are given the raw image is written to /sd/nfc/<id>.bin and the portable
 * /sd/nfc/<id>.nfc export is (re)written; rec->dump_len is updated. Always rewrites the NVS index.
 * Returns ESP_OK, or an error (the NVS write still succeeds even if the SD write fails — the list
 * survives without the dump). *reason (optional) gets a short human string on a soft failure. */
esp_err_t nocsif_nfc_store_put(nocsif_nfc_saved_rec_t *rec, const uint8_t *dump, size_t dump_len,
                               uint8_t *out_id, const char **reason);

/* Persist a metadata-only change (rename, ×emulated bump) for rec->id: updates the NVS index only, no SD
 * I/O. Returns ESP_OK or an NVS error. */
esp_err_t nocsif_nfc_store_touch(const nocsif_nfc_saved_rec_t *rec);

/* Delete slot `id`: drop it from the index (rewrite NVS) and remove /sd/nfc/<id>.{bin,nfc}. ESP_OK even
 * if the SD files were already gone. */
esp_err_t nocsif_nfc_store_delete(uint8_t id);

/* Read /sd/nfc/<id>.bin into buf (<= cap). Returns the byte count (0 if no dump / no card / absent).
 * SD read under the claim+lock; call it off the render fast-path (once per detail open is fine). */
size_t nocsif_nfc_store_load_dump(uint8_t id, uint8_t *buf, size_t cap);

/* (Re)write /sd/nfc/<id>.nfc from rec (+ optional dump) and copy its full path into out_path. Used by the
 * saved detail's Export action (SV13); the file already exists from the save, so this mainly surfaces the
 * path and refreshes it. Returns ESP_OK or an error. */
esp_err_t nocsif_nfc_store_export(const nocsif_nfc_saved_rec_t *rec, const uint8_t *dump, size_t dump_len,
                                  char *out_path, size_t out_len);

/* Parse a /sd/nfc/<basename> .nfc text file into *rec (+ its hex dump into dump[<=cap], *dump_len set).
 * rec->id is left NOCSIF_NFC_STORE_NO_ID so the caller store_put()s it into a free slot. Returns ESP_OK
 * or an error (bad path / not a NocSif .nfc / parse failure). */
esp_err_t nocsif_nfc_store_import(const char *basename, nocsif_nfc_saved_rec_t *rec,
                                  uint8_t *dump, size_t cap, size_t *dump_len);

/* Snapshot the basenames of importable .nfc files under /sd/nfc (sorted). `names` is a caller array of
 * [max][NOCSIF_NFC_STORE_FNAME_MAX]; returns the count written. One claim+lock pass. */
int nocsif_nfc_store_list_nfc(char (*names)[NOCSIF_NFC_STORE_FNAME_MAX], int max);

/* SV14 — storage usage: total bytes of /sd/nfc/*.{bin,nfc} (0 if no card) and the saved-entry count from
 * the index. Either out pointer may be NULL. The byte total is one claim+lock directory pass, BOUNDED
 * (entry cap + wall-clock cap + periodic yield) because the caller is the core-1 LVGL task; when a
 * cap cut the pass short, *partial (optional) is set and the total is a lower bound. */
void nocsif_nfc_store_usage(uint32_t *sd_bytes, int *count, bool *partial);

/* ---- generic small-blob key/value in the shared "nfc" NVS namespace (J2/J3/J4/J5 fusion store) ----
 *
 * A tiny durable blob store reusing this module's single NVS handle + the flash-safe shim, so another
 * NFC feature (e.g. the tap-action bind table) persists through here rather than opening its own handle
 * to the same namespace. `key` is a short NVS key distinct from this module's own "idx" index blob.
 * Both route every NVS op through nocsif_flash_safe_call (PSRAM-stacked callers are safe). Keep blobs
 * small — the nvs partition is 24 KB and shared with Wi-Fi creds / BLE bonds / passcode / settings. */

/* Save `len` bytes from `buf` under `key`. Returns ESP_OK, or an NVS error (incl. when NVS is
 * unavailable this session). */
esp_err_t nocsif_nfc_store_kv_save(const char *key, const void *buf, size_t len);

/* Load up to *len bytes for `key` into `buf`; on success *len is set to the stored length. Returns
 * ESP_OK, ESP_ERR_NVS_NOT_FOUND when the key is absent, or another NVS error. */
esp_err_t nocsif_nfc_store_kv_load(const char *key, void *buf, size_t *len);

/* ---- K2 — per-record recovered-key store (CRYPTO1 sector keys attached to a saved tag) ------------
 *
 * The sector keys recovered/captured for a saved MIFARE Classic tag (dictionary dump, nested, mfkey32)
 * are persisted ON THE RECORD — keyed off the saved slot id, NOT the UID — so they reload with the tag
 * and future work on it starts from the keys already known. Stored as a compact blob through the kv
 * store above (shared "nfc" NVS namespace, one "k<id>" key per record): a small header + only the
 * KNOWN keys as {sector, slot, key} triplets. No fixed per-sector array, so a sparsely-recovered card
 * costs a handful of bytes, and the whole thing is bounded to NOCSIF_NFC_KEYS_MAX triplets (the nvs
 * partition is 24 KB and shared with Wi-Fi creds / BLE bonds / passcode / settings). Reload-with-tag is
 * also implicit: nocsif_nfc_store_put() auto-extracts any keys spliced into a Classic dump's sector
 * trailers into this blob at save time, so a save-after-read carries its keys with no caller plumbing.
 * All ops route NVS through nocsif_flash_safe_call (PSRAM-stacked callers are safe); no SD I/O. */

#define NOCSIF_NFC_KEY_LEN   6             /* CRYPTO1 sector key length (matches keydict)             */
#define NOCSIF_NFC_KEYS_MAX  48            /* known sector keys stored per record (bounded; NVS tight)*/
#define NOCSIF_NFC_KEY_SLOT_A 0            /* ent.slot — key opens the sector with Key A              */
#define NOCSIF_NFC_KEY_SLOT_B 1            /* ent.slot — key opens the sector with Key B              */
#define NOCSIF_NFC_KEY_SECTOR_ANY 0xFF     /* ent.sector — sector not known (e.g. a captured key)     */

typedef struct nocsif_nfc_keys_s {
    uint8_t count;                         /* 0..NOCSIF_NFC_KEYS_MAX                                  */
    struct {
        uint8_t sector;                    /* 0..39, or NOCSIF_NFC_KEY_SECTOR_ANY                     */
        uint8_t slot;                      /* NOCSIF_NFC_KEY_SLOT_A / _B                              */
        uint8_t key[NOCSIF_NFC_KEY_LEN];
    } ent[NOCSIF_NFC_KEYS_MAX];
} nocsif_nfc_keys_t;

/* Load record `id`'s key set into *out (zeroed first). Returns the number of keys (0 if none / absent /
 * NVS unavailable). No hardware access beyond the routed NVS read — LVGL-task- and worker-safe. */
int nocsif_nfc_store_keys_load(uint8_t id, nocsif_nfc_keys_t *out);

/* Merge one recovered key into record `id`'s key set and persist it: a key already present for the same
 * (sector, slot) is overwritten (newest recovery wins), a new (sector, slot) is appended while there is
 * room, and an exact duplicate is a no-op. *was_new (optional) is true iff a brand-new triplet was added
 * (not an overwrite / dup). `sector` may be NOCSIF_NFC_KEY_SECTOR_ANY. Returns ESP_OK, ESP_ERR_NO_MEM
 * when the set is full, or an NVS error. */
esp_err_t nocsif_nfc_store_keys_add(uint8_t id, uint8_t sector, uint8_t slot,
                                    const uint8_t key[NOCSIF_NFC_KEY_LEN], bool *was_new);

/* Drop record `id`'s whole key set (called when the record is deleted). ESP_OK even if absent. */
esp_err_t nocsif_nfc_store_keys_delete(uint8_t id);

#ifdef __cplusplus
}
#endif
