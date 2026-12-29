/*
 * NocSif — durable saved-tag store (SV16). See nfc_store.h.
 *
 * Compact NVS index (one packed blob, only USED slots) + per-tag /sd/nfc/<id>.bin raw dump + portable
 * /sd/nfc/<id>.nfc text export. SD I/O uses the claim(File-Share)+FAT-lock discipline of sdfs.c/netstore.c
 * (so it is safe directly from the LVGL task); every NVS call is routed through nocsif_flash_safe_call so a
 * PSRAM-stacked caller never trips IDF's cache-disabled stack assert.
 */
#include "nfc_store.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"   /* vTaskDelay — yield to IDLE inside the bounded usage scan                 */
#include "nvs.h"
#include "esp_log.h"
#include "esp_timer.h"       /* esp_timer_get_time — wall-clock budget for the usage scan                */
#include "esp_heap_caps.h"   /* MALLOC_CAP_SPIRAM — keep the index cache OUT of the scarce int-DMA pool */

#include "flash_safe.h"   /* nocsif_flash_safe_call / _init                        */
#include "sdfs.h"         /* nocsif_sdfs_claim / _release (File-Share ownership)   */
#include "sdcard.h"       /* nocsif_sdcard_lock / _unlock (short FAT lock)         */

static const char *TAG = "nfcstore";

#define NS         "nfc"       /* NVS namespace (its own; never shares keys with settings) */
#define KEY_IDX    "idx"       /* the one packed index blob                                */
#define IDX_MAGIC  0x4E53u     /* 'N''S' little-endian                                     */
/* IDX_VER history: v1 = original (no note/folder). v2 (SV5/SV12) appends a per-entry note + folder.
 * A v1 blob on flash still loads: the init loader parses v1 entries with the frozen nfc_idx_ent_v1_t
 * layout, defaults note/folder to "", and rewrites the index as v2 once (so the owner's existing saved
 * tags, Wi-Fi/bonds-adjacent in the same 24 KB nvs, are NEVER dropped on the upgrade). */
#define IDX_VER    2
#define IDX_VER_V1 1           /* legacy on-flash layout handled by nfc_idx_ent_v1_t                */

/* ---- compact on-flash entry (packed; internal format, same MCU/compiler both ends) ----------
 * v2 (SV5/SV12) == the original v1 fields with `note` + `folder` APPENDED at the tail. Keeping the
 * common prefix byte-identical to v1 lets the upgrade copy the shared fields field-by-field (see
 * ent_v1_upgrade); the two new fields default to "" for a tag saved before the bump. */
typedef struct __attribute__((packed)) {
    uint8_t  used;
    uint8_t  id;
    char     name[NOCSIF_NFC_STORE_NAME_MAX];   /* 24 */
    uint8_t  source;
    uint16_t emulated;
    uint8_t  family;
    char     tech[8];
    char     model[20];
    uint8_t  uid[NOCSIF_NFC_UID_MAX];           /* 10 */
    uint8_t  uid_len;
    uint8_t  has_atqa_sak;
    uint8_t  atqa[2];
    uint8_t  sak;
    uint8_t  has_dsfid;
    uint8_t  dsfid;
    uint32_t mem_bytes;
    uint16_t block_count;
    uint8_t  block_size;
    uint16_t read_blocks;
    int8_t   writable;
    uint8_t  ndef_present;
    uint16_t ndef_off;
    uint16_t ndef_len;
    uint8_t  has_time;
    char     when[NOCSIF_NFC_STORE_WHEN_MAX];   /* 40 */
    uint8_t  has_gps;
    double   lat_deg;
    double   lon_deg;
    uint32_t dump_len;
    char     note[NOCSIF_NFC_STORE_NOTE_MAX];      /* 64 — SV5  (v2+)   */
    char     folder[NOCSIF_NFC_STORE_FOLDER_MAX];  /* 20 — SV12 (v2+)   */
} nfc_idx_ent_t;

/* FROZEN v1 on-flash entry — the exact layout written by IDX_VER 1. NEVER edit this: it is only ever
 * memcpy'd out of a legacy blob so old saves can be read + upgraded. (It is the v2 struct minus the two
 * trailing fields.) */
typedef struct __attribute__((packed)) {
    uint8_t  used;
    uint8_t  id;
    char     name[NOCSIF_NFC_STORE_NAME_MAX];
    uint8_t  source;
    uint16_t emulated;
    uint8_t  family;
    char     tech[8];
    char     model[20];
    uint8_t  uid[NOCSIF_NFC_UID_MAX];
    uint8_t  uid_len;
    uint8_t  has_atqa_sak;
    uint8_t  atqa[2];
    uint8_t  sak;
    uint8_t  has_dsfid;
    uint8_t  dsfid;
    uint32_t mem_bytes;
    uint16_t block_count;
    uint8_t  block_size;
    uint16_t read_blocks;
    int8_t   writable;
    uint8_t  ndef_present;
    uint16_t ndef_off;
    uint16_t ndef_len;
    uint8_t  has_time;
    char     when[NOCSIF_NFC_STORE_WHEN_MAX];
    uint8_t  has_gps;
    double   lat_deg;
    double   lon_deg;
    uint32_t dump_len;
} nfc_idx_ent_v1_t;

/* Upgrade a legacy v1 entry into a v2 entry: shared fields verbatim, new fields default empty. */
static void ent_v1_upgrade(nfc_idx_ent_t *e2, const nfc_idx_ent_v1_t *e1)
{
    memset(e2, 0, sizeof *e2);
    memcpy(e2, e1, sizeof *e1);   /* the v2 prefix is byte-identical to the whole v1 struct */
    e2->note[0]   = '\0';
    e2->folder[0] = '\0';
}

typedef struct __attribute__((packed)) {
    uint16_t magic;
    uint8_t  ver;
    uint8_t  count;
} nfc_idx_hdr_t;

#define IDX_BLOB_SZ (sizeof(nfc_idx_hdr_t) + NOCSIF_NFC_STORE_MAX * sizeof(nfc_idx_ent_t))

/* Module index cache + serialize scratch live in PSRAM, NOT internal .bss: every static internal byte
 * shrinks the contiguous int-DMA pool 1:1 and the #314 coex_budget.ld guard fails the link if we drift.
 * Both are allocated once at init; a NULL alloc leaves the store RAM-less (list degrades to empty,
 * mutations return an error) rather than crashing. Mutated only from the LVGL task (serialized). */
static nfc_idx_ent_t *s_idx;    /* [NOCSIF_NFC_STORE_MAX]; .used marks a live slot */
static uint8_t       *s_blob;   /* [IDX_BLOB_SZ] serialize scratch                 */
static nvs_handle_t   s_nvs;
static bool           s_nvs_ready;
static bool           s_loaded;

/* ---- routed NVS ops (flash_safe; NVS calls ONLY — the blob lives in s_blob on the caller side) ---- */
typedef struct { const void *in; void *out; size_t len; } nvs_op_t;

static esp_err_t op_open(void *a)
{
    (void)a;
    return nvs_open(NS, NVS_READWRITE, &s_nvs);
}
static esp_err_t op_get_idx(void *a)
{
    nvs_op_t *o = a;
    return nvs_get_blob(s_nvs, KEY_IDX, o->out, &o->len);   /* o->len in/out */
}
static esp_err_t op_set_idx(void *a)
{
    nvs_op_t *o = a;
    esp_err_t err = nvs_set_blob(s_nvs, KEY_IDX, o->in, o->len);
    return err == ESP_OK ? nvs_commit(s_nvs) : err;
}

/* Generic key/value blob ops (shared "nfc" namespace; key carried in the op). Used by the fusion
 * store (nfc_fusion.c) for the tap-action bind table + its small settings. */
typedef struct { const char *key; const void *in; void *out; size_t len; } nvs_kv_t;
static esp_err_t op_get_kv(void *a)
{
    nvs_kv_t *o = a;
    return nvs_get_blob(s_nvs, o->key, o->out, &o->len);   /* o->len in/out */
}
static esp_err_t op_set_kv(void *a)
{
    nvs_kv_t *o = a;
    esp_err_t err = nvs_set_blob(s_nvs, o->key, o->in, o->len);
    return err == ESP_OK ? nvs_commit(s_nvs) : err;
}
static esp_err_t op_del_kv(void *a)
{
    nvs_kv_t *o = a;
    esp_err_t err = nvs_erase_key(s_nvs, o->key);
    if (err == ESP_ERR_NVS_NOT_FOUND) return ESP_OK;             /* already gone == success */
    return err == ESP_OK ? nvs_commit(s_nvs) : err;
}

/* Rewrite the NVS index blob from the live s_idx entries. */
static esp_err_t idx_save(void)
{
    if (!s_nvs_ready || !s_idx || !s_blob) return ESP_ERR_INVALID_STATE;
    nfc_idx_hdr_t *h = (nfc_idx_hdr_t *)s_blob;
    h->magic = IDX_MAGIC;
    h->ver   = IDX_VER;
    uint8_t n = 0;
    uint8_t *p = s_blob + sizeof *h;
    for (int i = 0; i < NOCSIF_NFC_STORE_MAX; i++) {
        if (!s_idx[i].used) continue;
        memcpy(p, &s_idx[i], sizeof(nfc_idx_ent_t));
        p += sizeof(nfc_idx_ent_t);
        n++;
    }
    h->count = n;
    nvs_op_t o = { .in = s_blob, .out = NULL, .len = (size_t)(p - s_blob) };
    esp_err_t err = nocsif_flash_safe_call(op_set_idx, &o);
    if (err != ESP_OK) ESP_LOGE(TAG, "idx save -> %s", esp_err_to_name(err));
    return err;
}

/* ---- rec <-> compact entry -------------------------------------------------------------------- */
static void ent_from_rec(nfc_idx_ent_t *e, const nocsif_nfc_saved_rec_t *r, uint8_t id, uint32_t dump_len)
{
    const nocsif_nfc_info_t *in = &r->info;
    memset(e, 0, sizeof *e);
    e->used = 1;
    e->id   = id;
    snprintf(e->name, sizeof e->name, "%s", r->name);
    snprintf(e->note, sizeof e->note, "%s", r->note);       /* SV5  */
    snprintf(e->folder, sizeof e->folder, "%s", r->folder); /* SV12 */
    e->source   = r->source;
    e->emulated = r->emulated;
    e->family   = (uint8_t)in->family;
    snprintf(e->tech, sizeof e->tech, "%s", in->tech);
    snprintf(e->model, sizeof e->model, "%s", in->model);
    memcpy(e->uid, in->uid, sizeof e->uid);
    e->uid_len      = in->uid_len;
    e->has_atqa_sak = in->has_atqa_sak ? 1 : 0;
    e->atqa[0] = in->atqa[0]; e->atqa[1] = in->atqa[1];
    e->sak          = in->sak;
    e->has_dsfid    = in->has_dsfid ? 1 : 0;
    e->dsfid        = in->dsfid;
    e->mem_bytes    = in->mem_bytes;
    e->block_count  = in->block_count;
    e->block_size   = in->block_size;
    e->read_blocks  = in->read_blocks;
    e->writable     = in->writable;
    e->ndef_present = in->ndef_present ? 1 : 0;
    e->ndef_off     = in->ndef_off;
    e->ndef_len     = in->ndef_len;
    e->has_time     = r->has_time ? 1 : 0;
    snprintf(e->when, sizeof e->when, "%s", r->when);
    e->has_gps      = r->has_gps ? 1 : 0;
    e->lat_deg      = r->lat_deg;
    e->lon_deg      = r->lon_deg;
    e->dump_len     = dump_len;
}

static void rec_from_ent(nocsif_nfc_saved_rec_t *r, const nfc_idx_ent_t *e)
{
    memset(r, 0, sizeof *r);
    r->id = e->id;
    snprintf(r->name, sizeof r->name, "%s", e->name);
    snprintf(r->note, sizeof r->note, "%s", e->note);       /* SV5  */
    snprintf(r->folder, sizeof r->folder, "%s", e->folder); /* SV12 */
    r->source   = e->source;
    r->emulated = e->emulated;
    r->has_time = e->has_time != 0;
    snprintf(r->when, sizeof r->when, "%s", e->when);
    r->has_gps  = e->has_gps != 0;
    r->lat_deg  = e->lat_deg;
    r->lon_deg  = e->lon_deg;
    r->dump_len = e->dump_len;

    nocsif_nfc_info_t *in = &r->info;
    in->present = true;
    in->family  = (nocsif_nfc_family_t)e->family;
    snprintf(in->tech, sizeof in->tech, "%s", e->tech);
    snprintf(in->model, sizeof in->model, "%s", e->model);
    memcpy(in->uid, e->uid, sizeof in->uid);
    in->uid_len      = e->uid_len;
    in->has_atqa_sak = e->has_atqa_sak != 0;
    in->atqa[0] = e->atqa[0]; in->atqa[1] = e->atqa[1];
    in->sak          = e->sak;
    in->has_dsfid    = e->has_dsfid != 0;
    in->dsfid        = e->dsfid;
    in->mem_bytes    = e->mem_bytes;
    in->block_count  = e->block_count;
    in->block_size   = e->block_size;
    in->read_blocks  = e->read_blocks;
    in->writable     = e->writable;
    in->ndef_present = e->ndef_present != 0;
    in->ndef_off     = e->ndef_off;
    in->ndef_len     = e->ndef_len;
}

/* ---- SD claim + lock, mirroring netstore.c ---------------------------------------------------- */
static const char *store_lock(void)
{
    const char *why = nocsif_sdfs_claim();
    if (why) return why;
    if (!nocsif_sdcard_lock(1500)) { nocsif_sdfs_release(); return "card busy"; }
    return NULL;
}
static void store_unlock(void)
{
    nocsif_sdcard_unlock();
    nocsif_sdfs_release();
}
static void store_mkdir(void)   /* call under the lock */
{
    mkdir(NOCSIF_NFC_STORE_DIR, 0777);
}

static void path_bin(char *out, size_t n, uint8_t id) { snprintf(out, n, NOCSIF_NFC_STORE_DIR "/%u.bin", id); }
static void path_nfc(char *out, size_t n, uint8_t id) { snprintf(out, n, NOCSIF_NFC_STORE_DIR "/%u.nfc", id); }

static const char *src_str(uint8_t s)
{
    switch (s) {
        case NOCSIF_NFC_SRC_IMPORT: return "import";
        case NOCSIF_NFC_SRC_CLONE:  return "clone";
        default:                    return "read";
    }
}
static uint8_t src_parse(const char *s)
{
    if (!strcasecmp(s, "import")) return NOCSIF_NFC_SRC_IMPORT;
    if (!strcasecmp(s, "clone"))  return NOCSIF_NFC_SRC_CLONE;
    return NOCSIF_NFC_SRC_READ;
}

/* ---- .nfc text write / parse (under the lock, path pre-built) --------------------------------- */
static void nfc_write_text(FILE *f, const nocsif_nfc_saved_rec_t *r, const uint8_t *dump, size_t dump_len)
{
    const nocsif_nfc_info_t *in = &r->info;
    fprintf(f, "Filetype: NocSif NFC tag\n");
    fprintf(f, "Version: %d\n", IDX_VER);
    fprintf(f, "Name: %s\n", r->name);
    if (r->note[0])   fprintf(f, "Note: %s\n", r->note);       /* SV5  — omitted when empty */
    if (r->folder[0]) fprintf(f, "Folder: %s\n", r->folder);   /* SV12 — omitted when empty */
    fprintf(f, "Source: %s\n", src_str(r->source));
    fprintf(f, "Tech: %s\n", in->tech);
    fprintf(f, "Family: %u\n", (unsigned)in->family);
    if (in->model[0]) fprintf(f, "Model: %s\n", in->model);
    fprintf(f, "UID:");
    for (uint8_t i = 0; i < in->uid_len; i++) fprintf(f, " %02X", in->uid[i]);
    fprintf(f, "\n");
    fprintf(f, "UID len: %u\n", (unsigned)in->uid_len);
    if (in->has_atqa_sak) {
        fprintf(f, "ATQA: %02X %02X\n", in->atqa[0], in->atqa[1]);
        fprintf(f, "SAK: %02X\n", in->sak);
    }
    if (in->has_dsfid) fprintf(f, "DSFID: %02X\n", in->dsfid);
    fprintf(f, "Memory: %u\n", (unsigned)in->mem_bytes);
    fprintf(f, "Block size: %u\n", (unsigned)in->block_size);
    fprintf(f, "Block count: %u\n", (unsigned)in->block_count);
    fprintf(f, "Read blocks: %u\n", (unsigned)in->read_blocks);
    fprintf(f, "Writable: %d\n", (int)in->writable);
    fprintf(f, "NDEF: %u %u %u\n", (unsigned)(in->ndef_present ? 1 : 0),
            (unsigned)in->ndef_off, (unsigned)in->ndef_len);
    if (r->has_time) fprintf(f, "Saved: %s\n", r->when);
    if (r->has_gps)  fprintf(f, "GPS: %.6f %.6f\n", r->lat_deg, r->lon_deg);
    fprintf(f, "Dump len: %u\n", (unsigned)dump_len);
    fprintf(f, "Dump:\n");
    for (size_t i = 0; i < dump_len; i++) {
        fprintf(f, "%02X%s", dump[i], ((i & 0x0F) == 0x0F) ? "\n" : " ");
    }
    if (dump_len & 0x0F) fprintf(f, "\n");
}

/* Copy the value after "Key:" (first ':'), trimming leading spaces and trailing CR/LF/space. */
static void txt_val(char *dst, size_t dstlen, const char *val)
{
    while (*val == ' ') val++;
    snprintf(dst, dstlen, "%s", val);
    size_t n = strlen(dst);
    while (n && (dst[n - 1] == '\r' || dst[n - 1] == '\n' || dst[n - 1] == ' ')) dst[--n] = '\0';
}
/* Parse a run of space-separated hex bytes from `s` into out[<=cap]; returns bytes parsed. */
static size_t parse_hex_bytes(const char *s, uint8_t *out, size_t cap)
{
    size_t n = 0;
    while (*s && n < cap) {
        while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') s++;
        if (!*s) break;
        unsigned v;
        if (sscanf(s, "%2x", &v) != 1) break;
        out[n++] = (uint8_t)v;
        while (*s && *s != ' ' && *s != '\t' && *s != '\r' && *s != '\n') s++;
    }
    return n;
}

static bool nfc_parse_text(FILE *f, nocsif_nfc_saved_rec_t *r, uint8_t *dump, size_t cap, size_t *dump_len)
{
    memset(r, 0, sizeof *r);
    r->id = NOCSIF_NFC_STORE_NO_ID;
    r->info.present = true;
    size_t dn = 0;
    bool in_dump = false, is_nfc = false;
    char line[256];
    while (fgets(line, sizeof line, f)) {
        if (in_dump) {
            dn += parse_hex_bytes(line, dump + dn, (dn < cap) ? cap - dn : 0);
            continue;
        }
        char *colon = strchr(line, ':');
        if (!colon) continue;
        *colon = '\0';
        const char *key = line;
        const char *val = colon + 1;
        char v[128];
        txt_val(v, sizeof v, val);

        if      (!strcasecmp(key, "Filetype")) { is_nfc = (strstr(v, "NocSif") != NULL); }
        else if (!strcasecmp(key, "Name"))       snprintf(r->name, sizeof r->name, "%s", v);
        else if (!strcasecmp(key, "Note"))       snprintf(r->note, sizeof r->note, "%s", v);       /* SV5  */
        else if (!strcasecmp(key, "Folder"))     snprintf(r->folder, sizeof r->folder, "%s", v);   /* SV12 */
        else if (!strcasecmp(key, "Source"))     r->source = src_parse(v);
        else if (!strcasecmp(key, "Tech"))       snprintf(r->info.tech, sizeof r->info.tech, "%s", v);
        else if (!strcasecmp(key, "Family"))     r->info.family = (nocsif_nfc_family_t)atoi(v);
        else if (!strcasecmp(key, "Model"))      snprintf(r->info.model, sizeof r->info.model, "%s", v);
        else if (!strcasecmp(key, "UID")) {
            r->info.uid_len = (uint8_t)parse_hex_bytes(v, r->info.uid, sizeof r->info.uid);
        }
        else if (!strcasecmp(key, "ATQA")) {
            uint8_t a[2]; if (parse_hex_bytes(v, a, 2) == 2) {
                r->info.atqa[0] = a[0]; r->info.atqa[1] = a[1]; r->info.has_atqa_sak = true;
            }
        }
        else if (!strcasecmp(key, "SAK")) {
            uint8_t s; if (parse_hex_bytes(v, &s, 1) == 1) { r->info.sak = s; r->info.has_atqa_sak = true; }
        }
        else if (!strcasecmp(key, "DSFID")) {
            uint8_t d; if (parse_hex_bytes(v, &d, 1) == 1) { r->info.dsfid = d; r->info.has_dsfid = true; }
        }
        else if (!strcasecmp(key, "Memory"))      r->info.mem_bytes   = (uint32_t)strtoul(v, NULL, 10);
        else if (!strcasecmp(key, "Block size"))  r->info.block_size  = (uint8_t)atoi(v);
        else if (!strcasecmp(key, "Block count")) r->info.block_count = (uint16_t)atoi(v);
        else if (!strcasecmp(key, "Read blocks")) r->info.read_blocks = (uint16_t)atoi(v);
        else if (!strcasecmp(key, "Writable"))    r->info.writable    = (int8_t)atoi(v);
        else if (!strcasecmp(key, "NDEF")) {
            unsigned p = 0, off = 0, ln = 0; sscanf(v, "%u %u %u", &p, &off, &ln);
            r->info.ndef_present = (p != 0); r->info.ndef_off = (uint16_t)off; r->info.ndef_len = (uint16_t)ln;
        }
        else if (!strcasecmp(key, "Saved")) { snprintf(r->when, sizeof r->when, "%s", v); r->has_time = (v[0] != '\0'); }
        else if (!strcasecmp(key, "GPS")) {
            double la = 0, lo = 0; if (sscanf(v, "%lf %lf", &la, &lo) == 2) { r->lat_deg = la; r->lon_deg = lo; r->has_gps = true; }
            else if (sscanf(v, "%lf , %lf", &la, &lo) == 2) { r->lat_deg = la; r->lon_deg = lo; r->has_gps = true; }
        }
        else if (!strcasecmp(key, "Dump len")) { /* informational; actual count comes from the hex */ }
        else if (!strcasecmp(key, "Dump"))     { in_dump = true; }
    }
    if (dump_len) *dump_len = dn;
    if (r->name[0] == '\0') snprintf(r->name, sizeof r->name, "%s", r->info.tech[0] ? r->info.tech : "tag");
    return is_nfc && r->info.uid_len > 0;
}

static void ensure_readme(void)   /* call under the lock */
{
    const char *path = NOCSIF_NFC_STORE_DIR "/_README.txt";
    struct stat st;
    if (stat(path, &st) == 0) return;
    FILE *f = fopen(path, "w");
    if (!f) return;
    fprintf(f,
        "NocSif saved NFC tags\n"
        "=====================\n"
        "<id>.bin  raw memory image (clone-grade dump)\n"
        "<id>.nfc  portable text export (key=value header + hex) — drop one here over USB\n"
        "          File Share and it appears in Saved > Import.\n"
        "The on-watch list is rebuilt from an NVS index, so tags survive a reboot even\n"
        "without the card; the .bin reload powers the saved tag's memory map.\n");
    fclose(f);
}

/* ============================ public API ====================================================== */

int nocsif_nfc_store_init(void)
{
    if (!s_loaded) {
        (void)nocsif_flash_safe_init();   /* idempotent; settings_init already did this at boot */
        if (!s_idx)  s_idx  = heap_caps_calloc(NOCSIF_NFC_STORE_MAX, sizeof(nfc_idx_ent_t), MALLOC_CAP_SPIRAM);
        if (!s_blob) s_blob = heap_caps_malloc(IDX_BLOB_SZ, MALLOC_CAP_SPIRAM);
        if (!s_idx || !s_blob) {
            ESP_LOGE(TAG, "PSRAM cache alloc failed — saved tags are RAM-only this session");
            s_loaded = true;
            return 0;
        }
        if (!s_nvs_ready) {
            esp_err_t err = nocsif_flash_safe_call(op_open, NULL);
            if (err == ESP_OK) s_nvs_ready = true;
            else ESP_LOGW(TAG, "nvs_open('%s') -> %s (RAM-only this session)", NS, esp_err_to_name(err));
        }
        memset(s_idx, 0, NOCSIF_NFC_STORE_MAX * sizeof(nfc_idx_ent_t));
        if (s_nvs_ready) {
            nvs_op_t o = { .in = NULL, .out = s_blob, .len = IDX_BLOB_SZ };
            esp_err_t err = nocsif_flash_safe_call(op_get_idx, &o);
            bool upgraded = false;
            if (err == ESP_OK && o.len >= sizeof(nfc_idx_hdr_t)) {
                const nfc_idx_hdr_t *h = (const nfc_idx_hdr_t *)s_blob;
                const uint8_t *p   = s_blob + sizeof *h;
                const uint8_t *end = s_blob + o.len;
                if (h->magic != IDX_MAGIC) {
                    ESP_LOGW(TAG, "index magic mismatch (%04X) — ignoring", h->magic);
                } else if (h->ver == IDX_VER) {
                    for (int k = 0; k < h->count && (p + sizeof(nfc_idx_ent_t)) <= end; k++) {
                        nfc_idx_ent_t e;
                        memcpy(&e, p, sizeof e);
                        p += sizeof e;
                        if (e.used && e.id < NOCSIF_NFC_STORE_MAX) s_idx[e.id] = e;
                    }
                } else if (h->ver == IDX_VER_V1) {
                    /* Legacy index: parse the frozen v1 layout, default note/folder, upgrade in RAM, then
                     * rewrite as v2 once below — existing saves are preserved, NOT dropped. */
                    for (int k = 0; k < h->count && (p + sizeof(nfc_idx_ent_v1_t)) <= end; k++) {
                        nfc_idx_ent_v1_t e1;
                        memcpy(&e1, p, sizeof e1);
                        p += sizeof e1;
                        if (e1.used && e1.id < NOCSIF_NFC_STORE_MAX) ent_v1_upgrade(&s_idx[e1.id], &e1);
                    }
                    upgraded = true;
                    ESP_LOGI(TAG, "saved-tag index v1 -> v2 (note/folder defaulted on existing tags)");
                } else {
                    ESP_LOGW(TAG, "index ver %u unknown — ignoring", h->ver);
                }
            } else if (err != ESP_ERR_NVS_NOT_FOUND && err != ESP_OK) {
                ESP_LOGW(TAG, "idx load -> %s", esp_err_to_name(err));
            }
            if (upgraded) (void)idx_save();   /* persist the v2 blob so the next boot is native v2 */
        }
        s_loaded = true;
    }
    int n = 0;
    for (int i = 0; i < NOCSIF_NFC_STORE_MAX; i++) if (s_idx[i].used) n++;
    ESP_LOGI(TAG, "saved-tag store ready: %d entr%s", n, n == 1 ? "y" : "ies");
    return n;
}

bool nocsif_nfc_store_get(int i, nocsif_nfc_saved_rec_t *out)
{
    if (!s_idx || i < 0 || i >= NOCSIF_NFC_STORE_MAX || !out || !s_idx[i].used) return false;
    rec_from_ent(out, &s_idx[i]);
    return true;
}

/* K2 helper, defined with the per-record key store below. */
static void keys_extract_from_dump(uint8_t id, const nocsif_nfc_saved_rec_t *rec,
                                   const uint8_t *dump, size_t dump_len);

esp_err_t nocsif_nfc_store_put(nocsif_nfc_saved_rec_t *rec, const uint8_t *dump, size_t dump_len,
                               uint8_t *out_id, const char **reason)
{
    if (!rec) return ESP_ERR_INVALID_ARG;
    if (!s_loaded) nocsif_nfc_store_init();
    if (reason) *reason = NULL;
    if (!s_idx) { if (reason) *reason = "no store memory"; return ESP_ERR_NO_MEM; }

    int slot = rec->id;
    if (slot == NOCSIF_NFC_STORE_NO_ID) {
        slot = -1;
        for (int i = 0; i < NOCSIF_NFC_STORE_MAX; i++) if (!s_idx[i].used) { slot = i; break; }
        if (slot < 0) { if (reason) *reason = "library full"; return ESP_ERR_NO_MEM; }
    } else if (slot < 0 || slot >= NOCSIF_NFC_STORE_MAX) {
        return ESP_ERR_INVALID_ARG;
    }

    uint32_t stored_len = (uint32_t)((dump && dump_len) ? dump_len : rec->dump_len);

    /* SD: raw dump + portable export. A missing card is a soft failure — the index still records the
     * tag (it just has no reloadable dump until it is re-saved with a card). */
    if (dump && dump_len) {
        const char *why = store_lock();
        if (!why) {
            store_mkdir();
            ensure_readme();
            char p[48];
            path_bin(p, sizeof p, (uint8_t)slot);
            FILE *f = fopen(p, "wb");
            if (f) {
                size_t wl = dump_len > NOCSIF_NFC_STORE_DUMP_MAX ? NOCSIF_NFC_STORE_DUMP_MAX : dump_len;
                fwrite(dump, 1, wl, f);
                fclose(f);
                stored_len = (uint32_t)wl;
            } else {
                stored_len = 0;
                if (reason) *reason = "SD write failed";
            }
            rec->dump_len = stored_len;
            path_nfc(p, sizeof p, (uint8_t)slot);
            f = fopen(p, "w");
            if (f) { nfc_write_text(f, rec, dump, stored_len); fclose(f); }
            store_unlock();
        } else {
            stored_len = 0;
            rec->dump_len = 0;
            if (reason) *reason = why;
        }
    }

    ent_from_rec(&s_idx[slot], rec, (uint8_t)slot, stored_len);
    rec->id = (uint8_t)slot;
    if (out_id) *out_id = (uint8_t)slot;

    /* K2 — carry any CRYPTO1 keys the Classic dump has spliced into its sector trailers onto the
     * record's key blob, so they reload with the saved tag. Merges with existing keys; non-Classic no-op. */
    if (dump && dump_len) keys_extract_from_dump((uint8_t)slot, rec, dump, dump_len);

    return idx_save();
}

esp_err_t nocsif_nfc_store_touch(const nocsif_nfc_saved_rec_t *rec)
{
    if (!rec || rec->id >= NOCSIF_NFC_STORE_MAX) return ESP_ERR_INVALID_ARG;
    if (!s_idx) return ESP_ERR_NO_MEM;
    uint32_t keep = s_idx[rec->id].dump_len;
    ent_from_rec(&s_idx[rec->id], rec, rec->id, keep);
    return idx_save();
}

esp_err_t nocsif_nfc_store_delete(uint8_t id)
{
    if (id >= NOCSIF_NFC_STORE_MAX) return ESP_ERR_INVALID_ARG;
    if (!s_idx) return ESP_ERR_NO_MEM;
    memset(&s_idx[id], 0, sizeof s_idx[id]);
    esp_err_t err = idx_save();
    (void)nocsif_nfc_store_keys_delete(id);     /* K2 — drop the record's recovered-key blob too */

    const char *why = store_lock();
    if (!why) {
        char p[48];
        path_bin(p, sizeof p, id); remove(p);
        path_nfc(p, sizeof p, id); remove(p);
        store_unlock();
    }
    return err;
}

size_t nocsif_nfc_store_load_dump(uint8_t id, uint8_t *buf, size_t cap)
{
    if (id >= NOCSIF_NFC_STORE_MAX || !buf || cap == 0) return 0;
    const char *why = store_lock();
    if (why) return 0;
    char p[48];
    path_bin(p, sizeof p, id);
    size_t n = 0;
    FILE *f = fopen(p, "rb");
    if (f) { n = fread(buf, 1, cap, f); fclose(f); }
    store_unlock();
    return n;
}

esp_err_t nocsif_nfc_store_export(const nocsif_nfc_saved_rec_t *rec, const uint8_t *dump, size_t dump_len,
                                  char *out_path, size_t out_len)
{
    if (!rec || rec->id >= NOCSIF_NFC_STORE_MAX) return ESP_ERR_INVALID_ARG;
    const char *why = store_lock();
    if (why) return ESP_ERR_NOT_FOUND;
    store_mkdir();
    ensure_readme();
    char p[48];
    path_nfc(p, sizeof p, rec->id);
    esp_err_t err = ESP_FAIL;
    FILE *f = fopen(p, "w");
    if (f) { nfc_write_text(f, rec, dump ? dump : (const uint8_t *)"", dump ? dump_len : 0); fclose(f); err = ESP_OK; }
    store_unlock();
    if (out_path && out_len) snprintf(out_path, out_len, "%s", p);
    return err;
}

esp_err_t nocsif_nfc_store_import(const char *basename, nocsif_nfc_saved_rec_t *rec,
                                  uint8_t *dump, size_t cap, size_t *dump_len)
{
    if (!basename || !rec || !dump) return ESP_ERR_INVALID_ARG;
    /* basename only — reject any path separators / traversal. */
    if (strchr(basename, '/') || strchr(basename, '\\') || strstr(basename, "..")) return ESP_ERR_INVALID_ARG;
    const char *dot = strrchr(basename, '.');
    if (!dot || strcasecmp(dot, ".nfc") != 0) return ESP_ERR_INVALID_ARG;

    const char *why = store_lock();
    if (why) return ESP_ERR_NOT_FOUND;
    char path[NOCSIF_SDFS_PATH_MAX];
    snprintf(path, sizeof path, "%s/%s", NOCSIF_NFC_STORE_DIR, basename);
    FILE *f = fopen(path, "r");
    bool ok = false;
    if (f) { ok = nfc_parse_text(f, rec, dump, cap, dump_len); fclose(f); }
    store_unlock();
    if (!ok) return ESP_ERR_INVALID_RESPONSE;
    rec->source = NOCSIF_NFC_SRC_IMPORT;
    rec->id     = NOCSIF_NFC_STORE_NO_ID;
    return ESP_OK;
}

int nocsif_nfc_store_list_nfc(char (*names)[NOCSIF_NFC_STORE_FNAME_MAX], int max)
{
    if (!names || max <= 0) return 0;
    const char *why = store_lock();
    if (why) return 0;
    int n = 0;
    DIR *d = opendir(NOCSIF_NFC_STORE_DIR);
    if (d) {
        struct dirent *de;
        while ((de = readdir(d)) != NULL && n < max) {
            const char *nm = de->d_name;
            if (nm[0] == '.' || nm[0] == '_') continue;
            const char *dot = strrchr(nm, '.');
            if (!dot || strcasecmp(dot, ".nfc") != 0) continue;
            snprintf(names[n], NOCSIF_NFC_STORE_FNAME_MAX, "%s", nm);
            n++;
        }
        closedir(d);
    }
    store_unlock();
    /* case-insensitive sort (small n — insertion) */
    for (int i = 1; i < n; i++) {
        char tmp[NOCSIF_NFC_STORE_FNAME_MAX];
        snprintf(tmp, sizeof tmp, "%s", names[i]);
        int j = i - 1;
        while (j >= 0 && strcasecmp(names[j], tmp) > 0) {
            snprintf(names[j + 1], NOCSIF_NFC_STORE_FNAME_MAX, "%s", names[j]);
            j--;
        }
        snprintf(names[j + 1], NOCSIF_NFC_STORE_FNAME_MAX, "%s", tmp);
    }
    return n;
}

esp_err_t nocsif_nfc_store_kv_save(const char *key, const void *buf, size_t len)
{
    if (!key || (!buf && len)) return ESP_ERR_INVALID_ARG;
    if (!s_loaded) nocsif_nfc_store_init();
    if (!s_nvs_ready) return ESP_ERR_INVALID_STATE;
    nvs_kv_t o = { .key = key, .in = buf, .out = NULL, .len = len };
    esp_err_t err = nocsif_flash_safe_call(op_set_kv, &o);
    if (err != ESP_OK) ESP_LOGW(TAG, "kv save '%s' -> %s", key, esp_err_to_name(err));
    return err;
}

esp_err_t nocsif_nfc_store_kv_load(const char *key, void *buf, size_t *len)
{
    if (!key || !buf || !len) return ESP_ERR_INVALID_ARG;
    if (!s_loaded) nocsif_nfc_store_init();
    if (!s_nvs_ready) return ESP_ERR_INVALID_STATE;
    nvs_kv_t o = { .key = key, .in = NULL, .out = buf, .len = *len };
    esp_err_t err = nocsif_flash_safe_call(op_get_kv, &o);
    if (err == ESP_OK) *len = o.len;
    return err;
}

/* ---- K2 — per-record recovered-key store ------------------------------------------------------
 * Compact blob persisted through the kv store under one "k<id>" key per record. Serialized as a small
 * header + only the KNOWN keys; the kv value length IS count*entsz + hdr, so a sparse card is tiny. */
#define KEYS_MAGIC  0x324Bu    /* 'K''2' */
#define KEYS_VER    1

typedef struct __attribute__((packed)) { uint16_t magic; uint8_t ver; uint8_t count; } keys_hdr_t;
typedef struct __attribute__((packed)) { uint8_t sector; uint8_t slot; uint8_t key[NOCSIF_NFC_KEY_LEN]; } keys_ent_t;
#define KEYS_BLOB_SZ (sizeof(keys_hdr_t) + NOCSIF_NFC_KEYS_MAX * sizeof(keys_ent_t))

static void keys_nvs_name(char *out, size_t n, uint8_t id) { snprintf(out, n, "k%u", (unsigned)id); }

/* Load the on-flash blob for `id` into *out (zeroed first). Returns the key count (0 if absent/error). */
int nocsif_nfc_store_keys_load(uint8_t id, nocsif_nfc_keys_t *out)
{
    if (!out) return 0;
    memset(out, 0, sizeof *out);
    if (id >= NOCSIF_NFC_STORE_MAX) return 0;
    uint8_t blob[KEYS_BLOB_SZ];
    size_t len = sizeof blob;
    char nm[8];
    keys_nvs_name(nm, sizeof nm, id);
    if (nocsif_nfc_store_kv_load(nm, blob, &len) != ESP_OK || len < sizeof(keys_hdr_t)) return 0;
    const keys_hdr_t *h = (const keys_hdr_t *)blob;
    if (h->magic != KEYS_MAGIC || h->ver != KEYS_VER) return 0;
    int n = h->count;
    if (n > NOCSIF_NFC_KEYS_MAX) n = NOCSIF_NFC_KEYS_MAX;
    if (sizeof(keys_hdr_t) + (size_t)n * sizeof(keys_ent_t) > len) return 0;   /* truncated blob */
    const keys_ent_t *e = (const keys_ent_t *)(blob + sizeof *h);
    for (int i = 0; i < n; i++) {
        out->ent[i].sector = e[i].sector;
        out->ent[i].slot   = e[i].slot;
        memcpy(out->ent[i].key, e[i].key, NOCSIF_NFC_KEY_LEN);
    }
    out->count = (uint8_t)n;
    return n;
}

/* Serialize *keys and persist it under record `id`'s kv key. */
static esp_err_t keys_save(uint8_t id, const nocsif_nfc_keys_t *keys)
{
    uint8_t blob[KEYS_BLOB_SZ];
    keys_hdr_t *h = (keys_hdr_t *)blob;
    int n = keys->count;
    if (n > NOCSIF_NFC_KEYS_MAX) n = NOCSIF_NFC_KEYS_MAX;
    h->magic = KEYS_MAGIC; h->ver = KEYS_VER; h->count = (uint8_t)n;
    keys_ent_t *e = (keys_ent_t *)(blob + sizeof *h);
    for (int i = 0; i < n; i++) {
        e[i].sector = keys->ent[i].sector;
        e[i].slot   = keys->ent[i].slot;
        memcpy(e[i].key, keys->ent[i].key, NOCSIF_NFC_KEY_LEN);
    }
    char nm[8];
    keys_nvs_name(nm, sizeof nm, id);
    return nocsif_nfc_store_kv_save(nm, blob, sizeof *h + (size_t)n * sizeof(keys_ent_t));
}

/* Merge one key into *keys in place. Returns 1 if a brand-new triplet was appended, 2 on overwrite of an
 * existing (sector, slot)'s key, 0 on an exact duplicate (no change), -1 when the set is full. */
static int keys_merge_one(nocsif_nfc_keys_t *keys, uint8_t sector, uint8_t slot,
                          const uint8_t key[NOCSIF_NFC_KEY_LEN])
{
    for (int i = 0; i < keys->count; i++) {
        if (keys->ent[i].sector == sector && keys->ent[i].slot == slot) {
            if (memcmp(keys->ent[i].key, key, NOCSIF_NFC_KEY_LEN) == 0) return 0;   /* exact dup */
            memcpy(keys->ent[i].key, key, NOCSIF_NFC_KEY_LEN);                      /* overwrite */
            return 2;
        }
    }
    if (keys->count >= NOCSIF_NFC_KEYS_MAX) return -1;
    keys->ent[keys->count].sector = sector;
    keys->ent[keys->count].slot   = slot;
    memcpy(keys->ent[keys->count].key, key, NOCSIF_NFC_KEY_LEN);
    keys->count++;
    return 1;
}

esp_err_t nocsif_nfc_store_keys_add(uint8_t id, uint8_t sector, uint8_t slot,
                                    const uint8_t key[NOCSIF_NFC_KEY_LEN], bool *was_new)
{
    if (was_new) *was_new = false;
    if (id >= NOCSIF_NFC_STORE_MAX || !key) return ESP_ERR_INVALID_ARG;
    nocsif_nfc_keys_t keys;
    nocsif_nfc_store_keys_load(id, &keys);          /* zeroed on absent */
    int r = keys_merge_one(&keys, sector, slot, key);
    if (r < 0) return ESP_ERR_NO_MEM;
    if (r == 0) { if (was_new) *was_new = false; return ESP_OK; }   /* exact dup -> no NVS write */
    esp_err_t err = keys_save(id, &keys);
    if (err == ESP_OK && was_new) *was_new = (r == 1);
    return err;
}

esp_err_t nocsif_nfc_store_keys_delete(uint8_t id)
{
    if (id >= NOCSIF_NFC_STORE_MAX) return ESP_ERR_INVALID_ARG;
    if (!s_loaded) nocsif_nfc_store_init();
    if (!s_nvs_ready) return ESP_OK;                /* nothing persisted this session */
    char nm[8];
    keys_nvs_name(nm, sizeof nm, id);
    nvs_kv_t o = { .key = nm, .in = NULL, .out = NULL, .len = 0 };
    return nocsif_flash_safe_call(op_del_kv, &o);
}

/* Byte offset of sector `sector`'s trailer block in a standard 1K/4K Classic image (16-block big
 * sectors 32..39 on a 4K). -1 if out of range. Lets store_put recover the keys a dump has spliced into
 * its trailers without pulling in the RFAL geometry helpers here. */
static int classic_trailer_off(int sector)
{
    if (sector < 0)   return -1;
    if (sector < 32)  return (sector * 4 + 3) * 16;
    if (sector < 40)  return (128 + (sector - 32) * 16 + 15) * 16;
    return -1;
}
static bool key_is_set(const uint8_t *k)   /* an all-zero trailer slot means "not recovered" */
{
    for (int i = 0; i < NOCSIF_NFC_KEY_LEN; i++) if (k[i]) return true;
    return false;
}

/* K2 — at save time, lift any sector keys a Classic dump carries in its trailers onto the record's key
 * blob (merged with whatever is already stored). Keeps "keys reload with the saved tag" true for the
 * ordinary read/recover -> Save path with no caller plumbing. Silent no-op for a non-Classic tag. */
static void keys_extract_from_dump(uint8_t id, const nocsif_nfc_saved_rec_t *rec,
                                   const uint8_t *dump, size_t dump_len)
{
    if (!dump || !dump_len) return;
    if (rec->info.family != NOCSIF_NFC_FAM_A || rec->info.mf_sectors_total == 0) return;
    int nsec = rec->info.mf_sectors_total;
    if (nsec > 40) nsec = 40;

    nocsif_nfc_keys_t keys;
    nocsif_nfc_store_keys_load(id, &keys);
    bool changed = false;
    for (int sec = 0; sec < nsec; sec++) {
        int toff = classic_trailer_off(sec);
        if (toff < 0 || (size_t)(toff + 16) > dump_len) continue;
        const uint8_t *tr = dump + toff;
        if (key_is_set(tr))      { if (keys_merge_one(&keys, (uint8_t)sec, NOCSIF_NFC_KEY_SLOT_A, tr)      > 0) changed = true; }
        if (key_is_set(tr + 10)) { if (keys_merge_one(&keys, (uint8_t)sec, NOCSIF_NFC_KEY_SLOT_B, tr + 10) > 0) changed = true; }
    }
    if (changed) keys_save(id, &keys);
}

/* Bounds on the /sd/nfc byte-total pass below. This runs SYNCHRONOUSLY on the LVGL task — pinned to core 1 —
 * every time the Saved Tags list is built or re-filled. It used to stat() EVERY entry in the folder: a stat
 * is a full FAT directory search from the top (so the pass is O(n^2) in sector reads), and sdspi transfers
 * are CPU-polled, so the whole pass never gave the core back. With a few hundred .nfc files dropped into
 * /sd/nfc (File Share / Flipper libraries) that ran past the 8 s task-WDT while IDLE1 starved -> reboot on
 * opening Saved Tags. Now: cap the entries examined, cap the wall-clock, and hand the core to IDLE every
 * USAGE_SCAN_YIELD_US. Past a cap the total is a lower bound (*partial) — it is a header summary, not data. */
#define USAGE_SCAN_MAX_ENTRIES  96        /* files examined per pass                                  */
#define USAGE_SCAN_BUDGET_US    400000    /* wall-clock ceiling for the whole directory pass          */
#define USAGE_SCAN_YIELD_US     40000     /* longest the pass may hold the core before a vTaskDelay(1) */

void nocsif_nfc_store_usage(uint32_t *sd_bytes, int *count, bool *partial)
{
    if (partial) *partial = false;
    if (count) {
        int n = 0;
        if (s_idx) for (int i = 0; i < NOCSIF_NFC_STORE_MAX; i++) if (s_idx[i].used) n++;
        *count = n;
    }
    if (sd_bytes) {
        *sd_bytes = 0;
        const char *why = store_lock();
        if (!why) {
            DIR *d = opendir(NOCSIF_NFC_STORE_DIR);
            if (d) {
                struct dirent *de;
                char path[NOCSIF_SDFS_PATH_MAX];
                const int64_t t0 = esp_timer_get_time();
                int64_t last_yield = t0;
                int seen = 0;
                while ((de = readdir(d)) != NULL) {
                    if (de->d_name[0] == '.') continue;
                    const int64_t now = esp_timer_get_time();
                    if (seen >= USAGE_SCAN_MAX_ENTRIES || (now - t0) >= USAGE_SCAN_BUDGET_US) {
                        if (partial) *partial = true;      /* more files than we will stat on this thread */
                        break;
                    }
                    if ((now - last_yield) >= USAGE_SCAN_YIELD_US) {
                        vTaskDelay(1);                     /* let IDLE1 run (and reset its task-WDT) */
                        last_yield = esp_timer_get_time();
                    }
                    seen++;
                    snprintf(path, sizeof path, "%s/%s", NOCSIF_NFC_STORE_DIR, de->d_name);
                    struct stat st;
                    if (stat(path, &st) == 0 && S_ISREG(st.st_mode)) *sd_bytes += (uint32_t)st.st_size;
                }
                closedir(d);
            }
            store_unlock();
        }
    }
}
