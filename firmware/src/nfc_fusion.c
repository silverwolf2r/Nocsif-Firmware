/*
 * NocSif — NFC fusion features (J2 / J3 / J4 / J5). See nfc_fusion.h.
 *
 * Bind table + audit RAM ring live in PSRAM (off the scarce contiguous int-DMA pool, like nfc_store's
 * index cache). The bind table persists through nfc_store's NVS key/value (flash-safe). The audit log
 * does short SD I/O under the sdfs-claim + FAT lock, exactly like nfc_store. All functions run on the
 * LVGL task; the fire paths only request a DuckyScript run (non-blocking).
 */
#include "nfc_fusion.h"

#include <stdio.h>
#include <string.h>
#include <time.h>
#include <sys/stat.h>

#include "esp_log.h"
#include "esp_heap_caps.h"   /* MALLOC_CAP_SPIRAM — keep the caches OUT of the int-DMA pool */

#include "ndef.h"            /* nocsif_ndef_parse_handover / _find_in_dump                 */
#include "ducky.h"           /* nocsif_ducky_request_run_ex / _run_text                    */
#include "wifi.h"            /* nocsif_wifi_request_enable / _connect                      */
#include "gnss.h"            /* nocsif_gnss_fix_snapshot                                   */
#include "rtc.h"             /* nocsif_rtc_get                                             */
#include "nfc_store.h"       /* kv blob persistence + NOCSIF_NFC_STORE_DIR                 */
#include "sdfs.h"            /* nocsif_sdfs_claim / _release                               */
#include "sdcard.h"          /* nocsif_sdcard_lock / _unlock                               */

static const char *TAG = "nfcfusion";

/* ---- bind-table persistence (compact blob under the "nfc" NVS kv) ---- */
#define BIND_KEY      "bind"
#define AUDIT_KEY     "audit"
#define BIND_MAGIC    0x4642u    /* 'F''B' little-endian */
#define BIND_VER      1
typedef struct __attribute__((packed)) { uint16_t magic; uint8_t ver; uint8_t count; } bind_hdr_t;
#define BIND_BLOB_MAX (sizeof(bind_hdr_t) + NOCSIF_NFC_BIND_MAX * sizeof(nocsif_nfc_bind_t))

/* ---- audit SD log (bounded, rotated once at the byte cap) ---- */
#define AUDIT_LINE_MAX  160
#define AUDIT_PATH      NOCSIF_NFC_STORE_DIR "/audit.csv"
#define AUDIT_PATH_ROT  NOCSIF_NFC_STORE_DIR "/audit.0.csv"
#define AUDIT_BYTES_CAP (192u * 1024u)   /* rotate here -> total stays < ~2x this */
#define AUDIT_CSV_HDR   "timestamp,uid,tech,model,lat,lon\n"

/* Module caches (PSRAM; a NULL alloc degrades to empty/RAM-only, never crashes). */
static nocsif_nfc_bind_t *s_binds;        /* [NOCSIF_NFC_BIND_MAX] */
static int                s_bind_count;
static uint8_t           *s_blob;         /* [BIND_BLOB_MAX] serialize scratch */
static char             (*s_ring)[AUDIT_LINE_MAX];  /* [NOCSIF_NFC_AUDIT_RING] */
static int                s_ring_head, s_ring_count;
static bool               s_audit_on;
static uint32_t           s_audit_total;
static uint32_t           s_audit_bytes;
static bool               s_inited;

/* ---- SD claim + lock, mirroring nfc_store.c -------------------------------------------------- */
static const char *audit_lock(void)
{
    const char *why = nocsif_sdfs_claim();
    if (why) return why;
    if (!nocsif_sdcard_lock(1500)) { nocsif_sdfs_release(); return "card busy"; }
    return NULL;
}
static void audit_unlock(void)
{
    nocsif_sdcard_unlock();
    nocsif_sdfs_release();
}
static void audit_refresh_bytes(void)   /* own lock */
{
    s_audit_bytes = 0;
    const char *why = audit_lock();
    if (why) return;
    struct stat st;
    if (stat(AUDIT_PATH, &st) == 0)     s_audit_bytes += (uint32_t)st.st_size;
    if (stat(AUDIT_PATH_ROT, &st) == 0) s_audit_bytes += (uint32_t)st.st_size;
    audit_unlock();
}

/* ---- bind-table serialize ------------------------------------------------------------------- */
static esp_err_t bind_save(void)
{
    if (!s_binds || !s_blob) return ESP_ERR_NO_MEM;
    bind_hdr_t *h = (bind_hdr_t *)s_blob;
    h->magic = BIND_MAGIC;
    h->ver   = BIND_VER;
    h->count = (uint8_t)s_bind_count;
    uint8_t *p = s_blob + sizeof *h;
    for (int i = 0; i < s_bind_count; i++) {
        memcpy(p, &s_binds[i], sizeof(nocsif_nfc_bind_t));
        p += sizeof(nocsif_nfc_bind_t);
    }
    esp_err_t err = nocsif_nfc_store_kv_save(BIND_KEY, s_blob, (size_t)(p - s_blob));
    if (err != ESP_OK) ESP_LOGW(TAG, "bind save -> %s", esp_err_to_name(err));
    return err;
}

/* ============================ public API ====================================================== */

void nocsif_nfc_fusion_init(void)
{
    if (s_inited) return;
    if (!s_binds) s_binds = heap_caps_calloc(NOCSIF_NFC_BIND_MAX, sizeof(nocsif_nfc_bind_t), MALLOC_CAP_SPIRAM);
    if (!s_blob)  s_blob  = heap_caps_malloc(BIND_BLOB_MAX, MALLOC_CAP_SPIRAM);
    if (!s_ring)  s_ring  = heap_caps_calloc(NOCSIF_NFC_AUDIT_RING, AUDIT_LINE_MAX, MALLOC_CAP_SPIRAM);

    s_bind_count = 0;
    if (s_binds && s_blob) {
        size_t len = BIND_BLOB_MAX;
        esp_err_t err = nocsif_nfc_store_kv_load(BIND_KEY, s_blob, &len);
        if (err == ESP_OK && len >= sizeof(bind_hdr_t)) {
            const bind_hdr_t *h = (const bind_hdr_t *)s_blob;
            if (h->magic == BIND_MAGIC && h->ver == BIND_VER) {
                int n = h->count;
                if (n > NOCSIF_NFC_BIND_MAX) n = NOCSIF_NFC_BIND_MAX;
                const uint8_t *p = s_blob + sizeof *h;
                const uint8_t *end = s_blob + len;
                for (int i = 0; i < n && (p + sizeof(nocsif_nfc_bind_t)) <= end; i++) {
                    memcpy(&s_binds[s_bind_count], p, sizeof(nocsif_nfc_bind_t));
                    if (s_binds[s_bind_count].uid_len > NOCSIF_NFC_UID_MAX) s_binds[s_bind_count].uid_len = 0;
                    p += sizeof(nocsif_nfc_bind_t);
                    s_bind_count++;
                }
            } else {
                ESP_LOGW(TAG, "bind blob magic/ver mismatch (%04X v%u) — ignoring", h->magic, h->ver);
            }
        }
    }

    uint8_t v = 0; size_t l = sizeof v;
    if (nocsif_nfc_store_kv_load(AUDIT_KEY, &v, &l) == ESP_OK && l >= 1) s_audit_on = (v != 0);

    audit_refresh_bytes();
    s_inited = true;
    ESP_LOGI(TAG, "fusion ready: %d bind%s, audit %s", s_bind_count, s_bind_count == 1 ? "" : "s",
             s_audit_on ? "on" : "off");
}

int nocsif_nfc_bind_count(void)
{
    if (!s_inited) nocsif_nfc_fusion_init();
    return s_bind_count;
}

bool nocsif_nfc_bind_get(int idx, nocsif_nfc_bind_t *out)
{
    if (!s_inited) nocsif_nfc_fusion_init();
    if (!s_binds || !out || idx < 0 || idx >= s_bind_count) return false;
    *out = s_binds[idx];
    return true;
}

int nocsif_nfc_bind_find(const uint8_t *uid, uint8_t uid_len)
{
    if (!s_inited) nocsif_nfc_fusion_init();
    if (!s_binds || !uid || uid_len == 0) return -1;
    for (int i = 0; i < s_bind_count; i++) {
        if (s_binds[i].uid_len == uid_len && memcmp(s_binds[i].uid, uid, uid_len) == 0) return i;
    }
    return -1;
}

int nocsif_nfc_bind_put(const nocsif_nfc_bind_t *b)
{
    if (!s_inited) nocsif_nfc_fusion_init();
    if (!s_binds || !b) return -1;
    if (b->uid_len == 0 || b->uid_len > NOCSIF_NFC_UID_MAX) return -1;
    if (b->kind != NOCSIF_NFC_BIND_CRED && b->kind != NOCSIF_NFC_BIND_MACRO) return -1;
    if (b->data[0] == '\0') return -1;

    int slot = nocsif_nfc_bind_find(b->uid, b->uid_len);
    if (slot < 0) {
        if (s_bind_count >= NOCSIF_NFC_BIND_MAX) return -1;
        slot = s_bind_count++;
    }
    s_binds[slot] = *b;
    /* ensure NUL-termination of the copied strings */
    s_binds[slot].label[NOCSIF_NFC_BIND_LABEL_MAX - 1] = '\0';
    s_binds[slot].data[NOCSIF_NFC_BIND_DATA_MAX - 1]   = '\0';
    bind_save();
    return slot;
}

void nocsif_nfc_bind_remove(int idx)
{
    if (!s_inited) nocsif_nfc_fusion_init();
    if (!s_binds || idx < 0 || idx >= s_bind_count) return;
    for (int i = idx; i < s_bind_count - 1; i++) s_binds[i] = s_binds[i + 1];
    s_bind_count--;
    memset(&s_binds[s_bind_count], 0, sizeof s_binds[s_bind_count]);
    bind_save();
}

bool nocsif_nfc_bind_fire(int idx)
{
    if (!s_inited) nocsif_nfc_fusion_init();
    if (!s_binds || idx < 0 || idx >= s_bind_count) return false;
    const nocsif_nfc_bind_t *b = &s_binds[idx];
    if (b->data[0] == '\0') return false;

    nocsif_ducky_sink_t sink = (b->sink == NOCSIF_NFC_BIND_SINK_BLE)
                                   ? NOCSIF_DUCKY_SINK_BLE : NOCSIF_DUCKY_SINK_USB;

    if (b->kind == NOCSIF_NFC_BIND_MACRO) {
        nocsif_ducky_request_run_ex(b->data, sink);   /* J3 — play the SD macro file */
        return true;
    }
    /* J2 — type the credential literally (DuckyScript STRING takes the rest of the line verbatim),
     * optionally pressing ENTER after (login-token convenience). */
    char script[NOCSIF_NFC_BIND_DATA_MAX + 24];
    snprintf(script, sizeof script, "STRING %s\n%s", b->data, b->enter ? "ENTER\n" : "");
    nocsif_ducky_request_run_text(script, sink);
    return true;
}

/* ---- J4 handover ---------------------------------------------------------------------------- */

bool nocsif_nfc_handover_from_last_read(nocsif_nfc_handover_info_t *out)
{
    if (!out) return false;
    memset(out, 0, sizeof *out);
    const nocsif_nfc_info_t *in = nocsif_nfc_last_info();
    if (!in || !in->present) return false;

    const uint8_t *dump = NULL;
    size_t dlen = nocsif_nfc_last_dump(&dump);
    if (!dump || dlen == 0) return false;

    const uint8_t *msg = NULL;
    size_t mlen = 0;
    if (in->ndef_present) {                                /* Type-4 (ISO-DEP) — message already extracted */
        if (in->ndef_len == 0 || (size_t)in->ndef_off + in->ndef_len > dlen) return false;
        msg = dump + in->ndef_off;
        mlen = in->ndef_len;
    } else {                                               /* T2T / NFC-V — walk the CC + TLV image */
        if (in->family != NOCSIF_NFC_FAM_A && in->family != NOCSIF_NFC_FAM_V) return false;
        size_t off = 0, len = 0;
        if (!nocsif_ndef_find_in_dump(dump, dlen, in->family == NOCSIF_NFC_FAM_V, &off, &len)) return false;
        msg = dump + off;
        mlen = len;
    }

    nocsif_ndef_handover_t hv;
    if (!nocsif_ndef_parse_handover(msg, mlen, &hv)) return false;

    out->has_wifi = hv.has_wifi;
    if (hv.has_wifi) {
        snprintf(out->wifi_ssid, sizeof out->wifi_ssid, "%s", hv.wifi_ssid);
        snprintf(out->wifi_pass, sizeof out->wifi_pass, "%s", hv.wifi_pass);
        snprintf(out->wifi_auth, sizeof out->wifi_auth, "%s", hv.wifi_auth_label);
    }
    out->has_bt = hv.has_bt;
    if (hv.has_bt) {
        memcpy(out->bt_addr, hv.bt_addr, 6);
        snprintf(out->bt_name, sizeof out->bt_name, "%s", hv.bt_name);
    }
    return out->has_wifi || out->has_bt;
}

void nocsif_nfc_handover_join_wifi(const nocsif_nfc_handover_info_t *h)
{
    if (!h || !h->has_wifi || h->wifi_ssid[0] == '\0') return;
    nocsif_wifi_request_enable(true);
    nocsif_wifi_request_connect(h->wifi_ssid, h->wifi_pass[0] ? h->wifi_pass : NULL);
}

/* ---- J5 audit trail ------------------------------------------------------------------------- */

void nocsif_nfc_audit_set_enabled(bool on)
{
    if (!s_inited) nocsif_nfc_fusion_init();
    s_audit_on = on;
    uint8_t v = on ? 1 : 0;
    (void)nocsif_nfc_store_kv_save(AUDIT_KEY, &v, sizeof v);
}

bool nocsif_nfc_audit_enabled(void)
{
    if (!s_inited) nocsif_nfc_fusion_init();
    return s_audit_on;
}

static void ring_push(const char *line)
{
    if (!s_ring) return;
    snprintf(s_ring[s_ring_head], AUDIT_LINE_MAX, "%s", line);
    s_ring_head = (s_ring_head + 1) % NOCSIF_NFC_AUDIT_RING;
    if (s_ring_count < NOCSIF_NFC_AUDIT_RING) s_ring_count++;
}

static void audit_format(char *line, size_t cap, const nocsif_nfc_info_t *in)
{
    char stamp[24] = "0000-00-00 00:00:00";
    struct tm tm;
    if (nocsif_rtc_get(&tm)) {
        snprintf(stamp, sizeof stamp, "%04d-%02d-%02d %02d:%02d:%02d",
                 tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec);
    }
    char uid[2 * NOCSIF_NFC_UID_MAX + 1] = "";
    size_t o = 0;
    for (uint8_t i = 0; i < in->uid_len && i < NOCSIF_NFC_UID_MAX && o + 2 < sizeof uid; i++) {
        o += (size_t)snprintf(uid + o, sizeof uid - o, "%02X", in->uid[i]);
    }
    char lat[16] = "", lon[16] = "";
    nocsif_gnss_fix_t fx;
    if (nocsif_gnss_fix_snapshot(&fx) && fx.valid && (fx.lat_deg != 0.0 || fx.lon_deg != 0.0)) {
        snprintf(lat, sizeof lat, "%.6f", fx.lat_deg);
        snprintf(lon, sizeof lon, "%.6f", fx.lon_deg);
    }
    snprintf(line, cap, "%s,%s,%s,%s,%s,%s", stamp,
             uid[0] ? uid : "-", in->tech[0] ? in->tech : "-", in->model[0] ? in->model : "-", lat, lon);
}

void nocsif_nfc_audit_log_read(const nocsif_nfc_info_t *in)
{
    if (!s_inited) nocsif_nfc_fusion_init();
    if (!s_audit_on || !in || !in->present) return;

    char line[AUDIT_LINE_MAX];
    audit_format(line, sizeof line, in);
    ring_push(line);
    s_audit_total++;

    const char *why = audit_lock();
    if (why) return;   /* no card: the RAM ring still holds it for the screen */
    mkdir(NOCSIF_NFC_STORE_DIR, 0777);
    struct stat st;
    bool fresh = (stat(AUDIT_PATH, &st) != 0 || st.st_size == 0);
    FILE *f = fopen(AUDIT_PATH, "a");
    if (f) {
        if (fresh) { fputs("# NocSif NFC access log\n", f); fputs(AUDIT_CSV_HDR, f); }
        fprintf(f, "%s\n", line);
        fclose(f);
        if (stat(AUDIT_PATH, &st) == 0 && (uint32_t)st.st_size > AUDIT_BYTES_CAP) {
            remove(AUDIT_PATH_ROT);
            rename(AUDIT_PATH, AUDIT_PATH_ROT);   /* keep one previous generation; bound the total */
        }
    }
    s_audit_bytes = 0;
    if (stat(AUDIT_PATH, &st) == 0)     s_audit_bytes += (uint32_t)st.st_size;
    if (stat(AUDIT_PATH_ROT, &st) == 0) s_audit_bytes += (uint32_t)st.st_size;
    audit_unlock();
}

int nocsif_nfc_audit_ring_count(void)
{
    if (!s_inited) nocsif_nfc_fusion_init();
    return s_ring_count;
}

bool nocsif_nfc_audit_ring_get(int idx, char *out, size_t len)
{
    if (!s_inited) nocsif_nfc_fusion_init();
    if (!s_ring || !out || len == 0 || idx < 0 || idx >= s_ring_count) return false;
    int pos = s_ring_head - 1 - idx;
    pos %= NOCSIF_NFC_AUDIT_RING;
    if (pos < 0) pos += NOCSIF_NFC_AUDIT_RING;
    snprintf(out, len, "%s", s_ring[pos]);
    return true;
}

uint32_t nocsif_nfc_audit_total(void)      { if (!s_inited) nocsif_nfc_fusion_init(); return s_audit_total; }
uint32_t nocsif_nfc_audit_file_bytes(void) { if (!s_inited) nocsif_nfc_fusion_init(); return s_audit_bytes; }

void nocsif_nfc_audit_clear(void)
{
    if (!s_inited) nocsif_nfc_fusion_init();
    s_ring_head = 0;
    s_ring_count = 0;
    s_audit_total = 0;
    const char *why = audit_lock();
    if (!why) {
        remove(AUDIT_PATH);
        remove(AUDIT_PATH_ROT);
        audit_unlock();
    }
    s_audit_bytes = 0;
}

/* Copy the data rows (skipping the '#' banner + the CSV header) of `src` into `out`. */
static long audit_copy_body(const char *src, FILE *out)
{
    FILE *f = fopen(src, "r");
    if (!f) return 0;
    char ln[AUDIT_LINE_MAX + 8];
    long n = 0;
    while (fgets(ln, sizeof ln, f)) {
        if (ln[0] == '#' || ln[0] == '\n' || ln[0] == '\0') continue;
        if (strncmp(ln, "timestamp,", 10) == 0) continue;
        fputs(ln, out);
        size_t e = strlen(ln);
        if (e == 0 || ln[e - 1] != '\n') fputc('\n', out);
        n++;
    }
    fclose(f);
    return n;
}

esp_err_t nocsif_nfc_audit_export(int fmt, char *out_path, size_t out_len)
{
    if (!s_inited) nocsif_nfc_fusion_init();
    const char *ext = (fmt == 1) ? "txt" : "csv";
    char path[80];
    snprintf(path, sizeof path, NOCSIF_NFC_STORE_DIR "/audit-export.%s", ext);

    const char *why = audit_lock();
    if (why) return ESP_ERR_NOT_FOUND;
    mkdir(NOCSIF_NFC_STORE_DIR, 0777);
    FILE *o = fopen(path, "w");
    esp_err_t err = ESP_FAIL;
    if (o) {
        fputs("# NocSif NFC access log export\n", o);
        fputs(AUDIT_CSV_HDR, o);
        long rows = audit_copy_body(AUDIT_PATH_ROT, o);   /* oldest first */
        rows += audit_copy_body(AUDIT_PATH, o);
        fclose(o);
        if (rows > 0) { err = ESP_OK; }
        else          { remove(path); }
    }
    audit_unlock();
    if (err == ESP_OK && out_path && out_len) snprintf(out_path, out_len, "%s", path);
    return err;
}
