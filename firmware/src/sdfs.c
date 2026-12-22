/*
 * NocSif — shared microSD file-access rules implementation. See sdfs.h.
 */
#include "sdfs.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#include "esp_err.h"
#include "esp_log.h"
#include "esp_vfs_fat.h"      /* esp_vfs_fat_info — FAT totals */
#include "ff.h"               /* f_getfree / FATFS — the cluster + FAT sizes */
#include "diskio_sdmmc.h"     /* ff_diskio_get_pdrv_card — which FatFs drive is the card */

#include "sdcard.h"           /* card FAT lock and raw card handle */
#include "usb_gadget.h"       /* claim/release the card away from USB-MSC, and card format */

static const char *TAG = "sdfs";

bool nocsif_sdfs_path_ok(const char *p, bool allow_root)
{
    size_t n = strlen(p);
    if (n >= NOCSIF_SDFS_PATH_MAX) return false;
    if (strncmp(p, NOCSIF_SDFS_ROOT, 3) != 0) return false;
    if (p[3] == '\0') return allow_root;
    if (p[3] != '/') return false;
    const char *s = p + 4;
    for (;;) {
        const char *e = strchr(s, '/');
        size_t seg = e ? (size_t)(e - s) : strlen(s);
        if (seg == 0) return false;                                            /* empty segment, e.g. "//" */
        if (s[0] == '.' && (seg == 1 || (seg == 2 && s[1] == '.'))) return false;
        for (size_t i = 0; i < seg; i++) {
            if ((unsigned char)s[i] < 0x20 || s[i] == '\\') return false;
        }
        if (!e) return true;
        s = e + 1;
    }
}

bool nocsif_sdfs_name_ok(const char *n)
{
    size_t len = strlen(n);
    if (len == 0 || len >= NOCSIF_SDFS_NAME_MAX || n[0] == '.') return false;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)n[i];
        if (c < 0x20 || strchr("/\\:*?\"<>|", (int)c)) return false;
    }
    return true;
}

const char *nocsif_sdfs_claim(void)
{
    esp_err_t ce = nocsif_usb_gadget_claim_sd(2000);
    if (ce == ESP_OK) return NULL;
    if (ce == ESP_ERR_INVALID_STATE && nocsif_usb_gadget_mode() == NOCSIF_USB_MODE_MSC) {
        return "File Share has the card";
    }
    return "microSD unavailable";
}

void nocsif_sdfs_release(void)
{
    nocsif_usb_gadget_release_sd();
}

const char *nocsif_sdfs_mime(const char *name)
{
    const char *ext = strrchr(name, '.');
    if (!ext) return "application/octet-stream";
    ext++;
    if (!strcasecmp(ext, "pcap"))                                    return "application/vnd.tcpdump.pcap";
    if (!strcasecmp(ext, "gpx"))                                     return "application/gpx+xml";
    if (!strcasecmp(ext, "json"))                                    return "application/json";
    if (!strcasecmp(ext, "txt") || !strcasecmp(ext, "log") ||
        !strcasecmp(ext, "md")  || !strcasecmp(ext, "csv"))          return "text/plain";
    if (!strcasecmp(ext, "html"))                                    return "text/html";
    if (!strcasecmp(ext, "wav"))                                     return "audio/wav";
    if (!strcasecmp(ext, "mp3"))                                     return "audio/mpeg";
    if (!strcasecmp(ext, "png"))                                     return "image/png";
    if (!strcasecmp(ext, "jpg") || !strcasecmp(ext, "jpeg"))         return "image/jpeg";
    return "application/octet-stream";
}

static int ent_cmp(const void *a, const void *b)
{
    const nocsif_sdfs_ent_t *x = (const nocsif_sdfs_ent_t *)a, *y = (const nocsif_sdfs_ent_t *)b;
    if (x->is_dir != y->is_dir) return x->is_dir ? -1 : 1;
    return strcasecmp(x->name, y->name);
}

const char *nocsif_sdfs_list(const char *path, nocsif_sdfs_ent_t *ents, int max, int *n_out, bool *trunc)
{
    *n_out = 0;
    *trunc = false;
    const char *why = nocsif_sdfs_claim();
    if (why) return why;
    int  n = 0;
    bool opened = false;
    if (nocsif_sdcard_lock(1500)) {
        DIR *d = opendir(path);
        if (d) {
            opened = true;
            struct dirent *ent;
            char full[NOCSIF_SDFS_PATH_MAX + NOCSIF_SDFS_NAME_MAX + 2];
            while ((ent = readdir(d)) != NULL) {
                if (ent->d_name[0] == '.') continue;                       /* skip dotfiles, "." and ".." */
                if (strlen(ent->d_name) >= NOCSIF_SDFS_NAME_MAX) continue;
                if (n >= max) { *trunc = true; break; }
                nocsif_sdfs_ent_t *e = &ents[n];
                snprintf(e->name, sizeof e->name, "%s", ent->d_name);
                e->is_dir = (ent->d_type == DT_DIR);
                e->size   = 0;
                struct stat st;
                snprintf(full, sizeof full, "%s/%s", path, e->name);
                if (stat(full, &st) == 0) {                                /* trust this over d_type */
                    e->is_dir = S_ISDIR(st.st_mode);
                    if (!e->is_dir) e->size = (uint32_t)st.st_size;
                }
                n++;
            }
            closedir(d);
        }
        nocsif_sdcard_unlock();
    }
    nocsif_sdfs_release();
    if (!opened) return "folder unavailable";
    qsort(ents, n, sizeof ents[0], ent_cmp);
    *n_out = n;
    return NULL;
}

void nocsif_sdfs_info(bool *present, uint64_t *total, uint64_t *free_bytes)
{
    *present = (nocsif_sdcard_card() != NULL);
    *total = *free_bytes = 0;
    if (!*present) return;
    if (nocsif_sdfs_claim()) return;                        /* couldn't claim it: report present but no totals */
    if (nocsif_sdcard_lock(1500)) {
        uint64_t t = 0, f = 0;
        if (esp_vfs_fat_info(NOCSIF_SDFS_ROOT, &t, &f) == ESP_OK) { *total = t; *free_bytes = f; }
        nocsif_sdcard_unlock();
    }
    nocsif_sdfs_release();
}

void nocsif_sdfs_geometry(uint32_t *cluster_bytes, uint32_t *fat_bytes, const char **fs_name)
{
    *cluster_bytes = *fat_bytes = 0;
    *fs_name = "";
    sdmmc_card_t *card = nocsif_sdcard_card();
    if (card == NULL) return;
    if (nocsif_sdfs_claim()) return;                        /* File Share has it */
    const BYTE pdrv = ff_diskio_get_pdrv_card(card);
    if (pdrv != 0xFF && nocsif_sdcard_lock(1500)) {
        const char drv[3] = { (char)('0' + pdrv), ':', 0 };
        FATFS *fs = NULL;
        DWORD nfree = 0;
        if (f_getfree(drv, &nfree, &fs) == FR_OK && fs != NULL) {
#if FF_MAX_SS != FF_MIN_SS
            const uint32_t ss = fs->ssize;
#else
            const uint32_t ss = FF_MAX_SS;
#endif
            *cluster_bytes = (uint32_t)fs->csize * ss;
            *fat_bytes     = (uint32_t)fs->fsize * ss;
            *fs_name = fs->fs_type == FS_EXFAT ? "exfat" : fs->fs_type == FS_FAT32 ? "fat32"
                     : fs->fs_type == FS_FAT16 ? "fat16" : fs->fs_type == FS_FAT12 ? "fat12" : "";
        }
        nocsif_sdcard_unlock();
    }
    nocsif_sdfs_release();
}

/* No canonical pre-provisioning: each feature creates its own /sd/nocsif/<folder> on demand the first time
 * it writes (mkdir -p, EEXIST ignored — see gnss.c / wifi.c / ble.c / mic.c / lora.cpp / webdl.c / ota.c
 * and ui.c). The old nocsif_sdfs_provision() (bulk mkdir + README seeding, driven by the desktop app's
 * "Set up folders") was removed; nothing needs to be laid down ahead of use. */

const char *nocsif_sdfs_format(void)
{
    if (nocsif_sdcard_card() == NULL) return "no microSD card";
    const char *why = nocsif_sdfs_claim();
    if (why) return why;
    const char *err = NULL;
    if (nocsif_sdcard_lock(5000)) {
        err = nocsif_usb_gadget_sd_format();          /* handles the mount, mkfs, and remount itself */
        nocsif_sdcard_unlock();
    } else {
        err = "card busy";
    }
    nocsif_sdfs_release();
    ESP_LOGW(TAG, "format: %s", err ? err : "done");
    return err;
}
