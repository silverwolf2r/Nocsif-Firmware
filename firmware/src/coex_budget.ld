/*
 * coex_budget.ld — link-time budget for STATIC internal RAM (docs/RAM-BUDGET.md "Static DRAM is the
 * contiguous pool"). Companion to coex_guard.c, which guards the load-bearing sdkconfig keys; this one
 * guards the other silent regression: static growth.
 *
 * WHY: on the ESP32-S3, IRAM code, .data and .bss are carved from the same SRAM, and the main internal
 * heap region starts where they end (`_heap_start`) and runs to the ROM-reserved boundary at 0x3FCE9710
 * (boot log: "heap_init: At 3FCxxxxx len ...: RAM"). Every byte of static growth therefore comes straight
 * out of the one contiguous internal-DMA run the BLE controller, WiFi, the LoRa/NFC/SD bounces and the
 * mic share. Between 2026-09-24 and 2026-11-27 static DRAM grew ~41 KB, one feature at a time, with no
 * error anywhere; on the owner's unit that left int-DMA `largest` at ~4 KB idle and WiFi failing its
 * 124-180 B association allocations ("password incorrect"). Nothing flagged it until the radios broke.
 *
 * THE GUARD: the link FAILS if the static image ends above the limit below, i.e. if the main internal
 * heap region would be smaller than 164 KiB (0x3FCE9710 - 164 * 1024 = 0x3FCC0710). After the two cold-table
 * batches (2026-11-27) `_heap_start` was 0x3FCBC838 (~15.7 KB headroom). After the 2026-11-28 merges (NFC
 * worker static stack +6.5 KB, flash-safe shim, clock + RTC fixes) it is 0x3FCBE280 — 9,360 B of headroom.
 * 2026-12-10: 0x3FCBF5C8 (4,424 B; NFC emulation waves). 2026-12-11: FreeRTOS + ringbuf + I2C-ISR code moved
 * IRAM -> flash (sdkconfig.defaults) -> 0x3FCBBDC8, 18,760 B of headroom. The limit is unchanged.
 *
 * IF IT FIRES: do not just raise the number. Put the new cold table in PSRAM (ui.c UI_PSRAM_TABLE /
 * ui_live_pools_init, or a lazy heap_caps_calloc(MALLOC_CAP_SPIRAM) at the module's init — the #235/#238
 * pattern), or a PSRAM task stack (xTaskCreateWithCaps) when the task never touches flash. Raise the
 * limit only together with an on-device boot log showing int-DMA `largest` still clears the radio gates
 * with BLE + WiFi linked, and record the new number in docs/RAM-BUDGET.md.
 *
 * (0x3FCE9710 is the ESP32-S3 / IDF 5.5 ROM-reserved start; recompute the limit from the heap_init boot
 * line if an IDF bump moves it.)
 */
ASSERT(_heap_start <= 0x3FCC0710,
       "coex budget: static internal RAM (IRAM + .data + .bss) now ends above 0x3FCC0710 - the main internal heap would be < 164 KiB and the radios lose int-DMA. Move the new cold table to PSRAM; see firmware/src/coex_budget.ld + docs/RAM-BUDGET.md")
