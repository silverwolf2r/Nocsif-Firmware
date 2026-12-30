/* LTE Mode's receiver writes into the 64 KB banks from 0x3FCC0000 on, and no CPU can reach a bank meanwhile
 * (components/nomodem/esp_sdr/esp_sdr_rx_span.c). Static data must end below them. If this fires, move the newest table to PSRAM, as
 * coex_budget.ld says; that guard allows 1.8 KB more. */
ASSERT(_heap_start <= 0x3FCC0000, "static internal RAM reaches the banks of LTE Mode's receiver at 0x3FCC0000 (lte_banks.ld)")
