/*
 * NocSif §4.15 desktop bridge implementation (see bridge.h for the protocol).
 */
#include "bridge.h"
#include "hot.h"                         /* NOCSIF_HOT: this file is -Os; the mirror RLE loop stays -O2 */

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "freertos/idf_additions.h"     /* xTaskCreateWithCaps — places the task stack in PSRAM */
#include "esp_lvgl_port.h"              /* lvgl_port_lock — hands flash-touching work to the LVGL task */
#include "lvgl.h"
#include "driver/usb_serial_jtag.h"
#include "driver/usb_serial_jtag_vfs.h"
#include "esp_app_desc.h"
#include "esp_heap_caps.h"
#include "esp_memory_utils.h"           /* esp_ptr_external_ram — `mem a=stacks` internal vs PSRAM */
#include "flash_safe.h"                 /* `mem a=stacks` — the shared flash-op stack's placement + depth */
#include "driver/i2c_master.h"          /* i2c_master_probe — the health check's targeted census */
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "mbedtls/base64.h"
#include "cJSON.h"

#include "sdfs.h"
#include "sdcard.h"
#include "sd_bounce.h"        /* status: sd_bounce pool counters (the SD int-DMA crash fix's telemetry) */
#include "usb_gadget.h"
#include "power.h"
#include "display.h"
#include "display_io.h"
#include "i2c_scan.h"
#include "xl9555.h"                    /* haptic enable line (XL9555 IO6) for the DRV2605 presence probe */
#include "imu.h"
#include "rtc.h"
#include "audio.h"
#include "haptic.h"                    /* test t=haptic: fire a DRV2605 effect through the driver */
#include "mic.h"
#include "gnss.h"
#include "lora.h"
#include "meshtastic.h"
#include "nfc.h"
#include "keydict.h"                   /* nfc a=keyadd/keyimport: grow the MIFARE Classic key dictionary */
#include "nfc_fm11rf08s.h"                /* `nfc a=fm11` — Fudan FM11RF08S / FM11RF08 backdoor flow result */
#include "wifi.h"
#include "esp_wifi.h"                    /* wifi a=… radio knobs: esp_wifi_set_ps / get_ps */
#include "esp_freertos_hooks.h"          /* link: idle hooks for the CPU idle meter */
#include "esp_cpu.h"                     /* link: esp_cpu_get_cycle_count */
#include "esp_private/esp_clk.h"         /* link: esp_clk_cpu_freq */
#include "pm.h"                          /* link: DFS state */
#include "qos.h"                         /* gw clients: per-device usage + priority */
#include "esp_coexist.h"                 /* wifi coex=… */
#include "esp_bt.h"                       /* wifi btc=… — controller disable / enable bench knob */
#include "host/ble_hs.h"                  /* ble_hs_sched_reset after a controller restart */
#include "governor.h"                  /* wifi park= — phone-over-hotspot router-link park */
#include "gateway.h"        /* network-gateway test/status over the bridge (gw command) */
#include "signin.h"         /* wifi a=signin* — Wi-Fi sign-in pages (captive portals)    */
#include "ble.h"
#include "radio_state.h"
#include "coex.h"
#include "reliability.h"
#include "logbook.h"
#include "memdiag.h"                   /* mem — failed-allocation ring, heap walk, malloc threshold knob */
#include "ltemode.h"
#include "ltewatch.h"
#include "nomodem.h"
#include "trmode.h"                    /* tr — Travel Router mode status / enter / exit / router Wi-Fi set */
#include "ota.h"
#include "settings.h"
#include "ui.h"
#include "ui_theme.h"                   /* nocsif_accent_rgb — the desktop app matches the watch's accent color */

static const char *TAG = "bridge";

#define BR_PREFIX      "NB>"
#define BR_LINE_MAX    16384        /* max size of one request line (an 8 KB base64 chunk plus JSON)  */
#define BR_OUT_MAX     960          /* max size of one reply line — a single write(), under the stdio buffer size */
#define BR_FRAG_RAW    600          /* raw bytes per fragment line -> 800 base64 chars (~830 B line)  */
#define BR_CHUNK_MAX   8192         /* fs.get / fs.put payload size per request                       */
/* Console ring buffers (internal RAM, claimed first thing in app_main). RX: the driver's ISR drops
 * bytes once the ring is full, so a request line has to fit with margin even if this task is briefly
 * held off — the host keeps upload chunks under ~1 KB (720 raw bytes per chunk). TX: reply lines go
 * straight into this ring as one item (see out_line), so it needs to hold a whole line (BR_OUT_MAX). */
#define BR_RX_RING     4096
#define BR_TX_RING     2048

static bool   s_console;            /* true once the driver is installed (usb_serial_jtag_read_bytes works) */
static char  *s_line;               /* PSRAM buffer: the request line currently being assembled     */
static size_t s_len;
static bool   s_overflow;
static void   xfer_close_all(void); /* forward decl: closes any open file-transfer session (defined near the fs commands) */

bool nocsif_bridge_console_init(void)
{
    usb_serial_jtag_driver_config_t cfg = { .rx_buffer_size = BR_RX_RING, .tx_buffer_size = BR_TX_RING };
    esp_err_t e = usb_serial_jtag_driver_install(&cfg);
    if (e != ESP_OK) {
        ESP_LOGW(TAG, "console driver install -> %s; bridge disabled", esp_err_to_name(e));
        return false;
    }
    usb_serial_jtag_vfs_use_driver();
    s_console = true;
    return true;
}

/* ---- output: one line = ONE ring item, blocking until it fits ----------------------------------- *
 * Not routed through stdio: the console VFS writes byte by byte and, once the ring is full, retries
 * for 50 ms and then drops the rest (fail-fast, so logging never stalls when no host is attached) —
 * the first on-device runs lost whole reply lines that way. usb_serial_jtag_write_bytes instead
 * posts the whole line as one ring item and waits (up to 2 s) for room, so a reply is delivered
 * whole or not at all; log characters from other tasks can only land between complete items. The
 * line must always be smaller than the ring (BR_TX_RING). */
static void out_line(const char *json)
{
    char buf[BR_OUT_MAX + 8];
    int n = snprintf(buf, sizeof buf, BR_PREFIX "%s\n", json);
    if (n < 0) return;
    if ((size_t)n >= sizeof buf) n = (int)sizeof buf - 1;
    usb_serial_jtag_write_bytes(buf, (size_t)n, pdMS_TO_TICKS(2000));
}

static void json_escape(const char *in, char *out, size_t len)
{
    size_t o = 0;
    for (; in && *in && o + 2 < len; in++) {
        unsigned char c = (unsigned char)*in;
        if (c == '"' || c == '\\') { out[o++] = '\\'; out[o++] = (char)c; }
        else if (c < 0x20)         { out[o++] = ' '; }
        else                       { out[o++] = (char)c; }
    }
    out[o] = '\0';
}

/* Sends the final line of a reply: {"id":N,"ok":true,"end":true,<extra>} — extra is a ready-made
 * JSON field list, or NULL for none. */
static void reply_end(int id, const char *extra)
{
    char js[BR_OUT_MAX];
    snprintf(js, sizeof js, "{\"id\":%d,\"ok\":true,\"end\":true%s%s}", id, extra ? "," : "", extra ? extra : "");
    out_line(js);
}

static void reply_err(int id, const char *err)
{
    char esc[200], js[BR_OUT_MAX];
    json_escape(err, esc, sizeof esc);
    snprintf(js, sizeof js, "{\"id\":%d,\"ok\":false,\"end\":true,\"err\":\"%s\"}", id, esc);
    out_line(js);
}

/* Sends one data-fragment line: {"id":N,"d":"<base64>"}, covering up to BR_FRAG_RAW raw bytes. */
static void reply_frag(int id, const uint8_t *data, size_t n)
{
    char b64[BR_FRAG_RAW * 4 / 3 + 8];
    size_t olen = 0;
    if (mbedtls_base64_encode((unsigned char *)b64, sizeof b64, &olen, data, n) != 0) return;
    b64[olen] = '\0';
    char js[BR_OUT_MAX];
    snprintf(js, sizeof js, "{\"id\":%d,\"d\":\"%s\"}", id, b64);
    out_line(js);
}

/* ---- binary replies (a host that sent "bin":1 in the request) ------------------------------------ *
 * Base64 inside JSON lines costs a third of the console's bandwidth, and the console IS the ceiling
 * (~200 KB/s of characters), so a blob can instead travel raw: one announce line
 *   NB>{"id":N,"bin":TOTAL,"chunk":1024}
 * then TOTAL bytes in chunks, each ONE ring item (atomic against log writes, which can only land
 * between items): a 7-byte header — magic A5 5A 'N' 'B', chunk index (low byte), length (LE16) — and
 * the payload. The host scans for the magic between chunks (anything else there is log text), so a
 * log line from another task never corrupts the stream; a false magic inside log text would need the
 * exact 4 bytes AND a plausible length, and the announce's TOTAL bounds the damage to one reply. */
#define BR_BIN_CHUNK   1024                     /* well under BR_TX_RING so the ISR keeps draining while we wait */
static bool s_bin_req;                          /* this request asked for binary blobs */

static void reply_bin(int id, const uint8_t *data, size_t n)
{
    char js[96];
    snprintf(js, sizeof js, "{\"id\":%d,\"bin\":%u,\"chunk\":%u}", id, (unsigned)n, (unsigned)BR_BIN_CHUNK);
    out_line(js);
    uint8_t buf[7 + BR_BIN_CHUNK];
    unsigned idx = 0;
    for (size_t off = 0; off < n; off += BR_BIN_CHUNK, idx++) {
        size_t k = n - off;
        if (k > BR_BIN_CHUNK) k = BR_BIN_CHUNK;
        buf[0] = 0xA5; buf[1] = 0x5A; buf[2] = 'N'; buf[3] = 'B';
        buf[4] = (uint8_t)idx; buf[5] = (uint8_t)(k & 0xFF); buf[6] = (uint8_t)(k >> 8);
        memcpy(buf + 7, data + off, k);
        if (usb_serial_jtag_write_bytes(buf, 7 + k, pdMS_TO_TICKS(2000)) != (int)(7 + k)) return;   /* host gone: the reply times out */
    }
}

static void reply_blob(int id, const uint8_t *data, size_t n)
{
    if (s_bin_req) { reply_bin(id, data, n); return; }
    for (size_t off = 0; off < n; off += BR_FRAG_RAW) {
        size_t k = n - off;
        if (k > BR_FRAG_RAW) k = BR_FRAG_RAW;
        reply_frag(id, data + off, k);
    }
}

/* ---- small JSON helpers ------------------------------------------------------------------------- */
static const char *jstr(cJSON *root, const char *key, const char *dflt)
{
    cJSON *it = cJSON_GetObjectItem(root, key);
    return (cJSON_IsString(it) && it->valuestring) ? it->valuestring : dflt;
}
static int jint(cJSON *root, const char *key, int dflt)
{
    cJSON *it = cJSON_GetObjectItem(root, key);
    if (cJSON_IsNumber(it)) return (int)it->valuedouble;
    if (cJSON_IsBool(it))   return cJSON_IsTrue(it) ? 1 : 0;
    if (cJSON_IsString(it) && it->valuestring) return atoi(it->valuestring);
    return dflt;
}

/* ---- version / status / health ------------------------------------------------------------------ */
/* The OTA posture is read ONCE at init on the main task (which has an internal stack) and cached:
 * reading it calls esp_ota_get_state_partition, which memory-maps otadata (freezing the flash cache)
 * and asserts if called from a task whose stack lives in PSRAM — the first on-device run of the
 * `version` command panicked exactly there. Same rule as the flash writers: no flash write, erase,
 * or mmap from this task. */
static bool s_ota_pending;
static char s_ota_slot[16] = "?";

static const char *ota_state_str(void)
{
    return s_ota_pending ? "pending-verify" : "valid";
}

static void cmd_version(int id)
{
    const esp_app_desc_t *a = esp_app_get_description();
    uint8_t mac[6] = { 0 };
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    char crash[200], name[80], ver[40], proj[40], date[40], idf[40];
    json_escape(nocsif_reliability_last_crash_str(), crash, sizeof crash);
    json_escape(nocsif_settings_device_name(), name, sizeof name);
    json_escape(a ? a->version : "", ver, sizeof ver);
    json_escape(a ? a->project_name : "", proj, sizeof proj);
    snprintf(date, sizeof date, "%s %s", a ? a->date : "", a ? a->time : "");
    json_escape(a ? a->idf_ver : "", idf, sizeof idf);
    char extra[BR_OUT_MAX - 40];
    snprintf(extra, sizeof extra,
             "\"version\":\"%s\",\"project\":\"%s\",\"build\":\"%s\",\"idf\":\"%s\","
             "\"elf\":\"%02x%02x%02x%02x\",\"slot\":\"%s\",\"ota_state\":\"%s\",\"boot\":\"%s\","
             "\"safe\":%s,\"uptime_s\":%lld,\"name\":\"%s\","
             "\"mac\":\"%02X:%02X:%02X:%02X:%02X:%02X\",\"accent\":\"%06x\",\"crash\":\"%s\",\"proto\":2",
             ver, proj, date, idf,
             a ? a->app_elf_sha256[0] : 0, a ? a->app_elf_sha256[1] : 0,
             a ? a->app_elf_sha256[2] : 0, a ? a->app_elf_sha256[3] : 0,
             s_ota_slot, ota_state_str(), nocsif_reliability_reset_reason_str(),
             nocsif_reliability_safe_mode() ? "true" : "false",
             (long long)(esp_timer_get_time() / 1000000), name,
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5],
             (unsigned)(nocsif_accent_rgb() & 0xFFFFFF), crash);
    reply_end(id, extra);
}

static const char *usb_mode_str(nocsif_usb_mode_t m)
{
    switch (m) {
        case NOCSIF_USB_MODE_CDC: return "cdc";
        case NOCSIF_USB_MODE_HID: return "hid";
        case NOCSIF_USB_MODE_MSC: return "msc";
        default:                  return "detached";
    }
}

static void cmd_status(int id)
{
    nocsif_radio_state_t rs;
    nocsif_radio_state(&rs);
    bool vbus = nocsif_power_vbus_present();
    bool sd_present; uint64_t sd_total, sd_free;
    nocsif_sdfs_info(&sd_present, &sd_total, &sd_free);
    nocsif_gnss_fix_t fx;
    bool have_fix = nocsif_gnss_fix_snapshot(&fx);
    char ssid[80];
    json_escape(nocsif_wifi_saved_ssid(), ssid, sizeof ssid);
    nocsif_sd_bounce_stats_t sb;
    nocsif_sd_bounce_stats(&sb);
    /* Mic / pitch (tuners batch): the live YIN estimate while a tuner screen is up (0 otherwise), so a
     * script can play a bridge `test tone` and read back what the mic heard. */
    float pitch_hz = 0.0f, pitch_clar = 0.0f;
    nocsif_mic_pitch(&pitch_hz, &pitch_clar);
    nocsif_mic_state_t mst = nocsif_mic_state();
    const char *mic_st = mst == NOCSIF_MIC_ACTIVE ? "active" : (mst == NOCSIF_MIC_FAILED ? "failed" : "off");
    /* Speaker feed telemetry (loudness pass): dry = times the TX DMA ring ran empty this session (an
     * audible dropout each), worst_gap_ms = the last play's longest inter-write gap (ring = 60 ms). */
    uint32_t aud_dry = 0, aud_gap = 0;
    nocsif_audio_feed_stats(&aud_dry, &aud_gap);
    char extra[BR_OUT_MAX - 40];
    snprintf(extra, sizeof extra,
             "\"batt\":%d,\"vbus\":%s,\"asleep\":%s,"
             "\"heap_int\":%u,\"heap_psram\":%u,\"dma_free\":%u,\"dma_largest\":%u,"
             "\"wifi\":{\"on\":%s,\"link\":%s,\"parked\":%s,\"ssid\":\"%s\"},"
             "\"ble\":{\"on\":%s,\"link\":%s},\"usb\":\"%s\",\"companion\":%s,"
             "\"sd\":{\"present\":%s,\"total\":%llu,\"free\":%llu},"
             "\"sd_bounce\":{\"served\":%u,\"fallback\":%u,\"exhausted\":%u,\"heap_fail\":%u,\"peak\":%u},"
             "\"mic\":{\"state\":\"%s\",\"rx_ready\":%s,\"pitch_hz\":%.1f,\"clarity\":%.2f,\"level\":%u,\"peak\":%u},"
             "\"audio\":{\"playing\":%s,\"dry\":%u,\"worst_gap_ms\":%u},"
             "\"gnss\":{\"live\":%s,\"fix\":%d,\"sats\":%d},\"lora\":%s,\"uptime_s\":%lld",
             nocsif_power_batt_pct(), vbus ? "true" : "false", nocsif_display_is_asleep() ? "true" : "false",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL), (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
             (unsigned)nocsif_int_dma_free(), (unsigned)nocsif_int_dma_largest(),
             rs.wifi_sta_on ? "true" : "false", rs.wifi_link_live ? "true" : "false", rs.wifi_parked ? "true" : "false", ssid,
             rs.ble_logical_on ? "true" : "false", rs.ble_link_live ? "true" : "false",
             usb_mode_str(nocsif_usb_gadget_mode()), nocsif_wifi_companion_active() ? "true" : "false",
             sd_present ? "true" : "false", (unsigned long long)sd_total, (unsigned long long)sd_free,
             (unsigned)sb.served, (unsigned)sb.fallback, (unsigned)sb.exhausted, (unsigned)sb.heap_fail, (unsigned)sb.peak,
             mic_st, nocsif_mic_rx_ready() ? "true" : "false", (double)pitch_hz, (double)pitch_clar,
             (unsigned)nocsif_mic_level(), (unsigned)nocsif_mic_peak(),
             nocsif_audio_playing() ? "true" : "false", (unsigned)aud_dry, (unsigned)aud_gap,
             nocsif_gnss_live() ? "true" : "false", have_fix ? (int)fx.fix_type : 0, have_fix ? (int)fx.sats_used : 0,
             nocsif_lora_available() ? "true" : "false",
             (long long)(esp_timer_get_time() / 1000000));
    reply_end(id, extra);
}

/* Sends one health-check result line: {"id":N,"chk":{"n":"…","ok":true|false|null,"d":"…"}}.
 * ok=null means "not testable from here" — either a lazy worker that hasn't started, or hardware
 * with no standalone probe. */
static void chk(int id, const char *name, int ok /* 1 / 0 / -1 */, const char *detail)
{
    char esc[400], js[BR_OUT_MAX];
    json_escape(detail, esc, sizeof esc);
    snprintf(js, sizeof js, "{\"id\":%d,\"chk\":{\"n\":\"%s\",\"ok\":%s,\"d\":\"%s\"}}",
             id, name, ok > 0 ? "true" : (ok == 0 ? "false" : "null"), esc);
    out_line(js);
}

static void cmd_health(int id)
{
    char d[240];
    int pass = 0, fail = 0, skip = 0;
#define TALLY(ok) do { if ((ok) > 0) pass++; else if ((ok) == 0) fail++; else skip++; } while (0)

    /* I2C: probes the five on-board parts by address. A full 0x08-0x77 bus sweep at runtime picks
     * up ghost ACKs from the live IMU/touch traffic (an earlier run counted 17 "devices"), so this
     * targeted, boot-time sweep on a quiet bus gives the honest count instead. i2c_master_probe
     * takes the bus lock per probe. */
    static const struct { uint8_t addr; const char *name; } k_i2c[] = {
        { 0x1A, "touch" }, { 0x20, "expander" }, { 0x28, "IMU" }, { 0x34, "PMU" }, { 0x51, "RTC" },
    };
    int ok = -1, n = 0;
    i2c_master_bus_handle_t bus = nocsif_i2c_bus();
    if (bus) {
        size_t o = 0;
        for (size_t i = 0; i < sizeof k_i2c / sizeof k_i2c[0]; i++) {
            bool hit = (i2c_master_probe(bus, k_i2c[i].addr, 50) == ESP_OK);
            if (hit) n++;
            o += (size_t)snprintf(d + o, sizeof d - o, "%s%s 0x%02X %s", i ? " · " : "", k_i2c[i].name,
                                  k_i2c[i].addr, hit ? "ok" : "MISSING");
            if (o >= sizeof d) break;
        }
        ok = (n == 5) ? 1 : 0;
    } else {
        snprintf(d, sizeof d, "bus not up");
    }
    chk(id, "i2c", ok, d); TALLY(ok);

    bool vb = false;
    esp_err_t pe = nocsif_power_vbus_read(&vb);
    ok = (pe == ESP_OK) ? 1 : 0;
    snprintf(d, sizeof d, "battery %d%% · %s", nocsif_power_batt_pct(), pe == ESP_OK ? (vb ? "on USB power" : "on battery") : "PMU read failed");
    chk(id, "pmu", ok, d); TALLY(ok);

    uint32_t tf = nocsif_display_io_tx_fail();
    uint32_t st = nocsif_display_io_stalls();
    ok = (tf == 0 && st == 0) ? 1 : 0;
    snprintf(d, sizeof d, "%u DMA underruns, %u stalls over %u chunks · panel %s", (unsigned)tf, (unsigned)st,
             (unsigned)nocsif_display_io_color_chunks(), nocsif_display_is_asleep() ? "asleep" : "on");
    chk(id, "display", ok, d); TALLY(ok);

    ok = nocsif_imu_online() ? 1 : 0;
    uint32_t fifo_drop = 0, fifo_slow = 0;
    nocsif_imu_fifo_guard_stats(&fifo_drop, &fifo_slow);
    snprintf(d, sizeof d, ok ? "BHI260 online · wrist-wake %s · still %u s · fifo guard %u dropped / %u slow"
                             : "sensor hub not online",
             nocsif_imu_wrist_wake_available() ? "available" : "off", (unsigned)(nocsif_imu_still_ms() / 1000),
             (unsigned)fifo_drop, (unsigned)fifo_slow);
    chk(id, "imu", ok, d); TALLY(ok);

    struct tm t; bool have_t = nocsif_rtc_get(&t);
    ok = nocsif_rtc_time_valid() ? 1 : 0;
    if (have_t) snprintf(d, sizeof d, "%04d-%02d-%02d %02d:%02d:%02d%s", t.tm_year + 1900, t.tm_mon + 1, t.tm_mday,
                         t.tm_hour, t.tm_min, t.tm_sec, ok ? "" : " (not set)");
    else        snprintf(d, sizeof d, "RTC not readable");
    chk(id, "rtc", have_t ? ok : 0, d); TALLY(have_t ? ok : 0);

    bool sdp; uint64_t sdt, sdf;
    nocsif_sdfs_info(&sdp, &sdt, &sdf);
    ok = sdp ? 1 : 0;
    if (sdp) {
        sdmmc_card_t *card = nocsif_sdcard_card();
        double gb = card ? (double)card->csd.capacity * card->csd.sector_size / 1e9 : 0.0;
        snprintf(d, sizeof d, "%.1f GB card · FAT %.2f GB free of %.2f GB", gb, sdf / 1e9, sdt / 1e9);
    } else snprintf(d, sizeof d, "no card (Files, captures, carts, Update need one)");
    chk(id, "sd", ok, d); TALLY(ok);

    ok = nocsif_audio_available() ? 1 : 0;
    snprintf(d, sizeof d, ok ? "speaker worker up · I2S %s · volume %u" : "speaker worker not up",
             nocsif_audio_tx_ready() ? "ready" : "idle", (unsigned)nocsif_audio_volume());
    chk(id, "audio", ok, d); TALLY(ok);

    /* Mic: actively open the PDM RX so the check exercises it (otherwise lazy — up only while the
     * Microphone / Voice Memos screen is open). Open the channel, wait for it to start capturing, read
     * the level, then release it again (back to idle) unless a screen already had it capturing. */
    if (nocsif_reliability_safe_mode()) {
        chk(id, "mic", -1, "not probed (safe mode — workers suppressed)"); skip++;
    } else {
        bool mic_was_active = (nocsif_mic_state() == NOCSIF_MIC_ACTIVE);
        nocsif_mic_init();
        nocsif_mic_set_active(true);
        nocsif_mic_state_t ms = nocsif_mic_state();
        for (int i = 0; i < 16 && ms != NOCSIF_MIC_ACTIVE && ms != NOCSIF_MIC_FAILED; i++) {
            vTaskDelay(pdMS_TO_TICKS(50));                              /* wait for the PDM RX channel (~800 ms) */
            ms = nocsif_mic_state();
        }
        if (ms == NOCSIF_MIC_ACTIVE) vTaskDelay(pdMS_TO_TICKS(150));   /* let a couple of blocks set a level */
        ok = (nocsif_mic_state() == NOCSIF_MIC_ACTIVE) ? 1 : 0;
        snprintf(d, sizeof d, ok ? "PDM RX opened · level %u/100 (RMS)" : "PDM RX channel would not open (I2S/DMA)",
                 (unsigned)nocsif_mic_level());
        if (!mic_was_active) nocsif_mic_set_active(false);             /* leave it idle, channel freed */
        chk(id, "mic", ok, d); TALLY(ok);
    }

    nocsif_gnss_fix_t fx; bool hf = nocsif_gnss_fix_snapshot(&fx);
    if (nocsif_gnss_available()) {
        ok = 1;
        snprintf(d, sizeof d, "receiver answers · %s · fix %d · %d sats", nocsif_gnss_live() ? "streaming" : "idle",
                 hf ? (int)fx.fix_type : 0, hf ? (int)fx.sats_used : 0);
    } else { ok = -1; snprintf(d, sizeof d, "not brought up yet (opens with Location / the Governor cycle)"); }
    chk(id, "gnss", ok, d); TALLY(ok);

    /* LoRa: actively bring the SX1262 up — passively, no emission — so the check exercises it (otherwise
     * lazy — up only with a LoRa screen). Trigger a passive RX bring-up @915 MHz, wait for RadioLib
     * begin() to answer, report the RSSI, then tear the radio back down unless a screen already had it up. */
    if (nocsif_reliability_safe_mode()) {
        chk(id, "lora", -1, "not probed (safe mode — radio suppressed)"); skip++;
    } else if (nocsif_lora_lent()) {
        chk(id, "lora", -1, "not probed (a tower search has the chip)"); skip++;
    } else {
        bool lora_was_up = nocsif_lora_available();
        nocsif_lora_init();
        if (!lora_was_up) nocsif_lora_set_hunt(915.0f);   /* passive RX park — triggers bring-up, never TX */
        for (int i = 0; i < 40 && !nocsif_lora_available(); i++) vTaskDelay(pdMS_TO_TICKS(50));  /* up to ~2 s */
        ok = nocsif_lora_available() ? 1 : 0;
        if (ok) {
            nocsif_lora_hunt_t h = {0};
            if (!lora_was_up)
                for (int i = 0; i < 8 && !(nocsif_lora_hunt_snapshot(&h) && h.heard); i++) vTaskDelay(pdMS_TO_TICKS(50));
            if (h.heard) snprintf(d, sizeof d, "SX1262 answers · node %08lx · 915 MHz RSSI %d dBm",
                                  (unsigned long)nocsif_lora_node_id(), h.smoothed);
            else         snprintf(d, sizeof d, "SX1262 answers · node %08lx", (unsigned long)nocsif_lora_node_id());
        } else {
            snprintf(d, sizeof d, "SX1262 did not answer (passive bring-up failed — rail/SPI/module)");
        }
        if (!lora_was_up) nocsif_lora_deinit();           /* radio back down (rail off, RAM returned) */
        chk(id, "lora", ok, d); TALLY(ok);
    }

    /* NFC: actively run the ST25R3916 RF front-end / antenna self-test so the check VERIFIES the RF path
     * rather than skipping it — it drives the carrier and measures the antenna amplitude, so a dead TX
     * (this reference unit) reports a real fault instead of "not probed". Passive beyond the brief carrier
     * the self-test drives; brings the chip up on the NFC worker. */
    if (nocsif_reliability_safe_mode()) {
        chk(id, "nfc", -1, "not probed (safe mode — worker suppressed)"); skip++;
    } else {
        nocsif_nfc_init();
        nocsif_nfc_request_selftest();
        nocsif_nfc_test_t v = NOCSIF_NFC_TEST_PENDING;
        for (int i = 0; i < 60 && v == NOCSIF_NFC_TEST_PENDING; i++) {   /* wait for the verdict (up to ~3 s) */
            vTaskDelay(pdMS_TO_TICKS(50));
            v = nocsif_nfc_selftest_result();
        }
        switch (v) {
            case NOCSIF_NFC_TEST_OK:      ok = 1; snprintf(d, sizeof d, "ST25R3916 RF front-end + antenna radiate OK"); break;
            case NOCSIF_NFC_TEST_SHORTED: ok = 0; snprintf(d, sizeof d, "shorted antenna / matching (over-current) — hardware fault"); break;
            case NOCSIF_NFC_TEST_OPEN:    ok = 0; snprintf(d, sizeof d, "TX on but antenna amplitude flat — open antenna / broken match (hardware fault)"); break;
            case NOCSIF_NFC_TEST_TX_DEAD: ok = 0; snprintf(d, sizeof d, "field-on handshake (APON/CAT) never completed — TX driver / antenna fault"); break;
            case NOCSIF_NFC_TEST_DIGITAL: ok = 0; snprintf(d, sizeof d, "chip not answering on SPI (wiring / power)"); break;
            default:                      ok = 0; snprintf(d, sizeof d, "self-test did not complete (bring-up failed / SPI bus busy)"); break;
        }
        chk(id, "nfc", ok, d); TALLY(ok);
    }

    nocsif_radio_state_t rs; nocsif_radio_state(&rs);
    ok = nocsif_wifi_available() ? 1 : 0;
    snprintf(d, sizeof d, ok ? "driver up · STA %s · %s" : "driver not up",
             rs.wifi_sta_on ? (rs.wifi_parked ? "parked" : "on") : "off", rs.wifi_link_live ? "linked" : "no link");
    if (nocsif_ltemode_active()) { ok = -1; snprintf(d, sizeof d, "off in LTE Mode"); }
    chk(id, "wifi", ok, d); TALLY(ok);

    ok = (nocsif_ble_available() && nocsif_ble_boot_reserve_ran()) ? 1 : 0;
    snprintf(d, sizeof d, ok ? "controller resident · Bluetooth %s · phone %s" : "controller not up",
             rs.ble_logical_on ? "on" : "off", rs.ble_link_live ? "linked" : "not linked");
    if (nocsif_ltemode_active()) { ok = -1; snprintf(d, sizeof d, "off in LTE Mode"); }
    chk(id, "ble", ok, d); TALLY(ok);

    nocsif_usb_gadget_state_t us = nocsif_usb_gadget_state();
    ok = (us == NOCSIF_USB_GADGET_FAILED) ? 0 : 1;
    snprintf(d, sizeof d, "mode %s · %s%s", usb_mode_str(nocsif_usb_gadget_mode()),
             us == NOCSIF_USB_GADGET_FAILED ? "last switch failed: " : "gadget ok",
             us == NOCSIF_USB_GADGET_FAILED ? nocsif_usb_gadget_fail_reason() : "");
    chk(id, "usb", ok, d); TALLY(ok);

    size_t lg = nocsif_int_dma_largest();
    ok = (lg >= 8192) ? 1 : 0;
    snprintf(d, sizeof d, "internal free %u · largest DMA block %u · PSRAM free %u",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL), (unsigned)lg,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    chk(id, "memory", ok, d); TALLY(ok);

    ok = nocsif_reliability_safe_mode() ? 0 : 1;
    const char *cr = nocsif_reliability_last_crash_str();
    snprintf(d, sizeof d, "boot: %s · %s%s", nocsif_reliability_reset_reason_str(),
             cr[0] ? "last crash: " : "no crash recorded", cr[0] ? cr : "");
    chk(id, "reliability", ok, d); TALLY(ok);

    /* Haptic: VERIFY the DRV2605 rather than skip it. Assert its enable line (XL9555 IO6) and probe I2C
     * 0x5A. A silent chip is not necessarily a dead one: a DRV2605 that has stopped acknowledging only
     * comes back after a real power cycle of the 3.3 V rail (see haptic.c). */
    {
        nocsif_xl9555_haptic_enable(true);
        vTaskDelay(pdMS_TO_TICKS(20));
        i2c_master_bus_handle_t hbus = nocsif_i2c_bus();
        int hok = (hbus && i2c_master_probe(hbus, 0x5A, 50) == ESP_OK) ? 1 : 0;
        snprintf(d, sizeof d, hok ? "DRV2605 responds at 0x5A"
                                  : "DRV2605 silent at 0x5A — needs a full power-off/on (see haptic.c)");
        chk(id, "haptic", hok, d); TALLY(hok);
    }
#undef TALLY
    char extra[96];
    snprintf(extra, sizeof extra, "\"pass\":%d,\"fail\":%d,\"skip\":%d", pass, fail, skip);
    reply_end(id, extra);
}

static void cmd_test(int id, cJSON *root)
{
    const char *t = jstr(root, "t", "");
    if (!strcmp(t, "tone")) {
        /* Optional hz / ms / vol: a speaker sine at any pitch — the tuners' acoustic loopback source
         * (speaker -> mic -> YIN) so a pitch check needs no human. Defaults = the 1 kHz hardware test. */
        int hz = jint(root, "hz", 1000), ms = jint(root, "ms", 250), vol = jint(root, "vol", 90);
        if (hz < 20 || hz > 20000 || ms < 10 || ms > 2000 || vol < 1 || vol > 100) {
            reply_err(id, "tone: hz 20-20000, ms 10-2000, vol 1-100");
            return;
        }
        nocsif_audio_test_tone((uint32_t)hz, (uint32_t)ms, (uint8_t)vol);
        char m[96];
        snprintf(m, sizeof m, "\"msg\":\"%d Hz tone, %d ms, vol %d%%\"", hz, ms, vol);
        reply_end(id, m);
    }
    else if (!strcmp(t, "alert") || !strcmp(t, "ring")) {
        /* Fire a sample alert through the real notify path (DND, per-type + master switches all apply), or
         * the alarm / timer ring ({"t":"ring","k":3} = timer). The verdict is the "alert ..."/"ring ..." log. */
        const bool ring = !strcmp(t, "ring");
        const int k = jint(root, "k", ring ? 2 : 1);
        if (!nocsif_ui_test_alert(k, ring)) { reply_err(id, "UI not ready or bad kind"); return; }
        char m[64];
        snprintf(m, sizeof m, "\"msg\":\"%s posted (kind %d)\"", ring ? "ring" : "alert", k);
        reply_end(id, m);
    }
    else if (!strcmp(t, "haptic")) {
        /* The haptic sibling of the tone test: fire one DRV2605 ROM effect through the driver's ungated
         * test path (I2C only — safe on this task) and say whether the chip took it. "ready":false means
         * the chip is not answering — see haptic.c for why that is not the same as dead. */
        int fx = jint(root, "fx", NOCSIF_HAPTIC_ALERT);
        if (fx < 1 || fx > 123) {
            reply_err(id, "haptic: fx 1-123");
            return;
        }
        nocsif_haptic_test((uint8_t)fx);
        bool ready = nocsif_haptic_ready();
        char m[96];
        snprintf(m, sizeof m, "\"msg\":\"haptic effect %d %s\",\"ready\":%s", fx,
                 ready ? "fired" : "NOT played (chip silent)", ready ? "true" : "false");
        reply_end(id, m);
    }
    else if (!strcmp(t, "nfc"))  { nocsif_nfc_request_selftest();            reply_end(id, "\"msg\":\"NFC RF front-end self-test started — verdict in the log\""); }
    else if (!strcmp(t, "aat"))  { nocsif_nfc_request_aat_sweep();            reply_end(id, "\"msg\":\"NFC AAT antenna sweep started — table in the log\""); }
    else if (!strcmp(t, "aat2")) { nocsif_nfc_request_aat_grid();             reply_end(id, "\"msg\":\"NFC AAT 5x5 grid started — table in the log\""); }
    else if (!strcmp(t, "nfcreg")) { nocsif_nfc_request_reg_sweep();          reply_end(id, "\"msg\":\"NFC regulator sweep started — table in the log\""); }
    else if (!strcmp(t, "fieldmeter")) {
        int s = jint(root, "s", 20);
        nocsif_nfc_request_field_meter(s > 0 ? (unsigned)s : 20U);
        reply_end(id, "\"msg\":\"NFC reader-field meter started — bring the watch to a reader; levels in the log\"");
    }
    else if (!strcmp(t, "tune")) {
        /* Runtime NFC range overrides; any field left out keeps its current value. Not persisted. */
        char m[160];
        if (nocsif_nfc_set_tune(jint(root, "rxboost", NOCSIF_NFC_TUNE_KEEP), jint(root, "reg", NOCSIF_NFC_TUNE_KEEP),
                                jint(root, "lrx", NOCSIF_NFC_TUNE_KEEP), jint(root, "trg", NOCSIF_NFC_TUNE_KEEP),
                                jint(root, "ptm", NOCSIF_NFC_TUNE_KEEP), m, sizeof m)) {
            char out[200];
            snprintf(out, sizeof out, "\"msg\":\"%s\"", m);
            reply_end(id, out);
        } else {
            reply_err(id, m);
        }
    }
    else if (!strcmp(t, "nested")) { nocsif_nfc_request_nested_probe();       reply_end(id, "\"msg\":\"NFC nested feasibility probe started — verdict in the log\""); }
    else if (!strcmp(t, "capture")) { nocsif_nfc_request_reader_capture();    reply_end(id, "\"msg\":\"NFC reader-auth capture started (emulating Classic ~12 s) — present to a reader; frames in the log\""); }
    else if (!strcmp(t, "magic")) { nocsif_nfc_request_magic_probe();         reply_end(id, "\"msg\":\"NFC magic-tag probe started — hold a tag; class verdict in the log\""); }
    /* Magic write verbs (WR9-WR11 extension) — one per backdoor class, each a direct UID/block-0
     * write so a presented magic card can be driven + the result cross-checked on the PM3:
     *   {"c":"test","t":"magic-gen3"|"magic-gen4gdm"|"magic-super"[,"uid":"11223344","verify":1]}
     *   {"c":"test","t":"magic-gen3-lock"}   permanently freezes a gen3 UID — irreversible, own verb */
    else if (!strcmp(t, "magic-gen3") || !strcmp(t, "magic-gen4gdm") || !strcmp(t, "magic-super")) {
        const char *uidHex = jstr(root, "uid", "11223344");
        size_t ul = strlen(uidHex);
        uint8_t uid[4] = { 0, 0, 0, 0 };
        for (int i = 0; i < 4; i++) {
            char hi = ((size_t)(i * 2)     < ul) ? uidHex[i * 2]     : '0';
            char lo = ((size_t)(i * 2 + 1) < ul) ? uidHex[i * 2 + 1] : '0';
            char b[3] = { hi, lo, 0 };
            uid[i] = (uint8_t)strtol(b, NULL, 16);
        }
        uint8_t block0[16] = { uid[0], uid[1], uid[2], uid[3], 0x00, 0x08, 0x04, 0x00, 0, 0, 0, 0, 0, 0, 0, 0 };
        bool verify = jint(root, "verify", 1) ? true : false;
        nocsif_nfc_magic_class_t cls = !strcmp(t, "magic-gen3")     ? NOCSIF_NFC_MAGIC_GEN3
                                      : !strcmp(t, "magic-gen4gdm")  ? NOCSIF_NFC_MAGIC_GEN4_GDM
                                      :                                NOCSIF_NFC_MAGIC_SUPER;
        if (!nocsif_nfc_magic_write(NOCSIF_NFC_MAGIC_OP_UID, cls, block0, 1, verify)) {
            reply_err(id, "magic write busy or rejected — is a write already running?");
            return;
        }
        char m[160];
        snprintf(m, sizeof m, "\"msg\":\"%s UID write started -> %02X%02X%02X%02X — hold the tag; verdict in the log\"",
                 cls == NOCSIF_NFC_MAGIC_GEN3 ? "gen3" : cls == NOCSIF_NFC_MAGIC_GEN4_GDM ? "gen4-GDM" : "Super",
                 uid[0], uid[1], uid[2], uid[3]);
        reply_end(id, m);
    }
    else if (!strcmp(t, "magic-gen3-lock")) {
        if (!nocsif_nfc_request_magic_gen3_lock()) { reply_err(id, "lock busy or rejected — is a write already running?"); return; }
        reply_end(id, "\"msg\":\"gen3 permanent UID lock started — hold the tag; this is IRREVERSIBLE; verdict in the log\"");
    }
    else if (!strcmp(t, "solve")) { nocsif_nfc_request_solve_selftest();      reply_end(id, "\"msg\":\"mfkey32 solver known-answer self-test started — PASS/FAIL in the log\""); }
    else if (!strcmp(t, "nested-solve")) { nocsif_nfc_request_nested_selftest(); reply_end(id, "\"msg\":\"nested solver known-answer self-test started — PASS/FAIL in the log\""); }
    else if (!strcmp(t, "emu"))  { nocsif_nfc_request_emulate_selftest();      reply_end(id, "\"msg\":\"W5-E2 CRYPTO1 responder cipher self-test started — PASS/FAIL in the log/readout\""); }
    else if (!strcmp(t, "darkside-solve")) { nocsif_nfc_request_darkside_selftest(); reply_end(id, "\"msg\":\"darkside solver known-answer self-test started — PASS/FAIL in the log\""); }
    else if (!strcmp(t, "emurmt"))  { nocsif_nfc_set_emu_at_mode(1); reply_end(id, "\"msg\":\"Classic {at} reply = transparent-mode + RMT waveform (Flipper method); applies next emu session\""); }
    else if (!strcmp(t, "emufifo")) { nocsif_nfc_set_emu_at_mode(0); reply_end(id, "\"msg\":\"Classic {at} reply = FIFO fast arm (software FDT gate); applies next emu session\""); }
    else if (!strcmp(t, "emufdt"))  { nocsif_nfc_set_emu_at_mode(2); reply_end(id, "\"msg\":\"Classic {at} reply = FIFO + chip-FDT hardware grid placement (nonce mechanism); applies next emu session\""); }
    else if (!strcmp(t, "autopwn")) { nocsif_nfc_request_autopwn();           reply_end(id, "\"msg\":\"NFC autopwn started (dictionary -> nested) — hold a MIFARE Classic; verdict in the log\""); }
    else if (!strcmp(t, "darkside")) { nocsif_nfc_request_darkside();         reply_end(id, "\"msg\":\"NFC darkside started (parity oracle, straight at the card, no dict grind) — hold a MIFARE Classic; verdict in the log\""); }
    else if (!strcmp(t, "lora")) { nocsif_lora_request_hunt_selftest();       reply_end(id, "\"msg\":\"LoRa passive RSSI probe started — verdict in the log\""); }
    else if (!strcmp(t, "lora-reset")) { nocsif_lora_request_recover_selftest(); reply_end(id, "\"msg\":\"LoRa stuck-radio recovery self-test started — verdict in the log\""); }
    else if (!strcmp(t, "lora-watch")) {
        if (!nocsif_lora_request_watch_selftest()) reply_err(id, "the LoRa radio is not running: open a LoRa screen first");
        else reply_end(id, "\"msg\":\"LoRa settling-time measurement started (about 10 s) — result in the log\"");
    }
    else if (!strcmp(t, "gnss")) { nocsif_gnss_request_selftest();            reply_end(id, "\"msg\":\"GNSS self-test started — verdict in the log\""); }
    /* UL — MIFARE Ultralight / NTAG21x parallel path (nfc_ul). Hold a UL/NTAG tag to the front.
     *   {"c":"test","t":"ul-pwd"[,"brute":1,"start":N,"count":N]}  32-bit PWD_AUTH recovery (dict/brute)
     *   {"c":"test","t":"ul-tear"[,"page":N,"us":N,"cycles":N,"wr":"AABBCCDD"]}  EEPROM tear-off */
    else if (!strcmp(t, "ul-pwd")) {
        int brute = jint(root, "brute", 0);
        nocsif_nfc_request_ul_pwd(brute ? true : false,
                                  (uint32_t)jint(root, "start", 0), (uint32_t)jint(root, "count", 0));
        reply_end(id, brute
            ? "\"msg\":\"UL password brute (bounded, interruptible) started — hold a UL/NTAG tag; PACK + verdict in the log\""
            : "\"msg\":\"UL password dictionary started — hold a UL/NTAG tag; PACK + verdict in the log\"");
    }
    else if (!strcmp(t, "ul-tear")) {
        int page = jint(root, "page", 3);                 /* default: the OTP / one-way page */
        int us   = jint(root, "us", 600);                 /* tear delay (us after the WRITE) */
        int cyc  = jint(root, "cycles", 1);
        const char *wr = jstr(root, "wr", "00000000");    /* 8 hex nibbles -> 4 WRITE bytes */
        size_t wl = strlen(wr);
        uint8_t data[4] = { 0, 0, 0, 0 };
        for (int i = 0; i < 4; i++) {
            char hi = ((size_t)(i * 2)     < wl) ? wr[i * 2]     : '0';
            char lo = ((size_t)(i * 2 + 1) < wl) ? wr[i * 2 + 1] : '0';
            char b[3] = { hi, lo, 0 };
            data[i] = (uint8_t)strtol(b, NULL, 16);
        }
        nocsif_nfc_request_ul_tearoff((uint8_t)page, data,
                                      (uint32_t)(us < 0 ? 0 : us), (uint32_t)(cyc < 1 ? 1 : cyc));
        reply_end(id, "\"msg\":\"UL tear-off started — hold a UL/NTAG tag; before/after page + verdict in the log\"");
    }
    else reply_err(id, "unknown test (tone | haptic | nfc | aat | aat2 | nfcreg | fieldmeter | tune | nested | nested-solve | emu | emurmt | emufifo | emufdt | darkside-solve | autopwn | darkside | capture | solve | magic | magic-gen3 | magic-gen4gdm | magic-super | magic-gen3-lock | ul-pwd | ul-tear | lora | lora-reset | lora-watch | gnss)");
}

/* ---- NFC read-parity surface (bridge-driven key dictionary + recovered-image export) ----------
 * Exercises the EXISTING read/recover path (nfc.cpp classic_dump / classic_autopwn) from the bridge
 * so a presented MIFARE Classic can be read + key-recovered and the result pulled back for a
 * byte-for-byte check against a known-good reference. No CRYPTO1 cipher math is touched — this only
 * grows the dictionary (keydict.c custom list) and streams the last read's raw image + sector tally.
 *   {"c":"nfc","a":"keyadd","keys":["6A1987C40A21",...]}  add 12-hex keys to the custom dictionary
 *   {"c":"nfc","a":"keyimport"}                           import every /sd/nfc/keys/*.dic into custom
 *   {"c":"nfc","a":"keylist"}                             mode + active / custom / base key counts
 *   {"c":"nfc","a":"dump"}                                stream the last read's image (reply_blob)
 * Typical run: nfc keyadd -> test autopwn (tag held) -> nfc dump. */
static int nfc_hexval(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}
static int nfc_hex12_to_key(const char *s, uint8_t out[NOCSIF_KEYDICT_KEY_LEN])
{
    if (s == NULL || strlen(s) != 2 * NOCSIF_KEYDICT_KEY_LEN) return 0;
    for (int i = 0; i < NOCSIF_KEYDICT_KEY_LEN; i++) {
        int hi = nfc_hexval((unsigned char)s[2 * i]);
        int lo = nfc_hexval((unsigned char)s[2 * i + 1]);
        if (hi < 0 || lo < 0) return 0;
        out[i] = (uint8_t)((hi << 4) | lo);
    }
    return 1;
}

static void cmd_nfc(int id, cJSON *root)
{
    const char *a = jstr(root, "a", "");
    if (!strcmp(a, "keyadd")) {
        cJSON *arr = cJSON_GetObjectItem(root, "keys");
        if (!cJSON_IsArray(arr)) { reply_err(id, "keyadd: keys must be an array of 12-hex strings"); return; }
        nocsif_keydict_init();                 /* idempotent: load the cache even if no NFC screen opened */
        int accepted = 0, bad = 0, full = 0;
        cJSON *it;
        cJSON_ArrayForEach(it, arr) {
            uint8_t k[NOCSIF_KEYDICT_KEY_LEN];
            if (!cJSON_IsString(it) || !nfc_hex12_to_key(it->valuestring, k)) { bad++; continue; }
            esp_err_t e = nocsif_keydict_custom_add(k);   /* dedup -> ESP_OK; persists NVS + SD mirror */
            if (e == ESP_OK)              accepted++;
            else if (e == ESP_ERR_NO_MEM) full++;
        }
        char extra[112];
        snprintf(extra, sizeof extra, "\"accepted\":%d,\"bad\":%d,\"full\":%d,\"active\":%d,\"custom\":%d",
                 accepted, bad, full, nocsif_keydict_count(), nocsif_keydict_custom_count());
        reply_end(id, extra);
    }
    else if (!strcmp(a, "keyimport")) {
        nocsif_keydict_init();
        int scanned = 0;
        int added = nocsif_keydict_import_sd(&scanned);
        char extra[112];
        snprintf(extra, sizeof extra, "\"added\":%d,\"scanned\":%d,\"active\":%d,\"custom\":%d",
                 added, scanned, nocsif_keydict_count(), nocsif_keydict_custom_count());
        reply_end(id, extra);
    }
    else if (!strcmp(a, "keylist")) {
        nocsif_keydict_init();
        char extra[112];
        snprintf(extra, sizeof extra, "\"mode\":\"%s\",\"active\":%d,\"custom\":%d,\"base\":%d",
                 nocsif_keydict_mode_str(), nocsif_keydict_count(),
                 nocsif_keydict_custom_count(), nocsif_keydict_base_count());
        reply_end(id, extra);
    }
    else if (!strcmp(a, "keyclear")) {
        if (!jint(root, "confirm", 0)) {
            reply_err(id, "send confirm:1 — this drops every learned/custom key (built-in sets stay)");
            return;
        }
        nocsif_keydict_init();
        esp_err_t e = nocsif_keydict_custom_clear();   /* operator + auto-folded keys only; base set untouched */
        if (e != ESP_OK) { reply_err(id, "keyclear failed"); return; }
        char extra[96];
        snprintf(extra, sizeof extra, "\"custom\":%d,\"active\":%d",
                 nocsif_keydict_custom_count(), nocsif_keydict_count());
        reply_end(id, extra);
    }
    else if (!strcmp(a, "dump")) {
        const uint8_t *buf = NULL;
        size_t n = nocsif_nfc_last_dump(&buf);
        if (buf == NULL || n == 0) { reply_err(id, "no dump — run `test autopwn` on a presented tag first"); return; }
        const nocsif_nfc_autopwn_t *ap = nocsif_nfc_last_autopwn();
        reply_blob(id, buf, n);
        char extra[128];
        snprintf(extra, sizeof extra,
                 "\"n\":%u,\"sectors_total\":%u,\"sectors_found\":%u,\"dict\":%u,\"nested\":%u",
                 (unsigned)n, ap->sectors_total, ap->sectors_found, ap->dict_sectors, ap->nested_sectors);
        reply_end(id, extra);
    }
    else if (!strcmp(a, "fm11")) {
        nocsif_nfc_request_fm11();
        reply_end(id, "\"msg\":\"FM11RF08S backdoor flow queued — hold a Classic card to the front\"");
    }
    else if (!strcmp(a, "status")) {
        const nocsif_fm11_result_t *r = nocsif_nfc_last_fm11();
        char vd[160];
        json_escape(r->verdict, vd, sizeof vd);
        char extra[BR_OUT_MAX - 40];
        snprintf(extra, sizeof extra,
                 "\"backdoor\":%d,\"sectors_total\":%u,\"sectors_dumped\":%u,\"sectors_recovered\":%u,"
                 "\"blocks_read\":%u,\"elapsed_ms\":%u,\"key\":\"%02X%02X%02X%02X%02X%02X\","
                 "\"verdict\":\"%s\"",
                 (int)r->backdoor,
                 (unsigned)r->sectors_total, (unsigned)r->sectors_dumped,
                 (unsigned)r->sectors_recovered, (unsigned)r->blocks_read,
                 (unsigned)r->elapsed_ms,
                 r->key[0], r->key[1], r->key[2], r->key[3], r->key[4], r->key[5],
                 vd);
        reply_end(id, extra);
    }
    else reply_err(id, "nfc: keyadd | keyimport | keylist | keyclear | dump | fm11 | status");
}

/* ---- microSD --------------------------------------------------------------------------------- */
static void cmd_sd_info(int id)
{
    bool p; uint64_t t, f;
    nocsif_sdfs_info(&p, &t, &f);
    const int det = nocsif_sdcard_detect();          /* the slot's card-detect switch: 1 in, 0 empty, -1 unknown */
    sdmmc_card_t *card = nocsif_sdcard_card();
    uint32_t clus = 0, fat = 0;
    const char *fs = "";
    nocsif_sdfs_geometry(&clus, &fat, &fs);          /* on FAT32 the FAT is what a host reads end to end on mount */
    char extra[256];
    snprintf(extra, sizeof extra, "\"present\":%s,\"total\":%llu,\"free\":%llu,\"detect\":%d,\"khz\":%d,"
             "\"fs\":\"%s\",\"cluster\":%u,\"fat\":%u", p ? "true" : "false", (unsigned long long)t,
             (unsigned long long)f, det, card ? card->real_freq_khz : 0, fs, (unsigned)clus, (unsigned)fat);
    reply_end(id, extra);
}

static void cmd_sd_format(int id, cJSON *root)
{
    if (!jint(root, "confirm", 0)) { reply_err(id, "send confirm:1 — this erases the whole card"); return; }
    xfer_close_all();
    const char *err = nocsif_sdfs_format();
    if (err) reply_err(id, err); else reply_end(id, "\"msg\":\"card formatted\"");
}

/* Re-probe a microSD that was absent at boot / reseated since — power-cycle the card + re-run init WITHOUT
 * a reboot, then (re)mount the File-Share storage. Blocks up to ~6 s here on the bridge task (SD over SPI,
 * no internal flash — safe on the PSRAM stack). */
static void cmd_sd_rescan(int id)
{
    const char *err = nocsif_usb_gadget_sd_rescan();
    if (err) { reply_err(id, err); return; }
    bool p; uint64_t t, f;
    nocsif_sdfs_info(&p, &t, &f);
    char extra[192];
    snprintf(extra, sizeof extra, "\"present\":%s,\"total\":%llu,\"free\":%llu,\"msg\":\"rescanned\"",
             p ? "true" : "false", (unsigned long long)t, (unsigned long long)f);
    reply_end(id, extra);
}

/* ---- files ----------------------------------------------------------------------------------- */
/* Transfer sessions keep the FILE* open across chunk requests. Reopening/seeking/closing on every
 * single chunk made uploads crawl at 3 KB/s (FatFs walks the cluster chain on every append-open and
 * syncs the directory entry on every close). Only one put and one get session run at a time; a
 * session closes on completion, on a different path/offset showing up, on any error, and after
 * BR_SESSION_IDLE_MS with no request (checked once per task loop iteration). The FAT lock is still
 * only held per chunk — only the file handle persists across them (the §4.10 download path keeps
 * its handle the same way). */
#define BR_SESSION_IDLE_MS 30000    /* longer than the host's retry window (6 s x 3), so a retried
                                       chunk still finds its session */
typedef struct {
    FILE   *f;
    char    path[NOCSIF_SDFS_PATH_MAX + 8];   /* put: the .part path · get: the file */
    long    off;                              /* next offset the handle is positioned at */
    long    size;                             /* get: file size */
    int64_t last_us;
} xfer_t;
static xfer_t s_put, s_get;

/* Closes under the lock; discard also removes the (partial) file. */
static void xfer_close(xfer_t *x, bool discard)
{
    if (!x->f) return;
    if (nocsif_sdcard_lock(3000)) {
        fclose(x->f);
        if (discard) remove(x->path);
        nocsif_sdcard_unlock();
    } else {
        fclose(x->f);
    }
    x->f = NULL;
    x->path[0] = '\0';
    x->off = x->size = 0;
}

static void xfer_close_all(void)
{
    xfer_close(&s_put, true);
    xfer_close(&s_get, false);
}

static void xfer_idle_check(void)
{
    int64_t now = esp_timer_get_time();
    if (s_put.f && now - s_put.last_us > (int64_t)BR_SESSION_IDLE_MS * 1000) {
        ESP_LOGW(TAG, "fs: upload %s abandoned (idle) — discarded", s_put.path);
        xfer_close(&s_put, true);
    }
    if (s_get.f && now - s_get.last_us > (int64_t)BR_SESSION_IDLE_MS * 1000) xfer_close(&s_get, false);
}

static void cmd_fs_ls(int id, cJSON *root)
{
    const char *p = jstr(root, "p", NOCSIF_SDFS_ROOT);
    if (!nocsif_sdfs_path_ok(p, true)) { reply_err(id, "bad path"); return; }
    nocsif_sdfs_ent_t *ents = heap_caps_calloc(NOCSIF_SDFS_LIST_MAX, sizeof *ents, MALLOC_CAP_SPIRAM);
    if (!ents) { reply_err(id, "out of memory"); return; }
    int n = 0; bool trunc = false;
    const char *err = nocsif_sdfs_list(p, ents, NOCSIF_SDFS_LIST_MAX, &n, &trunc);
    if (err) { free(ents); reply_err(id, err); return; }
    char esc[NOCSIF_SDFS_NAME_MAX * 2], js[BR_OUT_MAX];
    for (int i = 0; i < n; i++) {
        json_escape(ents[i].name, esc, sizeof esc);
        snprintf(js, sizeof js, "{\"id\":%d,\"e\":{\"n\":\"%s\",\"d\":%d,\"s\":%u}}", id, esc,
                 ents[i].is_dir ? 1 : 0, (unsigned)ents[i].size);
        out_line(js);
    }
    free(ents);
    char pesc[NOCSIF_SDFS_PATH_MAX * 2], extra[NOCSIF_SDFS_PATH_MAX * 2 + 64];
    json_escape(p, pesc, sizeof pesc);
    snprintf(extra, sizeof extra, "\"path\":\"%s\",\"n\":%d,\"trunc\":%s", pesc, n, trunc ? "true" : "false");
    reply_end(id, extra);
}

static void cmd_fs_get(int id, cJSON *root)
{
    const char *p = jstr(root, "p", "");
    int off = jint(root, "off", 0), len = jint(root, "len", BR_CHUNK_MAX);
    if (!nocsif_sdfs_path_ok(p, false) || off < 0 || len <= 0) { reply_err(id, "bad path / range"); return; }
    if (len > BR_CHUNK_MAX) len = BR_CHUNK_MAX;
    if (s_get.f && (strcmp(s_get.path, p) != 0 || s_get.off != (long)off)) xfer_close(&s_get, false);
    const char *why = nocsif_sdfs_claim();
    if (why) { xfer_close(&s_get, false); reply_err(id, why); return; }
    uint8_t *buf = heap_caps_malloc(BR_CHUNK_MAX, MALLOC_CAP_SPIRAM);
    const char *err = buf ? NULL : "out of memory";
    size_t n = 0;
    if (!err) {
        if (nocsif_sdcard_lock(3000)) {
            if (!s_get.f) {                                      /* opens + seeks once per session */
                struct stat st;
                s_get.f = (stat(p, &st) == 0 && S_ISREG(st.st_mode)) ? fopen(p, "rb") : NULL;
                if (s_get.f && fseek(s_get.f, off, SEEK_SET) != 0) { fclose(s_get.f); s_get.f = NULL; }
                if (s_get.f) { snprintf(s_get.path, sizeof s_get.path, "%s", p); s_get.off = off; s_get.size = (long)st.st_size; }
                else err = "no such file";
            }
            if (!err) {
                n = fread(buf, 1, (size_t)len, s_get.f);
                s_get.off += (long)n;
                s_get.last_us = esp_timer_get_time();
            }
            nocsif_sdcard_unlock();
        } else err = "card busy";
    }
    nocsif_sdfs_release();
    if (err) { if (buf) heap_caps_free(buf); xfer_close(&s_get, false); reply_err(id, err); return; }
    long size = s_get.size;
    if (n < (size_t)len || s_get.off >= s_get.size) xfer_close(&s_get, false);   /* end of file: session done */
    reply_blob(id, buf, n);
    heap_caps_free(buf);
    char extra[96];
    snprintf(extra, sizeof extra, "\"size\":%ld,\"off\":%d,\"n\":%u", size, off, (unsigned)n);
    reply_end(id, extra);
}

static void cmd_fs_put(int id, cJSON *root)
{
    const char *p = jstr(root, "p", "");
    const char *d = jstr(root, "d", "");
    int off = jint(root, "off", 0), final = jint(root, "final", 0);
    if (!nocsif_sdfs_path_ok(p, false) || off < 0) { reply_err(id, "bad path"); return; }
    const char *slash = strrchr(p, '/');
    if (!slash || !nocsif_sdfs_name_ok(slash + 1)) { reply_err(id, "bad file name"); return; }
    char part[NOCSIF_SDFS_PATH_MAX + 8];
    snprintf(part, sizeof part, "%s.part", p);
    uint8_t *buf = heap_caps_malloc(BR_CHUNK_MAX, MALLOC_CAP_SPIRAM);
    if (!buf) { reply_err(id, "out of memory"); return; }
    size_t n = 0;
    if (d[0] && mbedtls_base64_decode(buf, BR_CHUNK_MAX, &n, (const unsigned char *)d, strlen(d)) != 0) {
        heap_caps_free(buf); reply_err(id, "bad base64 (chunk too big?)"); return;
    }
    /* A fresh upload (offset 0), or a request naming a different target, replaces any stale session. */
    if (s_put.f && (off == 0 || strcmp(s_put.path, part) != 0)) xfer_close(&s_put, true);
    const char *why = nocsif_sdfs_claim();
    if (why) { heap_caps_free(buf); xfer_close(&s_put, true); reply_err(id, why); return; }
    const char *err = NULL;
    bool done = false;
    if (nocsif_sdcard_lock(3000)) {
        if (!s_put.f) {
            if (off != 0) err = "offset mismatch — restart the upload";
            else {
                s_put.f = fopen(part, "wb");
                if (!s_put.f) err = "cannot write to the card";
                else { snprintf(s_put.path, sizeof s_put.path, "%s", part); s_put.off = 0; }
            }
        }
        if (!err) {
            if (n && (long)(off + n) == s_put.off) { /* a retried chunk whose reply was lost — already written */ }
            else if ((long)off != s_put.off)        err = "offset mismatch — restart the upload";
            else if (n && fwrite(buf, 1, n, s_put.f) != n) err = "card write failed (full?)";
            else s_put.off += (long)n;
            s_put.last_us = esp_timer_get_time();
        }
        if (!err && final) {
            fclose(s_put.f);
            s_put.f = NULL;
            remove(p);
            if (rename(part, p) != 0) { err = "cannot replace the file"; remove(part); }
            done = true;
        }
        if (err && s_put.f) { fclose(s_put.f); s_put.f = NULL; remove(part); }
        if (err || done) { s_put.path[0] = '\0'; s_put.off = 0; }
        nocsif_sdcard_unlock();
    } else err = "card busy";
    nocsif_sdfs_release();
    heap_caps_free(buf);
    if (err) { reply_err(id, err); return; }
    char extra[64];
    snprintf(extra, sizeof extra, "\"off\":%ld,\"final\":%s", s_put.f ? s_put.off : (long)(off + n), final ? "true" : "false");
    if (final) ESP_LOGI(TAG, "fs: wrote %s (%u bytes)", p, (unsigned)(off + n));
    reply_end(id, extra);
}

static void cmd_fs_rm(int id, cJSON *root)
{
    const char *p = jstr(root, "p", "");
    if (!nocsif_sdfs_path_ok(p, false)) { reply_err(id, "bad path"); return; }
    const char *why = nocsif_sdfs_claim();
    if (why) { reply_err(id, why); return; }
    const char *err = NULL;
    if (nocsif_sdcard_lock(1500)) {
        struct stat st;
        if (stat(p, &st) != 0)          err = "no such file";
        else if (S_ISDIR(st.st_mode))   { if (rmdir(p) != 0) err = "folder not empty"; }
        else if (remove(p) != 0)        err = "delete failed";
        nocsif_sdcard_unlock();
    } else err = "card busy";
    nocsif_sdfs_release();
    ESP_LOGI(TAG, "fs: rm %s%s%s", p, err ? " FAILED: " : "", err ? err : "");
    if (err) reply_err(id, err); else reply_end(id, NULL);
}

static void cmd_fs_mkdir(int id, cJSON *root)
{
    const char *p = jstr(root, "p", "");
    const char *slash = strrchr(p, '/');
    if (!nocsif_sdfs_path_ok(p, false) || !slash || !nocsif_sdfs_name_ok(slash + 1)) { reply_err(id, "bad path"); return; }
    const char *why = nocsif_sdfs_claim();
    if (why) { reply_err(id, why); return; }
    const char *err = NULL;
    if (nocsif_sdcard_lock(1500)) {
        struct stat st;
        if (stat(p, &st) == 0)           err = S_ISDIR(st.st_mode) ? NULL : "a file has that name";
        else if (mkdir(p, 0777) != 0)    err = "cannot create the folder";
        nocsif_sdcard_unlock();
    } else err = "card busy";
    nocsif_sdfs_release();
    if (err) reply_err(id, err); else reply_end(id, NULL);
}

/* ---- control (rides the companion dispatch → LVGL task) ---------------------------------------- */
static void cmd_ctl(int id, cJSON *root)
{
    const char *a = jstr(root, "a", "");
    nocsif_companion_cmd_t c = { 0 };
    if (!strcmp(a, "touch")) {
        if (!nocsif_wifi_companion_touch(jint(root, "x", 0), jint(root, "y", 0), jint(root, "s", 0))) { reply_err(id, "UI not ready"); return; }
        reply_end(id, NULL);
        return;
    }
    if      (!strcmp(a, "launch")) { c.type = NOCSIF_COMPANION_CMD_LAUNCH; snprintf(c.arg, sizeof c.arg, "%s", jstr(root, "app", "")); }   /* "app" carries the target's id string */
    else if (!strcmp(a, "back"))   { c.type = NOCSIF_COMPANION_CMD_BACK; }
    else if (!strcmp(a, "home"))   { c.type = NOCSIF_COMPANION_CMD_HOME; }
    else if (!strcmp(a, "type"))   { c.type = NOCSIF_COMPANION_CMD_TYPE; snprintf(c.arg, sizeof c.arg, "%s", jstr(root, "text", "")); }
    else if (!strcmp(a, "key"))    { c.type = NOCSIF_COMPANION_CMD_KEY;  snprintf(c.arg, sizeof c.arg, "%s", jstr(root, "key", "")); }
    else if (!strcmp(a, "bright")) { c.type = NOCSIF_COMPANION_CMD_BRIGHTNESS; snprintf(c.arg, sizeof c.arg, "%d", jint(root, "v", 128)); }
    else if (!strcmp(a, "vol"))    { c.type = NOCSIF_COMPANION_CMD_VOLUME;     snprintf(c.arg, sizeof c.arg, "%d", jint(root, "v", 128)); }
    else if (!strcmp(a, "button")) { c.type = NOCSIF_COMPANION_CMD_BUTTON;
                                     snprintf(c.arg, sizeof c.arg, "%s.%s", jstr(root, "k", "fn")[0] == 'p' ? "pwr" : "fn",
                                              jint(root, "l", 0) ? "long" : "short"); }
    else if (!strcmp(a, "cast"))   { c.type = NOCSIF_COMPANION_CMD_CAST; snprintf(c.arg, sizeof c.arg, "%d", jint(root, "on", 0) ? 1 : 0); }
    else if (!strcmp(a, "wake"))   { c.type = NOCSIF_COMPANION_CMD_WAKE; }    /* mirror hamburger: light the panel */
    else if (!strcmp(a, "reset"))  { c.type = NOCSIF_COMPANION_CMD_RESET; }   /* mirror hamburger: reboot (viewer confirmed) */
    else { reply_err(id, "unknown action"); return; }
    if (c.type == NOCSIF_COMPANION_CMD_LAUNCH && !c.arg[0]) { reply_err(id, "launch needs \"app\""); return; }
    if (!nocsif_wifi_companion_dispatch(&c)) { reply_err(id, "UI not ready"); return; }
    reply_end(id, NULL);
}

static void cmd_menu(int id)
{
    enum { MENU_BUF = 8192 };
    char *js = heap_caps_malloc(MENU_BUF, MALLOC_CAP_SPIRAM);
    if (!js) { reply_err(id, "out of memory"); return; }
    if (!nocsif_wifi_companion_menu_json(js, MENU_BUF)) { heap_caps_free(js); reply_err(id, "UI not ready"); return; }
    reply_blob(id, (const uint8_t *)js, strlen(js));
    heap_caps_free(js);
    reply_end(id, "\"enc\":\"json\"");
}

static void cmd_state(int id)
{
    char js[512];
    if (!nocsif_wifi_companion_state_json(js, sizeof js)) { reply_err(id, "UI not ready"); return; }
    char extra[600];
    snprintf(extra, sizeof extra, "\"state\":%s", js);
    reply_end(id, extra);
}

/* ---- live view: `mirror` (see bridge.h) ------------------------------------------------------- *
 * Pull-based so the protocol stays request/reply: the host sends the sequence it last received (and
 * full:1 to resync), the watch answers with the changed rectangle since then as PackBits RLE over
 * 16-bit pixels (the dark UI packs ~5-10×; worst case +0.4 %), a tiny {"none":true}, or {"busy":true}
 * when the UI could not be locked (the host must re-request a full frame it asked for, never treat busy
 * as "no change" — that was the black live view). Touch rides the same poll: "t" is one [x, y, pressed]
 * or a LIST of them (a whole swipe's worth of points, queued into the remote pointer's ring in order),
 * so one round trip carries input and output. Every reply also carries the viewer flags asleep / blank /
 * focused (nocsif_ui_mirror_flags). A sequence the host echoes that isn't the last one sent means it
 * missed a frame → full frame. */
static uint32_t s_mir_sent_seq;

static void mirror_touch_point(cJSON *pt)
{
    if (!cJSON_IsArray(pt) || cJSON_GetArraySize(pt) < 3) return;
    nocsif_wifi_companion_touch((int)cJSON_GetArrayItem(pt, 0)->valuedouble,
                                (int)cJSON_GetArrayItem(pt, 1)->valuedouble,
                                (int)cJSON_GetArrayItem(pt, 2)->valuedouble);
}

/* ",\"asleep\":0,\"blank\":0,\"focused\":0" — appended to every mirror reply. */
static void mirror_flags_str(char *out, size_t len)
{
    bool asleep = false, blank = false, focused = false;
    nocsif_ui_mirror_flags(&asleep, &blank, &focused);
    snprintf(out, len, ",\"asleep\":%d,\"blank\":%d,\"focused\":%d", asleep ? 1 : 0, blank ? 1 : 0, focused ? 1 : 0);
}

NOCSIF_HOT static size_t rle565_encode(const uint8_t *src, size_t npx, uint8_t *dst, size_t cap)
{
    const uint16_t *p = (const uint16_t *)src;           /* src is a malloc'd (aligned) buffer */
    size_t i = 0, o = 0;
    while (i < npx) {
        size_t run = 1;
        while (i + run < npx && run < 129 && p[i + run] == p[i]) run++;
        if (run >= 2) {                                   /* 0x80..0xFF: a run of (n & 0x7F) + 2 repeated pixels */
            if (o + 3 > cap) break;
            dst[o++] = (uint8_t)(0x80 | (run - 2));
            memcpy(dst + o, &p[i], 2);
            o += 2;
            i += run;
            continue;
        }
        size_t lit = 1;                                   /* 0x00..0x7F: n + 1 literal pixels follow */
        while (i + lit < npx && lit < 128 && !(i + lit + 1 < npx && p[i + lit] == p[i + lit + 1])) lit++;
        if (o + 1 + lit * 2 > cap) break;
        dst[o++] = (uint8_t)(lit - 1);
        memcpy(dst + o, &p[i], lit * 2);
        o += lit * 2;
        i += lit;
    }
    return o;
}

static void cmd_mirror(int id, cJSON *root)
{
    enum { RAW_MAX = NOCSIF_UI_MIRROR_W * NOCSIF_UI_MIRROR_H * 2, RLE_MAX = RAW_MAX + RAW_MAX / 128 + 64 };
    uint32_t hseq = (uint32_t)jint(root, "seq", 0);
    int scale = jint(root, "scale", 1) == 2 ? 2 : 1;            /* 1 = the panel's own pixels, 2 = half-size */
    bool full = jint(root, "full", 0) != 0 || hseq != s_mir_sent_seq;
    cJSON *t = cJSON_GetObjectItem(root, "t");
    if (cJSON_IsArray(t)) {
        if (cJSON_GetArraySize(t) >= 3 && cJSON_IsNumber(cJSON_GetArrayItem(t, 0))) {
            mirror_touch_point(t);                                   /* one [x, y, pressed] */
        } else {
            cJSON *pt; cJSON_ArrayForEach(pt, t) mirror_touch_point(pt);   /* [[x, y, pressed], …] in order */
        }
    }
    uint8_t *raw = heap_caps_malloc(RAW_MAX, MALLOC_CAP_SPIRAM);
    uint8_t *rle = heap_caps_malloc(RLE_MAX, MALLOC_CAP_SPIRAM);
    if (!raw || !rle) { if (raw) heap_caps_free(raw); if (rle) heap_caps_free(rle); reply_err(id, "out of memory"); return; }
    int x = 0, y = 0, w = 0, h = 0;
    uint32_t seq = s_mir_sent_seq;
    char flags[80], extra[240];
    mirror_flags_str(flags, sizeof flags);
    bool delta = jint(root, "delta", 0) != 0;                   /* the host keeps a base → XOR deltas please */
    int r = nocsif_ui_mirror_poll(full, scale, &delta, raw, RAW_MAX, &x, &y, &w, &h, &seq);
    if (r <= 0) {
        heap_caps_free(raw); heap_caps_free(rle);
        snprintf(extra, sizeof extra, "\"%s\":true,\"seq\":%u%s", r < 0 ? "busy" : "none", (unsigned)s_mir_sent_seq, flags);
        reply_end(id, extra);
        return;
    }
    size_t n = rle565_encode(raw, (size_t)w * h, rle, RLE_MAX);
    s_mir_sent_seq = seq;
    reply_blob(id, rle, n);
    heap_caps_free(raw); heap_caps_free(rle);
    snprintf(extra, sizeof extra, "\"seq\":%u,\"x\":%d,\"y\":%d,\"w\":%d,\"h\":%d,\"scale\":%d,\"enc\":\"rle565\",\"raw\":%u,\"full\":%s,\"delta\":%s%s",
             (unsigned)seq, x, y, w, h, scale, (unsigned)((size_t)w * h * 2), full ? "true" : "false", delta ? "true" : "false", flags);
    reply_end(id, extra);
}

static void cmd_screenshot(int id)
{
    enum { SHOT_MAX = NOCSIF_UI_MIRROR_W * NOCSIF_UI_MIRROR_H * 2 };
    uint8_t *buf = heap_caps_malloc(SHOT_MAX, MALLOC_CAP_SPIRAM);
    if (!buf) { reply_err(id, "out of memory"); return; }
    int w = 0, h = 0;
    if (!nocsif_ui_screenshot(buf, SHOT_MAX, &w, &h)) { heap_caps_free(buf); reply_err(id, "UI busy"); return; }
    reply_blob(id, buf, (size_t)w * h * 2);
    heap_caps_free(buf);
    char extra[64];
    snprintf(extra, sizeof extra, "\"w\":%d,\"h\":%d,\"fmt\":\"rgb565le\"", w, h);
    reply_end(id, extra);
}

/* ⚠ Flash may not be touched DIRECTLY from this PSRAM-stacked task (reads included: every SPI-flash API
 * call disables the cache and asserts esp_task_stack_is_sane_cache_disabled). The logbook lives in a flash
 * partition; nocsif_logbook_read_tail now routes its reads through the flash-safe shim (flash_safe.h), and
 * the read still hops to the LVGL task via lv_async_call (taskLVGL may itself be PSRAM-stacked now —
 * NOCSIF_LVGL_STACK_PSRAM — which is fine for the same reason). Same route for reboot: esp_restart from a
 * PSRAM stack is IDF-supported (esp_restart_noos moves SP to internal RAM under
 * CONFIG_FREERTOS_TASK_CREATE_ALLOW_EXT_MEM), and the registered shutdown handlers do no flash I/O. */
typedef struct { char *buf; size_t n; SemaphoreHandle_t done; } logtail_req_t;
static void logtail_async(void *p)
{
    logtail_req_t *r = p;
    nocsif_logbook_read_tail(r->buf, r->n);
    xSemaphoreGive(r->done);
}
static void reboot_async(void *p) { (void)p; esp_restart(); }

/* Runs fn(arg) on the LVGL task; returns true once it's actually been queued. */
static bool on_lvgl(lv_async_cb_t fn, void *arg)
{
    if (!lvgl_port_lock(500)) return false;
    lv_async_call(fn, arg);
    lvgl_port_unlock();
    return true;
}

/* `home [snap=0|1] [lbl=0|1] [ic=0|1] [bg=0|1]` — Home render A/B + profile. snap = cached planet icons
 * on/off; lbl / ic / bg = 1 hides the planet names / icons / wallpaper (diagnostics, not persisted; all run
 * on the LVGL task). Replies with the LVGL lag gauge and the render profile accumulated SINCE THE PREVIOUS
 * `home` call (then restarts it): per-frame us for the refresh and its parts, dirty rects + pixels. */
static void home_snap_async(void *arg) { nocsif_ui_home_snap(arg != NULL); }
static void home_ab_async(void *arg)
{
    int v = (int)(intptr_t)arg;   /* 2 bits per knob: 0 = leave, 1 = off(show), 2 = on(hide) */
    nocsif_ui_home_ab(((v >> 0) & 3) - 1, ((v >> 2) & 3) - 1, ((v >> 4) & 3) - 1);
}
static void cmd_home(int id, cJSON *root)
{
    const int snap = jint(root, "snap", -1);
    const int lbl = jint(root, "lbl", -1), ic = jint(root, "ic", -1), bg = jint(root, "bg", -1);
    if (snap == 0 || snap == 1) {
        if (!on_lvgl(home_snap_async, snap ? (void *)1 : NULL)) { reply_err(id, "UI busy"); return; }
        vTaskDelay(pdMS_TO_TICKS(300));
    }
    if (lbl >= 0 || ic >= 0 || bg >= 0) {
        int v = ((lbl < 0 ? 0 : (lbl ? 2 : 1)) << 0) | ((ic < 0 ? 0 : (ic ? 2 : 1)) << 2) | ((bg < 0 ? 0 : (bg ? 2 : 1)) << 4);
        if (!on_lvgl(home_ab_async, (void *)(intptr_t)v)) { reply_err(id, "UI busy"); return; }
        vTaskDelay(pdMS_TO_TICKS(300));
    }
    uint32_t avg = 0, mx = 0;
    nocsif_ui_lvgl_tick_stats(&avg, &mx);
    nocsif_ui_render_prof_t p;
    nocsif_ui_render_prof(&p, true);
    const uint32_t n = p.frames ? p.frames : 1;
    char extra[420];
    snprintf(extra, sizeof extra,
             "\"snap\":%d,\"lvgl_avg_x10\":%u,\"lvgl_max_ms\":%u,\"frames\":%u,\"win_ms\":%u,\"fps_x10\":%u,"
             "\"refr_us\":%u,\"refr_max_us\":%u,\"layout_us\":%u,\"flush_cb_us\":%u,\"flush_wait_us\":%u,"
             "\"draw_us\":%u,\"loop_us\":%u,\"rects\":%u,\"kpx\":%u,\"kpx_max\":%u",
             nocsif_ui_home_snap_on() ? 1 : 0, (unsigned)avg, (unsigned)mx, (unsigned)p.frames,
             (unsigned)(p.win_us / 1000), (unsigned)(p.win_us ? (uint64_t)p.frames * 10000000ULL / p.win_us : 0),
             (unsigned)(p.refr_us / n), (unsigned)p.refr_max_us, (unsigned)(p.layout_us / n),
             (unsigned)(p.flush_cb_us / n), (unsigned)(p.flush_wait_us / n),
             (unsigned)((p.refr_us - p.layout_us - p.flush_cb_us - p.flush_wait_us) / n),
             (unsigned)(p.frames > 1 ? p.loop_us / (p.frames - 1) : 0),
             (unsigned)(p.rects / n), (unsigned)(p.px / n / 1000), (unsigned)(p.px_max / 1000));
    reply_end(id, extra);
}

static void cmd_log_tail(int id, cJSON *root)
{
    int n = jint(root, "n", 2048);
    if (n < 64) n = 64;
    if (n > 8192) n = 8192;
    /* The request struct lives on the heap: if the wait below times out while the async call is
     * still queued, it's simply leaked, never freed while an async could still be about to touch
     * it, and never a stack object it might reference later. */
    logtail_req_t *r = heap_caps_calloc(1, sizeof *r, MALLOC_CAP_SPIRAM);
    if (r) { r->buf = heap_caps_malloc((size_t)n, MALLOC_CAP_SPIRAM); r->n = (size_t)n; r->done = xSemaphoreCreateBinary(); }
    if (!r || !r->buf || !r->done) {
        if (r) { if (r->buf) heap_caps_free(r->buf); if (r->done) vSemaphoreDelete(r->done); heap_caps_free(r); }
        reply_err(id, "out of memory");
        return;
    }
    r->buf[0] = '\0';
    if (!on_lvgl(logtail_async, r)) {
        heap_caps_free(r->buf); vSemaphoreDelete(r->done); heap_caps_free(r);   /* never queued, so safe to free now */
        reply_err(id, "UI busy");
        return;
    }
    if (!xSemaphoreTake(r->done, pdMS_TO_TICKS(4000))) {
        ESP_LOGW(TAG, "log.tail: UI did not answer in 4 s (request leaked on purpose)");
        reply_err(id, "UI busy");
        return;
    }
    reply_blob(id, (const uint8_t *)r->buf, strlen(r->buf));
    heap_caps_free(r->buf); vSemaphoreDelete(r->done); heap_caps_free(r);
    reply_end(id, "\"enc\":\"text\"");
}

/* W5-E3: last finished NFC emulation session's stats (latched at session end; survives the unplug the
 * owner needs to reach a door reader, plus re-arm and heartbeat log churn). */
static void cmd_emustat(int id, cJSON *root)
{
    (void)root;
    const nocsif_nfc_emu_t *e = nocsif_nfc_emulate_last();
    char out[512];
    snprintf(out, sizeof out,
             "\"emu\":{\"sel\":%d,\"frames\":%d,\"served\":%d,\"auth\":%d,\"nrar\":%d,\"respMin\":%u,"
             "\"ntDisp\":%u,\"ntCrypto\":%u,\"ntBuild\":%u,\"inTime\":%d,\"maxLm\":%u,\"mode\":%d,"
             "\"uidLen\":%u,\"follow\":%d,\"atReal\":%u,\"atDisp\":%u,\"atCompute\":%u,\"atLat\":%u,\"atFast\":%u,\"atGate\":%d,\"rGate\":%d,"
             "\"fBits\":%u,\"fErr\":%d,\"cClen\":%u,\"cmd0\":%u,\"cmd1\":%u,\"atMode\":%d,\"atMrt\":%d,"
             "\"atFireBM\":%d,\"atFireAvail\":%d}",
             e->selections, e->frames, e->reads_served, e->auth_seen, e->reached_nrar, e->resp_latency_us,
             e->nt_dispatch_us, e->nt_crypto_us, e->nt_build_us, (int)e->responded_in_time,
             e->max_lm_state, (int)e->mode, e->uid_len,
             e->reached_follow, e->at_real_us, e->at_dispatch_us, e->at_compute_us, e->at_lat_us, e->at_fast,
             nocsif_emu_at_gate_get(), nocsif_emu_read_gate_get(),
             e->follow_bits_raw, e->follow_err, e->cmd_clen, e->cmd0, e->cmd1,
             nocsif_nfc_get_emu_at_mode(), nocsif_emu_at_mrt_get(),
             nocsif_emu_at_fire_get(), nocsif_emu_at_fire_available());
    reply_end(id, out);
}

/* W5-G: get/set the transparent-{at} FDT gate (us since {nr}{ar} RX-done) to sweep the reply onto the
 * PICC frame-delay grid across door taps without reflashing. {"c":"atgate"} reads; add "us":N to set. */
static void cmd_atgate(int id, cJSON *root)
{
    int us = jint(root, "us", -1);
    if (us >= 0) { nocsif_emu_at_gate_set(us); }
    char out[32];
    snprintf(out, sizeof out, "\"atGate\":%d", nocsif_emu_at_gate_get());
    reply_end(id, out);
}

/* W5-G3: grid-phase sweep of the transparent {at} fire. {"c":"atsweep","on":1,"lo":90,"hi":104} enables and
 * cycles the gate across [lo,hi] us per reply (one door tap ~= 200 auth attempts = a full 9.44 us period);
 * "on":0 reverts to the fixed atgate. {"c":"atsweep"} reads back the latched accept window. After a tap:
 * wonCount>0 with wonLo/wonHi = the grid slot the reader tolerated -> set atgate to its centre + disable. */
static void cmd_atsweep(int id, cJSON *root)
{
    int on = jint(root, "on", -1);
    int lo = jint(root, "lo", -1);
    int hi = jint(root, "hi", -1);
    if (on >= 0) { nocsif_emu_at_gate_sweep_set(on, lo, hi); }
    int o = 0, l = 0, h = 0, won = -1, wlo = -1, whi = -1, tu = 0; unsigned wc = 0;
    nocsif_emu_at_gate_sweep_get(&o, &l, &h, &won, &wlo, &whi, &wc, &tu);
    char out[160];
    snprintf(out, sizeof out,
             "\"on\":%d,\"lo\":%d,\"hi\":%d,\"won\":%d,\"wonLo\":%d,\"wonHi\":%d,\"wonCount\":%u,\"thisUs\":%d",
             o, l, h, won, wlo, whi, wc, tu);
    reply_end(id, out);
}

/* W5-G phase 2: get/set the FIFO READ-reply FDT gate (us since the READ command's RX-done) to sweep the
 * encrypted block reply onto the grid across door taps without reflashing. {"c":"rgate"} reads; "us":N sets. */
static void cmd_rgate(int id, cJSON *root)
{
    int us = jint(root, "us", -1);
    if (us >= 0) { nocsif_emu_read_gate_set(us); }
    char out[32];
    snprintf(out, sizeof out, "\"rGate\":%d", nocsif_emu_read_gate_get());
    reply_end(id, out);
}

/* W5-H: get/set the chip-FDT {at} MASK_RX_TIMER (64/fc steps, at-mode 2) to sweep the HARDWARE-placed {at}
 * edge onto the grid across door taps without reflashing. {"c":"atmrt"} reads; add "reg":N (1..255) to set. */
static void cmd_atmrt(int id, cJSON *root)
{
    int reg = jint(root, "reg", -1);
    if (reg >= 0) { nocsif_emu_at_mrt_set(reg); }
    char out[32];
    snprintf(out, sizeof out, "\"atMrt\":%d", nocsif_emu_at_mrt_get());
    reply_end(id, out);
}

/* W5-F3: A/B the bare-metal deterministic {at} fire (register tx_start, jitter-free) vs the IDF
 * rmt_transmit fallback, without reflashing. {"c":"atfire"} reads; add "bm":0|1 to set. */
static void cmd_atfire(int id, cJSON *root)
{
    int bm = jint(root, "bm", -1);
    if (bm >= 0) { nocsif_emu_at_fire_set(bm); }
    char out[64];
    snprintf(out, sizeof out, "\"atFireBareMetal\":%d,\"available\":%d",
             nocsif_emu_at_fire_get(), nocsif_emu_at_fire_available());
    reply_end(id, out);
}

/* W5-F3 bench diagnostic: split the {at} transport turnaround — waveform build vs RMTMEM symbol load
 * (us) — with synthetic data, so the ~97 us FDT cost can be profiled at the BENCH with NO reader. Run
 * with Emulate RUNNING (so the RMT channel is up) but no reader near the watch (it shares the build
 * buffers). {"c":"attime"} -> {"atBuildUs":..,"atLoadUs":..,"atSym":..}. 0s = RMT path not up yet. */
static void cmd_attime(int id, cJSON *root)
{
    (void)root;
    unsigned b = 0, l = 0, n = 0;
    nocsif_emu_at_profile(&b, &l, &n);
    char out[96];
    snprintf(out, sizeof out, "\"atBuildUs\":%u,\"atLoadUs\":%u,\"atSym\":%u", b, l, n);
    reply_end(id, out);
}

/* {"c":"atseg"} -> {"atCmdUs":..,"atPrepUs":..,"atGateUs":..}: the last transparent {at} reply's
 * post-cipher window split (transparent command issue / prepare / FDT gate+stamp). Captured on a REAL
 * reply — run a door exchange first; 0s until one has happened. Splits the stable ~19 us residual. */
static void cmd_atseg(int id, cJSON *root)
{
    (void)root;
    unsigned cmd = 0, prep = 0, gate = 0;
    nocsif_emu_at_seg_us(&cmd, &prep, &gate);
    char out[96];
    snprintf(out, sizeof out, "\"atCmdUs\":%u,\"atPrepUs\":%u,\"atGateUs\":%u", cmd, prep, gate);
    reply_end(id, out);
}

/* W5-G4 {"c":"atdiag"} -> last/won follow bits+err + follow timing vs our fire. With the sweep latching on
 * reachedFollow (fBits>0), wonLo/wonHi from `atsweep` = the placement range the reader ANSWERED in; atdiag
 * adds the won fBits/fErr and the timing: rearmUs = (RX-armed - fire) must be < the reader's follow FDT or
 * a very-early follow is truncated (scenario C); rxDoneUs = (RX-done - fire) = the follow turnaround. */
static void cmd_atdiag(int id, cJSON *root)
{
    (void)root;
    int lfb = -1, lfe = 0, wfb = -1, wfe = 0, rearm = -1, rxd = -1;
    nocsif_emu_at_diag_get(&lfb, &lfe, &wfb, &wfe, &rearm, &rxd);
    char out[160];
    snprintf(out, sizeof out,
             "\"lastFBits\":%d,\"lastFErr\":%d,\"wonFBits\":%d,\"wonFErr\":%d,\"rearmUs\":%d,\"rxDoneUs\":%d",
             lfb, lfe, wfb, wfe, rearm, rxd);
    reply_end(id, out);
}

/* W5-G4 {"c":"atfollow"} -> the RAW follow bytes of the representative auth (hex), so the fragment can be
 * decoded off-watch: a 7-bit short frame (REQA 0x26 / WUPA 0x52) = restart/reject, vs the tail of a real
 * encrypted command = cold-RX-re-arm truncation (reader accepted). raw is as received; with PAR_RX_KEEP a
 * >=1-byte frame is 9 bits/byte (parity interleaved), a 7-bit short frame carries no parity. */
static void cmd_atfollow(int id, cJSON *root)
{
    (void)root;
    uint8_t raw[18] = {0};
    int bits = 0, err = 0;
    nocsif_emu_last_follow_get(raw, (int)sizeof raw, &bits, &err);
    int nby = (bits + 7) / 8;
    if (nby > (int)sizeof raw) { nby = (int)sizeof raw; }
    if (nby < 0) { nby = 0; }
    char hex[2 * 18 + 1];
    int p = 0;
    for (int i = 0; i < nby; i++) { p += snprintf(hex + p, sizeof hex - (size_t)p, "%02X", raw[i]); }
    hex[p] = '\0';
    char out[128];
    snprintf(out, sizeof out, "\"fBits\":%d,\"fErr\":%d,\"raw\":\"%s\"", bits, err, hex);
    reply_end(id, out);
}

/* W5-G4 {"c":"atcap","on":1|0} arms/disarms per-reply follow-SEQUENCE capture; {"c":"atcap"} reads the last
 * reply's frames as a JSON array frames:[{bits,err,doneUs},...] (doneUs = RX-done - fire). A ~36-bit frame
 * before a 7-bit one => READ-then-repoll ({at} accepted; cold-RX-rearm is the wall); a lone late 7-bit
 * short frame => true reject. Derive each frame's RXS = doneUs - bits*128/13.56. */
static void cmd_atcap(int id, cJSON *root)
{
    int on = jint(root, "on", -1);
    if (on >= 0) { nocsif_emu_at_cap_set(on); }
    int o = 0, bits[6] = {0}, errs[6] = {0}, dus[6] = {0};
    int n = nocsif_emu_at_cap_get(&o, bits, errs, dus, 6);
    char frames[512];
    int p = 0;
    p += snprintf(frames + p, sizeof frames - (size_t)p, "[");
    for (int i = 0; i < n; i++) {
        p += snprintf(frames + p, sizeof frames - (size_t)p, "%s{\"bits\":%d,\"err\":%d,\"doneUs\":%d}",
                      (i ? "," : ""), bits[i], errs[i], dus[i]);
    }
    p += snprintf(frames + p, sizeof frames - (size_t)p, "]");
    char out[576];
    snprintf(out, sizeof out, "\"on\":%d,\"n\":%d,\"frames\":%s", o, n, frames);
    reply_end(id, out);
}

static void cmd_usb(int id, cJSON *root)
{
    const char *m = jstr(root, "mode", "");
    nocsif_usb_mode_t mode;
    if      (!strcmp(m, "detached")) mode = NOCSIF_USB_MODE_DETACHED;
    else if (!strcmp(m, "cdc"))      mode = NOCSIF_USB_MODE_CDC;
    else if (!strcmp(m, "hid"))      mode = NOCSIF_USB_MODE_HID;
    else if (!strcmp(m, "msc"))      mode = NOCSIF_USB_MODE_MSC;
    else { reply_err(id, "unknown mode (detached | cdc | hid | msc)"); return; }
    xfer_close_all();
    reply_end(id, "\"msg\":\"switching — this console goes away while a gadget mode is active\"");
    nocsif_usb_gadget_request_mode(mode);
}

/* ---- network gateway (travel router): toggle a capability + report state --------------------- *
 * {"c":"gw","a":"share|filter|tunnel|portal|dnst","on":0|1}  toggle (omit "on" to just read)
 * {"c":"gw","a":"reload"}   re-read the SD config    {"c":"gw","a":"status"}  full state (default)
 * Toggles use the no-persist test entry (this task has a PSRAM stack — must not write NVS). */
static void cmd_gw(int id, cJSON *root)
{
    const char *a = jstr(root, "a", "status");
    if (!strcmp(a, "reload")) { nocsif_gateway_request_reload(); reply_end(id, "\"msg\":\"gateway config reload requested\""); return; }
    /* Uplink captive-portal sign-in controls (headless testing of the Travel Router assistant). */
    if (!strcmp(a, "signin"))    { nocsif_gateway_uplink_signin(); reply_end(id, "\"msg\":\"uplink sign-in probe/accept started\""); return; }
    if (!strcmp(a, "autoaccept")){ int on = jint(root, "on", -1); if (on >= 0) nocsif_gateway_uplink_autoaccept(on != 0);
                                   reply_end(id, "\"msg\":\"autoaccept set\""); return; }
    if (!strcmp(a, "passthru"))  { int on = jint(root, "on", -1); if (on >= 0) nocsif_gateway_uplink_passthru(on != 0);
                                   reply_end(id, "\"msg\":\"passthru set\""); return; }
    if (!strcmp(a, "clients")) {  /* devices on the hotspot: usage + priority (qos.h) */
        nocsif_qos_client_t cl[4];
        int n = nocsif_qos_clients(cl, 4);
        nocsif_qos_stats_t q; nocsif_qos_stats(&q);
        char cj[BR_OUT_MAX - 64];
        int o = snprintf(cj, sizeof cj,
            "\"hooked\":%d,\"txcb\":%d,\"prio_active\":%d,\"prio_up\":%u,\"prio_dn\":%u,\"shed\":%u,"
            "\"tx_full\":%u,\"over\":%u,\"prio_fail\":%u,\"inflight\":%d,\"cap\":%d,\"clients\":[",
            q.hooked, q.txcb, q.prio_active, (unsigned)q.prio_up, (unsigned)q.prio_dn, (unsigned)q.shed,
            (unsigned)q.tx_full, (unsigned)q.over, (unsigned)q.prio_fail, (int)q.inflight, (int)q.cap);
        for (int i = 0; i < n && o < (int)sizeof cj - 160; i++) {
            const uint8_t *ip = (const uint8_t *)&cl[i].ip;
            o += snprintf(cj + o, sizeof cj - (size_t)o,
                "%s{\"mac\":\"%02x:%02x:%02x:%02x:%02x:%02x\",\"ip\":\"%u.%u.%u.%u\",\"rssi\":%d,"
                "\"up_kbps\":%u,\"dn_kbps\":%u,\"up_kb\":%u,\"dn_kb\":%u,\"prio_pps\":%u}",
                i ? "," : "", cl[i].mac[0], cl[i].mac[1], cl[i].mac[2], cl[i].mac[3], cl[i].mac[4], cl[i].mac[5],
                ip[0], ip[1], ip[2], ip[3], cl[i].rssi, (unsigned)cl[i].up_kbps, (unsigned)cl[i].dn_kbps,
                (unsigned)(cl[i].up_bytes / 1024), (unsigned)(cl[i].dn_bytes / 1024), (unsigned)cl[i].prio_pps);
        }
        snprintf(cj + o, sizeof cj - (size_t)o, "]");
        reply_end(id, cj);
        return;
    }
    if (!strcmp(a, "dns")) {      /* hotspot DNS relay counters + pipeline telemetry, NAT table, IP drops */
        nocsif_gw_dns_stats_t d; nocsif_gateway_dns_relay_stats(&d);
        nocsif_gw_nat_stats_t t; nocsif_gateway_nat_stats(&t);
        char dj[480];
        snprintf(dj, sizeof dj,
            "\"q\":%u,\"fwd\":%u,\"cached\":%u,\"blocked\":%u,\"tmo\":%u,\"resent\":%u,\"stale\":%u,"
            "\"dup\":%u,\"inflight\":%u,\"peak\":%u,\"full\":%u,\"rtt_avg_ms\":%u,\"rtt_max_ms\":%u,"
            "\"nat_tcp\":%u,\"nat_udp\":%u,\"nat_icmp\":%u,\"nat_forced\":%u,"
            "\"ip_fw\":%u,\"ip_drop\":%u,\"ip_rterr\":%u,\"ip_memerr\":%u",
            (unsigned)nocsif_gateway_dns_queries(), (unsigned)nocsif_gateway_dns_forwarded(),
            (unsigned)nocsif_gateway_dns_cached(), (unsigned)nocsif_gateway_dns_blocked(),
            (unsigned)d.timeouts, (unsigned)d.resent, (unsigned)d.stale, (unsigned)d.dup,
            (unsigned)d.inflight, (unsigned)d.peak, (unsigned)d.full, (unsigned)d.rtt_avg_ms, (unsigned)d.rtt_max_ms,
            (unsigned)t.tcp, (unsigned)t.udp, (unsigned)t.icmp, (unsigned)t.forced,
            (unsigned)t.ip_fw, (unsigned)t.ip_drop, (unsigned)t.ip_rterr, (unsigned)t.ip_memerr);
        reply_end(id, dj);
        return;
    }
    if (!strcmp(a, "mirror")) {   /* live-mirror pipeline telemetry (web remote) + tuning knobs fps / q / pause / prio / hi / lo / tos / codec / diff / early / nodelay */
        int fps = jint(root, "fps", -1), q = jint(root, "q", -1), pause = jint(root, "pause", -1), prio = jint(root, "prio", -1);
        int hi = jint(root, "hi", -1), lo = jint(root, "lo", -1), tos = jint(root, "tos", -1);
        int sub = jint(root, "sub", -1), blk = jint(root, "blk", -1);
        if (sub > 0 || blk >= 0) nocsif_wifi_mirror_codec(sub, blk);
        const int imem = jint(root, "imem", -1);
        if (imem == 0 || imem == 1) nocsif_wifi_mirror_codec(imem, -1);
        const int fwd = jint(root, "fwd", -1);
        if (fwd >= 0) nocsif_wifi_mirror_fwd_floor(fwd);
        const int codec = jint(root, "codec", -1), diff = jint(root, "diff", -1), early = jint(root, "early", -1);
        const int nodelay = jint(root, "nodelay", -1);
        if (codec >= 0 || diff >= 0 || early >= 0 || nodelay >= 0) nocsif_wifi_mirror_path(codec, diff, early, nodelay);
        const int txb = jint(root, "txb", -1);
        if (txb >= 0) nocsif_wifi_mirror_txb(txb);
        const int idle = jint(root, "idle", -1);
        if (idle >= 0) nocsif_wifi_mirror_idle(idle);
        const int pace = jint(root, "pace", -1);
        if (pace >= 0) nocsif_wifi_mirror_pace_mode(pace);
        if (fps >= 0 || q >= 0 || pause >= 0 || prio >= 0) nocsif_wifi_mirror_tune(fps, q, pause, prio);
        if (hi > 0 || lo > 0 || tos >= 0) nocsif_wifi_mirror_pace(hi, lo, tos);
        nocsif_mirror_stats_t ms; nocsif_wifi_mirror_stats(&ms);
        char mj[1000];
        snprintf(mj, sizeof mj,
                 "\"frames\":%u,\"fps_x10\":%u,\"enc_avg_ms\":%u,\"enc_max_ms\":%u,\"kb_frame\":%u,\"dirty_pct\":%u,"
                 "\"stalls\":%u,\"resets\":%u,\"enc_fail\":%u,\"quality\":%u,\"send_kbps\":%u,\"clients\":%u,"
                 "\"interval_ms\":%u,\"lvgl_avg_x10\":%u,\"lvgl_max_ms\":%u,\"paused\":%u,\"prio\":%u,"
                 "\"hi\":%u,\"lo\":%u,\"tos\":%u,\"captures\":%u,\"sub\":%u,\"blk\":%u,\"imem\":%u,\"fwd\":%u,\"fwd_pps\":%u,"
                 "\"enc_us\":%u,\"bytes_frame\":%u,\"codec\":%u,\"diff\":%u,\"early\":%u,\"nodelay\":%u,\"tap_us_s\":%u,\"txb\":%u,\"rl\":[%u,%u,%u,%u,%u,%u],"
                 "\"flushes\":%u,\"idle_ms\":%u,\"pace\":%u,\"surface\":%d,\"dma_largest\":%u",
                 (unsigned)ms.frames, (unsigned)ms.fps_x10, (unsigned)ms.enc_avg_ms, (unsigned)ms.enc_max_ms,
                 (unsigned)ms.kb_per_frame, (unsigned)ms.dirty_pct, (unsigned)ms.stalls, (unsigned)ms.resets,
                 (unsigned)ms.enc_fail, (unsigned)ms.quality, (unsigned)ms.send_kbps, (unsigned)ms.clients,
                 (unsigned)ms.interval_ms, (unsigned)ms.lvgl_avg_x10, (unsigned)ms.lvgl_max_ms, (unsigned)ms.paused,
                 (unsigned)ms.prio, (unsigned)ms.lag_hi_ms, (unsigned)ms.lag_lo_ms, (unsigned)ms.tos,
                 (unsigned)ms.captures, (unsigned)ms.sub, (unsigned)ms.blk, (unsigned)ms.imem, (unsigned)ms.fwd_floor_ms, (unsigned)ms.fwd_pps,
                 (unsigned)ms.enc_avg_us, (unsigned)ms.bytes_frame, (unsigned)ms.codec, (unsigned)ms.diff, (unsigned)ms.early,
                 (unsigned)ms.nodelay, (unsigned)ms.tap_us_s, (unsigned)ms.txb,
                 (unsigned)ms.rl_read, (unsigned)ms.rl_flush, (unsigned)ms.rl_cap, (unsigned)ms.rl_take, (unsigned)ms.rl_enc,
                 (unsigned)ms.rl_sent, (unsigned)ms.flushes, (unsigned)ms.idle_ms, (unsigned)ms.pace,
                 nocsif_wifi_companion_active(),
                 (unsigned)nocsif_int_dma_largest());
        reply_end(id, mj);
        return;
    }
    char cap = 0;
    if      (!strcmp(a, "share"))  cap = 's';
    else if (!strcmp(a, "filter")) cap = 'f';
    else if (!strcmp(a, "tunnel")) cap = 't';
    else if (!strcmp(a, "portal")) cap = 'p';
    else if (!strcmp(a, "dnst"))   cap = 'd';
    else if (!strcmp(a, "remote")) cap = 'r';
    if (cap) {
        int on = jint(root, "on", -1);
        if (on >= 0) nocsif_gateway_set_test(cap, on != 0);
    } else if (strcmp(a, "status") != 0) {
        reply_err(id, "gw a: share|filter|tunnel|portal|dnst|remote|signin|autoaccept|passthru|status|mirror|reload (+on:0/1)");
        return;
    }
    char extra[BR_OUT_MAX];
    snprintf(extra, sizeof extra,
        "\"avail\":%d,\"status\":\"%s\",\"detail\":\"%s\","
        "\"share\":%d,\"filter\":%d,\"tunnel\":%d,\"portal\":%d,\"dnst\":%d,"
        "\"remote\":%d,\"remote_act\":%d,"
        "\"clients\":%d,\"ap_ssid\":\"%s\",\"ap_ip\":\"%s\",\"uplink\":\"%s\","
        "\"dns_q\":%u,\"dns_blocked\":%u,\"dns_fwd\":%u,\"dns_cached\":%u,\"blocklist\":%d,\"filter_st\":\"%s\","
        "\"fwd_pps\":%u,\"fwd_kbps\":%u,\"fast\":%d,"
        "\"up_st\":\"%s\",\"up_signin\":%d,\"up_autoacc\":%d,\"up_pxy\":%d,"
        "\"tunnel_up\":%d,\"tunnel_st\":\"%s\",\"endpoint\":\"%s\","
        "\"signed\":%d,\"portal_st\":\"%s\",\"dnst_st\":\"%s\"",
        nocsif_gateway_available(), nocsif_gateway_status_str(), nocsif_gateway_detail_str(),
        nocsif_gateway_share_active(), nocsif_gateway_filter_active(), nocsif_gateway_tunnel_active(),
        nocsif_gateway_portal_active(), nocsif_gateway_dnst_active(),
        nocsif_gateway_remote_wanted(), nocsif_gateway_remote_active(),
        nocsif_gateway_client_count(), nocsif_gateway_ap_ssid(), nocsif_gateway_ap_ip_str(),
        nocsif_gateway_uplink_ip_str(),
        (unsigned)nocsif_gateway_dns_queries(), (unsigned)nocsif_gateway_dns_blocked(),
        (unsigned)nocsif_gateway_dns_forwarded(), (unsigned)nocsif_gateway_dns_cached(),
        nocsif_gateway_blocklist_size(),
        nocsif_gateway_filter_status_str(),
        (unsigned)nocsif_gateway_fwd_pps(), (unsigned)nocsif_gateway_fwd_kbps(),
        nocsif_wifi_gateway_profile_armed(),
        nocsif_gateway_uplink_status_str(), nocsif_gateway_uplink_signin_needed(),
        nocsif_gateway_uplink_autoaccept_on(), nocsif_gateway_uplink_passthru_on(),
        nocsif_gateway_tunnel_up(), nocsif_gateway_tunnel_status_str(), nocsif_gateway_tunnel_endpoint_str(),
        nocsif_gateway_signed_count(), nocsif_gateway_portal_status_str(), nocsif_gateway_dnst_status_str());
    reply_end(id, extra);
}

/* ---- internal-RAM diagnostics (memdiag.h) ---------------------------------------------------------
 *   mem            pools now + lowest ever, failed-allocation counts, the internal heap's used/free
 *                  block histogram (<=64 / <=256 / <=1K / <=2K / <=4K / >4K) and its four largest used blocks
 *   mem a=fails    the newest recorded failures, one "e" line each (pc = caller chain for addr2line)
 *   mem a=blocks   the int-DMA map: the 32 largest used blocks + 16 largest free holes, with addresses
 *   mem a=psram    the same map for PSRAM (blocks of 4 KB and more) + free / lowest ever / largest free block
 *   mem a=stacks   each known task's stack start (internal / PSRAM) + high-water mark — match to a=blocks
 *   mem ext=N      live: malloc() prefers internal RAM below N bytes (boot: CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL) */
static void cmd_mem(int id, cJSON *root)
{
    const char *a = jstr(root, "a", "");
    const int ext = jint(root, "ext", -1);
    if (ext >= 0) nocsif_memdiag_extmem_set((size_t)ext);
    if (!strcmp(a, "fails")) {
        char js[BR_OUT_MAX];
        int n = 0;
        nocsif_memdiag_fail_t f;
        for (int i = 0; nocsif_memdiag_fail_get(i, &f); i++, n++) {
            snprintf(js, sizeof js,
                     "{\"id\":%d,\"e\":{\"t_ms\":%u,\"size\":%u,\"caps\":\"0x%x\",\"task\":\"%s\",\"int\":%u,\"dma_free\":%u,"
                     "\"dma_lg\":%u,\"pc\":\"0x%08x 0x%08x 0x%08x 0x%08x 0x%08x 0x%08x 0x%08x 0x%08x\"}}",
                     id, (unsigned)f.t_ms, (unsigned)f.size, (unsigned)f.caps, f.task, (unsigned)f.int_free,
                     (unsigned)f.dma_free, (unsigned)f.dma_largest, (unsigned)f.pc[0], (unsigned)f.pc[1],
                     (unsigned)f.pc[2], (unsigned)f.pc[3], (unsigned)f.pc[4], (unsigned)f.pc[5], (unsigned)f.pc[6],
                     (unsigned)f.pc[7]);
            out_line(js);
        }
        char extra[96];
        snprintf(extra, sizeof extra, "\"n\":%d,\"fails\":%u,\"skipped\":%u", n, (unsigned)nocsif_memdiag_fail_count(),
                 (unsigned)nocsif_memdiag_fail_skipped());
        reply_end(id, extra);
        return;
    }
    const bool psram = !strcmp(a, "psram");
    if (psram || !strcmp(a, "blocks")) {
        /* The int-DMA MAP: the largest used blocks (who holds the pool) and the free holes, each with its
         * address — `big[4]` with names attached once matched against `mem a=stacks` / the boot log. */
        enum { MB_USED = 32, MB_FREE = 16 };
        nocsif_memdiag_blk_t *b = heap_caps_calloc(MB_USED + MB_FREE, sizeof *b, MALLOC_CAP_SPIRAM);
        if (!b) { reply_err(id, "no memory"); return; }
        const uint32_t caps = psram ? MALLOC_CAP_SPIRAM : NOCSIF_DMA_CAPS;
        const int nu = nocsif_memdiag_blocks(caps, true, psram ? 4096 : 256, b, MB_USED);
        const int nf = nocsif_memdiag_blocks(caps, false, psram ? 4096 : 32, b + MB_USED, MB_FREE);
        char js[128];
        for (int i = 0; i < nu + nf; i++) {
            const nocsif_memdiag_blk_t *e = (i < nu) ? &b[i] : &b[MB_USED + (i - nu)];
            snprintf(js, sizeof js, "{\"id\":%d,\"e\":{\"used\":%d,\"at\":\"0x%08x\",\"size\":%u}}",
                     id, i < nu, (unsigned)e->addr, (unsigned)e->size);
            out_line(js);
        }
        heap_caps_free(b);
        char extra[128];
        int o = snprintf(extra, sizeof extra, "\"used_n\":%d,\"free_n\":%d", nu, nf);
        if (psram) snprintf(extra + o, sizeof extra - (size_t)o, ",\"ps_free\":%u,\"ps_min\":%u,\"ps_lg\":%u",
                            (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
                            (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_SPIRAM),
                            (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM));
        reply_end(id, extra);
        return;
    }
    if (!strcmp(a, "stacks")) {
        /* Where each known task's stack lives (start address; internal vs PSRAM) + its high-water mark. An
         * internal stack is one of the used blocks in `mem a=blocks` (same start address); a PSRAM stack
         * costs the int-DMA pool nothing. xTaskGetHandle is the task-safe lookup (no trace facility needed). */
        static const char *const names[] = {
            "main", "taskLVGL", "ble", "nimble_host", "btController", "wifi", "gateway", "logflush",
            "nocsif_wx", "sys_evt", "tiT", "esp_timer", "ipc0", "ipc1", "IDLE0", "IDLE1", "ota", "nfc",
            "lora", "mic", "audio", "imu", "gnss", "buttons", "usb_gadget", "TinyUSB", "bridge", "httpd",
            "mdns", "dnsrelay", "wifiparse", "ducky", "signin",
        };
        char js[160];
        int n = 0;
        for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) {
            TaskHandle_t h = xTaskGetHandle(names[i]);
            if (h == NULL) continue;
            const uint8_t *lo = pxTaskGetStackStart(h);
            snprintf(js, sizeof js, "{\"id\":%d,\"e\":{\"task\":\"%s\",\"at\":\"0x%08x\",\"mem\":\"%s\",\"hwm\":%u}}",
                     id, names[i], (unsigned)(uintptr_t)lo, esp_ptr_external_ram(lo) ? "psram" : "internal",
                     (unsigned)uxTaskGetStackHighWaterMark(h));
            out_line(js);
            n++;
        }
        /* The flash-safe shim's shared stack (not a task): where it lives, its deepest use, routed calls. */
        nocsif_flash_safe_stats_t fs;
        nocsif_flash_safe_stats(&fs);
        snprintf(js, sizeof js,
                 "{\"id\":%d,\"e\":{\"task\":\"(flash_safe)\",\"at\":\"0x%08x\",\"mem\":\"%s\",\"hwm\":%u,"
                 "\"calls\":%u,\"refused\":%u}}",
                 id, (unsigned)(uintptr_t)fs.stack, fs.stack == NULL ? "none" : (fs.rtc ? "rtc" : "internal"),
                 (unsigned)(fs.size - fs.max_used), (unsigned)fs.calls, (unsigned)fs.refused);
        out_line(js);
        char extra[48];
        snprintf(extra, sizeof extra, "\"n\":%d,\"tasks\":%u", n, (unsigned)uxTaskGetNumberOfTasks());
        reply_end(id, extra);
        return;
    }
    nocsif_memdiag_walk_t w;
    nocsif_memdiag_walk(MALLOC_CAP_INTERNAL, &w);
    char extra[BR_OUT_MAX - 40];
    snprintf(extra, sizeof extra,
             "\"int_free\":%u,\"int_lg\":%u,\"int_min\":%u,\"dma_free\":%u,\"dma_lg\":%u,\"dma_min\":%u,"
             "\"fails\":%u,\"skipped\":%u,\"ext\":%u,"
             "\"used_n\":[%u,%u,%u,%u,%u,%u],\"used_b\":[%u,%u,%u,%u,%u,%u],"
             "\"free_n\":[%u,%u,%u,%u,%u,%u],\"free_b\":[%u,%u,%u,%u,%u,%u],\"big\":[%u,%u,%u,%u]",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)nocsif_int_dma_free(), (unsigned)nocsif_int_dma_largest(),
             (unsigned)heap_caps_get_minimum_free_size(NOCSIF_DMA_CAPS),
             (unsigned)nocsif_memdiag_fail_count(), (unsigned)nocsif_memdiag_fail_skipped(),
             (unsigned)nocsif_memdiag_extmem_get(),
             (unsigned)w.used_n[0], (unsigned)w.used_n[1], (unsigned)w.used_n[2], (unsigned)w.used_n[3], (unsigned)w.used_n[4], (unsigned)w.used_n[5],
             (unsigned)w.used_b[0], (unsigned)w.used_b[1], (unsigned)w.used_b[2], (unsigned)w.used_b[3], (unsigned)w.used_b[4], (unsigned)w.used_b[5],
             (unsigned)w.free_n[0], (unsigned)w.free_n[1], (unsigned)w.free_n[2], (unsigned)w.free_n[3], (unsigned)w.free_n[4], (unsigned)w.free_n[5],
             (unsigned)w.free_b[0], (unsigned)w.free_b[1], (unsigned)w.free_b[2], (unsigned)w.free_b[3], (unsigned)w.free_b[4], (unsigned)w.free_b[5],
             (unsigned)w.big_used[0], (unsigned)w.big_used[1], (unsigned)w.big_used[2], (unsigned)w.big_used[3]);
    reply_end(id, extra);
}

/* ---- station link (wifi.h link check) -------------------------------------------------------------
 *   wifi           RSSI / channel + the router link check (watching / misses / last RTT / probes / re-joins)
 *   wifi a=dump    also print the driver's internal statistics to the log
 *   wifi a=rejoin  drop and re-join the current network now (the link check's own remedy, by hand)
 *   wifi a=signin [accept=0|1]       check for a sign-in page now; accept=1 (default) accepts a terms page even
 *                                    with auto-accept off; accept=0 follows the auto-accept settings
 *   wifi a=signin_status             state / detail / page URL / what it asks for / policy
 *   wifi a=signin_auto on=0|1        "Auto-accept terms" (global)
 *   wifi a=signin_check on=0|1       "Check for sign-in pages" on every join
 *   wifi a=signin_net on=0|1 [ssid=] per network: 0 = never auto-accept there (default: this network)
 *   wifi a=signin_probe url=… [recheck=s]  bench: probe this URL instead of the public check, re-check every s
 *                                    seconds (RAM only; url="" / recheck=0 restore the defaults)
 *   wifi a=signin_form               NEEDS_INPUT: the fields the page asks for, one "f" line each
 *   wifi a=signin_fill vals={name:value,…}  fill them in and sign in (by field name; a box takes 0/1, a choice
 *                                    its value or its text; fields left out keep their defaults). Values go to
 *                                    the sign-in run only, are never logged or saved */
/* `wifi a=tune` persists through the LVGL task: NVS writes must not run on this PSRAM-stacked task. */
static int s_tune_req[6];   /* srx stx rxq agg atx reset */
static void tune_save_async(void *arg)
{
    (void)arg;
    if (s_tune_req[5] == 1) nocsif_wifi_lean_tune_reset();
    nocsif_wifi_lean_tune_save(s_tune_req[0], s_tune_req[1], s_tune_req[2], s_tune_req[3], s_tune_req[4]);
}

/* wifi a=signin_form: one line per field, then the form id. */
static void cmd_wifi_signin_form(int id)
{
    nocsif_signin_form_t *fm = heap_caps_malloc(sizeof *fm, MALLOC_CAP_SPIRAM);
    if (!fm) { reply_err(id, "out of memory"); return; }
    if (!nocsif_signin_form(fm)) { free(fm); reply_err(id, "no form: the sign-in page isn't asking for details"); return; }
    static const char *const kinds[] = { "text", "email", "number", "secret", "check", "choice" };
    char js[BR_OUT_MAX], name[100], label[84], val[200], opts[560];
    for (int k = 0; k < fm->n; k++) {
        const nocsif_signin_field_t *d = &fm->f[k];
        json_escape(d->name, name, sizeof name);
        json_escape(d->label, label, sizeof label);
        json_escape(d->kind == NOCSIF_SI_F_SECRET ? "" : d->value, val, sizeof val);
        size_t o = 0;
        opts[0] = '\0';
        for (int i = 0; i < d->nopts && o + 4 < sizeof opts; i++) {
            char v[84], t[84];
            json_escape(d->opt_val[i], v, sizeof v);
            json_escape(d->opt_txt[i], t, sizeof t);
            int w = snprintf(opts + o, sizeof opts - o, "%s[\"%s\",\"%s\"]", i ? "," : "", v, t);
            if (w < 0 || (size_t)w >= sizeof opts - o) { opts[o] = '\0'; break; }
            o += (size_t)w;
        }
        snprintf(js, sizeof js, "{\"id\":%d,\"f\":{\"i\":%d,\"kind\":\"%s\",\"name\":\"%s\",\"label\":\"%s\",\"req\":%d,"
                 "\"value\":\"%s\",\"on\":%d,\"opts\":[%s]}}", id, k, d->kind < 6 ? kinds[d->kind] : "?", name, label,
                 d->required ? 1 : 0, val, d->checked ? 1 : 0, opts);
        out_line(js);
    }
    char host[200], extra[300];
    json_escape(fm->host, host, sizeof host);
    snprintf(extra, sizeof extra, "\"form\":%u,\"host\":\"%s\",\"n\":%d", (unsigned)fm->id, host, fm->n);
    free(fm);
    reply_end(id, extra);
}

/* wifi a=signin_fill vals={…}: start from the form's defaults, overlay the given values by field name. */
static bool signin_fill_from(cJSON *vals, char *err, size_t errsz)
{
    nocsif_signin_form_t *fm = heap_caps_malloc(sizeof *fm, MALLOC_CAP_SPIRAM);
    nocsif_signin_fill_t *fv = heap_caps_calloc(1, sizeof *fv, MALLOC_CAP_SPIRAM);
    bool ok = false;
    if (!fm || !fv) { snprintf(err, errsz, "out of memory"); goto out; }
    if (!nocsif_signin_form(fm)) { snprintf(err, errsz, "no form: the sign-in page isn't asking for details"); goto out; }
    fv->form_id = fm->id;
    for (int k = 0; k < fm->n; k++) {
        const nocsif_signin_field_t *d = &fm->f[k];
        snprintf(fv->val[k], sizeof fv->val[k], "%s", d->kind == NOCSIF_SI_F_SECRET ? "" : d->value);
        fv->on[k] = d->checked ? 1 : 0;
        cJSON *v = cJSON_GetObjectItem(vals, d->name);
        if (!v) continue;
        if (d->kind == NOCSIF_SI_F_CHECK) {
            fv->on[k] = (cJSON_IsTrue(v) || (cJSON_IsNumber(v) && v->valueint) ||
                         (cJSON_IsString(v) && strcmp(v->valuestring, "0") && strcmp(v->valuestring, "false") &&
                          v->valuestring[0])) ? 1 : 0;
        } else if (d->kind == NOCSIF_SI_F_CHOICE && cJSON_IsString(v)) {
            int pick = -1;
            for (int i = 0; i < d->nopts && pick < 0; i++) if (!strcmp(d->opt_val[i], v->valuestring)) pick = i;
            for (int i = 0; i < d->nopts && pick < 0; i++) if (!strcasecmp(d->opt_txt[i], v->valuestring)) pick = i;
            if (pick < 0) { snprintf(err, errsz, "%s: no such choice", d->name); goto out; }
            snprintf(fv->val[k], sizeof fv->val[k], "%s", d->opt_val[pick]);
        } else if (cJSON_IsString(v)) {
            snprintf(fv->val[k], sizeof fv->val[k], "%s", v->valuestring);
        } else if (cJSON_IsNumber(v)) {
            snprintf(fv->val[k], sizeof fv->val[k], "%d", v->valueint);
        }
    }
    ok = nocsif_signin_fill(fv);
    if (!ok) snprintf(err, errsz, "the form changed or the link dropped - read it again");
out:
    if (fv) { memset(fv, 0, sizeof *fv); free(fv); }
    free(fm);
    return ok;
}

/* Every signin action answers with the current sign-in state (the bench reads it after each step). */
static void cmd_wifi_signin(int id, cJSON *root, const char *a)
{
    const int on = jint(root, "on", -1);
    if (!strcmp(a, "signin"))                       nocsif_signin_check(jint(root, "accept", 1) != 0);
    else if (!strcmp(a, "signin_auto")  && on >= 0) nocsif_signin_set_auto(on != 0);
    else if (!strcmp(a, "signin_check") && on >= 0) nocsif_signin_set_check(on != 0);
    else if (!strcmp(a, "signin_net")   && on >= 0) nocsif_signin_set_net_auto(jstr(root, "ssid", nocsif_signin_ssid_str()), on != 0);
    else if (!strcmp(a, "signin_probe")) {          /* bench: url= probe override; recheck=<s> re-check period (0 = 15 min) */
        cJSON *u = cJSON_GetObjectItem(root, "url");
        if (cJSON_IsString(u)) nocsif_signin_set_probe_override(u->valuestring);
        const int rs = jint(root, "recheck", -1);
        if (rs >= 0) nocsif_signin_set_recheck_s((uint32_t)rs);
    }
    else if (!strcmp(a, "signin_form"))             { cmd_wifi_signin_form(id); return; }
    else if (!strcmp(a, "signin_fill")) {
        cJSON *vals = cJSON_GetObjectItem(root, "vals");
        char err[96];
        if (!cJSON_IsObject(vals)) { reply_err(id, "vals={field name: value, ...}"); return; }
        if (!signin_fill_from(vals, err, sizeof err)) { reply_err(id, err); return; }
    }
    else if (strcmp(a, "signin_status"))            { reply_err(id, "signin actions: signin|signin_status|signin_auto|signin_check|signin_net|signin_probe|signin_form|signin_fill"); return; }
    char ssid[68], detail[100], url[200], needs[100], probe[120];
    json_escape(nocsif_signin_ssid_str(),   ssid,   sizeof ssid);
    json_escape(nocsif_signin_detail_str(), detail, sizeof detail);
    json_escape(nocsif_signin_url_str(),    url,    sizeof url);
    json_escape(nocsif_signin_needs_str(),  needs,  sizeof needs);
    json_escape(nocsif_signin_probe_url(),  probe,  sizeof probe);
    char extra[900];
    snprintf(extra, sizeof extra,
             "\"state\":%d,\"status\":\"%s\",\"detail\":\"%s\",\"ssid\":\"%s\",\"url\":\"%s\",\"needs\":\"%s\","
             "\"blocked\":%d,\"can_accept\":%d,\"online\":%d,\"auto\":%d,\"check\":%d,\"net_auto\":%d,\"probe\":\"%s\",\"gen\":%u,"
             "\"evt\":%d,\"evt_gen\":%u,\"recheck_s\":%u,\"can_fill\":%d,\"form\":%u",
             (int)nocsif_signin_state(), nocsif_signin_status_str(), detail, ssid, url, needs,
             nocsif_signin_blocked() ? 1 : 0, nocsif_signin_can_accept() ? 1 : 0, nocsif_signin_online() ? 1 : 0, nocsif_signin_auto_on() ? 1 : 0,
             nocsif_signin_check_on() ? 1 : 0, nocsif_signin_net_auto_here() ? 1 : 0, probe,
             (unsigned)nocsif_signin_gen(), (int)nocsif_signin_event_kind(), (unsigned)nocsif_signin_event_gen(),
             (unsigned)nocsif_signin_recheck_s(), nocsif_signin_can_fill() ? 1 : 0, (unsigned)nocsif_signin_form_id());
    reply_end(id, extra);
}

static void cmd_wifi(int id, cJSON *root)
{
    const char *a = jstr(root, "a", "");
    if (!strcmp(a, "rejoin")) { nocsif_wifi_request_rejoin(); reply_end(id, "\"msg\":\"re-join requested\""); return; }
    if (!strncmp(a, "signin", 6)) { cmd_wifi_signin(id, root, a); return; }
    if (!strcmp(a, "tune")) {   /* wifi a=tune [srx=2..6] [stx=2..8] [rxq=2..64] [agg=0|1] [atx=0|1] [reset=1] — saved now, next boot */
        s_tune_req[0] = jint(root, "srx", -1); s_tune_req[1] = jint(root, "stx", -1);
        s_tune_req[2] = jint(root, "rxq", -1); s_tune_req[3] = jint(root, "agg", -1);
        s_tune_req[4] = jint(root, "atx", -1); s_tune_req[5] = jint(root, "reset", -1);
        if (!on_lvgl(tune_save_async, NULL)) { reply_err(id, "UI busy"); return; }
        vTaskDelay(pdMS_TO_TICKS(300));                 /* let the LVGL task commit before the read-back */
    }
    /* Radio A/B knobs (runtime only, bench use): ps = esp_wifi_set_ps (0 none / 1 min / 2 max modem — the Governor
     * re-asserts its own choice when its state changes), coex = esp_coex_preference_set (0 wifi / 1 bt / 2 balance),
     * btc = 0 / 1 disables / re-enables the (idle) Bluetooth controller to see whether coexistence is what keeps
     * the station dozing (2026-10-13: set_ps(NONE) is accepted but the driver still sleeps 38 % of the time). */
    const int k_ps = jint(root, "ps", -1), k_coex = jint(root, "coex", -1), k_btc = jint(root, "btc", -1);
    const int k_park = nocsif_gov_phone_park(jint(root, "park", -1));   /* park=0 never|1 auto (< 4 TX bufs)|2 always: router link parked while a hotspot viewer drives */
    /* bgl=0|1 bgw=MS bgi=MS: background BLE alert scan while the web remote is in use (1 = lite window/interval, 0 = stand down) */
    const int k_bgl = jint(root, "bgl", -1), k_bgw = jint(root, "bgw", -1), k_bgi = jint(root, "bgi", -1);
    if (k_bgl >= 0 || k_bgw >= 0 || k_bgi >= 0) nocsif_ble_bg_lite_tune(k_bgl, k_bgw, k_bgi);
    if (k_ps >= 0 && k_ps <= 2) esp_wifi_set_ps((wifi_ps_type_t)k_ps);
    if (k_coex >= 0 && k_coex < (int)ESP_COEX_PREFER_NUM) esp_coex_preference_set((esp_coex_prefer_t)k_coex);
    if (k_btc == 0) ESP_LOGW("bridge", "bt controller disable -> %s", esp_err_to_name(esp_bt_controller_disable()));
    if (k_btc == 1) {
        esp_err_t e = esp_bt_controller_enable(ESP_BT_MODE_BLE);
        ESP_LOGW("bridge", "bt controller enable -> %s", esp_err_to_name(e));
        if (e == ESP_OK) ble_hs_sched_reset(BLE_HS_ECONTROLLER);   /* the host re-syncs with the restarted controller */
    }
    wifi_ps_type_t ps_now = WIFI_PS_MIN_MODEM;
    esp_wifi_get_ps(&ps_now);
    int rssi = 0, ch = 0;
    const bool assoc = nocsif_wifi_sta_diag(&rssi, &ch, !strcmp(a, "dump"));
    nocsif_wifi_link_check_t lc;
    nocsif_wifi_link_check_stats(&lc);
    nocsif_wifi_lean_tune_t on, sv;
    nocsif_wifi_lean_tune_active(&on);
    nocsif_wifi_lean_tune_saved(&sv);
    char extra[640];
    snprintf(extra, sizeof extra,
             "\"park\":%d,\"parked\":%d,\"ps\":%d,\"bt_ctl\":%d,\"bt_scan\":%d,\"bt_lite\":%d,\"bt_adv\":%d,\"bt_hold\":%d,"
             "\"assoc\":%d,\"rssi\":%d,\"channel\":%d,\"lc_watching\":%d,\"lc_off\":%d,\"lc_miss\":%u,\"lc_rtt_ms\":%u,"
             "\"lc_probes\":%u,\"lc_heals\":%u,\"lc_alive_by_rx\":%u,\"rx_ucast\":%u,"
             "\"lean\":{\"srx\":%d,\"stx\":%d,\"rxq\":%d,\"agg\":%d,\"ba\":%d,\"atx\":%d},"
             "\"lean_next\":{\"srx\":%d,\"stx\":%d,\"rxq\":%d,\"agg\":%d,\"atx\":%d},\"gw_profile\":%d",
             k_park, nocsif_gov_phone_parked() ? 1 : 0,
             (int)ps_now, (int)esp_bt_controller_get_status(), nocsif_ble_scan_active() ? 1 : 0, nocsif_ble_scan_lite() ? 1 : 0,
             nocsif_ble_adv_active() ? 1 : 0, nocsif_ble_bg_held() ? 1 : 0,
             assoc ? 1 : 0, rssi, ch, lc.watching ? 1 : 0, lc.off ? 1 : 0, (unsigned)lc.miss, (unsigned)lc.rtt_ms,
             (unsigned)lc.probes, (unsigned)lc.heals, (unsigned)lc.alive_by_rx, (unsigned)lc.rx_ucast,
             on.srx, on.stx, on.rxq, on.agg, on.ba, on.atx, sv.srx, sv.stx, sv.rxq, sv.agg, sv.atx,
             nocsif_wifi_gateway_profile_armed() ? 1 : 0);
    reply_end(id, extra);
}

/* ---- link: CPU idle per core + radio link modes (Travel Router speed work) ----------------------
 *   link [ms=1500]   CPU idle % per core over the window, CPU clock, DFS, station + hotspot bandwidth /
 *                    802.11 modes, the uplink's signal, each hotspot client's signal and mode, TX power cap.
 * The idle meter costs nothing until asked: the idle hooks let the cores sleep (waiti) as usual, and only
 * during a measurement window they spin and add up the cycles between consecutive idle-loop passes. */
static volatile bool     s_cpu_meas;
static volatile uint64_t s_idle_cyc[2];
static uint32_t          s_idle_last[2];
static bool idle_hook_on(int c)
{
    if (!s_cpu_meas) { s_idle_last[c] = 0; return true; }
    uint32_t now = esp_cpu_get_cycle_count(), last = s_idle_last[c];
    s_idle_last[c] = now;
    if (last && now - last < 4000) s_idle_cyc[c] += now - last;   /* a short gap = the idle loop spinning */
    return false;
}
static bool idle_hook0(void) { return idle_hook_on(0); }
static bool idle_hook1(void) { return idle_hook_on(1); }

/* `ble`: the phone link (host kind, ANCS/HID state, per-link HID map) + remembered handsets — read-only, for
 * verifying pairing / the keyboard-map rule without screenshots. Scratch in PSRAM (no static DRAM). */
static void cmd_ble(int id)
{
    char *b = heap_caps_malloc(640, MALLOC_CAP_SPIRAM);
    if (!b) { reply_err(id, "no memory"); return; }
    nocsif_ble_diag_json(b, 640);
    reply_end(id, b);
    free(b);
}

static void cmd_link(int id, cJSON *root)
{
    static bool hooked;
    if (!hooked) {
        esp_register_freertos_idle_hook_for_cpu(idle_hook0, 0);
        esp_register_freertos_idle_hook_for_cpu(idle_hook1, 1);
        hooked = true;
    }
    int ms = jint(root, "ms", 1500);
    if (ms < 200) ms = 200;
    if (ms > 5000) ms = 5000;
    s_idle_cyc[0] = s_idle_cyc[1] = 0;
    s_cpu_meas = true;
    vTaskDelay(pdMS_TO_TICKS(ms));
    s_cpu_meas = false;
    uint32_t mhz = (uint32_t)(esp_clk_cpu_freq() / 1000000);
    uint64_t total = (uint64_t)ms * 1000ULL * mhz;
    unsigned idle0 = (unsigned)(s_idle_cyc[0] * 100 / total), idle1 = (unsigned)(s_idle_cyc[1] * 100 / total);

    wifi_bandwidth_t sbw = 0, abw = 0;
    uint8_t sproto = 0, aproto = 0;
    int8_t txp = 0;
    esp_wifi_get_bandwidth(WIFI_IF_STA, &sbw);
    esp_wifi_get_bandwidth(WIFI_IF_AP, &abw);
    esp_wifi_get_protocol(WIFI_IF_STA, &sproto);
    esp_wifi_get_protocol(WIFI_IF_AP, &aproto);
    esp_wifi_get_max_tx_power(&txp);
    wifi_ap_record_t up = { 0 };
    bool linked = esp_wifi_sta_get_ap_info(&up) == ESP_OK;

    char cl[200]; int o = 0;
    cl[0] = '\0';
    wifi_sta_list_t sl;
    if (esp_wifi_ap_get_sta_list(&sl) == ESP_OK) {
        for (int i = 0; i < sl.num && i < 4 && o < (int)sizeof cl - 48; i++)
            o += snprintf(cl + o, sizeof cl - (size_t)o, "%s{\"rssi\":%d,\"n\":%d,\"g\":%d,\"b\":%d}", i ? "," : "",
                          sl.sta[i].rssi, sl.sta[i].phy_11n, sl.sta[i].phy_11g, sl.sta[i].phy_11b);
    }
    char extra[520];
    snprintf(extra, sizeof extra,
        "\"idle0\":%u,\"idle1\":%u,\"cpu_mhz\":%u,\"dfs\":%d,\"ms\":%d,"
        "\"sta_bw\":%d,\"ap_bw\":%d,\"sta_proto\":%u,\"ap_proto\":%u,\"txp_q\":%d,"
        "\"up\":{\"linked\":%d,\"rssi\":%d,\"ch\":%u,\"second\":%d,\"n\":%d,\"g\":%d,\"b\":%d},\"clients\":[%s]",
        idle0, idle1, (unsigned)mhz, nocsif_pm_dfs_enabled() ? 1 : 0, ms,
        sbw == WIFI_BW_HT40 ? 40 : 20, abw == WIFI_BW_HT40 ? 40 : 20, sproto, aproto, txp,
        linked ? 1 : 0, up.rssi, up.primary, (int)up.second, up.phy_11n, up.phy_11g, up.phy_11b, cl);
    reply_end(id, extra);
}

/* ---- Travel Router mode (trmode.h) -------------------------------------------------------------
 *   tr               mode this boot + the router Wi-Fi set (active / saved)
 *   tr a=on|off      save the mode flag and restart (via the LVGL task: NVS write + restart)
 *   tr a=tune [srx=] [stx=] [cache=] [rxq=] [ba=] [atx=] [amsdu=]   save the router Wi-Fi set (next boot)
 *   tr a=tune reset=1   drop the saved set: the next boot uses the defaults
 * The reply also carries int-DMA free / largest around this boot's router esp_wifi_init and right now. */
static nocsif_wifi_router_tune_t s_rt_req;
static void tr_on_async(void *arg)   { (void)arg; nocsif_trmode_set_and_restart(true); }
static void tr_off_async(void *arg)  { (void)arg; nocsif_trmode_set_and_restart(false); }
static void tr_tune_async(void *arg) { (void)arg; nocsif_wifi_router_tune_save(&s_rt_req); }
static void tr_reset_async(void *arg) { (void)arg; nocsif_wifi_router_tune_reset(); }

static void cmd_tr(int id, cJSON *root)
{
    const char *a = jstr(root, "a", "status");
    if (!strcmp(a, "on") || !strcmp(a, "off")) {
        reply_end(id, "\"msg\":\"restarting\"");
        vTaskDelay(pdMS_TO_TICKS(300));
        if (!on_lvgl(!strcmp(a, "on") ? tr_on_async : tr_off_async, NULL)) reply_err(id, "UI busy");
        return;
    }
    if (!strcmp(a, "tune")) {
        s_rt_req.srx = jint(root, "srx", -1); s_rt_req.stx = jint(root, "stx", -1); s_rt_req.cache = jint(root, "cache", -1);
        s_rt_req.rxq = jint(root, "rxq", -1); s_rt_req.ba = jint(root, "ba", -1);   s_rt_req.atx = jint(root, "atx", -1);
        s_rt_req.amsdu = jint(root, "amsdu", -1);
        if (!on_lvgl(jint(root, "reset", 0) ? tr_reset_async : tr_tune_async, NULL)) { reply_err(id, "UI busy"); return; }
        vTaskDelay(pdMS_TO_TICKS(300));
    }
    nocsif_wifi_router_tune_t on, sv;
    nocsif_wifi_router_tune_active(&on);
    nocsif_wifi_router_tune_saved(&sv);
    nocsif_wifi_router_init_mem_t im;
    nocsif_wifi_router_init_mem(&im);
    char extra[640];
    snprintf(extra, sizeof extra,
             "\"active\":%d,\"router\":{\"srx\":%d,\"stx\":%d,\"cache\":%d,\"rxq\":%d,\"ba\":%d,\"atx\":%d,\"amsdu\":%d},"
             "\"router_next\":{\"srx\":%d,\"stx\":%d,\"cache\":%d,\"rxq\":%d,\"ba\":%d,\"atx\":%d,\"amsdu\":%d},"
             "\"init_dma\":{\"before_free\":%u,\"before_lg\":%u,\"after_free\":%u,\"after_lg\":%u},"
             "\"dma_free\":%u,\"dma_lg\":%u,\"ble_needs_restart\":%d",
             nocsif_trmode_active() ? 1 : 0, on.srx, on.stx, on.cache, on.rxq, on.ba, on.atx, on.amsdu,
             sv.srx, sv.stx, sv.cache, sv.rxq, sv.ba, sv.atx, sv.amsdu,
             im.before_free, im.before_largest, im.after_free, im.after_largest,
             (unsigned)nocsif_int_dma_free(), (unsigned)nocsif_int_dma_largest(), nocsif_ble_needs_restart() ? 1 : 0);
    reply_end(id, extra);
}

/* ---- LTE Mode (ltemode.h) ----------------------------------------------------------------------
 *   lte                        in the mode?, the receiver, the job and how far it is
 *   lte a=enter|leave          restart into / out of the mode
 *   lte a=scan [k=gsm|umts|old|lte|nr|both|all] [b=<4G band>] [n=<5G band>] [khz=]      0 = all bands
 *   lte a=cells | a=meter i=<cell> [hunt=1] | a=live [v=] | a=phones [w=] [i=<only that one of seen>] | a=seen | a=test | a=stop | a=xtal (forget it)
 *   lte a=diag khz=   | a=span [khz=] [msps=16|40|80] [n=]   | a=mem   | a=speed     (their report is in the log, tag "lte")
 *   lte a=play f=<recording on the SD> khz=     a made-up 2G or 3G tower (nomodem's old/play.h) through the readers, instead of the radio
 *              watch=1: into the watching's made-up session instead of the list
 *   lte a=watch [do=...]       "Watch for changes" (ltewatch.h): its state, after
 *      do=learn [k=] [b=] [n=] | start | stop | forget | normal [i=<change>] (without i: all)
 *      do=list | known         the changes (why: CELLSCAN_WHY_*) / the baseline, a line each
 *      fake=1 with learn or start: a made-up session. No radio, a baseline of its own (NVS key "test"); do=forget ends it. For it:
 *      do=feed k=gsm|umts|lte|nr [whole=0] cells=[[khz,pci,snr,mcc,mnc,area,cell,level],...]     what one search "heard"; from mcc on optional */
static int lte_kind(const char *k)
{
    static const struct { const char *name; int kind; } t[] = {
        { "gsm", CELLSCAN_KIND_GSM }, { "umts", CELLSCAN_KIND_UMTS }, { "old", CELLSCAN_KIND_OLD }, { "lte", CELLSCAN_KIND_LTE },
        { "nr", CELLSCAN_KIND_NR }, { "both", CELLSCAN_KIND_BOTH }, { "all", CELLSCAN_KIND_ALL },
    };
    for (size_t i = 0; i < sizeof t / sizeof t[0]; i++) if (!strcmp(k, t[i].name)) return t[i].kind;
    return CELLSCAN_KIND_NONE;
}
static const char *lte_play(const char *path, int khz, bool watch)      /* NULL, or what went wrong */
{
    if (!nocsif_sdfs_path_ok(path, false)) return "bad path";
    const char *err = nocsif_sdfs_claim();
    if (err) return err;
    void *mem = NULL;
    size_t n = 0;
    if (nocsif_sdcard_lock(3000)) {
        struct stat st;
        FILE *f = stat(path, &st) == 0 && st.st_size > 0 ? fopen(path, "rb") : NULL;
        if (f) {
            mem = heap_caps_malloc((size_t)st.st_size, MALLOC_CAP_SPIRAM);
            const size_t size = (size_t)st.st_size;
            for (size_t k = 1; mem && n < size && k; n += k) k = fread((uint8_t *)mem + n, 1, size - n < 16384 ? size - n : 16384, f);
            if (mem && n != size) { free(mem); mem = NULL; }
            fclose(f);
        }
        nocsif_sdcard_unlock();
    } else err = "card busy";
    nocsif_sdfs_release();
    if (!mem) return err ? err : "no such file, or no memory for it";
    if (watch) return nocsif_ltewatch_play(mem, n, khz) ? NULL : "no made-up session, or busy";
    return nomodem_play(mem, n, khz, false) ? NULL : "busy, or the receiver did not start";
}
static void lte_enter_async(void *arg) { (void)arg; nocsif_ltemode_enter(NULL); }
static void lte_leave_async(void *arg) { (void)arg; nocsif_ltemode_leave(); }

static void lte_cells(int id)
{
    cellscan_box_t *b = heap_caps_malloc(sizeof *b, MALLOC_CAP_SPIRAM);
    if (!b) { reply_err(id, "out of memory"); return; }
    nomodem_cells(b);
    char js[BR_OUT_MAX];
    for (uint32_t i = 0; i < b->ncells && i < CELLSCAN_CELLS; i++) {
        const cellscan_cell_t *c = &b->cells[i];
        snprintf(js, sizeof js, "{\"id\":%d,\"e\":{\"i\":%u,\"g\":%d,\"khz\":%ld,\"band\":%d,\"pci\":%d,\"snr\":%.1f,\"sig\":%.1f,"
                 "\"flags\":%d,\"prb\":%d,\"mcc\":%d,\"mnc\":%d,\"tac\":%lu,\"cell\":%llu}}", id, (unsigned)i,
                 c->flags & CELLSCAN_F_GSM ? 2 : c->flags & CELLSCAN_F_UMTS ? 3 : c->flags & CELLSCAN_F_NR ? 5 : 4, (long)c->khz, c->band, c->pci, c->snr_x10 / 10.0, c->signal_x10 / 10.0,
                 c->flags, c->nprb, c->mcc, c->mnc, (unsigned long)c->tac,
                 (unsigned long long)c->cell_id | (unsigned long long)c->cell_id_hi << 32);
        out_line(js);
    }
    snprintf(js, sizeof js, "\"n\":%u,\"kind\":%d,\"stopped\":%d,\"s\":%lu", (unsigned)b->ncells, b->kind, b->stopped, (unsigned long)b->elapsed_s);
    free(b);
    reply_end(id, js);
}

static int lte_gen(unsigned flags) { return flags & CELLSCAN_F_GSM ? 2 : flags & CELLSCAN_F_UMTS ? 3 : flags & CELLSCAN_F_NR ? 5 : 4; }

static void lte_watch_list(int id, bool known)
{
    union { struct base b; cellscan_cell_t c[CELLSCAN_CELLS]; } *m = heap_caps_malloc(sizeof *m, MALLOC_CAP_SPIRAM);
    if (!m) { reply_err(id, "out of memory"); return; }
    char js[320];
    int n;
    if (known) nocsif_ltewatch_base(&m->b), n = m->b.n;
    else       n = nocsif_ltewatch_changes(m->c);
    for (int i = 0; i < n; i++) {
        const struct base_known *k = &m->b.cell[i];
        const cellscan_cell_t *c = &m->c[i];
        if (known)
            snprintf(js, sizeof js, "{\"id\":%d,\"e\":{\"i\":%d,\"g\":%d,\"khz\":%ld,\"pci\":%d,\"snr\":%d,\"sig\":%d,\"seen\":%d,\"flags\":%d,\"mcc\":%d,\"mnc\":%d,\"tac\":%lu,\"cell\":%llu}}",
                     id, i, lte_gen(k->flags), (long)k->khz, k->pci, k->snr, k->signal, k->seen, k->flags, k->mcc, k->mnc & 0x7FFF, (unsigned long)k->tac,
                     (unsigned long long)k->cell_id | (unsigned long long)k->cell_id_hi << 32);
        else
            snprintf(js, sizeof js, "{\"id\":%d,\"e\":{\"i\":%d,\"g\":%d,\"khz\":%ld,\"pci\":%d,\"snr\":%.1f,\"why\":%u,\"odd\":%d,\"gone\":%d,\"mcc\":%d,\"mnc\":%d,\"tac\":%lu,\"cell\":%llu}}",
                     id, i, lte_gen(c->flags), (long)c->khz, c->pci, c->snr_x10 / 10.0, c->why & ~CELLSCAN_WHY_ODD, c->why & CELLSCAN_WHY_ODD ? 1 : 0, c->why & CELLSCAN_WHY_GONE ? 1 : 0,
                     c->mcc, c->mnc, (unsigned long)c->tac, (unsigned long long)c->cell_id | (unsigned long long)c->cell_id_hi << 32);
        out_line(js);
    }
    free(m);
    snprintf(js, sizeof js, "\"n\":%d", n);
    reply_end(id, js);
}

static const char *lte_watch_feed(cJSON *root)      /* NULL, or what is wrong */
{
    const int kind = lte_kind(jstr(root, "k", ""));
    const cJSON *list = cJSON_GetObjectItemCaseSensitive(root, "cells"), *row;
    const int n = cJSON_GetArraySize(list);
    if (n > NOMODEM_HEARD) return "too many cells";
    cellscan_cell_t *c = heap_caps_calloc(NOMODEM_HEARD, sizeof *c, MALLOC_CAP_SPIRAM), *o = c;
    if (!c) return "out of memory";
    cJSON_ArrayForEach(row, list) {
        double v[8] = { 0, 0, 0, 0, 0, 0, 0, NAN };
        for (int i = 0; i < 8 && i < cJSON_GetArraySize(row); i++) v[i] = cJSON_GetArrayItem(row, i)->valuedouble;
        const uint64_t cell = (uint64_t)v[6];
        *o++ = (cellscan_cell_t){
            .khz = (int32_t)v[0], .pci = (uint16_t)v[1], .snr_x10 = (int16_t)(v[2] * 10), .signal_x10 = (int16_t)((isnan(v[7]) ? v[2] - 60 : v[7]) * 10),
            .mcc = (uint16_t)v[3], .mnc = (uint16_t)v[4], .mnc_digits = v[3] >= 310 && v[3] <= 316 ? 3 : 2, .tac = (uint32_t)v[5], .cell_id = (uint32_t)cell, .cell_id_hi = (uint8_t)(cell >> 32),
            .tdd_config = -1, .tdd_ssp = -1,
            .flags = (uint8_t)(CELLSCAN_F_MIB | (v[3] > 0 ? CELLSCAN_F_SIB1 : 0) | (kind == CELLSCAN_KIND_GSM ? CELLSCAN_F_GSM : kind == CELLSCAN_KIND_UMTS ? CELLSCAN_F_UMTS : kind == CELLSCAN_KIND_NR ? CELLSCAN_F_NR : 0)),
        };
    }
    const bool ok = nocsif_ltewatch_feed(kind, c, n, jint(root, "whole", 1) != 0);
    free(c);
    return ok ? NULL : "no made-up session, or not this kind's turn";
}

static void cmd_lte_watch(int id, cJSON *root)
{
    const char *d = jstr(root, "do", ""), *err = NULL;
    const bool fake = jint(root, "fake", 0) != 0;
    if (!strcmp(d, "list") || !strcmp(d, "known")) { lte_watch_list(id, d[0] == 'k'); return; }
    if (!strcmp(d, "learn")) {
        const int kind = lte_kind(jstr(root, "k", "lte"));
        if (kind == CELLSCAN_KIND_NONE) err = "k: gsm, umts, old, lte, nr, both or all";
        else if (!nocsif_ltewatch_learn(kind, jint(root, "b", CELLSCAN_BAND_ALL_FDD), jint(root, "n", CELLSCAN_BAND_ALL), fake)) err = "the other session runs: do=stop first";
    }
    else if (!strcmp(d, "start"))  err = nocsif_ltewatch_start(fake) ? NULL : "nothing learned yet, or the other session runs";
    else if (!strcmp(d, "stop"))   nocsif_ltewatch_stop();
    else if (!strcmp(d, "forget")) nocsif_ltewatch_forget();
    else if (!strcmp(d, "feed"))   err = lte_watch_feed(root);
    else if (!strcmp(d, "normal")) {
        const int i = jint(root, "i", -1);
        cellscan_cell_t *c = heap_caps_malloc(CELLSCAN_CELLS * sizeof *c, MALLOC_CAP_SPIRAM);
        if (!c || i >= nocsif_ltewatch_changes(c) || !nocsif_ltewatch_accept(i < 0 ? NULL : &c[i])) err = "no such change";
        free(c);
    }
    else if (d[0]) err = "unknown do";
    if (err) { reply_err(id, err); return; }
    ltewatch_t s;
    nocsif_ltewatch_get(&s);
    char extra[400];
    snprintf(extra, sizeof extra, "\"mode\":\"%s\",\"ended\":%d,\"have\":%d,\"fake\":%d,\"paused\":%d,\"listening\":%d,\"lost\":%d,\"unsaved\":%d,\"kinds\":%d,\"b\":%d,\"n\":%d,"
             "\"known\":%d,\"round\":%d,\"done\":%d,\"now\":%d,\"holes\":%d,\"changes\":%d,\"odd\":%d",
             s.mode == LTEWATCH_LEARN ? "learn" : s.mode == LTEWATCH_WATCH ? "watch" : "off", s.ended, s.have, s.made_up, s.paused, s.listening, s.lost, s.unsaved, s.kinds, s.lte_band, s.nr_band,
             s.known, s.round, s.done, s.now_kind, s.holes, s.changes, s.odd);
    reply_end(id, extra);
}

/* Watch for changes gives way to every other tool, as it does on the screens. */
static void lte_give_way(void)
{
    struct nomodem_now n;
    nomodem_now(&n);
    if (n.job != NOMODEM_LISTEN) return;
    nomodem_stop();
    for (int i = 0; i < 150 && n.job == NOMODEM_LISTEN; i++) vTaskDelay(pdMS_TO_TICKS(20)), nomodem_now(&n);
}

static void lte_seen(int id)      /* where something sends, that may be a phone */
{
    struct phone_seen *s = heap_caps_malloc(PHONE_SEEN * sizeof *s, MALLOC_CAP_SPIRAM);
    const int n = s ? nomodem_phones_seen(s) : 0;
    char js[160];
    for (int i = 0; i < n; i++) {
        snprintf(js, sizeof js, "{\"id\":%d,\"e\":{\"i\":%d,\"khz\":%ld,\"from\":%ld,\"to\":%ld,\"carrier\":%d,\"score\":%d,\"times\":%d,\"ago\":%lu}}", id, i,
                 (long)s[i].khz, (long)s[i].at.from, (long)s[i].at.to, s[i].carrier, s[i].score, s[i].times,
                 (unsigned long)((uint32_t)(esp_timer_get_time() / 1000) - s[i].ms));
        out_line(js);
    }
    free(s);
    snprintf(js, sizeof js, "\"n\":%d", n);
    reply_end(id, js);
}

static void cmd_lte(int id, cJSON *root)
{
    const char *a = jstr(root, "a", "status");
    if (!strcmp(a, "enter") || !strcmp(a, "leave")) {
        reply_end(id, "\"msg\":\"restarting\"");
        vTaskDelay(pdMS_TO_TICKS(300));
        if (!on_lvgl(!strcmp(a, "enter") ? lte_enter_async : lte_leave_async, NULL)) reply_err(id, "UI busy");
        return;
    }
    if (strcmp(a, "status")) {
        if (!nocsif_ltemode_active()) { reply_err(id, "not in LTE Mode"); return; }
        const int khz = jint(root, "khz", 0);
        bool ok = true;
        if (strcmp(a, "cells") && strcmp(a, "watch") && strcmp(a, "seen") && strcmp(a, "mem") && strcmp(a, "stop")) lte_give_way();
        if      (!strcmp(a, "cells")) { lte_cells(id); return; }
        else if (!strcmp(a, "watch")) { cmd_lte_watch(id, root); return; }
        else if (!strcmp(a, "scan")) {
            const int kind = lte_kind(jstr(root, "k", "lte"));
            if (kind == CELLSCAN_KIND_NONE) { reply_err(id, "k: gsm, umts, old, lte, nr, both or all"); return; }
            ok = nomodem_scan(kind, jint(root, "b", CELLSCAN_BAND_ALL), jint(root, "n", CELLSCAN_BAND_ALL), khz);
        } else if (!strcmp(a, "meter")) {
            cellscan_box_t *b = heap_caps_malloc(sizeof *b, MALLOC_CAP_SPIRAM);
            const unsigned i = (unsigned)jint(root, "i", 0);
            if (b) nomodem_cells(b);
            ok = b && i < b->ncells && nomodem_meter(&b->cells[i], jint(root, "hunt", 0) != 0);
            free(b);
        }
        else if (!strcmp(a, "live"))   ok = nomodem_live(jint(root, "v", 0));
        else if (!strcmp(a, "phones")) {      /* i: only that one of "seen" */
            struct phone_seen *s = heap_caps_malloc(PHONE_SEEN * sizeof *s, MALLOC_CAP_SPIRAM);
            const int i = jint(root, "i", -1);
            ok = s && (i < 0 || i < nomodem_phones_seen(s)) && nomodem_phones(jint(root, "w", 0), i < 0 ? NULL : &s[i]);
            free(s);
        }
        else if (!strcmp(a, "seen"))   { lte_seen(id); return; }
        else if (!strcmp(a, "test"))   ok = nomodem_test();
        else if (!strcmp(a, "xtal"))   ok = nomodem_forget_xtal();
        else if (!strcmp(a, "diag"))   ok = nomodem_diag(khz);
        else if (!strcmp(a, "span"))   ok = nomodem_span_test(khz ? khz : 2437000, jint(root, "msps", 16), jint(root, "n", 40000));
        else if (!strcmp(a, "speed"))  ok = nomodem_speed();
        else if (!strcmp(a, "play")) {
            const char *err = lte_play(jstr(root, "f", ""), khz ? khz : 1935200, jint(root, "watch", 0) != 0);
            if (err) { reply_err(id, err); return; }
        }
        else if (!strcmp(a, "mem"))    nomodem_report_memory();
        else if (!strcmp(a, "stop"))   nomodem_stop();
        else { reply_err(id, "unknown action"); return; }
        if (!ok) { reply_err(id, "busy, or the receiver did not start"); return; }
    }
    struct nomodem_now n;
    nomodem_now(&n);
    char extra[640];
    snprintf(extra, sizeof extra,
             "\"active\":%d,\"rc\":%d,\"job\":%d,\"stopping\":%d,\"kind\":%d,\"naming\":%d,\"khz\":%ld,\"part\":%d,\"ms\":%lu,"
             "\"have\":%d,\"snr\":%.1f,\"sig\":%.1f,\"rounds\":%lu,\"done\":%d,\"of\":%d,\"wrong\":%d,\"ready\":%d,\"phone_khz\":%ld,"
             "\"live\":%lu,\"xtal\":%d,\"ppb\":%ld,\"list\":%lu,\"waits\":%d",
             nocsif_ltemode_active() ? 1 : 0, n.rc, n.job, n.stopping, n.now_kind, n.naming, (long)n.khz, n.part, (unsigned long)n.took_ms,
             n.have, n.snr_x10 / 10.0, n.signal_x10 / 10.0, (unsigned long)n.rounds, n.done, n.of, n.wrong, n.ready, (long)n.phone_khz,
             (unsigned long)n.live_seq, n.xtal_known, (long)n.xtal_ppb, (unsigned long)n.list_seq, n.waits);
    reply_end(id, extra);
}

/* ---- LoRa Signal Alerts (apps/sigalert.c; counters in RAM only) ------------------------------------------
 *   lal [w=N]                                        all of it, or one watch in detail
 *   lal a=en|saver v=0|1                             the switches
 *   lal a=add lo=KHZ [hi=KHZ] [thr=DBM] [name=..]    a new watch       a=on w=N v=0|1    a=del w=N
 *   lal a=reset                                      zero the counters
 *   lal a=settle v=MS                                how long the receiver settles after a hop (RAM only)
 * A change is made by the UI's next 0.5 s tick; the reply still shows the state before it. */
static void cmd_lal(int id, cJSON *root)
{
    char extra[BR_OUT_MAX - 40];
    const char *a = jstr(root, "a", "");
    const int   lo = jint(root, "lo", 0);
    if (!strcmp(a, "settle")) (void)nocsif_lora_watch_settle_ms(jint(root, "v", 0));
    else if (a[0] && !nocsif_ui_lal_cmd(a, jint(root, "w", -1), lo, jint(root, "hi", lo), jint(root, "thr", -75), jint(root, "v", 1), jstr(root, "name", ""))) {
        reply_err(id, "the change before is still waiting"); return;
    }
    nocsif_ui_lal_json(extra, sizeof extra, a[0] ? -1 : jint(root, "w", -1));
    reply_end(id, extra);
}

/* ---- Meshtastic (apps/mesh.c, meshtastic.c) ---------------------------------------------------------------
 *   mesh                                             state and counters
 *   mesh a=set [on=] [preset=0..8] [hops=] [dbm=] [alert=] [pname=.. pkey=.. | words=..]
 *   mesh a=send text=.. [chan=0|1]                   0 = the public channel (anybody can read it), 1 = the private one
 *   mesh a=msgs [i=N]                                one message, 0 = the newest */
static void cmd_mesh(int id, cJSON *root)
{
    char extra[BR_OUT_MAX - 40];
    const char *a = jstr(root, "a", "");
    if (!strcmp(a, "set")) {
        const char *pname = jstr(root, "pname", NULL), *words = jstr(root, "words", "");
        char key[48];
        snprintf(key, sizeof key, "%s", jstr(root, "pkey", ""));
        if (words[0]) nocsif_mt_key_from_words(words, key);
        if (!nocsif_ui_mesh_cmd(jint(root, "on", INT32_MIN), jint(root, "preset", INT32_MIN), jint(root, "hops", INT32_MIN),
                                jint(root, "dbm", INT32_MIN), jint(root, "alert", INT32_MIN), pname, key)) {
            reply_err(id, "the change before is still waiting"); return;
        }
    } else if (!strcmp(a, "send")) {
        const uint32_t seq = nocsif_mt_send(jstr(root, "text", ""), jint(root, "chan", 1), esp_timer_get_time());
        if (!seq) { reply_err(id, "not taken: no text, no such channel, or too many are waiting"); return; }
        snprintf(extra, sizeof extra, "\"seq\":%u", (unsigned)seq);
        reply_end(id, extra); return;
    } else if (!strcmp(a, "msgs")) {
        nocsif_mt_msg_t m;
        if (!nocsif_mt_msg_get(jint(root, "i", 0), &m)) { reply_err(id, "no such message"); return; }
        char who[64], text[NOCSIF_MT_TEXT_MAX * 2 + 2];
        json_escape(m.who, who, sizeof who);
        json_escape(m.text, text, sizeof text);
        snprintf(extra, sizeof extra, "\"seq\":%u,\"from\":\"%08lx\",\"who\":\"%s\",\"chan\":%d,\"state\":\"%s\",\"dbm\":%d,\"hops\":%d,\"ago_s\":%d,\"text\":\"%s\"",
                 (unsigned)m.seq, (unsigned long)m.from, who, m.chan, nocsif_mt_state_str(m.state), m.rssi, m.hops,
                 (int)((esp_timer_get_time() - m.us) / 1000000), text);
        reply_end(id, extra); return;
    } else if (a[0]) { reply_err(id, "unknown action (set | send | msgs)"); return; }
    nocsif_ui_mesh_json(extra, sizeof extra);
    reply_end(id, extra);
}

/* ---- NFC hardnested nonce collection (TL5) ---------------------------------------------------- *
 * Drives the on-watch collection of encrypted nonces from a HARDENED MIFARE Classic and streams back a
 * byte-for-byte Proxmark3 nonce file for the owner to crack off-watch (PC / pm3) — the watch never
 * cracks a hardened card. Three ops on one subcommand (non-blocking; the capture runs on the NFC
 * worker):
 *   {"c":"nfc.hardnested","op":"start","blk":0,"kt":0,"key":"FFFFFFFFFFFF","tblk":4,"tkt":0,"count":2000}
 *       Arm: blk/kt/key = a sector block whose key is already known (the auth anchor); tblk/tkt = the
 *       hardened key to capture nonces for; count = nonces to collect (even, clamped). Returns at once.
 *   {"c":"nfc.hardnested","op":"status"}  (default)
 *       Poll: {"state":"running|done|...","collected":N,"target":M}.
 *   {"c":"nfc.hardnested","op":"get"}
 *       Once state==done, streams the nonce file as a base64 blob (or raw, if the request set "bin":1).
 * Present the hardened card to the watch and keep it in the field for the whole run. */
static bool parse_key6(const char *s, uint8_t out[6])
{
    if (s == NULL) { return false; }
    int n = 0;
    uint8_t b = 0;
    for (const char *p = s; *p; p++) {
        char c = *p;
        int v;
        if      (c >= '0' && c <= '9') { v = c - '0'; }
        else if (c >= 'a' && c <= 'f') { v = c - 'a' + 10; }
        else if (c >= 'A' && c <= 'F') { v = c - 'A' + 10; }
        else { return false; }                       /* only hex digits (no spaces/separators) */
        b = (uint8_t)((b << 4) | v);
        if ((n & 1) == 1) { out[n / 2] = b; b = 0; }
        n++;
    }
    return n == 12;                                  /* exactly 6 bytes */
}

static const char *hardnested_state_str(nocsif_nfc_hardnested_state_t s)
{
    switch (s) {
        case NOCSIF_NFC_HARDNESTED_IDLE:    return "idle";
        case NOCSIF_NFC_HARDNESTED_RUNNING: return "running";
        case NOCSIF_NFC_HARDNESTED_DONE:    return "done";
        case NOCSIF_NFC_HARDNESTED_NOCARD:  return "nocard";
        case NOCSIF_NFC_HARDNESTED_NOKEY:   return "nokey";
        case NOCSIF_NFC_HARDNESTED_NOMEM:   return "nomem";
        case NOCSIF_NFC_HARDNESTED_ERR:     return "error";
        default:                            return "?";
    }
}

static void cmd_nfc_hardnested(int id, cJSON *root)
{
    const char *op = jstr(root, "op", "status");

    if (!strcmp(op, "get")) {
        const uint8_t *buf = NULL;
        size_t n = 0;
        if (!nocsif_nfc_hardnested_blob(&buf, &n)) {
            reply_err(id, "no nonce file ready — run op:start, then poll op:status until done");
            return;
        }
        reply_blob(id, buf, n);
        reply_end(id, NULL);
        return;
    }

    if (!strcmp(op, "start")) {
        uint8_t key[6];
        if (!parse_key6(jstr(root, "key", ""), key)) {
            reply_err(id, "key must be 12 hex chars (the known anchor sector key)");
            return;
        }
        int blk  = jint(root, "blk",  0);
        int kt   = jint(root, "kt",   0);
        int tblk = jint(root, "tblk", 4);
        int tkt  = jint(root, "tkt",  0);
        int cnt  = jint(root, "count", 2000);
        if (blk < 0 || blk > 255 || tblk < 0 || tblk > 255) { reply_err(id, "blk/tblk out of range (0-255)"); return; }
        if (cnt < 2) { cnt = 2; }
        nocsif_nfc_request_hardnested_collect((uint8_t)blk, kt ? 1 : 0, key,
                                              (uint8_t)tblk, tkt ? 1 : 0, (uint32_t)cnt);
        char extra[160];
        snprintf(extra, sizeof extra,
                 "\"msg\":\"hardnested collection armed — hold the card in the field; poll op:status\",\"target\":%d",
                 cnt);
        reply_end(id, extra);
        return;
    }

    /* default: status */
    char extra[128];
    snprintf(extra, sizeof extra, "\"state\":\"%s\",\"collected\":%u,\"target\":%u",
             hardnested_state_str(nocsif_nfc_hardnested_state()),
             (unsigned)nocsif_nfc_hardnested_collected(),
             (unsigned)nocsif_nfc_hardnested_target());
    reply_end(id, extra);
}

/* ---- dispatch --------------------------------------------------------------------------------- */
/* {"c":"mic"} — recorder / capture status. "ratio":8|16 picks the PDM down-sampling ratio (until reboot);
 * "rec":"/sd/...wav" [,"ms":4000] [,"raw":1] starts a take that stops itself (raw = no loudness pass). */
static void cmd_mic(int id, cJSON *root)
{
    const int ratio = jint(root, "ratio", 0), ms = jint(root, "ms", 4000);
    const char *p = jstr(root, "rec", "");
    if (ratio != 0 && ratio != 8 && ratio != 16) { reply_err(id, "ratio: 8 or 16"); return; }
    if (p[0] && (!nocsif_sdfs_path_ok(p, false) || ms < 100 || ms > NOCSIF_MIC_REC_MAX_SECS * 1000)) { reply_err(id, "bad path / ms"); return; }
    if ((ratio || p[0]) && nocsif_mic_recording()) { reply_err(id, "already recording"); return; }
    if (ratio) nocsif_mic_bench_ratio(ratio);
    if (p[0]) {
        nocsif_mic_init();
        nocsif_mic_bench_record(p, (uint32_t)ms, jint(root, "raw", 0) != 0);
    }
    static const char *const k_rec[] = { "idle", "recording", "saving", "done", "error" };
    char extra[160];
    snprintf(extra, sizeof extra, "\"rec\":\"%s\",\"secs\":%u,\"err\":%d,\"ratio\":%d,\"dropped\":%u",
             k_rec[nocsif_mic_record_state()], (unsigned)nocsif_mic_record_secs(), (int)nocsif_mic_rec_error(),
             nocsif_mic_pdm_ratio(), (unsigned)nocsif_mic_overflows());
    reply_end(id, extra);
}

static void handle_line(const char *line)
{
    if (line[0] != '{') return;                     /* not JSON for us — probably a stray terminal keystroke */
    cJSON *root = cJSON_Parse(line);
    if (!root) { reply_err(0, "bad JSON"); return; }
    int id = jint(root, "id", 0);
    const char *c = jstr(root, "c", "");
    s_bin_req = jint(root, "bin", 0) != 0;          /* per request: blobs raw (reply_bin) or base64 lines */
    if      (!strcmp(c, "ping"))         reply_end(id, "\"proto\":2,\"name\":\"NocSif\"");
    else if (!strcmp(c, "version"))      cmd_version(id);
    else if (!strcmp(c, "status"))       cmd_status(id);
    else if (!strcmp(c, "health"))       cmd_health(id);
    else if (!strcmp(c, "test"))         cmd_test(id, root);
    else if (!strcmp(c, "nfc"))          cmd_nfc(id, root);
    else if (!strcmp(c, "sd.info"))      cmd_sd_info(id);
    else if (!strcmp(c, "sd.format"))    cmd_sd_format(id, root);
    else if (!strcmp(c, "sd.rescan"))    cmd_sd_rescan(id);
    else if (!strcmp(c, "fs.ls"))        cmd_fs_ls(id, root);
    else if (!strcmp(c, "fs.get"))       cmd_fs_get(id, root);
    else if (!strcmp(c, "fs.put"))       cmd_fs_put(id, root);
    else if (!strcmp(c, "fs.rm"))        cmd_fs_rm(id, root);
    else if (!strcmp(c, "fs.mkdir"))     cmd_fs_mkdir(id, root);
    else if (!strcmp(c, "ctl"))          cmd_ctl(id, root);
    else if (!strcmp(c, "menu"))         cmd_menu(id);
    else if (!strcmp(c, "state"))        cmd_state(id);
    else if (!strcmp(c, "screenshot"))   cmd_screenshot(id);
    else if (!strcmp(c, "mirror"))       cmd_mirror(id, root);
    else if (!strcmp(c, "log.tail"))     cmd_log_tail(id, root);
    else if (!strcmp(c, "emustat"))      cmd_emustat(id, root);
    else if (!strcmp(c, "atgate"))       cmd_atgate(id, root);
    else if (!strcmp(c, "atsweep"))      cmd_atsweep(id, root);
    else if (!strcmp(c, "rgate"))        cmd_rgate(id, root);
    else if (!strcmp(c, "atmrt"))        cmd_atmrt(id, root);
    else if (!strcmp(c, "atfire"))       cmd_atfire(id, root);
    else if (!strcmp(c, "attime"))       cmd_attime(id, root);
    else if (!strcmp(c, "atseg"))        cmd_atseg(id, root);
    else if (!strcmp(c, "atdiag"))       cmd_atdiag(id, root);
    else if (!strcmp(c, "atfollow"))     cmd_atfollow(id, root);
    else if (!strcmp(c, "atcap"))        cmd_atcap(id, root);
    else if (!strcmp(c, "usb"))          cmd_usb(id, root);
    else if (!strcmp(c, "gw"))           cmd_gw(id, root);
    else if (!strcmp(c, "mem"))          cmd_mem(id, root);
    else if (!strcmp(c, "wifi"))         cmd_wifi(id, root);
    else if (!strcmp(c, "link"))         cmd_link(id, root);
    else if (!strcmp(c, "home"))         cmd_home(id, root);
    else if (!strcmp(c, "mic"))          cmd_mic(id, root);
    else if (!strcmp(c, "ble"))          cmd_ble(id);
    else if (!strcmp(c, "tr"))           cmd_tr(id, root);
    else if (!strcmp(c, "lte"))          cmd_lte(id, root);
    else if (!strcmp(c, "lal"))          cmd_lal(id, root);
    else if (!strcmp(c, "mesh"))         cmd_mesh(id, root);
    else if (!strcmp(c, "reboot"))       { xfer_close_all(); reply_end(id, "\"msg\":\"rebooting\""); vTaskDelay(pdMS_TO_TICKS(300));
                                           if (!on_lvgl(reboot_async, NULL)) reply_err(id, "UI busy"); }
    else if (!strcmp(c, "nfc.hardnested")) cmd_nfc_hardnested(id, root);
    else reply_err(id, "unknown command");
    cJSON_Delete(root);
}

static void bridge_task(void *arg)
{
    (void)arg;
    uint8_t tmp[256];
    for (;;) {
        int n = usb_serial_jtag_read_bytes(tmp, sizeof tmp, pdMS_TO_TICKS(250));
        if (n <= 0) { xfer_idle_check(); continue; }
        for (int i = 0; i < n; i++) {
            char c = (char)tmp[i];
            if (c == '\n' || c == '\r') {
                if (s_len && !s_overflow) { s_line[s_len] = '\0'; handle_line(s_line); }
                else if (s_overflow)      { reply_err(0, "line too long"); }
                s_len = 0;
                s_overflow = false;
                continue;
            }
            if (s_len + 1 >= BR_LINE_MAX) { s_overflow = true; continue; }
            s_line[s_len++] = c;
        }
    }
}

void nocsif_bridge_init(void)
{
    if (!s_console) return;
    /* Runs on the caller's (main task's, internal) stack — see the note on ota_state_str above.
     * Called after nocsif_ota_confirm, so a freshly-OTA'd image already reads "valid" here. */
    s_ota_pending = nocsif_ota_pending_verify();
    snprintf(s_ota_slot, sizeof s_ota_slot, "%s", nocsif_ota_running_label());
    s_line = heap_caps_malloc(BR_LINE_MAX, MALLOC_CAP_SPIRAM);
    if (!s_line) { ESP_LOGW(TAG, "no memory for the line buffer; bridge disabled"); return; }
    /* 32 KB stack, in PSRAM so it costs nothing scarce: a directory listing (FatFs long-filename
     * buffers, a stat per entry, plus the reply buffers) overflowed an earlier 8 KB stack, and the
     * screenshot command renders a full LVGL frame on THIS same task. */
    /* Priority 10: above the UI, below WiFi/BT. The RX ring only holds about 3 ms of data at USB
     * speed, and the driver's ISR drops whatever doesn't fit, so this task must drain it promptly. */
    if (xTaskCreateWithCaps(bridge_task, "bridge", 32768, NULL, 10, NULL, MALLOC_CAP_SPIRAM) != pdPASS) {
        ESP_LOGW(TAG, "task create failed; bridge disabled");
        return;
    }
    ESP_LOGI(TAG, "desktop bridge listening on the USB console (JSON lines, replies prefixed " BR_PREFIX ")");
}
