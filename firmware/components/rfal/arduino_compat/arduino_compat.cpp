/*
 * NocSif — Arduino-compatibility shim implementation over ESP-IDF.
 * See Arduino.h / SPI.h / Wire.h for the rationale.  This is the ONLY place the
 * vendored ST25R3916 / RFAL library touches the SoC; everything else is portable C++.
 */
#include "Arduino.h"
#include "SPI.h"

#include <string.h>
#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "hal/spi_ll.h"           /* W5-E2b: bare-metal GPSPI3 transport for the FDT-critical window */
#include "esp_timer.h"
#include "esp_cpu.h"              /* esp_cpu_get_cycle_count — bare-metal bounded-poll timeout */
#include "esp_rom_sys.h"          /* esp_rom_delay_us */
#include "esp_heap_caps.h"        /* DMA-capable bounce buffer */
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

/* ---- GPIO ---------------------------------------------------------------------- */
extern "C" void pinMode(int pin, int mode)
{
    gpio_config_t cfg = {};
    cfg.pin_bit_mask = 1ULL << pin;
    cfg.intr_type    = GPIO_INTR_DISABLE;
    switch (mode) {
        case OUTPUT:
            cfg.mode = GPIO_MODE_OUTPUT;
            break;
        case INPUT_PULLUP:
            cfg.mode = GPIO_MODE_INPUT;
            cfg.pull_up_en = GPIO_PULLUP_ENABLE;
            break;
        case INPUT_PULLDOWN:
            cfg.mode = GPIO_MODE_INPUT;
            cfg.pull_down_en = GPIO_PULLDOWN_ENABLE;
            break;
        case INPUT:
        default:
            cfg.mode = GPIO_MODE_INPUT;
            break;
    }
    gpio_config(&cfg);
}

extern "C" void digitalWrite(int pin, int level)
{
    gpio_set_level((gpio_num_t)pin, level ? 1 : 0);
}

extern "C" int digitalRead(int pin)
{
    return gpio_get_level((gpio_num_t)pin) ? HIGH : LOW;
}

/* ---- timing -------------------------------------------------------------------- */
extern "C" uint32_t millis(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

extern "C" uint32_t micros(void)
{
    return (uint32_t)esp_timer_get_time();
}

extern "C" void delay(uint32_t ms)
{
    if (ms == 0) {
        taskYIELD();
        return;
    }
    /* Short delays (< 10 ms) are settle/timing-critical during chip bring-up and would
     * round to 0 ticks under vTaskDelay at a coarse tick rate, so busy-wait them exactly.
     * The nfc worker is a low-priority task, so a few ms of busy-wait is harmless. Longer
     * delays sleep cooperatively (+1 tick guards against sub-tick truncation). */
    if (ms < 10) {
        esp_rom_delay_us(ms * 1000U);
    } else {
        vTaskDelay(pdMS_TO_TICKS(ms) + 1);
    }
}

extern "C" void delayMicroseconds(uint32_t us)
{
    esp_rom_delay_us(us);
}

extern "C" void yield(void)
{
    taskYIELD();
}

/* ---- interrupts (no-op: this fork polls the IRQ line — see Arduino.h) ----------- */
extern "C" void attachInterrupt(int pin, void (*isr)(void), int mode)
{
    (void)pin; (void)isr; (void)mode;
}

extern "C" void detachInterrupt(int pin)
{
    (void)pin;
}

/* ---- W5-E2b bare-metal GPSPI3 transport (the FDT-critical fast path) ------------- *
 * The ST25R3916 is the SPI3 device; SPI3_HOST (==2) -> &GPSPI3. During the card-emulation
 * session the bus is held once and every RFAL byte goes straight through the peripheral
 * registers, bypassing the ~33 us spi_master per-call overhead the E2b gate measured. CS is
 * NOT touched here — RFAL drives it via digitalWrite, exactly as on the slow path. */
#define NOCSIF_NFC_SPI_HOST   SPI3_HOST

static bool s_fast_any = false;   /* any instance in fast mode -> responder switches to tight-spin poll */

/* One full-duplex, single-line, CPU-buffer transfer burst of `count` bytes, in place (tx==rx==buf),
 * chunked to the 64-byte hardware data buffer. Mirrors IDF spi_hal_setup_trans/user_start exactly;
 * leaves clock + CPOL/CPHA as the enterFastMode() warm-up applied for this device. */
static inline void nocsif_bm_xfer(uint8_t *buf, size_t count)
{
    spi_dev_t *hw = SPI_LL_GET_HW(NOCSIF_NFC_SPI_HOST);
    if (hw == nullptr) { return; }
    /* Stage each chunk through a word-aligned 64-byte local: spi_ll_write_buffer copies 4 bytes at a
     * time, which would over-read a 1-2 byte RFAL buffer, and spi_ll_read_buffer likewise. Exact-size
     * memcpy in/out keeps every access in-bounds (the old spi_master path used a DMA bounce for the
     * same reason). 64 bytes = the GPSPI3 CPU data-buffer depth, so one chunk per transfer. */
    uint8_t tmp[64] __attribute__((aligned(4)));
    size_t off = 0;
    while (off < count) {
        size_t chunk = count - off;
        if (chunk > sizeof(tmp)) { chunk = sizeof(tmp); }
        const size_t bits = chunk * 8U;
        memcpy(tmp, buf + off, chunk);
        spi_ll_set_mosi_bitlen(hw, bits);
        spi_ll_set_miso_bitlen(hw, bits);
        spi_ll_write_buffer(hw, tmp, bits);
        spi_ll_clear_int_stat(hw);
        spi_ll_apply_config(hw);
        spi_ll_user_start(hw);
        /* Bounded poll: a healthy ≤64-byte op at 5 MHz is ≤~110 us; cap well above that so a wedged
         * peripheral can't hang the worker while it holds the bus (~5 ms @ 240 MHz CPU clock). */
        uint32_t t0 = esp_cpu_get_cycle_count();
        while (!spi_ll_usr_is_done(hw)) {
            if ((esp_cpu_get_cycle_count() - t0) > (240U * 5000U)) { break; }
        }
        spi_ll_read_buffer(hw, tmp, bits);
        memcpy(buf + off, tmp, chunk);
        off += chunk;
    }
}

/* ---- SPI (esp-idf spi_device transport) ---------------------------------------- */
void SPIClass::beginTransaction(SPISettings settings)
{
    (void)settings;   /* clock/mode are fixed on the esp-idf device (nfc.cpp) */
    if (_fast) { return; }   /* bus already held + peripheral configured for the session */
    if (_dev != nullptr) {
        /* Hold the shared SPI3 bus for the whole CS-asserted window so an SD transaction
         * on the same bus cannot interleave between the command byte and the data. */
        spi_device_acquire_bus(_dev, portMAX_DELAY);
    }
}

void SPIClass::endTransaction()
{
    if (_fast) { return; }   /* bus is handed back by exitFastMode(), not per-op */
    if (_dev != nullptr) {
        spi_device_release_bus(_dev);
    }
}

bool SPIClass::fastActive() { return s_fast_any; }

void SPIClass::enterFastMode(int csPin)
{
    if (_dev == nullptr || _fast) { return; }
    /* Hold the spi_master bus for the whole session (caller already holds nocsif_sdcard_lock, so
     * SPI3 is ours). One ordinary polling transfer with CS forced high applies this device's clock
     * (5 MHz) + SPI mode 1 to the peripheral without the chip seeing any clocks. */
    spi_device_acquire_bus(_dev, portMAX_DELAY);
    gpio_set_level((gpio_num_t)csPin, 1);
    spi_transaction_t warm = {};
    warm.flags = SPI_TRANS_USE_TXDATA;
    warm.length = 8;
    warm.tx_data[0] = 0x00;
    (void)spi_device_polling_transmit(_dev, &warm);

    spi_dev_t *hw = SPI_LL_GET_HW(NOCSIF_NFC_SPI_HOST);
    if (hw != nullptr) {
        spi_ll_disable_int(hw);                 /* polling only — no SPI ISR in the critical window */
        spi_ll_master_set_mode(hw, 1);          /* ST25R3916 = SPI mode 1; set explicitly so the fast path
                                                   never inherits a mode a prior SD/LoRa transfer left on
                                                   the peripheral (the warm-up only re-applies on a device
                                                   switch, which may not happen). */
        spi_ll_set_half_duplex(hw, false);
        spi_ll_set_sio_mode(hw, 0);
        spi_line_mode_t lm; lm.cmd_lines = 1; lm.addr_lines = 1; lm.data_lines = 1;
        spi_ll_master_set_line_mode(hw, lm);
        spi_ll_set_command_bitlen(hw, 0);
        spi_ll_set_addr_bitlen(hw, 0);
        spi_ll_set_dummy(hw, 0);
        spi_ll_enable_mosi(hw, 1);
        spi_ll_enable_miso(hw, 1);
        /* CRITICAL: the shared SPI3 bus is DMA-enabled (SPI_DMA_CH_AUTO), so spi_master routes EVERY
         * transfer through GDMA and leaves the peripheral in DMA mode (dma_rx/tx_ena=1). Our bare-metal
         * path writes/reads the CPU data-buffer (W0..W15) instead, so we must switch the peripheral to
         * CPU mode: disable DMA and reset the CPU AFIFOs. Without this, TX reads from the (empty) DMA
         * FIFO and RX lands in the DMA FIFO — reads come back 0x00 even though the clocks complete, which
         * is exactly what the E2b DATA CHECK caught. spi_master re-enables DMA on the next transfer after
         * exitFastMode() releases the bus, so the handback stays clean. */
        spi_ll_dma_tx_enable(hw, 0);
        spi_ll_dma_rx_enable(hw, 0);
        spi_ll_cpu_tx_fifo_reset(hw);
        spi_ll_cpu_rx_fifo_reset(hw);
        /* W5-E2c: raise the clock for the held fast session to 10 MHz (the ST25R3916's rated SPI
         * max). The GPSPI source clock is 80 MHz, so pre=1,n=8 -> 80/8 = 10 MHz exactly. This is a
         * direct peripheral-register write that applies ONLY while this session holds the bus; it
         * doubles the on-wire clock rate, roughly halving the on-wire portion of each burst in the
         * FDT-critical window. The device's normal 5 MHz is reinstated in exitFastMode() before the
         * bus is handed back, so every other (SD / LoRa / NFC slow-path) user is unaffected. */
        spi_ll_master_set_clock(hw, 80 * 1000 * 1000, 10 * 1000 * 1000, 128);
        spi_ll_apply_config(hw);   /* latch the new clock now; each burst still re-applies after its bitlen */
    }
    _fast = true;
    s_fast_any = true;
}

void SPIClass::exitFastMode()
{
    if (!_fast) { return; }
    _fast = false;
    s_fast_any = false;
    if (_dev != nullptr) {
        /* W5-E2c: reinstate the device's normal 5 MHz BEFORE handing the bus back. spi_master only
         * re-applies a device's clock on a device switch (same reason enterFastMode re-forces the SPI
         * mode), so an NFC slow-path transfer that reuses this peripheral without an intervening
         * switch must not inherit the fast session's 10 MHz. Done while we still hold the bus. */
        spi_dev_t *hw = SPI_LL_GET_HW(NOCSIF_NFC_SPI_HOST);
        if (hw != nullptr) {
            spi_ll_master_set_clock(hw, 80 * 1000 * 1000, 5 * 1000 * 1000, 128);
            spi_ll_apply_config(hw);
            /* Re-enable the trans-done interrupt enterFastMode() disabled. spi_master enables it only once
             * (spi_hal_init) and sdspi's data phase is interrupt-driven (spi_device_transmit, portMAX_DELAY),
             * so leaving it off makes the next SD block read/write on SPI3 block forever. */
            spi_ll_enable_int(hw);
        }
        spi_device_release_bus(_dev);   /* next spi_master transfer re-applies device config cleanly */
    }
}

uint8_t SPIClass::transfer(uint8_t data)
{
    if (_fast) {
        uint8_t b = data;
        nocsif_bm_xfer(&b, 1);
        return b;
    }
    if (_dev == nullptr) {
        return 0;
    }
    spi_transaction_t t = {};
    t.flags     = SPI_TRANS_USE_TXDATA | SPI_TRANS_USE_RXDATA;   /* no DMA buffer for 1 byte */
    t.length    = 8;
    t.tx_data[0] = data;
    if (spi_device_polling_transmit(_dev, &t) != ESP_OK) {
        return 0;
    }
    return t.rx_data[0];
}

/* The shared SPI3 bus runs with DMA (SPI_DMA_CH_AUTO), so a block transfer's buffer must be
 * DMA-capable AND word-aligned. RFAL hands us small *stack* buffers (often unaligned), which
 * the DMA path rejects — the vendor never hit this because their ESP32-S3 default is bit-banged
 * soft-SPI. So route every block transfer through a DMA-capable, 4-byte-aligned bounce buffer
 * (ST25R3916 FIFO depth is 512; +8 covers DMA rx round-up). NFC runs single-threaded on the
 * worker, so one static bounce is race-free. */
#define NOCSIF_SPI_BOUNCE_SZ 520
static uint8_t *s_spi_bounce;

/* Claim the DMA bounce from the int-DMA pool. Boot-reserved (nocsif_nfc_boot_reserve ->
 * reserveBounce) so the 520 B lands while the pool is still one pristine run; claimed lazily
 * on first NFC use it fails under steady-state fragmentation (largest int-DMA can be < 520 B),
 * leaving the chip-ID read stale -> rfalNfcInitialize ERR_HW_MISMATCH(36). Idempotent. */
bool SPIClass::reserveBounce()
{
    if (s_spi_bounce == nullptr) {
        s_spi_bounce = (uint8_t *)heap_caps_aligned_alloc(
            4, NOCSIF_SPI_BOUNCE_SZ, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    }
    return s_spi_bounce != nullptr;
}

void SPIClass::transfer(void *buf, size_t count)
{
    if (buf == nullptr || count == 0) {
        return;
    }
    if (_fast) {
        nocsif_bm_xfer((uint8_t *)buf, count);   /* in place, straight through GPSPI3 */
        return;
    }
    if (_dev == nullptr) {
        return;
    }
    if (!reserveBounce()) {
        return;   /* out of DMA memory — leave buf untouched (read returns stale) */
    }
    size_t off = 0;
    while (off < count) {
        size_t chunk = count - off;
        if (chunk > NOCSIF_SPI_BOUNCE_SZ) {
            chunk = NOCSIF_SPI_BOUNCE_SZ;   /* defensive: RFAL never exceeds 512 in one call */
        }
        memcpy(s_spi_bounce, (uint8_t *)buf + off, chunk);
        spi_transaction_t t = {};
        t.length    = chunk * 8;
        t.tx_buffer = s_spi_bounce;
        t.rx_buffer = s_spi_bounce;   /* full-duplex, in-place — Arduino transfer() semantics */
        if (spi_device_polling_transmit(_dev, &t) == ESP_OK) {
            memcpy((uint8_t *)buf + off, s_spi_bounce, chunk);
        }
        off += chunk;
    }
}
