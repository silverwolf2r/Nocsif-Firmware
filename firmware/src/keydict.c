/*
 * NocSif — MIFARE Classic CRYPTO1 key-dictionary manager (NFC TL6). See keydict.h.
 *
 * Built-in STANDARD + EXTENDED key sets live `const` in flash. The operator CUSTOM list lives in a
 * small PSRAM array (every static internal byte shrinks the scarce contiguous int-DMA pool 1:1 — the
 * #314 coex_budget.ld guard is strict), persisted as a compact NVS blob (own "nfckd" namespace) via
 * nocsif_flash_safe_call and mirrored to /sd/nfc/keys/custom.dic via the sdfs claim + FAT lock. The
 * mode is one i32 in the shared "nocsif" settings namespace. The query path (count/get/mode) is pure
 * RAM + flash-`const` so the NFC worker can call it without touching flash/SPI/SD.
 */
#include "keydict.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include "nvs.h"
#include "esp_log.h"
#include "esp_heap_caps.h"   /* MALLOC_CAP_SPIRAM — keep the custom list OUT of the int-DMA pool */

#include "flash_safe.h"      /* nocsif_flash_safe_call / _init                        */
#include "settings.h"        /* mode persisted as one i32 in the "nocsif" namespace   */
#include "sdfs.h"            /* nocsif_sdfs_claim / _release (File-Share ownership)   */
#include "sdcard.h"          /* nocsif_sdcard_lock / _unlock (short FAT lock)         */

static const char *TAG = "keydict";

#define KLEN  NOCSIF_KEYDICT_KEY_LEN

/* ---- built-in STANDARD head ----------------------------------------------------------------------
 * The published factory / MAD / NDEF / vendor / transit keys that open the vast majority of
 * un-diversified Classic tags (the high-hit head of the Proxmark3 / Flipper-Momentum default lists).
 * Ordered most-common-first so a typical sector authenticates on an early key. Kept bounded: the dump
 * is a synchronous per-sector attack holding the SD/SPI3 lock (~45 ms per key re-select). */
static const uint8_t KD_STD[][KLEN] = {
    { 0xFF,0xFF,0xFF,0xFF,0xFF,0xFF },   /* factory default / blank transport        */
    { 0xA0,0xA1,0xA2,0xA3,0xA4,0xA5 },   /* NFC Forum MAD key A                       */
    { 0xD3,0xF7,0xD3,0xF7,0xD3,0xF7 },   /* NFC Forum public NDEF key                */
    { 0x00,0x00,0x00,0x00,0x00,0x00 },   /* all-zero                                 */
    { 0xB0,0xB1,0xB2,0xB3,0xB4,0xB5 },   /* MAD / infrastructure key B               */
    { 0xA5,0xA4,0xA3,0xA2,0xA1,0xA0 },   /* MAD access key A (reversed)              */
    { 0x89,0xEC,0xA9,0x7F,0x8C,0x2A },   /* MAD access key B                         */
    { 0xA0,0xB0,0xC0,0xD0,0xE0,0xF0 },   /* incrementing default                     */
    { 0xA1,0xB1,0xC1,0xD1,0xE1,0xF1 },   /* incrementing default                     */
    { 0xC0,0xC1,0xC2,0xC3,0xC4,0xC5 },   /* incrementing default                     */
    { 0xD0,0xD1,0xD2,0xD3,0xD4,0xD5 },   /* incrementing default                     */
    { 0xAA,0xBB,0xCC,0xDD,0xEE,0xFF },   /* common                                   */
    { 0x4D,0x3A,0x99,0xC3,0x51,0xDD },   /* common                                   */
    { 0x1A,0x98,0x2C,0x7E,0x45,0x9A },   /* common                                   */
    { 0x71,0x4C,0x5C,0x88,0x6E,0x97 },   /* common                                   */
    { 0x58,0x7E,0xE5,0xF9,0x35,0x0F },   /* common                                   */
    { 0xA0,0x47,0x8C,0xC3,0x90,0x91 },   /* common                                   */
    { 0x53,0x3C,0xB6,0xC7,0x23,0xF6 },   /* common                                   */
    { 0x8F,0xD0,0xA4,0xF2,0x56,0xE9 },   /* common                                   */
    { 0xB2,0x7C,0xCA,0xB3,0x0D,0xBD },   /* common                                   */
    { 0x5C,0x8F,0xF9,0x99,0x0D,0xA2 },   /* Mifare 1K EV1 (S50) signature block      */
    { 0x75,0xCC,0xB5,0x9C,0x9B,0xED },   /* Mifare 1K EV1 (S50) signature block      */
    { 0xD0,0x1A,0xFE,0xEB,0x89,0x0A },   /* Mifare 1K EV1 (S50) signature block      */
    { 0x4B,0x79,0x1B,0xEA,0x7B,0xCC },   /* Mifare 1K EV1 (S50) signature block      */
    { 0x48,0x23,0x74,0x13,0x86,0xAB },   /* Mifare Plus SE post-1K blocks            */
    { 0x32,0x65,0x87,0xC3,0xD1,0x7F },   /* Mifare Plus SE post-1K blocks            */
    { 0xFA,0xFA,0xFA,0xFA,0xFA,0xFA },   /* fitness / access vendor default          */
    { 0xFB,0xFB,0xFB,0xFB,0xFB,0xFB },   /* fitness / access vendor default          */
    { 0x5A,0x1B,0x85,0xFC,0xE2,0x0A },   /* transit (Wien) key B                     */
    { 0xD2,0xEC,0xE8,0xB9,0x39,0x5E },   /* library system default                   */
    { 0x14,0x94,0xE8,0x16,0x63,0xD7 },   /* NSCP default                             */
    { 0x7C,0x9F,0xB8,0x47,0x42,0x42 },   /* NFC Tools default                        */
    { 0xE0,0x00,0x00,0x00,0x00,0x00 },   /* cloner default                           */
    { 0xA6,0x45,0x98,0xA7,0x74,0x78 },   /* transit (RKF SL) key A                   */
    { 0x5C,0x59,0x8C,0x9C,0x58,0xB5 },   /* transit (RKF SL) key B                   */
    { 0xFC,0x00,0x01,0x87,0x78,0xF7 },   /* transit (Västtrafiken) key A             */
    { 0x00,0x00,0x0F,0xFE,0x24,0x88 },   /* transit (Västtrafiken) key B             */
    { 0x26,0x94,0x0B,0x21,0xFF,0x5D },   /* transit (RKF SL) key A                   */
    { 0x72,0x2B,0xFC,0xC5,0x37,0x5F },   /* transit (RKF Rejsekort) key A            */
    { 0xF1,0xD8,0x3F,0x96,0x43,0x14 },   /* transit (RKF Rejsekort) key B            */
    /* additional published vendor / access-control / intercom keys from the open-source default
     * dictionaries (Proxmark3 mfc_default_keys.dic / Flipper). All public — they only broaden the
     * no-recovery read coverage; a diversified card's real key still comes from the solver + auto-fold. */
    { 0xA2,0x2A,0xE1,0x29,0xC0,0x13 },   /* Vigik (intercom / building access)       */
    { 0x49,0xFA,0xE4,0xE3,0x84,0x9F },   /* Vigik                                    */
    { 0x38,0xFC,0xF3,0x30,0x72,0xE0 },   /* Vigik                                    */
    { 0x8A,0xD5,0x51,0x7B,0x4B,0x18 },   /* Vigik                                    */
    { 0x50,0x93,0x59,0xF1,0x31,0xB1 },   /* Vigik                                    */
    { 0x6C,0x78,0x92,0x8E,0x13,0x17 },   /* Vigik                                    */
    { 0x48,0x45,0x58,0x41,0x43,0x54 },   /* "HEXACT" access control (ASCII)          */
    { 0x2A,0x2C,0x13,0xCC,0x24,0x2A },   /* common access-control default            */
    { 0x50,0x4B,0x55,0x4C,0x4C,0x00 },   /* "PKULL" vendor default (ASCII)           */
    { 0xA9,0x3C,0x7A,0x3A,0xE2,0xF8 },   /* access-control vendor default            */
};
#define KD_STD_N  ((int)(sizeof KD_STD / sizeof KD_STD[0]))

/* ---- built-in EXTENDED extras ---------------------------------------------------------------------
 * Low-entropy / sequence defaults that appear in the public extended dictionaries and are NOT in the
 * STANDARD head. Still bounded so "extended" stays inside the synchronous dump's time budget; a truly
 * large list is an import (/sd/nfc/keys/*.dic) or a future chunked loader, never this flash array. */
static const uint8_t KD_EXT[][KLEN] = {
    { 0x00,0x00,0x00,0x00,0x00,0x01 },
    { 0x11,0x11,0x11,0x11,0x11,0x11 },
    { 0x22,0x22,0x22,0x22,0x22,0x22 },
    { 0x33,0x33,0x33,0x33,0x33,0x33 },
    { 0x44,0x44,0x44,0x44,0x44,0x44 },
    { 0x55,0x55,0x55,0x55,0x55,0x55 },
    { 0x66,0x66,0x66,0x66,0x66,0x66 },
    { 0x77,0x77,0x77,0x77,0x77,0x77 },
    { 0x88,0x88,0x88,0x88,0x88,0x88 },
    { 0x99,0x99,0x99,0x99,0x99,0x99 },
    { 0xAA,0xAA,0xAA,0xAA,0xAA,0xAA },
    { 0xBB,0xBB,0xBB,0xBB,0xBB,0xBB },
    { 0xCC,0xCC,0xCC,0xCC,0xCC,0xCC },
    { 0xDD,0xDD,0xDD,0xDD,0xDD,0xDD },
    { 0xEE,0xEE,0xEE,0xEE,0xEE,0xEE },
    { 0x01,0x23,0x45,0x67,0x89,0xAB },
    { 0x12,0x34,0x56,0x78,0x9A,0xBC },
    { 0x12,0x34,0x56,0x78,0x90,0xAB },
    { 0xAB,0xCD,0xEF,0x12,0x34,0x56 },
    { 0x1A,0x2B,0x3C,0x4D,0x5E,0x6F },
    { 0xF0,0xF1,0xF2,0xF3,0xF4,0xF5 },
    { 0x01,0x02,0x03,0x04,0x05,0x06 },
    { 0xA1,0xA2,0xA3,0xA4,0xA5,0xA6 },
    { 0xB1,0xB2,0xB3,0xB4,0xB5,0xB6 },
    { 0x12,0x31,0x23,0x12,0x31,0x23 },
    { 0x32,0x13,0x21,0x32,0x13,0x21 },
    { 0x11,0x22,0x33,0x44,0x55,0x66 },
    { 0x66,0x55,0x44,0x33,0x22,0x11 },
    { 0x99,0x88,0x77,0x66,0x55,0x44 },
    { 0x01,0x01,0x01,0x01,0x01,0x01 },
};
#define KD_EXT_N  ((int)(sizeof KD_EXT / sizeof KD_EXT[0]))

/* ---- built-in BIG tier (full Momentum/Proxmark default dictionary) + UL-C key list ---------------
 * KD_BIG (2475 CRYPTO1 keys) + KD_ULC (50 Ultralight-C 2K-3DES keys), both `const` in flash. The big
 * tier is NEVER part of the active-mode set or the dict-on-read scan (that stays the small STD/EXT
 * head, bounded for the per-tap synchronous dump). It is exposed ONLY through the scan_big query, which
 * the EXPLICIT "Recover keys" / autopwn action uses inside its own wall budget. See keydict.h. */
#include "keydict_big_data.h"

/* ---- module state --------------------------------------------------------------------------------
 * Custom keys live in PSRAM (fixed-cap). Mutated only from the LVGL task; the NFC worker only READS
 * via the bounds-checked query path, so a concurrent read during an edit can at worst try a half-
 * written key (which simply fails the auth) — never a crash. */
#define MODE_NVS_KEY  "nfc.kd.mode"
#define NS_CUSTOM     "nfckd"
#define KEY_CUSTOM    "keys"
#define KD_MAGIC      0x4B44u     /* 'K''D' */
#define KD_VER        1

static uint8_t  (*s_custom)[KLEN];          /* [NOCSIF_KEYDICT_CUSTOM_MAX][6] in PSRAM */
static int        s_custom_n;
static int        s_mode = NOCSIF_KEYDICT_STD;
static bool       s_loaded;
static nvs_handle_t s_nvs;
static bool       s_nvs_ready;

/* Guards every CUSTOM-list MUTATION (manual add/remove/clear from the LVGL task + the K2 auto-fold from
 * the NFC worker). The query path (count/get/custom_get) stays lock-free — it only READS and already
 * tolerates a half-written key per the module note. s_dirty marks keys learned but not yet persisted. */
static SemaphoreHandle_t s_mtx;
static bool              s_dirty;
static void kd_lock_mtx(void)   { if (s_mtx) xSemaphoreTake(s_mtx, portMAX_DELAY); }
static void kd_unlock_mtx(void) { if (s_mtx) xSemaphoreGive(s_mtx); }

/* Packed on-flash custom-key blob: header + only the used keys. */
typedef struct __attribute__((packed)) { uint16_t magic; uint8_t ver; uint8_t count; } kd_hdr_t;
#define KD_BLOB_SZ (sizeof(kd_hdr_t) + NOCSIF_KEYDICT_CUSTOM_MAX * KLEN)

/* ---- routed NVS ops (flash_safe) ----------------------------------------------------------------- */
typedef struct { const void *in; void *out; size_t len; } kd_op_t;
static esp_err_t op_open(void *a) { (void)a; return nvs_open(NS_CUSTOM, NVS_READWRITE, &s_nvs); }
static esp_err_t op_get(void *a)  { kd_op_t *o = a; return nvs_get_blob(s_nvs, KEY_CUSTOM, o->out, &o->len); }
static esp_err_t op_set(void *a)
{
    kd_op_t *o = a;
    esp_err_t err = nvs_set_blob(s_nvs, KEY_CUSTOM, o->in, o->len);
    return err == ESP_OK ? nvs_commit(s_nvs) : err;
}

/* ---- SD claim + lock, mirroring nfc_store.c ------------------------------------------------------ */
static const char *kd_lock(void)
{
    const char *why = nocsif_sdfs_claim();
    if (why) return why;
    if (!nocsif_sdcard_lock(1500)) { nocsif_sdfs_release(); return "card busy"; }
    return NULL;
}
static void kd_unlock(void) { nocsif_sdcard_unlock(); nocsif_sdfs_release(); }

static void hex_key(char *out, const uint8_t k[KLEN])   /* 12 hex chars + NUL */
{
    snprintf(out, 13, "%02X%02X%02X%02X%02X%02X", k[0], k[1], k[2], k[3], k[4], k[5]);
}

/* Parse the first 12 hex digits of `s` into key[6]; returns true iff exactly 6 bytes were read and the
 * remainder is only whitespace / a comment. Tolerates spaces and ':' between bytes. */
static bool parse_key_line(const char *s, uint8_t key[KLEN])
{
    int nib = 0; uint8_t cur = 0, n = 0;
    for (; *s; s++) {
        char c = *s;
        if (c == ' ' || c == '\t' || c == ':' || c == '-') continue;
        if (c == '\r' || c == '\n' || c == '#' || c == ';') break;   /* EOL / comment */
        int v;
        if      (c >= '0' && c <= '9') v = c - '0';
        else if (c >= 'a' && c <= 'f') v = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') v = c - 'A' + 10;
        else return false;                                           /* junk -> reject line */
        cur = (uint8_t)((cur << 4) | v);
        if (++nib == 2) { if (n >= KLEN) return false; key[n++] = cur; cur = 0; nib = 0; }
    }
    return n == KLEN && nib == 0;
}

/* True if `key` is already in the built-in STD/EXT sets or the current custom list. */
static bool key_known(const uint8_t key[KLEN])
{
    for (int i = 0; i < KD_STD_N; i++) if (memcmp(KD_STD[i], key, KLEN) == 0) return true;
    for (int i = 0; i < KD_EXT_N; i++) if (memcmp(KD_EXT[i], key, KLEN) == 0) return true;
    if (s_custom) for (int i = 0; i < s_custom_n; i++) if (memcmp(s_custom[i], key, KLEN) == 0) return true;
    return false;
}

/* Serialize the custom list into a blob and persist it to NVS. */
static esp_err_t custom_save_nvs(void)
{
    if (!s_nvs_ready || !s_custom) return ESP_ERR_INVALID_STATE;
    uint8_t blob[KD_BLOB_SZ];
    kd_hdr_t *h = (kd_hdr_t *)blob;
    h->magic = KD_MAGIC; h->ver = KD_VER; h->count = (uint8_t)s_custom_n;
    memcpy(blob + sizeof *h, s_custom, (size_t)s_custom_n * KLEN);
    kd_op_t o = { .in = blob, .out = NULL, .len = sizeof *h + (size_t)s_custom_n * KLEN };
    esp_err_t err = nocsif_flash_safe_call(op_set, &o);
    if (err != ESP_OK) ESP_LOGE(TAG, "custom save -> %s", esp_err_to_name(err));
    return err;
}

/* Rewrite /sd/nfc/keys/custom.dic from the custom list (one 12-hex key per line). Soft-fails with no
 * card — the NVS blob is the source of truth, the file is a viewable / editable mirror. */
static void custom_save_sd(void)
{
    const char *why = kd_lock();
    if (why) { ESP_LOGW(TAG, "SD mirror skipped: %s", why); return; }
    mkdir("/sd/nfc", 0777);
    mkdir(NOCSIF_KEYDICT_DIR, 0777);
    char path[NOCSIF_SDFS_PATH_MAX];
    snprintf(path, sizeof path, "%s/%s", NOCSIF_KEYDICT_DIR, NOCSIF_KEYDICT_CUSTOM_FILE);
    FILE *f = fopen(path, "w");
    if (f) {
        fprintf(f, "# NocSif custom MIFARE Classic keys — one 12-hex key per line.\n");
        fprintf(f, "# Drop a .dic file here over USB File Share, then NFC Tools > Key Dictionary > Import.\n");
        char hx[13];
        for (int i = 0; i < s_custom_n; i++) { hex_key(hx, s_custom[i]); fprintf(f, "%s\n", hx); }
        fclose(f);
    }
    kd_unlock();
}

static void custom_persist(void) { custom_save_nvs(); custom_save_sd(); }

/* ============================ public API ========================================================= */

int nocsif_keydict_init(void)
{
    if (!s_loaded) {
        (void)nocsif_flash_safe_init();   /* idempotent; settings_init already did this at boot */
        if (!s_mtx) s_mtx = xSemaphoreCreateMutex();   /* NULL -> mutators run unguarded (log, don't crash) */
        if (!s_mtx) ESP_LOGW(TAG, "mutex alloc failed — custom-list mutations unguarded");
        if (!s_custom) s_custom = heap_caps_calloc(NOCSIF_KEYDICT_CUSTOM_MAX, KLEN, MALLOC_CAP_SPIRAM);
        if (!s_custom) ESP_LOGE(TAG, "PSRAM custom-key cache alloc failed — built-in sets only");

        s_mode = nocsif_settings_get_i32(MODE_NVS_KEY, NOCSIF_KEYDICT_STD);
        if (s_mode < 0 || s_mode > NOCSIF_KEYDICT_OFF) s_mode = NOCSIF_KEYDICT_STD;

        if (s_custom && !s_nvs_ready) {
            esp_err_t err = nocsif_flash_safe_call(op_open, NULL);
            if (err == ESP_OK) s_nvs_ready = true;
            else ESP_LOGW(TAG, "nvs_open('%s') -> %s (custom list RAM-only)", NS_CUSTOM, esp_err_to_name(err));
        }
        if (s_custom && s_nvs_ready) {
            uint8_t blob[KD_BLOB_SZ];
            kd_op_t o = { .in = NULL, .out = blob, .len = sizeof blob };
            esp_err_t err = nocsif_flash_safe_call(op_get, &o);
            if (err == ESP_OK && o.len >= sizeof(kd_hdr_t)) {
                const kd_hdr_t *h = (const kd_hdr_t *)blob;
                if (h->magic == KD_MAGIC && h->ver == KD_VER) {
                    int n = h->count;
                    if (n > NOCSIF_KEYDICT_CUSTOM_MAX) n = NOCSIF_KEYDICT_CUSTOM_MAX;
                    if (sizeof(kd_hdr_t) + (size_t)n * KLEN <= o.len) {
                        memcpy(s_custom, blob + sizeof *h, (size_t)n * KLEN);
                        s_custom_n = n;
                    }
                } else {
                    ESP_LOGW(TAG, "custom blob magic/ver mismatch (%04X v%u) — ignoring", h->magic, h->ver);
                }
            }
        }
        s_loaded = true;
    }
    ESP_LOGI(TAG, "key dictionary ready: mode=%s, custom=%d, active=%d",
             nocsif_keydict_mode_str(), s_custom_n, nocsif_keydict_count());
    return nocsif_keydict_count();
}

nocsif_keydict_mode_t nocsif_keydict_mode(void) { return (nocsif_keydict_mode_t)s_mode; }

const char *nocsif_keydict_mode_str(void)
{
    switch (s_mode) {
        case NOCSIF_KEYDICT_EXT:    return "extended";
        case NOCSIF_KEYDICT_CUSTOM: return "custom";
        case NOCSIF_KEYDICT_OFF:    return "off";
        default:                    return "standard";
    }
}

void nocsif_keydict_set_mode(nocsif_keydict_mode_t m)
{
    if ((int)m < 0 || (int)m > NOCSIF_KEYDICT_OFF) return;
    s_mode = (int)m;
    nocsif_settings_set_i32(MODE_NVS_KEY, s_mode);
}

int nocsif_keydict_base_count(void)
{
    switch (s_mode) {
        case NOCSIF_KEYDICT_STD: return KD_STD_N;
        case NOCSIF_KEYDICT_EXT: return KD_STD_N + KD_EXT_N;
        default:                 return 0;            /* custom / off add no built-ins */
    }
}

int nocsif_keydict_count(void)
{
    if (s_mode == NOCSIF_KEYDICT_OFF) return 0;
    return s_custom_n + nocsif_keydict_base_count();
}

bool nocsif_keydict_get(int i, uint8_t out[KLEN])
{
    if (!out || i < 0 || s_mode == NOCSIF_KEYDICT_OFF) return false;
    /* [0, custom_n) -> custom keys */
    if (i < s_custom_n) {
        if (!s_custom) return false;
        memcpy(out, s_custom[i], KLEN);
        return true;
    }
    i -= s_custom_n;
    if (s_mode == NOCSIF_KEYDICT_CUSTOM) return false;   /* custom-only: no built-ins */
    if (i < KD_STD_N) { memcpy(out, KD_STD[i], KLEN); return true; }
    i -= KD_STD_N;
    if (s_mode == NOCSIF_KEYDICT_EXT && i < KD_EXT_N) { memcpy(out, KD_EXT[i], KLEN); return true; }
    return false;
}

/* ---- "scan everything" view (dictionary-on-read) ------------------------------------------------
 * The auto key-recovery that runs on a plain MIFARE Classic READ wants Flipper-like coverage: the
 * WHOLE built-in dictionary (custom + std + ext) regardless of the user's selected mode, so a common
 * default key isn't skipped just because the manager is left on "std". The only mode honoured here is
 * OFF — if the owner explicitly disabled the dictionary, the auto read tries nothing either. Ordering
 * matches nocsif_keydict_get (custom first, then std, then ext) so recovered/common keys hit first. */
int nocsif_keydict_scan_count(void)
{
    if (s_mode == NOCSIF_KEYDICT_OFF) return 0;
    return s_custom_n + KD_STD_N + KD_EXT_N;
}

bool nocsif_keydict_scan_get(int i, uint8_t out[KLEN])
{
    if (!out || i < 0 || s_mode == NOCSIF_KEYDICT_OFF) return false;
    if (i < s_custom_n) { if (!s_custom) return false; memcpy(out, s_custom[i], KLEN); return true; }
    i -= s_custom_n;
    if (i < KD_STD_N) { memcpy(out, KD_STD[i], KLEN); return true; }
    i -= KD_STD_N;
    if (i < KD_EXT_N) { memcpy(out, KD_EXT[i], KLEN); return true; }
    return false;
}

/* ---- BIG-tier scan view (custom + std + ext + the full KD_BIG dictionary) ------------------------
 * Same ordering as scan_get so the fast head keys (recovered, custom, std, ext) are still tried first;
 * the 2475-key KD_BIG tail follows. For the EXPLICIT dictionary-attack / autopwn action ONLY — never
 * the per-tap auto read (which uses scan_count/scan_get). OFF still means try nothing. The KD_BIG tail
 * may repeat a handful of std/ext keys; that is a few wasted re-auths on the explicit path, not a bug. */
int nocsif_keydict_scan_big_count(void)
{
    if (s_mode == NOCSIF_KEYDICT_OFF) return 0;
    return s_custom_n + KD_STD_N + KD_EXT_N + KD_BIG_N;
}

bool nocsif_keydict_scan_big_get(int i, uint8_t out[KLEN])
{
    if (!out || i < 0 || s_mode == NOCSIF_KEYDICT_OFF) return false;
    if (i < s_custom_n) { if (!s_custom) return false; memcpy(out, s_custom[i], KLEN); return true; }
    i -= s_custom_n;
    if (i < KD_STD_N) { memcpy(out, KD_STD[i], KLEN); return true; }
    i -= KD_STD_N;
    if (i < KD_EXT_N) { memcpy(out, KD_EXT[i], KLEN); return true; }
    i -= KD_EXT_N;
    if (i < KD_BIG_N) { memcpy(out, KD_BIG[i], KLEN); return true; }
    return false;
}

/* ---- Ultralight-C 2K-3DES key dictionary (16-byte keys; NOT 4-byte UL-EV1 passwords) -------------
 * Flash-const; independent of the CRYPTO1 mode (UL-C auth is a different cipher). The caller feeds each
 * into the UL-C mutual-AUTHENTICATE probe. Count is unconditional (no mode gate — UL-C has no OFF). */
int nocsif_keydict_ulc_count(void) { return KD_ULC_N; }

bool nocsif_keydict_ulc_get(int i, uint8_t out[NOCSIF_KEYDICT_ULC_KEY_LEN])
{
    if (!out || i < 0 || i >= KD_ULC_N) return false;
    memcpy(out, KD_ULC[i], NOCSIF_KEYDICT_ULC_KEY_LEN);
    return true;
}

/* Fixed built-in tier sizes (flash-const; no mode gate) for the manager's dictionary breakdown. */
int nocsif_keydict_std_count(void) { return KD_STD_N; }
int nocsif_keydict_ext_count(void) { return KD_EXT_N; }
int nocsif_keydict_big_count(void) { return KD_BIG_N; }

int nocsif_keydict_custom_count(void) { return s_custom_n; }

bool nocsif_keydict_custom_get(int i, uint8_t out[KLEN])
{
    if (!s_custom || !out || i < 0 || i >= s_custom_n) return false;
    memcpy(out, s_custom[i], KLEN);
    return true;
}

/* RAM-only append of one key (mutex held by the caller): dedup against built-ins + the custom list,
 * bound to the cap. Returns ESP_OK and sets *added=true on a real add, ESP_OK/added=false on a dup, or
 * ESP_ERR_NO_MEM when the list is full. No persistence — the caller decides when to flush. */
static esp_err_t custom_add_mem(const uint8_t key[KLEN], bool *added)
{
    if (added) *added = false;
    if (!s_custom) return ESP_ERR_NO_MEM;
    if (key_known(key)) return ESP_OK;                           /* dedup: already covered */
    if (s_custom_n >= NOCSIF_KEYDICT_CUSTOM_MAX) return ESP_ERR_NO_MEM;
    memcpy(s_custom[s_custom_n++], key, KLEN);
    if (added) *added = true;
    return ESP_OK;
}

esp_err_t nocsif_keydict_custom_add(const uint8_t key[KLEN])
{
    if (!key) return ESP_ERR_INVALID_ARG;
    if (!s_loaded) nocsif_keydict_init();
    kd_lock_mtx();
    bool added = false;
    esp_err_t err = custom_add_mem(key, &added);
    if (err == ESP_OK && added) { custom_persist(); s_dirty = false; }
    kd_unlock_mtx();
    return err;
}

esp_err_t nocsif_keydict_custom_remove(int i)
{
    kd_lock_mtx();
    esp_err_t err = ESP_OK;
    if (!s_custom || i < 0 || i >= s_custom_n) { err = ESP_ERR_INVALID_ARG; }
    else {
        for (int j = i; j < s_custom_n - 1; j++) memcpy(s_custom[j], s_custom[j + 1], KLEN);
        s_custom_n--;
        memset(s_custom[s_custom_n], 0, KLEN);
        custom_persist();
        s_dirty = false;
    }
    kd_unlock_mtx();
    return err;
}

esp_err_t nocsif_keydict_custom_clear(void)
{
    kd_lock_mtx();
    esp_err_t err = ESP_OK;
    if (!s_custom) { err = ESP_ERR_NO_MEM; }
    else {
        s_custom_n = 0;
        memset(s_custom, 0, (size_t)NOCSIF_KEYDICT_CUSTOM_MAX * KLEN);
        custom_persist();
        s_dirty = false;
    }
    kd_unlock_mtx();
    return err;
}

esp_err_t nocsif_keydict_learn(const uint8_t key[KLEN], bool *was_new)
{
    if (was_new) *was_new = false;
    if (!key) return ESP_ERR_INVALID_ARG;
    if (!s_loaded) nocsif_keydict_init();
    kd_lock_mtx();
    bool added = false;
    esp_err_t err = custom_add_mem(key, &added);
    if (err == ESP_OK && added) { s_dirty = true; if (was_new) *was_new = true; }
    kd_unlock_mtx();
    return err;
}

void nocsif_keydict_commit(void)
{
    kd_lock_mtx();
    if (s_dirty) { custom_persist(); s_dirty = false; }
    kd_unlock_mtx();
}

int nocsif_keydict_import_sd(int *scanned)
{
    if (scanned) *scanned = 0;
    if (!s_loaded) nocsif_keydict_init();
    if (!s_custom) return 0;

    /* Take the mutation mutex BEFORE the SD lock, the same order commit() uses (mutex -> SD), so the
     * manual import and the K2 auto-fold can never deadlock against each other. */
    kd_lock_mtx();
    const char *why = kd_lock();
    if (why) { ESP_LOGW(TAG, "import: %s", why); kd_unlock_mtx(); return 0; }

    int added = 0, seen = 0;
    DIR *d = opendir(NOCSIF_KEYDICT_DIR);
    if (d) {
        struct dirent *de;
        char path[NOCSIF_SDFS_PATH_MAX];
        while ((de = readdir(d)) != NULL) {
            const char *nm = de->d_name;
            if (nm[0] == '.') continue;
            const char *dot = strrchr(nm, '.');
            if (!dot || strcasecmp(dot, ".dic") != 0) continue;
            snprintf(path, sizeof path, "%s/%s", NOCSIF_KEYDICT_DIR, nm);
            FILE *f = fopen(path, "r");
            if (!f) continue;
            char line[64];
            while (fgets(line, sizeof line, f)) {
                uint8_t key[KLEN];
                if (!parse_key_line(line, key)) continue;
                seen++;
                if (key_known(key)) continue;
                if (s_custom_n >= NOCSIF_KEYDICT_CUSTOM_MAX) continue;
                memcpy(s_custom[s_custom_n++], key, KLEN);
                added++;
            }
            fclose(f);
        }
        closedir(d);
    }
    kd_unlock();

    if (scanned) *scanned = seen;
    if (added > 0) { custom_save_nvs(); custom_save_sd(); s_dirty = false; }   /* persist merged list */
    kd_unlock_mtx();
    ESP_LOGI(TAG, "import: %d scanned, %d new (custom now %d)", seen, added, s_custom_n);
    return added;
}

/* Reload-as-REPLACE from the hand-editable mirror /sd/nfc/keys/custom.dic. Unlike import_sd (merge of
 * every *.dic), this treats custom.dic as the single source of truth: the list becomes EXACTLY the
 * file's keys, so a line the owner deleted is dropped. Same lock order as import_sd (mutex -> SD) so it
 * can never deadlock the K2 auto-fold. The list is only cleared AFTER the file opens, so a missing card
 * / file leaves the saved keys untouched (returns -1). */
int nocsif_keydict_reload_sd(int *scanned)
{
    if (scanned) *scanned = 0;
    if (!s_loaded) nocsif_keydict_init();
    if (!s_custom) return -1;

    kd_lock_mtx();
    const char *why = kd_lock();
    if (why) { ESP_LOGW(TAG, "reload: %s", why); kd_unlock_mtx(); return -1; }

    char path[NOCSIF_SDFS_PATH_MAX];
    snprintf(path, sizeof path, "%s/%s", NOCSIF_KEYDICT_DIR, NOCSIF_KEYDICT_CUSTOM_FILE);
    FILE *f = fopen(path, "r");
    if (!f) { kd_unlock(); kd_unlock_mtx(); ESP_LOGW(TAG, "reload: no %s (list unchanged)", path); return -1; }

    /* custom.dic is authoritative now: rebuild the list from scratch (dedup against built-ins + the keys
     * already taken from this file, bounded to the cap). */
    s_custom_n = 0;
    memset(s_custom, 0, (size_t)NOCSIF_KEYDICT_CUSTOM_MAX * KLEN);
    int seen = 0;
    char line[64];
    while (fgets(line, sizeof line, f)) {
        uint8_t key[KLEN];
        if (!parse_key_line(line, key)) continue;
        seen++;
        if (key_known(key)) continue;                            /* skip built-ins + in-file dups */
        if (s_custom_n >= NOCSIF_KEYDICT_CUSTOM_MAX) continue;
        memcpy(s_custom[s_custom_n++], key, KLEN);
    }
    fclose(f);
    kd_unlock();                                                 /* drop SD before custom_save_sd re-locks */

    if (scanned) *scanned = seen;
    custom_save_nvs();                                           /* NVS now matches the owner's edit */
    custom_save_sd();                                            /* rewrite the normalised mirror      */
    s_dirty = false;
    kd_unlock_mtx();
    ESP_LOGI(TAG, "reload: %d scanned, custom now %d", seen, s_custom_n);
    return s_custom_n;
}
