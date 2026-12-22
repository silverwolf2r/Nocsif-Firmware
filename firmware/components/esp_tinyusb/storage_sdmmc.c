/*
 * SPDX-FileCopyrightText: 2025 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>
#include <inttypes.h>
#include "esp_log.h"
#include "esp_err.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "soc/soc_caps.h"
#include "sdkconfig.h"
#include "msc_storage.h"
#include "tinyusb.h"
#include "device/usbd_pvt.h"    /* NocSif: usbd_defer_func (read-ahead runs as a TinyUSB deferred job) */
#include "tinyusb_msc.h"


#if SOC_SDMMC_HOST_SUPPORTED
#include "diskio_sdmmc.h"
#include "esp_private/sdmmc_common.h"   /* NocSif: sdmmc_read_sectors_dma (read-ahead into PSRAM, see below) */

static const char *TAG = "storage_sdmmc";

static sdmmc_card_t *_scard = NULL;

/* ---- NocSif: File Share read-ahead + host-read telemetry ----------------------------------------------
 *
 * WHY: TinyUSB's MSC class serves a READ(10) strictly in series — tud_msc_read10_cb fills its single
 * endpoint buffer from the card, THEN that buffer goes out over USB, THEN the next read10_cb runs. Over
 * SDSPI at 20 MHz an 8 KB chunk takes ~5 ms to read and ~7 ms to send at USB full speed, so the host saw
 * ~650 KB/s with the card idle while USB sends and USB idle while the card reads. That matters most when
 * the drive appears: Windows reads the WHOLE first FAT before a FAT32 volume opens (FASTFAT's free-cluster
 * scan — 14.7 MB on the owner's 64 GB card with 16 KB clusters, ~23 s), and Explorer, file dialogs and
 * anything else that touches drives wait on that mount: the "PC lags when File Share turns on".
 *
 * HOW: after serving a chunk, queue the NEXT chunk's card read as a TinyUSB deferred function. It runs on
 * the TinyUSB task as soon as this chunk's USB transfer is armed — the DWC2 ISR feeds the endpoint FIFO, the
 * task is otherwise idle until the transfer completes — so the card read overlaps the USB transfer, and the
 * next read10_cb finds its data waiting and only memcpy's it. Everything runs on the one TinyUSB task in
 * event-queue (FIFO) order, so the read path, the prefetch and the deferred WRITE(10) never race; the only
 * cross-task call is invalidation (FAT handoff between app and host), which bumps a generation counter.
 *
 * WHERE: the buffer is PSRAM, zero internal RAM. sdspi never DMAs into the caller's buffer — every block
 * lands in its own internal block_buf and is memcpy'd out — so sdmmc_read_sectors_dma is fine with any
 * destination. Only the public sdmmc_read_sectors refuses PSRAM (an SDMMC-peripheral rule) and would fall
 * back to one CMD17 per sector through a heap temp.
 *
 * WHEN: a chunk triggers a prefetch if it continued the previous read (sequential) or was a full buffer
 * (more of the same command likely follows). A wasted prefetch costs no host latency in the common case —
 * it runs while the triggering chunk is still on the wire. Any WRITE(10) and any app/host handoff
 * invalidates the buffer. */
#define RA_BYTES CONFIG_TINYUSB_MSC_BUFSIZE

static uint8_t     *s_ra_buf;               /* PSRAM, RA_BYTES; NULL = read-ahead off (alloc failed) */
static uint32_t     s_ra_lba;               /* first sector held */
static uint32_t     s_ra_count;             /* sectors held; 0 = empty */
static uint32_t     s_ra_gen;               /* generation the held sectors belong to */
static uint32_t     s_gen;                  /* bumped by every invalidation (any task) */
static bool         s_ra_queued;            /* a prefetch is queued on the TinyUSB task */
static uint32_t     s_ra_q_lba, s_ra_q_count, s_ra_q_gen;
static uint32_t     s_last_end = UINT32_MAX; /* end sector of the previous host read (sequential test) */
static portMUX_TYPE s_ra_mux = portMUX_INITIALIZER_UNLOCKED;

/* Telemetry + the volume's FAT position, learned from the host's own MBR / boot-sector reads. */
static tinyusb_msc_sdmmc_stats_t s_stats;
static uint32_t s_vbr_lba = UINT32_MAX;     /* boot sector of the first FAT/exFAT partition; MAX = not known */
static uint32_t s_fat_lba;                  /* first sector of the mount-scan region (valid when s_stats.fat_sectors):
                                             * FAT #1 on FAT12/16/32, the allocation bitmap on exFAT */
static uint32_t s_xroot_lba = UINT32_MAX;   /* exFAT: first sector of the root directory; MAX = not exFAT / not known */
static uint32_t s_xheap_lba, s_xspc;        /* exFAT: cluster-heap start, 512 B card sectors per cluster */

static void ra_invalidate(void)
{
    portENTER_CRITICAL(&s_ra_mux);
    s_gen++;
    s_ra_count = 0;
    s_last_end = UINT32_MAX;
    portEXIT_CRITICAL(&s_ra_mux);
}

/* Deferred on the TinyUSB task: fill the buffer with the queued range while the previous chunk is on the
 * wire. Skipped if an invalidation happened since it was queued. */
static void ra_prefetch(void *arg)
{
    (void)arg;
    sdmmc_card_t *card = _scard;
    portENTER_CRITICAL(&s_ra_mux);
    const uint32_t lba = s_ra_q_lba, count = s_ra_q_count, gen = s_ra_q_gen;
    const bool live = (gen == s_gen);
    if (live) {
        s_ra_count = 0;                     /* about to be overwritten */
    }
    portEXIT_CRITICAL(&s_ra_mux);

    if (live && card != NULL) {
        const uint32_t ss = card->csd.sector_size;
        const esp_err_t err = sdmmc_read_sectors_dma(card, s_ra_buf, lba, count, (size_t)count * ss);
        portENTER_CRITICAL(&s_ra_mux);
        if (err == ESP_OK && gen == s_gen) {
            s_ra_lba   = lba;
            s_ra_count = count;
            s_ra_gen   = gen;
        }
        portEXIT_CRITICAL(&s_ra_mux);
        if (err != ESP_OK) {
            ESP_LOGD(TAG, "read-ahead %" PRIu32 "+%" PRIu32 " failed: %s", lba, count, esp_err_to_name(err));
        }
    }
    s_ra_queued = false;                    /* TinyUSB task only */
}

/* TinyUSB task, after a host read of [lba, lba+count): queue the next chunk if the pattern says so. */
static void ra_after_read(uint32_t lba, uint32_t count)
{
    const uint32_t ss = _scard->csd.sector_size;
    const uint32_t ra_max = (ss != 0) ? RA_BYTES / ss : 0;
    const bool sequential = (lba == s_last_end);
    s_last_end = lba + count;
    if (s_ra_buf == NULL || s_ra_queued || ra_max == 0 || !(sequential || count >= ra_max)) {
        return;
    }
    const uint32_t cap  = (uint32_t)_scard->csd.capacity;
    const uint32_t next = lba + count;
    if (next >= cap) {
        return;
    }
    const uint32_t n = (cap - next < ra_max) ? cap - next : ra_max;
    portENTER_CRITICAL(&s_ra_mux);
    const bool have = s_ra_count != 0 && s_ra_gen == s_gen &&
                      next >= s_ra_lba && next + n <= s_ra_lba + s_ra_count;
    s_ra_q_lba = next;
    s_ra_q_count = n;
    s_ra_q_gen = s_gen;
    portEXIT_CRITICAL(&s_ra_mux);
    if (!have) {
        s_ra_queued = true;
        usbd_defer_func(ra_prefetch, NULL, false);
    }
}

static inline uint16_t rd16(const uint8_t *p)
{
    return (uint16_t)(p[0] | (p[1] << 8));
}

static inline uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* A FAT boot sector? (jump opcode, power-of-two geometry, a FAT count, the 0x55AA signature) */
static bool is_fat_vbr(const uint8_t *p)
{
    const uint16_t bps = rd16(p + 11);
    const uint8_t  spc = p[13];
    return (p[0] == 0xEB || p[0] == 0xE9) && p[510] == 0x55 && p[511] == 0xAA &&
           (bps == 512 || bps == 1024 || bps == 2048 || bps == 4096) &&
           spc != 0 && (spc & (spc - 1)) == 0 && rd16(p + 14) != 0 && (p[16] == 1 || p[16] == 2);
}

/* An exFAT boot sector? ("EXFAT   " name, sector shift 512..4096 B, cluster <= 32 MB, the 0x55AA signature) */
static bool is_exfat_vbr(const uint8_t *p)
{
    return memcmp(p + 3, "EXFAT   ", 8) == 0 && p[510] == 0x55 && p[511] == 0xAA &&
           p[108] >= 9 && p[108] <= 12 && p[108] + p[109] <= 25;
}

/* Learn where the host's mount scan reads from a host read that just landed in `data` — FAT #1 on FAT12/16/32
 * (Windows reads all of it), the allocation bitmap on exFAT (found via the boot sector, then the root directory's
 * bitmap entry, which the host reads first for the same reason). Called with s_ra_mux held. */
static void learn_layout(uint32_t lba, uint32_t count, const uint8_t *data, uint32_t ss)
{
    if (s_stats.fat_sectors != 0 || ss != 512) {
        return;
    }
    for (uint32_t i = 0; i < count; i++) {
        const uint8_t *p = data + i * ss;
        const uint32_t sec = lba + i;
        const bool vbr_here = (sec == s_vbr_lba || (sec == 0 && s_vbr_lba == UINT32_MAX));
        if (sec == 0 && s_vbr_lba == UINT32_MAX && !is_fat_vbr(p) && !is_exfat_vbr(p)) {
            if (p[510] != 0x55 || p[511] != 0xAA) {
                continue;
            }
            for (int k = 0; k < 4; k++) {                     /* MBR: the first FAT/exFAT-type partition */
                const uint8_t *e = p + 446 + 16 * k;
                const uint8_t type = e[4];
                const uint32_t start = rd32(e + 8);
                if (start != 0 && (type == 0x01 || type == 0x04 || type == 0x06 || type == 0x07 ||
                                   type == 0x0B || type == 0x0C || type == 0x0E)) {
                    s_vbr_lba = start;                        /* 0x07 is exFAT or NTFS: the boot sector decides */
                    break;
                }
            }
        } else if (vbr_here && is_fat_vbr(p)) {
            const uint32_t per = rd16(p + 11) / 512;              /* FS sectors -> 512 B card sectors */
            const uint32_t fatsz = rd16(p + 22) ? rd16(p + 22) : rd32(p + 36);
            s_vbr_lba = sec;
            s_fat_lba = sec + rd16(p + 14) * per;
            s_stats.fat_sectors = fatsz * per;
            return;
        } else if (vbr_here && is_exfat_vbr(p)) {
            const uint32_t per = 1u << (p[108] - 9);              /* FS sectors -> 512 B card sectors */
            s_vbr_lba = sec;
            s_xheap_lba = sec + rd32(p + 88) * per;               /* ClusterHeapOffset */
            s_xspc = 1u << (p[108] + p[109] - 9);
            s_xroot_lba = s_xheap_lba + (rd32(p + 96) - 2) * s_xspc;   /* FirstClusterOfRootDirectory */
            s_stats.exfat = true;
        } else if (s_xroot_lba != UINT32_MAX && sec >= s_xroot_lba && sec < s_xroot_lba + s_xspc) {
            for (uint32_t off = 0; off < 512; off += 32) {        /* root directory: find the bitmap entry */
                const uint8_t *d = p + off;
                if (d[0] == 0x00) {
                    break;                                        /* end of directory */
                }
                if (d[0] == 0x81 && (d[1] & 1) == 0) {            /* Allocation Bitmap (of the first FAT) */
                    const uint32_t first = rd32(d + 20);
                    const uint64_t bytes = (uint64_t)rd32(d + 24) | ((uint64_t)rd32(d + 28) << 32);
                    if (first >= 2) {
                        s_fat_lba = s_xheap_lba + (first - 2) * s_xspc;
                        s_stats.fat_sectors = (uint32_t)((bytes + 511) / 512);
                    }
                    return;
                }
            }
        }
    }
}

/* TinyUSB task: count a served host read (and learn the FAT position from it). */
static void note_host_read(uint32_t lba, uint32_t count, const void *data, bool hit)
{
    const uint32_t ss = _scard->csd.sector_size;
    const int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&s_ra_mux);
    s_stats.reads++;
    s_stats.ra_hits += hit ? 1 : 0;
    s_stats.bytes += count * ss;
    if (s_stats.first_read_us == 0) {
        s_stats.first_read_us = now;
    }
    s_stats.last_read_us = now;
    learn_layout(lba, count, (const uint8_t *)data, ss);
    if (s_stats.fat_sectors != 0) {
        const uint32_t a = (lba > s_fat_lba) ? lba : s_fat_lba;
        const uint32_t b = (lba + count < s_fat_lba + s_stats.fat_sectors) ? lba + count : s_fat_lba + s_stats.fat_sectors;
        if (b > a) {
            s_stats.fat_read_sectors += b - a;
        }
    }
    portEXIT_CRITICAL(&s_ra_mux);
}

void tinyusb_msc_sdmmc_stats_reset(void)
{
    portENTER_CRITICAL(&s_ra_mux);
    memset(&s_stats, 0, sizeof(s_stats));
    s_vbr_lba = UINT32_MAX;
    s_fat_lba = 0;
    s_xroot_lba = UINT32_MAX;
    portEXIT_CRITICAL(&s_ra_mux);
}

void tinyusb_msc_sdmmc_stats_get(tinyusb_msc_sdmmc_stats_t *out)
{
    portENTER_CRITICAL(&s_ra_mux);
    *out = s_stats;
    portEXIT_CRITICAL(&s_ra_mux);
}
/* ---- end NocSif read-ahead ------------------------------------------------------------------------------ */

static esp_err_t storage_sdmmc_mount(BYTE pdrv)
{
    assert(_scard != NULL);
    ra_invalidate();                        /* NocSif: the app may now write; drop what the host saw */
    ff_diskio_register_sdmmc(pdrv, _scard);
    ff_sdmmc_set_disk_status_check(pdrv, false);
    return ESP_OK;
}

static esp_err_t storage_sdmmc_unmount(void)
{
    BYTE pdrv;
    pdrv = ff_diskio_get_pdrv_card(_scard);
    if (pdrv == 0xff) {
        ESP_LOGE(TAG, "Invalid state");
        return ESP_ERR_INVALID_STATE;
    }

    char drv[3] = {(char)('0' + pdrv), ':', 0};
    f_mount(0, drv, 0);
    ff_diskio_unregister(pdrv);
    ra_invalidate();                        /* NocSif: nothing cached from before the app's writes */

    return ESP_OK;
}

static inline size_t storage_sdmmc_get_sector_count(void)
{
    assert(_scard);
    return (size_t)_scard->csd.capacity;
}

static inline size_t storage_sdmmc_get_sector_size(void)
{
    assert(_scard);
    assert(_scard->csd.sector_size != 0); // Sector size must be non-zero if SDMMC card was initialized correctly
    return (size_t)_scard->csd.sector_size;
}

static esp_err_t storage_sdmmc_sector_read(uint32_t lba, uint32_t offset, size_t size, void *dest)
{
    assert(_scard);
    uint32_t sector_size = storage_sdmmc_get_sector_size();
    const uint32_t count = size / sector_size;

    /* NocSif: serve from the read-ahead buffer when it holds the whole request. */
    bool hit = false;
    if (offset == 0 && count != 0 && s_ra_buf != NULL) {
        portENTER_CRITICAL(&s_ra_mux);
        hit = s_ra_count != 0 && s_ra_gen == s_gen &&
              lba >= s_ra_lba && lba + count <= s_ra_lba + s_ra_count;
        const uint32_t at = hit ? (lba - s_ra_lba) * sector_size : 0;
        portEXIT_CRITICAL(&s_ra_mux);
        if (hit) {
            memcpy(dest, s_ra_buf + at, (size_t)count * sector_size);
        }
    }
    if (!hit) {
        esp_err_t err = sdmmc_read_sectors(_scard, dest, lba, count);
        if (err != ESP_OK) {
            return err;
        }
    }
    note_host_read(lba, count, dest, hit);
    ra_after_read(lba, count);
    return ESP_OK;
}

static esp_err_t storage_sdmmc_sector_write(uint32_t lba, uint32_t offset, size_t size, const void *src)
{
    assert(_scard);
    ra_invalidate();                        /* NocSif: never serve sectors from before a host write */
    uint32_t sector_size = storage_sdmmc_get_sector_size();
    return sdmmc_write_sectors(_scard, src, lba, size / sector_size);
}

static esp_err_t storage_sdmmc_get_info(storage_info_t *info)
{
    ESP_RETURN_ON_FALSE(info, ESP_ERR_INVALID_ARG, TAG, "Storage info pointer can't be NULL");

    info->total_sectors = (uint32_t) storage_sdmmc_get_sector_count();
    info->sector_size = (uint32_t) storage_sdmmc_get_sector_size();
    return ESP_OK;
}

static void storage_sdmmc_close(void)
{
    ra_invalidate();
    _scard = NULL;
}

// Constant struct of function pointers
const storage_medium_t sdmmc_storage_medium = {
    .type = STORAGE_MEDIUM_TYPE_SDMMC,
    .mount = &storage_sdmmc_mount,
    .unmount = &storage_sdmmc_unmount,
    .read = &storage_sdmmc_sector_read,
    .write = &storage_sdmmc_sector_write,
    .get_info = &storage_sdmmc_get_info,
    .close = &storage_sdmmc_close,
};

esp_err_t storage_sdmmc_open_medium(sdmmc_card_t *card, const storage_medium_t **medium)
{
    ESP_RETURN_ON_FALSE(medium != NULL, ESP_ERR_INVALID_ARG, TAG, "Storage API pointer can't be NULL");
    ESP_RETURN_ON_FALSE(card, ESP_ERR_INVALID_ARG, TAG, "SDMMC card handle can't be NULL");

    ra_invalidate();
    _scard = card;
    if (s_ra_buf == NULL) {                 /* NocSif: kept for the session once claimed */
        s_ra_buf = heap_caps_malloc(RA_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (s_ra_buf != NULL) {
            ESP_LOGI(TAG, "File Share read-ahead: %d KB PSRAM buffer", RA_BYTES / 1024);
        } else {
            ESP_LOGW(TAG, "File Share read-ahead OFF (no PSRAM for its %d KB buffer)", RA_BYTES / 1024);
        }
    }
    *medium = &sdmmc_storage_medium;
    return ESP_OK;
}
#endif // SOC_SDMMC_HOST_SUPPORTED
