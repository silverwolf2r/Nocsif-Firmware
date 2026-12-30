/*
 * ltemode.c — LTE Mode (see ltemode.h).
 */
#include "ltemode.h"

#include <limits.h>
#include <string.h>

#include "driver/gpio.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_private/regi2c_ctrl.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "imu.h"
#include "lora.h"
#include "ltewatch.h"
#include "nfc.h"
#include "nomodem.h"
#include "power.h"
#include "reliability.h"
#include "sdcard.h"
#include "settings.h"
#include "xl9555.h"

static const char *TAG = "ltemode";

#define K_PPB "lte_ppb"     /* the crystal's error, measured on a tower's signal: later scans are faster. INT32_MIN = not yet */

bool nocsif_ltemode_active(void) { return nomodem_boot(); }

bool nocsif_radios_off(void) { return nomodem_boot() || nocsif_reliability_safe_mode(); }

/* Analog register: block 0x65 on host 1, register 0, bit 4 (RX_LO_* in rx_lo.h). */
#define LO_BLOCK 0x65
#define LO_HOST  1
#define LO_REG   0
#define LO_BIT   4

void nocsif_ltemode_radio_back(void)
{
    if (!regi2c_ctrl_read_reg_mask(LO_BLOCK, LO_HOST, LO_REG, LO_BIT, LO_BIT)) return;
    regi2c_ctrl_write_reg_mask(LO_BLOCK, LO_HOST, LO_REG, LO_BIT, LO_BIT, 0);
    ESP_LOGW(TAG, "radio: LTE Mode left the receiver tuned low; %s",
             regi2c_ctrl_read_reg_mask(LO_BLOCK, LO_HOST, LO_REG, LO_BIT, LO_BIT) ? "it stays so: no Wi-Fi or Bluetooth"
                                                                                  : "back to normal");
}

static void xtal_save(bool known, int32_t ppb) { nocsif_settings_set_i32(K_PPB, known ? ppb : INT32_MIN); }

/* The LoRa chip, which hears 2G and 3G below 1 GHz: its supply, the switch to its antenna, and the bus it shares with the SD card. */
static volatile bool s_bus_up;
void nocsif_ltemode_bus_up(void) { s_bus_up = true; }

static bool low_power(bool on)
{
    enum { ANTENNA = 11 };      /* XL9555 output */
    for (int i = 0; on && !s_bus_up && i < 500; i++)   /* at boot: until main.c has brought up the SD card, which sets up the bus without its lock */
        vTaskDelay(pdMS_TO_TICKS(20));
    if (on && !nocsif_lora_lend(true)) return false;
    const bool ok = nocsif_power_lora_rail(on) == ESP_OK && (!on || nocsif_xl9555_set_output(ANTENNA, true) == ESP_OK);
    if (!on || !ok) (void)nocsif_lora_lend(false);
    return ok;
}
static bool low_bus(bool take)
{
    if (take) return nocsif_sdcard_lock(3000);
    nocsif_sdcard_unlock();
    return true;
}

static void restart(void);

/* The receiver is deaf after one start in fifty; the next one has always been good. Once, then the screens say it. */
#define AGAIN 0x4c746541u
static RTC_NOINIT_ATTR uint32_t s_again;
static void started(bool ok)
{
    const bool was_again = s_again == AGAIN;
    s_again = 0;
    if (ok || was_again) return;
    s_again = AGAIN;
    ESP_LOGW(TAG, "the receiver is deaf: LTE Mode starts once more");
    nomodem_request_boot();
    restart();
}

bool nocsif_ltemode_xtal(int32_t *ppb)
{
    *ppb = nocsif_settings_get_i32(K_PPB, INT32_MIN);
    return *ppb != INT32_MIN;
}

void nocsif_ltemode_forget_xtal(void) { xtal_save(false, 0); }

/* The plan crosses one restart in RTC RAM. The sum tells it from what is in there after a power-on. */
#define PLAN_MAGIC 0x4C504C4Eu
static RTC_NOINIT_ATTR struct { uint32_t magic, sum; nocsif_ltemode_plan_t plan; } s_rtc;
static nocsif_ltemode_plan_t s_plan;

static uint32_t plan_sum(const nocsif_ltemode_plan_t *p)
{
    uint32_t s = PLAN_MAGIC;
    for (size_t i = 0; i < sizeof *p; i++) s = (s ^ ((const uint8_t *)p)[i]) * 16777619u;
    return s;
}

const nocsif_ltemode_plan_t *nocsif_ltemode_plan(void) { return &s_plan; }

/* The other chips next to the receiver (docs/design/lte-coexistence.md). A long capture stops both cores for up to 16 ms. Whoever has the SPI3 lock is in
 * the middle of an exchange (NFC, LoRa, SD), so the receiver takes it for its captures. What cannot be cut into turns is waited for: the watch
 * as a card owes its reader an answer within 86 us, and a raw Sub-GHz frame is timed by the CPU. */
static bool chips_held(void)
{
    const nocsif_nfc_emu_state_t   emu = nocsif_nfc_emulate_state();
    const nocsif_nfc_trace_state_t trace = nocsif_nfc_trace_state();
    return emu == NOCSIF_NFC_EMU_LISTENING || emu == NOCSIF_NFC_EMU_SELECTED || trace == NOCSIF_NFC_TRACE_ARMED || trace == NOCSIF_NFC_TRACE_ACTIVE ||
           nocsif_nfc_capture_state() == NOCSIF_NFC_CAP_LISTENING || nocsif_subghz_tx_active();
}

void nocsif_ltemode_start(void)
{
    if (!nomodem_boot()) return;
    if (s_rtc.magic == PLAN_MAGIC && s_rtc.sum == plan_sum(&s_rtc.plan)) s_plan = s_rtc.plan;
    s_rtc.magic = 0;
    int32_t ppb;
    const bool known = nocsif_ltemode_xtal(&ppb);
    const struct nomodem_host host = {
        .xtal_known = known, .xtal_ppb = known ? ppb : 0, .xtal_save = xtal_save, .heading = nocsif_imu_heading_deg,
        .low_power = low_power, .low_bus = low_bus, .started = started,
        .held = chips_held, .quiet = nocsif_sdcard_lock, .loud = nocsif_sdcard_unlock,
    };
    const int rc = nomodem_start(&host);
    ESP_LOGW(TAG, "LTE Mode: Wi-Fi and Bluetooth are off, the receiver has the radio (%d)", rc);
}

bool nocsif_ltemode_searching(void)
{
    if (!nomodem_boot()) return false;
    struct nomodem_now n;
    nomodem_now(&n);
    return n.job == NOMODEM_SCAN || n.job == NOMODEM_LISTEN;
}

static void restart(void)
{
    vTaskDelay(pdMS_TO_TICKS(150));                                  /* let the log line out */
    for (int i = 0; i < 100 && gpio_get_level(GPIO_NUM_0) == 0; i++)  /* FN held through a reset means "download mode" */
        vTaskDelay(pdMS_TO_TICKS(50));
    esp_restart();
}

void nocsif_ltemode_enter(const nocsif_ltemode_plan_t *plan)
{
    ESP_LOGW(TAG, "entering LTE Mode: restarting");
    s_rtc.magic = 0;
    if (plan) {
        memset(&s_rtc.plan, 0, sizeof s_rtc.plan);      /* the sum counts its gaps, too */
        s_rtc.plan.one_khz = plan->one_khz, s_rtc.plan.hunt = plan->hunt, s_rtc.plan.cell = plan->cell;
        s_rtc.sum = plan_sum(&s_rtc.plan);
        s_rtc.magic = PLAN_MAGIC;
    }
    nomodem_request_boot();
    restart();
}

void nocsif_ltemode_leave(void)
{
    ESP_LOGW(TAG, "leaving LTE Mode: restarting");
    nomodem_close();
    nocsif_ltewatch_flush();
    restart();
}

/* App ids (and their children "id.*") whose radio the receiver has in the mode. All others are there, NFC, LoRa, USB and GPS included. */
static const char *const k_paused[] = {
    "ble", "phone", "notif", "controllers", "ctrl",      /* Bluetooth */
    "wifi", "system.companion", "gnss.wardrive",         /* Wi-Fi, web control, the map of Wi-Fi networks */
};

bool nocsif_ltemode_app_paused(const char *app_id)
{
    if (!nomodem_boot() || app_id == NULL) return false;
    for (size_t i = 0; i < sizeof k_paused / sizeof k_paused[0]; i++) {
        const size_t n = strlen(k_paused[i]);
        if (strncmp(app_id, k_paused[i], n) == 0 && (app_id[n] == '\0' || app_id[n] == '.')) return true;
    }
    return false;
}
