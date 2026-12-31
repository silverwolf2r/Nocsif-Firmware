/*
 * NocSif — per-device names + notes for Bluetooth devices (see ble_labels.h for the file format).
 */
#include "ble_labels.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"

#include "ble.h"         /* nocsif_ble_addr_type_str                                         */
#include "sdcard.h"      /* nocsif_sdcard_lock / nocsif_sdcard_unlock (short FAT lock)       */
#include "sdfs.h"        /* nocsif_sdfs_claim / nocsif_sdfs_release (File-Share ownership)   */

static const char *TAG = "ble_labels";

#define BL_PATH_MAX   72     /* NOCSIF_BLE_LABEL_DIR + "/a4c1385fbb02_0.txt" */
#define BL_NAME_LEN   18     /* "a4c1385fbb02_0.txt"                         */
#define BL_BODY_SEP   "---"

typedef struct {
    uint8_t addr[6];
    uint8_t type;
    char    label[NOCSIF_BLE_LABEL_MAX];
} bl_ent_t;

static bl_ent_t *s_ent;      /* [NOCSIF_BLE_LABELS_MAX] in PSRAM, allocated on the first load */
static int       s_cnt;

/* ---- claim + lock, mirroring netstore.c ------------------------------------------------ */
static const char *bl_lock(uint32_t timeout_ms)
{
    const char *why = nocsif_sdfs_claim();
    if (why) return why;
    if (!nocsif_sdcard_lock(timeout_ms)) {
        nocsif_sdfs_release();
        return "card busy";
    }
    return NULL;
}
static void bl_unlock(void)
{
    nocsif_sdcard_unlock();
    nocsif_sdfs_release();
}

/* ---- cache ----------------------------------------------------------------------------- */
static bl_ent_t *cache_find(const uint8_t addr[6], uint8_t type)
{
    for (int i = 0; i < s_cnt; i++) {
        if (s_ent[i].type == type && memcmp(s_ent[i].addr, addr, 6) == 0) return &s_ent[i];
    }
    return NULL;
}

static void cache_set(const uint8_t addr[6], uint8_t type, const char *label)
{
    bl_ent_t *e = cache_find(addr, type);
    if (label[0] == '\0') {                       /* no name: drop the entry */
        if (e) *e = s_ent[--s_cnt];
        return;
    }
    if (e == NULL) {
        if (s_ent == NULL) {
            s_ent = heap_caps_calloc(NOCSIF_BLE_LABELS_MAX, sizeof *s_ent, MALLOC_CAP_SPIRAM);
            if (s_ent == NULL) { ESP_LOGW(TAG, "no memory for the name cache"); return; }
        }
        if (s_cnt >= NOCSIF_BLE_LABELS_MAX) {
            ESP_LOGW(TAG, "more than %d named devices: the lists show the first %d", s_cnt, s_cnt);
            return;
        }
        e = &s_ent[s_cnt++];
        memcpy(e->addr, addr, 6);
        e->type = type;
    }
    snprintf(e->label, sizeof e->label, "%s", label);
}

const char *nocsif_ble_label_lookup(const uint8_t addr[6], uint8_t addr_type)
{
    const bl_ent_t *e = cache_find(addr, addr_type);
    return e ? e->label : "";
}

nocsif_ble_addr_stability_t nocsif_ble_addr_stability(const uint8_t addr[6], uint8_t addr_type)
{
    if (addr_type != 1) return NOCSIF_BLE_ADDR_FIXED;             /* public / identity (already resolved) */
    return (addr[5] >> 6) == 3 ? NOCSIF_BLE_ADDR_SEMI : NOCSIF_BLE_ADDR_ROTATING;   /* top two bits = the sub-type */
}

/* ---- file names + parsing -------------------------------------------------------------- */
static void bl_path(char *out, size_t len, const uint8_t a[6], uint8_t type, const char *ext)
{
    snprintf(out, len, NOCSIF_BLE_LABEL_DIR "/%02x%02x%02x%02x%02x%02x_%u.%s",
             a[5], a[4], a[3], a[2], a[1], a[0], (unsigned)type, ext);
}

/* "a4c1385fbb02_0.txt" -> address (LSB first, as NimBLE stores it) + type. */
static bool bl_name_parse(const char *n, uint8_t addr[6], uint8_t *type)
{
    if (strlen(n) != BL_NAME_LEN || n[12] != '_' || !isdigit((unsigned char)n[13]) ||
        strcasecmp(n + 14, ".txt") != 0) return false;
    for (int i = 0; i < 6; i++) {
        unsigned v;
        if (!isxdigit((unsigned char)n[2 * i]) || !isxdigit((unsigned char)n[2 * i + 1])) return false;
        if (sscanf(n + 2 * i, "%2x", &v) != 1) return false;
        addr[5 - i] = (uint8_t)v;
    }
    *type = (uint8_t)(n[13] - '0');
    return true;
}

/* Copy a one-line value: control characters become spaces, the ends are trimmed, and a cut never leaves
 * half a UTF-8 character behind. */
static void bl_clean(char *dst, size_t len, const char *src)
{
    while (*src == ' ' || *src == '\t') src++;
    size_t n = 0;
    while (src[n] && n < len - 1) {
        dst[n] = ((unsigned char)src[n] < 0x20) ? ' ' : src[n];
        n++;
    }
    if (src[n]) {
        while (n > 0 && ((unsigned char)src[n] & 0xC0) == 0x80) n--;
    }
    while (n > 0 && dst[n - 1] == ' ') n--;
    dst[n] = '\0';
}

/* Read the key=value head, leaving `f` at the first byte of the notes. */
static void bl_read_head(FILE *f, char *label, size_t label_len, char *adv, size_t adv_len)
{
    char line[128];
    label[0] = '\0';
    if (adv) adv[0] = '\0';
    while (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = '\0';
        if (strcmp(line, BL_BODY_SEP) == 0) return;
        if      (strncmp(line, "label=", 6) == 0)              bl_clean(label, label_len, line + 6);
        else if (adv && strncmp(line, "advertised=", 11) == 0) bl_clean(adv, adv_len, line + 11);
    }
}

/* ---- load ------------------------------------------------------------------------------ */
void nocsif_ble_labels_load(void)
{
    int64_t t0 = esp_timer_get_time();
    const char *why = bl_lock(300);               /* a screen is opening: don't wait long, the old names do */
    if (why) { ESP_LOGI(TAG, "names not refreshed: %s", why); return; }

    DIR *d = opendir(NOCSIF_BLE_LABEL_DIR);
    if (d == NULL) {
        if (errno == ENOENT) s_cnt = 0;           /* nothing saved on this card */
        bl_unlock();
        return;
    }
    s_cnt = 0;
    int files = 0;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL && s_cnt < NOCSIF_BLE_LABELS_MAX) {
        uint8_t addr[6], type;
        if (!bl_name_parse(ent->d_name, addr, &type)) continue;
        char path[BL_PATH_MAX], label[NOCSIF_BLE_LABEL_MAX];
        bl_path(path, sizeof path, addr, type, "txt");
        FILE *f = fopen(path, "r");
        if (f == NULL) continue;
        bl_read_head(f, label, sizeof label, NULL, 0);
        fclose(f);
        cache_set(addr, type, label);
        files++;
    }
    closedir(d);
    bl_unlock();
    ESP_LOGI(TAG, "%d names from %d files in %d ms", s_cnt, files, (int)((esp_timer_get_time() - t0) / 1000));
}

const char *nocsif_ble_label_read(const uint8_t addr[6], uint8_t addr_type,
                                  char *notes, size_t notes_len, bool *too_long)
{
    notes[0] = '\0';
    *too_long = false;
    const char *why = bl_lock(1500);
    if (why) return why;

    char path[BL_PATH_MAX], label[NOCSIF_BLE_LABEL_MAX] = "";
    bl_path(path, sizeof path, addr, addr_type, "txt");
    FILE *f = fopen(path, "r");
    if (f) {
        bl_read_head(f, label, sizeof label, NULL, 0);
        size_t n = 0;
        int ch;
        while ((ch = fgetc(f)) != EOF) {
            if (ch == '\r') continue;             /* a file saved on Windows */
            if (n >= notes_len - 1) { *too_long = true; break; }
            notes[n++] = (char)ch;
        }
        notes[n] = '\0';
        if (ferror(f)) why = "read failed";
        fclose(f);
    }
    bl_unlock();
    if (why == NULL) cache_set(addr, addr_type, label);
    return why;
}

/* ---- save ------------------------------------------------------------------------------ */
/* Rewrite one device's file. label / notes NULL = keep what the card has (notes are streamed across, so a
 * long hand-written file survives a rename). Written beside the old file and swapped in, so a failed write
 * leaves the old one intact. */
static const char *bl_update(const uint8_t addr[6], uint8_t type, const char *advertised,
                             const char *label, const char *notes)
{
    const char *why = bl_lock(1500);
    if (why) return why;
    mkdir("/sd/nocsif", 0777);
    mkdir("/sd/nocsif/ble", 0777);
    mkdir(NOCSIF_BLE_LABEL_DIR, 0777);

    char path[BL_PATH_MAX], tmp[BL_PATH_MAX];
    bl_path(path, sizeof path, addr, type, "txt");
    bl_path(tmp, sizeof tmp, addr, type, "tmp");

    char name[NOCSIF_BLE_LABEL_MAX] = "", adv[NOCSIF_BLE_LABEL_MAX] = "";
    bool have_notes = false;
    FILE *old = fopen(path, "r");
    if (old) {
        bl_read_head(old, name, sizeof name, adv, sizeof adv);
        int ch = fgetc(old);
        if (ch != EOF) { have_notes = true; ungetc(ch, old); }
        if (ferror(old)) {                        /* don't write back a file that was only half read */
            fclose(old);
            bl_unlock();
            return "read failed";
        }
    }
    if (label) bl_clean(name, sizeof name, label);
    if (notes) have_notes = notes[0] != '\0';
    if (advertised && advertised[0]) bl_clean(adv, sizeof adv, advertised);

    if (name[0] == '\0' && !have_notes) {         /* nothing left to remember */
        if (old) {
            fclose(old);
            if (remove(path) != 0) why = "delete failed";
        }
        bl_unlock();
        if (why == NULL) cache_set(addr, type, "");
        return why;
    }

    bool ok = false;
    FILE *f = fopen(tmp, "w");
    if (f) {
        fprintf(f, "# NocSif Bluetooth device. Notes go below the " BL_BODY_SEP " line.\n"
                   "addr=%02x:%02x:%02x:%02x:%02x:%02x\ntype=%s\n",
                addr[5], addr[4], addr[3], addr[2], addr[1], addr[0], nocsif_ble_addr_type_str(type));
        if (adv[0]) fprintf(f, "advertised=%s\n", adv);
        fprintf(f, "label=%s\n" BL_BODY_SEP "\n", name);
        ok = true;
        if (notes) {
            size_t n = strlen(notes);
            ok = fwrite(notes, 1, n, f) == n;
        } else if (old) {
            char buf[256];
            size_t n;
            while (ok && (n = fread(buf, 1, sizeof buf, old)) > 0) ok = fwrite(buf, 1, n, f) == n;
            if (ferror(old)) ok = false;
        }
        if (ferror(f)) ok = false;
        if (fclose(f) != 0) ok = false;
        if (!ok) remove(tmp);
    }
    if (old) fclose(old);
    if (ok) {                                     /* FatFs won't rename onto an existing file */
        if (old) remove(path);
        ok = rename(tmp, path) == 0;
    }
    bl_unlock();
    if (!ok) { ESP_LOGW(TAG, "save failed: %s (errno %d)", path, errno); return "save failed"; }
    cache_set(addr, type, name);
    return NULL;
}

const char *nocsif_ble_label_set_name(const uint8_t addr[6], uint8_t addr_type,
                                      const char *advertised, const char *name)
{
    return bl_update(addr, addr_type, advertised, name ? name : "", NULL);
}

const char *nocsif_ble_label_set_notes(const uint8_t addr[6], uint8_t addr_type,
                                       const char *advertised, const char *notes)
{
    return bl_update(addr, addr_type, advertised, NULL, notes ? notes : "");
}
