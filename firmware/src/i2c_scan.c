/*
 * NocSif — shared I2C bus + scan (M0.1). See i2c_scan.h.
 *
 * IDF is 5.5.x, so this uses the new bus/device driver (driver/i2c_master.h),
 * not the deprecated legacy driver/i2c.h. Probing is done with
 * i2c_master_probe(), which drives a bare address frame and reports the ACK.
 *
 * Stuck-bus recovery (boot census "every address timed out", 2026-12-12):
 * the I2C slaves are NOT reset when the ESP32-S3 is — an esptool flash resets
 * the SoC into download mode mid-firmware, and if that lands inside a touch /
 * IMU / PMU read, the slave keeps driving SDA (it is waiting for SCL clocks
 * that never come). Seen only on "boot reason: usb" boots (~3 of 14 logged),
 * never on sw-restart or power-on. Two things then turned one stuck bit into a
 * whole failed census:
 *   1. nothing clocked the bus clear before the driver started, and
 *   2. IDF 5.5.4 i2c_master_probe() never resets the controller after a
 *      timeout (no FSM reset, no clear-bus) and forces the bus status back to
 *      DONE, so every later probe timed out too (~3 s boot stall), and the
 *      first PMU write (ALDO2) failed before the next device transaction's
 *      reset-and-clear finally freed the bus.
 * So nocsif_i2c_init() clocks the lines free (9 SCL + STOP) before the driver
 * claims them, and the boot census stops a stuck sweep early, resets the
 * controller (which also clocks the bus), and probes once more.
 */
#include "i2c_scan.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "esp_log.h"
#include "esp_rom_sys.h"      /* esp_rom_delay_us — bit-banged bus recovery */

#define NOCSIF_I2C_PORT      I2C_NUM_0
#define NOCSIF_I2C_SDA_GPIO  GPIO_NUM_3   /* docs/HARDWARE.md: SDA = GPIO3 */
#define NOCSIF_I2C_SCL_GPIO  GPIO_NUM_2   /* docs/HARDWARE.md: SCL = GPIO2 */
#define NOCSIF_I2C_PROBE_MS  50           /* per-address timeout; a NACK returns fast */
#define NOCSIF_I2C_SCAN_LO   0x08         /* skip the reserved 0x00-0x07 ... */
#define NOCSIF_I2C_SCAN_HI   0x77         /* ... and 0x78-0x7F address blocks */
#define NOCSIF_I2C_STUCK_RUN 3            /* this many timeouts in a row => stop the sweep */

/* Bit-banged recovery (UM10204 §3.1.16): up to 9 SCL pulses at ~100 kHz while
 * SDA is held low, then a STOP; a few rounds in case the STOP lands on a 0 bit
 * of a slave that is still sending. A slave may stretch SCL, so each release
 * waits for SCL to really go high, bounded. */
#define NOCSIF_I2C_RECOVER_HALF_US  5
#define NOCSIF_I2C_RECOVER_CLOCKS   9
#define NOCSIF_I2C_RECOVER_ROUNDS   3
#define NOCSIF_I2C_STRETCH_MAX_US   1000

static const char *TAG = "i2c";

/* NULL until nocsif_i2c_init() succeeds; then shared by all I2C users. */
static i2c_master_bus_handle_t s_bus;

/* Line levels seen before the driver took the pins, and what freeing them took. */
static int  s_boot_sda = 1, s_boot_scl = 1;
static int  s_boot_clocks;      /* SCL pulses clocked while a slave held SDA low */
static bool s_boot_freed = true;

/* Expected devices on the T-Watch Ultra I2C bus (docs/HARDWARE.md). Several do
 * NOT ACK from a cold boot, and that is not a fault:
 *   - CST9217 is held in reset until XL9555 GPIO10 is driven,
 *   - the sensor sits on AXP2101 ALDO4 which may default off,
 *   - the haptic driver is gated by XL9555 GPIO6.
 * The AXP2101 (powers the SoC), XL9555 and RTC should always answer. */
typedef struct {
    uint8_t     addr;
    const char *name;
    const char *note;
    bool        always;   /* must ACK on a healthy bus; absence => real fault, not "maybe off" */
} nocsif_i2c_dev_t;

static const nocsif_i2c_dev_t k_known[] = {
    { 0x1A, "CST9217 touch",   "held in reset via XL9555 GPIO10",                    false },
    { 0x20, "XL9555 expander", "gates display power (GPIO7) / touch reset (GPIO10)", true  },
    { 0x28, "BHI260AP sensor", "power via AXP2101 ALDO4 (may be off)",               false },
    { 0x34, "AXP2101 PMU",     "always present (powers the SoC)",                    true  },
    { 0x51, "PCF85063A RTC",   "always present (VRTC/backup battery)",               true  },
    { 0x5A, "DRV2605 haptic",  "enable via XL9555 GPIO6",                            false },
};
#define K_KNOWN_COUNT (sizeof(k_known) / sizeof(k_known[0]))

static const nocsif_i2c_dev_t *known_lookup(uint8_t addr)
{
    for (size_t i = 0; i < K_KNOWN_COUNT; i++) {
        if (k_known[i].addr == addr) {
            return &k_known[i];
        }
    }
    return NULL;
}

/* Release SCL (open-drain, pulled up) and wait, bounded, for it to really rise:
 * a slave may be stretching the clock. false = SCL held low past the bound. */
static bool recover_scl_release(void)
{
    gpio_set_level(NOCSIF_I2C_SCL_GPIO, 1);
    for (int us = 0; us < NOCSIF_I2C_STRETCH_MAX_US; us++) {
        if (gpio_get_level(NOCSIF_I2C_SCL_GPIO)) {
            esp_rom_delay_us(NOCSIF_I2C_RECOVER_HALF_US);
            return true;
        }
        esp_rom_delay_us(1);
    }
    return false;
}

static void recover_scl_low(void)
{
    gpio_set_level(NOCSIF_I2C_SCL_GPIO, 0);
    esp_rom_delay_us(NOCSIF_I2C_RECOVER_HALF_US);
}

/* Free a bus left mid-transfer by the reset, BEFORE the driver claims the pins.
 * SCL is pulsed only while SDA reads LOW: a slave left sending shifts its bits
 * out until it reaches a 1 or the ACK slot (where SDA stays high = NACK, which
 * ends its read). A slave left RECEIVING has SDA released, so it never gets a
 * run of 1-bits it would ACK and commit as a register write; the STOP that
 * follows aborts its partial byte instead. On an idle bus this is a single
 * STOP (~15 us), which every slave ignores. */
static void bus_recover(void)
{
    const gpio_config_t io = {
        .pin_bit_mask = (1ULL << NOCSIF_I2C_SDA_GPIO) | (1ULL << NOCSIF_I2C_SCL_GPIO),
        .mode         = GPIO_MODE_INPUT_OUTPUT_OD,
        .pull_up_en   = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_DISABLE,
    };
    gpio_set_level(NOCSIF_I2C_SDA_GPIO, 1);   /* released before the outputs enable: no glitch low */
    gpio_set_level(NOCSIF_I2C_SCL_GPIO, 1);
    gpio_config(&io);
    esp_rom_delay_us(2 * NOCSIF_I2C_RECOVER_HALF_US);

    s_boot_sda = gpio_get_level(NOCSIF_I2C_SDA_GPIO);
    s_boot_scl = gpio_get_level(NOCSIF_I2C_SCL_GPIO);
    s_boot_clocks = 0;

    if (s_boot_scl || recover_scl_release()) {
        for (int round = 0; round < NOCSIF_I2C_RECOVER_ROUNDS; round++) {
            bool ok = true;
            for (int i = 0; i < NOCSIF_I2C_RECOVER_CLOCKS && !gpio_get_level(NOCSIF_I2C_SDA_GPIO); i++) {
                recover_scl_low();
                if (!(ok = recover_scl_release())) {
                    break;
                }
                s_boot_clocks++;
            }
            if (!ok) {
                break;
            }
            /* STOP: SDA low while SCL is low, SCL high, then SDA high. */
            recover_scl_low();
            gpio_set_level(NOCSIF_I2C_SDA_GPIO, 0);
            esp_rom_delay_us(NOCSIF_I2C_RECOVER_HALF_US);
            if (!recover_scl_release()) {
                break;
            }
            gpio_set_level(NOCSIF_I2C_SDA_GPIO, 1);
            esp_rom_delay_us(NOCSIF_I2C_RECOVER_HALF_US);
            if (gpio_get_level(NOCSIF_I2C_SDA_GPIO)) {
                break;
            }
        }
    }
    gpio_set_level(NOCSIF_I2C_SDA_GPIO, 1);
    gpio_set_level(NOCSIF_I2C_SCL_GPIO, 1);
    esp_rom_delay_us(NOCSIF_I2C_RECOVER_HALF_US);
    s_boot_freed = gpio_get_level(NOCSIF_I2C_SDA_GPIO) && gpio_get_level(NOCSIF_I2C_SCL_GPIO);
}

esp_err_t nocsif_i2c_init(void)
{
    if (s_bus != NULL) {
        return ESP_OK;
    }
    bus_recover();
    if (!s_boot_sda || !s_boot_scl) {
        ESP_LOGW(TAG, "bus recovery: SDA=%d SCL=%d at boot (a device left mid-transfer by the reset) — "
                      "%s after %d clock(s) + STOP",
                 s_boot_sda, s_boot_scl, s_boot_freed ? "freed" : "STILL HELD LOW", s_boot_clocks);
    }
    const i2c_master_bus_config_t cfg = {
        .i2c_port = NOCSIF_I2C_PORT,
        .sda_io_num = NOCSIF_I2C_SDA_GPIO,
        .scl_io_num = NOCSIF_I2C_SCL_GPIO,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,  /* board has externals too; harmless in parallel */
    };
    esp_err_t err = i2c_new_master_bus(&cfg, &s_bus);
    if (err != ESP_OK) {
        s_bus = NULL;
        ESP_LOGE(TAG, "i2c_new_master_bus failed: %s", esp_err_to_name(err));
        return err;
    }
    ESP_LOGI(TAG, "I2C master bus up: SDA=%d SCL=%d port=%d (internal pullups on; lines %s at boot)",
             NOCSIF_I2C_SDA_GPIO, NOCSIF_I2C_SCL_GPIO, NOCSIF_I2C_PORT,
             (s_boot_sda && s_boot_scl) ? "idle" : s_boot_freed ? "recovered" : "STUCK");
    return ESP_OK;
}

i2c_master_bus_handle_t nocsif_i2c_bus(void)
{
    return s_bus;
}

typedef struct {
    int     found;      /* addresses that ACKed */
    int     timeouts;   /* probes that timed out (stuck bus, or the bus lock busy > 50 ms) */
    uint8_t stopped_at; /* != 0: sweep stopped here after NOCSIF_I2C_STUCK_RUN timeouts in a row */
} scan_result_t;

/* Sweep the address range into present[128].
 * The i2c_master driver logs a warning on every NACK, which would bury the
 * report, so its "i2c.master" tag is muted for the duration of the sweep (our
 * own timeout warnings use the "i2c" tag and are unaffected).
 * A run of timeouts stops the sweep: IDF's probe never resets the controller
 * after one, so on a stuck bus every remaining address would time out as well,
 * 50 ms apiece (~3 s at boot), and tell us nothing more. */
static scan_result_t scan_bus(bool present[128])
{
    for (int i = 0; i < 128; i++) {
        present[i] = false;
    }

    scan_result_t r = { 0 };
    int run = 0;
    esp_log_level_t prev = esp_log_level_get("i2c.master");
    esp_log_level_set("i2c.master", ESP_LOG_NONE);

    for (uint8_t addr = NOCSIF_I2C_SCAN_LO; addr <= NOCSIF_I2C_SCAN_HI; addr++) {
        esp_err_t err = i2c_master_probe(s_bus, addr, NOCSIF_I2C_PROBE_MS);
        if (err == ESP_OK) {
            present[addr] = true;
            r.found++;
            run = 0;
        } else if (err == ESP_ERR_TIMEOUT) {
            r.timeouts++;
            ESP_LOGW(TAG, "probe 0x%02X timed out (bus stuck or busy)", addr);
            if (++run >= NOCSIF_I2C_STUCK_RUN) {
                r.stopped_at = addr;
                break;
            }
        } else {
            run = 0;   /* ESP_ERR_NOT_FOUND is the ordinary "nobody home" case. */
        }
    }

    esp_log_level_set("i2c.master", prev);
    return r;
}

/* Boot census. Runs before any other module has a device on the bus, which is
 * what makes i2c_master_bus_reset() safe here: it takes no bus lock, so it must
 * never run while another task may be mid-transaction (hence no reset in the
 * periodic nocsif_i2c_scan_compact()). */
int nocsif_i2c_scan(void)
{
    if (s_bus == NULL) {
        ESP_LOGE(TAG, "scan requested but bus not initialized");
        return -1;
    }

    bool present[128];
    scan_result_t r = scan_bus(present);
    if (r.timeouts > 0) {
        /* FSM reset + hardware clear-bus (9 SCL pulses), then one more sweep. */
        esp_err_t rerr = i2c_master_bus_reset(s_bus);
        ESP_LOGW(TAG, "census: %d probe timeout(s)%s — controller reset + bus clear (%s), probing again",
                 r.timeouts, r.stopped_at ? ", sweep stopped" : "", esp_err_to_name(rerr));
        r = scan_bus(present);
        if (r.timeouts > 0) {
            ESP_LOGE(TAG, "census: bus still stuck after recovery (%d timeout(s)) — the FAULTs below "
                          "are the bus, not the parts", r.timeouts);
        } else {
            ESP_LOGI(TAG, "census: bus recovered, %d device(s) answered", r.found);
        }
    }
    int found = r.found;

    /* i2cdetect-style grid. */
    printf("I2C scan  SDA=%d SCL=%d  (probed 0x%02X-0x%02X)\n",
           NOCSIF_I2C_SDA_GPIO, NOCSIF_I2C_SCL_GPIO, NOCSIF_I2C_SCAN_LO, NOCSIF_I2C_SCAN_HI);
    printf("     0  1  2  3  4  5  6  7  8  9  a  b  c  d  e  f\n");
    for (int row = 0; row < 128; row += 16) {
        printf("%02x:", row);
        for (int col = 0; col < 16; col++) {
            int addr = row + col;
            if (addr < NOCSIF_I2C_SCAN_LO || addr > NOCSIF_I2C_SCAN_HI) {
                printf("   ");
            } else if (present[addr]) {
                printf(" %02x", addr);
            } else {
                printf(" --");
            }
        }
        printf("\n");
    }

    /* Per-device breakdown. */
    printf("found %d device(s):\n", found);
    for (int addr = NOCSIF_I2C_SCAN_LO; addr <= NOCSIF_I2C_SCAN_HI; addr++) {
        if (present[addr]) {
            const nocsif_i2c_dev_t *d = known_lookup((uint8_t)addr);
            printf("  0x%02X  %s\n", addr, d ? d->name : "unknown / unexpected device");
        }
    }

    /* Always-present parts (PMU, expander, RTC) must ACK on a healthy bus.
     * With internal pullups on, a pin-swap / wiring fault NACKs
     * (ESP_ERR_NOT_FOUND) rather than timing out, so the "bus stuck" warning
     * above never fires — absence of one of these is a real fault, not a
     * "maybe unpowered". */
    for (size_t i = 0; i < K_KNOWN_COUNT; i++) {
        if (k_known[i].always && !present[k_known[i].addr]) {
            ESP_LOGE(TAG, "FAULT 0x%02X %s expected to ALWAYS ACK but absent — check SDA/SCL pins, pullups, power",
                     k_known[i].addr, k_known[i].name);
        }
    }

    /* Genuinely gated parts: absence during bring-up is expected, with the
     * likely reason, so it isn't mistaken for a dead part. */
    bool header_done = false;
    for (size_t i = 0; i < K_KNOWN_COUNT; i++) {
        if (!k_known[i].always && !present[k_known[i].addr]) {
            if (!header_done) {
                printf("expected but absent (likely unpowered / in reset):\n");
                header_done = true;
            }
            printf("  0x%02X  %-15s (%s)\n", k_known[i].addr, k_known[i].name, k_known[i].note);
        }
    }

    return found;
}

int nocsif_i2c_scan_compact(void)
{
    if (s_bus == NULL) {
        return -1;
    }

    bool present[128];
    scan_result_t r = scan_bus(present);
    int found = r.found;

    char line[160];
    int n = r.stopped_at
        ? snprintf(line, sizeof line, "rescan: stopped at 0x%02X after %d timeouts (bus busy/stuck), %d device(s) so far:",
                   r.stopped_at, NOCSIF_I2C_STUCK_RUN, found)
        : snprintf(line, sizeof line, "rescan: %d device(s):", found);
    for (int addr = NOCSIF_I2C_SCAN_LO; addr <= NOCSIF_I2C_SCAN_HI && n > 0 && n < (int)sizeof line; addr++) {
        if (present[addr]) {
            n += snprintf(line + n, sizeof line - n, " 0x%02X", addr);
        }
    }
    ESP_LOGI(TAG, "%s", line);
    return found;
}
