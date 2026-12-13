/*
 * NocSif — DRV2605L haptic driver (M11 watch-core, slice A2). See haptic.h.
 *
 * Init + play sequence mirrors LilyGo's initDrv() / SensorLib's DRV2605 driver: check the chip answers
 * (STATUS read — the device id is in bits 7:5), bring it out of standby into internal-trigger mode,
 * select ERM waveform library 1, configure the ERM motor (open-loop), then play effects by loading the
 * waveform sequencer and setting GO.
 *
 * Hardware (T-Watch Ultra V1.0 schematic + on-device traces, 2026-11-10):
 *   - U11 DRV2605L: VDD = VDD3V3 (always on), SDA/SCL straight on the main bus, EN = M_EN = XL9555 P06
 *     with a pull-up — the chip is enabled from power-on; main.c drives IO6 high as well.
 *   - THE GOTCHA: this chip can end up no longer acknowledging its address at all, and nothing
 *     reachable from firmware brings it back — not the enable pin, not a bus clear, not any reset of
 *     the ESP32 — because its supply never drops across those. Only a real power cycle of VDD3V3 does.
 *     A unit in that state looks exactly like a dead or unpopulated chip (and was written off as one
 *     for months). What puts it there is still unknown: a normal boot, every bus habit of this firmware
 *     (zero-length probes, bus-clear pulses, the address sweep), warm resets, esp_restart() and the ROM
 *     download mode were each shown NOT to.
 * So this driver checks for the chip at init, says so in the log if it stops answering later, and can
 * recover it at boot with one PMU-level rail restart — see nocsif_haptic_boot_recover().
 */
#include "haptic.h"

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_timer.h"
#include "driver/i2c_master.h"

#include "i2c_scan.h"      /* nocsif_i2c_bus() */
#include "logbook.h"       /* flush before a rail restart */
#include "power.h"         /* nocsif_power_pmu_restart() */
#include "reliability.h"   /* reset-reason string for the "silent at boot" log line */
#include "settings.h"      /* persisted "haptic_en" master enable + the recovery marker */

static const char *TAG = "haptic";

#define DRV2605_I2C_ADDR      0x5A
#define HAPTIC_I2C_HZ         400000
#define HAPTIC_I2C_TIMEOUT_MS 50
#define HAPTIC_LOCK_WAIT_MS   30      /* skip a play rather than block a caller (LVGL) for long */
#define HAPTIC_FAILS_MAX      2       /* consecutive failed plays before the chip is declared gone */

/* Boot recovery (nocsif_haptic_boot_recover): 1 = a silent chip gets ONE PMU rail restart per episode;
 * 0 = never power-cycle on our own, only report. */
#ifndef NOCSIF_HAPTIC_BOOT_RECOVER
#define NOCSIF_HAPTIC_BOOT_RECOVER 1
#endif
#define HAPTIC_NVS_RECOVER    "hap_por"   /* 1 = a rail restart was already spent on the current episode */

/* Bench drill for the recovery path (default OFF, like the other NOCSIF_*_TEST hooks): build with 1 and
 * the first boot of that image pretends the chip is silent, so the real recovery runs end to end —
 * marker, PMU restart, power-on boot, "is back" — on a healthy chip. One shot per image (NVS "hd_por_id"
 * holds the build stamp), so it cannot repeat. */
#ifndef NOCSIF_HAPTIC_RECOVER_DRILL
#define NOCSIF_HAPTIC_RECOVER_DRILL 0
#endif

/* DRV2605 register map (TI DRV2605L datasheet). */
#define DRV_STATUS      0x00     /* bits 7:5 device id: 3 = DRV2605, 4 = DRV2604, 6 = DRV2604L, 7 = DRV2605L */
#define DRV_MODE        0x01
#define DRV_RTPIN       0x02
#define DRV_LIBRARY     0x03
#define DRV_WAVESEQ1    0x04
#define DRV_WAVESEQ2    0x05
#define DRV_GO          0x0C
#define DRV_OVERDRIVE   0x0D
#define DRV_SUSTAINPOS  0x0E
#define DRV_SUSTAINNEG  0x0F
#define DRV_BREAK       0x10
#define DRV_AUDIOMAX    0x13
#define DRV_FEEDBACK    0x1A     /* bit7: 0 = ERM, 1 = LRA */
#define DRV_CONTROL3    0x1D     /* bit5: ERM open-loop     */

#define DRV_MODE_INTTRIG  0x00   /* out of standby, internal trigger */

static i2c_master_dev_handle_t s_dev;
static SemaphoreHandle_t       s_lock;
static bool                    s_ready;      /* registers configured — a play has succeeded this boot        */
static bool                    s_absent;     /* chip not answering — plays are cheap no-ops until the next boot */
static uint8_t                 s_fails;      /* consecutive failed plays since the last good one               */
static bool                    s_enabled = true;  /* master "Haptics" switch (NVS "haptic_en") */

static esp_err_t drv_w(uint8_t reg, uint8_t val)
{
    uint8_t b[2] = { reg, val };
    return i2c_master_transmit(s_dev, b, sizeof b, HAPTIC_I2C_TIMEOUT_MS);
}

static esp_err_t drv_r(uint8_t reg, uint8_t *val)
{
    return i2c_master_transmit_receive(s_dev, &reg, 1, val, 1, HAPTIC_I2C_TIMEOUT_MS);
}

/* Configure the DRV2605 for internal-trigger ERM playback. The first write also serves as a probe: a
 * chip that is not answering won't ACK it and this returns an error. Call under s_lock. */
static esp_err_t drv_hw_init(void)
{
    uint8_t fb, c3;
    if (drv_w(DRV_MODE, DRV_MODE_INTTRIG) != ESP_OK) {
        return ESP_ERR_NOT_FOUND;
    }
    drv_w(DRV_RTPIN,      0x00);
    drv_w(DRV_WAVESEQ1,   NOCSIF_HAPTIC_CLICK);
    drv_w(DRV_WAVESEQ2,   0x00);
    drv_w(DRV_OVERDRIVE,  0x00);
    drv_w(DRV_SUSTAINPOS, 0x00);
    drv_w(DRV_SUSTAINNEG, 0x00);
    drv_w(DRV_BREAK,      0x00);
    drv_w(DRV_AUDIOMAX,   0x64);
    drv_w(DRV_LIBRARY,    0x01);                  /* ERM waveform library 1 */
    if (drv_r(DRV_FEEDBACK, &fb) == ESP_OK) drv_w(DRV_FEEDBACK, fb & 0x7F);   /* select ERM (clear LRA bit) */
    if (drv_r(DRV_CONTROL3, &c3) == ESP_OK) drv_w(DRV_CONTROL3, c3 | 0x20);   /* ERM open-loop */
    drv_w(DRV_MODE, DRV_MODE_INTTRIG);
    return ESP_OK;
}

esp_err_t nocsif_haptic_init(void)
{
    if (s_dev != NULL) return ESP_OK;
    if (s_lock == NULL) {
        s_lock = xSemaphoreCreateMutex();
        if (s_lock == NULL) return ESP_ERR_NO_MEM;
    }
    i2c_master_bus_handle_t bus = nocsif_i2c_bus();
    if (bus == NULL) { ESP_LOGE(TAG, "i2c bus not up"); return ESP_ERR_INVALID_STATE; }
    i2c_device_config_t dc = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address  = DRV2605_I2C_ADDR,
        .scl_speed_hz    = HAPTIC_I2C_HZ,
    };
    esp_err_t e = i2c_master_bus_add_device(bus, &dc, &s_dev);
    if (e != ESP_OK) { ESP_LOGE(TAG, "i2c add 0x5A failed: %s", esp_err_to_name(e)); return e; }

    s_enabled = nocsif_settings_get_i32("haptic_en", 1) != 0;   /* master switch, default on */

    /* Presence: a bare address probe first (it stays quiet on a NACK), then stock's own check — a STATUS
     * read. The register config itself stays lazy, on the first play. */
    uint8_t st = 0;
    if (i2c_master_probe(bus, DRV2605_I2C_ADDR, HAPTIC_I2C_TIMEOUT_MS) == ESP_OK &&
        drv_r(DRV_STATUS, &st) == ESP_OK) {
        ESP_LOGI(TAG, "init — DRV2605 answers at 0x5A (device id %d), haptics %s",
                 st >> 5, s_enabled ? "on" : "off");
    } else {
        s_absent = true;
        ESP_LOGW(TAG, "init — DRV2605 does not answer at 0x5A (boot reason: %s) — haptics off this boot",
                 nocsif_reliability_reset_reason_str());
    }

#if NOCSIF_HAPTIC_RECOVER_DRILL
    {
        uint32_t stamp = 5381;                    /* djb2 of the build time = "this image" */
        for (const char *p = __DATE__ " " __TIME__; *p; p++) stamp = stamp * 33u + (uint8_t)*p;
        int32_t id = (int32_t)((stamp & 0x7FFFFFFFu) | 1u);
        if (!s_absent && nocsif_settings_get_i32("hd_por_id", 0) != id &&
            nocsif_settings_set_i32("hd_por_id", id) == ESP_OK) {
            s_absent = true;
            ESP_LOGW(TAG, "RECOVER DRILL: treating the DRV2605 as silent for this one boot");
        }
    }
#endif
    return ESP_OK;
}

void nocsif_haptic_boot_recover(bool allow)
{
    if (s_dev == NULL) return;
    bool spent = nocsif_settings_get_i32(HAPTIC_NVS_RECOVER, 0) != 0;

    if (!s_absent) {
        if (spent) {                               /* answering again: re-arm the one shot for the next episode */
            nocsif_settings_set_i32(HAPTIC_NVS_RECOVER, 0);
            ESP_LOGI(TAG, "DRV2605 is back after the rail restart");
        }
        return;
    }
    if (spent) {
        ESP_LOGW(TAG, "DRV2605 still silent after a rail restart — treating it as absent (no further restarts)");
        return;
    }
    if (!NOCSIF_HAPTIC_BOOT_RECOVER) {
        ESP_LOGW(TAG, "DRV2605 silent — it stays that way until the watch is fully powered off and on");
        return;
    }
    if (!allow) {
        ESP_LOGW(TAG, "DRV2605 silent — rail restart skipped this boot (safe mode / charge-first)");
        return;
    }
    /* A freshly OTA'd image that has not been confirmed yet must not be power-cycled: the bootloader
     * would read the unconfirmed reboot as a failed update and roll back. Next boot will do it. */
    esp_ota_img_states_t ota = ESP_OTA_IMG_UNDEFINED;
    const esp_partition_t *run = esp_ota_get_running_partition();
    if (run != NULL && esp_ota_get_state_partition(run, &ota) == ESP_OK && ota == ESP_OTA_IMG_PENDING_VERIFY) {
        ESP_LOGW(TAG, "DRV2605 silent — rail restart deferred (this image is still pending OTA confirmation)");
        return;
    }
    /* The marker must be durably written BEFORE the rails cycle, so that a chip which is really gone
     * (or a failed write) can never turn this into a boot loop. */
    if (nocsif_settings_set_i32(HAPTIC_NVS_RECOVER, 1) != ESP_OK ||
        nocsif_settings_get_i32(HAPTIC_NVS_RECOVER, 0) != 1) {
        ESP_LOGW(TAG, "DRV2605 silent — rail restart skipped (could not persist the one-shot marker)");
        return;
    }
    ESP_LOGW(TAG, "DRV2605 silent at 0x5A — restarting the PMU rails once to power-cycle it (the watch reboots)");
    nocsif_logbook_flush();
    vTaskDelay(pdMS_TO_TICKS(100));
    nocsif_power_pmu_restart();
    vTaskDelay(pdMS_TO_TICKS(3000));               /* the rails drop here; still running = the PMU ignored it */
    ESP_LOGE(TAG, "PMU restart did not take effect — haptics stay off this boot");
}

bool nocsif_haptic_available(void)
{
    return s_dev != NULL;
}

/* Shared play core. Lazily configures the chip on the first call; latches s_absent if it does not
 * answer (at first, or any more) so later calls are cheap no-ops. Call with the master-enable gate
 * already decided. */
static void haptic_fire(uint8_t effect)
{
    if (s_dev == NULL || s_lock == NULL || s_absent) return;
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(HAPTIC_LOCK_WAIT_MS)) != pdTRUE) return;

    if (!s_ready) {
        if (drv_hw_init() != ESP_OK) {
            s_absent = true;
            xSemaphoreGive(s_lock);
            ESP_LOGW(TAG, "DRV2605 not responding at 0x5A — haptics off this boot");
            return;
        }
        s_ready = true;
        ESP_LOGI(TAG, "DRV2605 online (0x5A)");
    }

    bool lost = false;
    if (drv_w(DRV_WAVESEQ1, effect) == ESP_OK &&
        drv_w(DRV_WAVESEQ2, 0x00)   == ESP_OK &&
        drv_w(DRV_GO,       0x01)   == ESP_OK) {
        s_fails = 0;
    } else if (++s_fails >= HAPTIC_FAILS_MAX) {
        s_absent = true;                          /* it was working and has gone quiet: stop hammering the bus */
        s_ready  = false;
        lost     = true;
    }
    xSemaphoreGive(s_lock);

    if (lost) {
        /* The log line IS the trap: the lines before it in the logbook show what the watch was doing when
         * the chip went quiet, which is the missing piece of the gotcha in the file header. */
        ESP_LOGE(TAG, "DRV2605 STOPPED ANSWERING at 0x5A after working this boot (uptime %lld s) — haptics off; "
                      "it stays silent until VDD3V3 is power-cycled (the next boot's recovery does that once)",
                 (long long)(esp_timer_get_time() / 1000000));
    }
}

void nocsif_haptic_play(uint8_t effect)
{
    if (!s_enabled) return;         /* master switch off → silent UI feedback */
    haptic_fire(effect);
}

void nocsif_haptic_test(uint8_t effect)
{
    haptic_fire(effect);            /* ungated — the on-demand hardware test */
}

bool nocsif_haptic_ready(void)
{
    return s_ready;
}

void nocsif_haptic_set_enabled(bool on)
{
    s_enabled = on;
    nocsif_settings_set_i32("haptic_en", on ? 1 : 0);
}

bool nocsif_haptic_enabled(void)
{
    return s_enabled;
}
