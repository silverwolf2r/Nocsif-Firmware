/*
 * NocSif — one shared read-only snapshot of BLE + WiFi radio state.
 *
 * Combines the cached getters from ble.c and wifi.c into a single struct, so every UI
 * surface that shows radio status (Control Center tiles, the Connectivity hub, watchface
 * labels) reads the same truth instead of keeping its own local copy. Purely a composition
 * of existing cached reads — no locking, no task, no hardware touched here.
 *
 * This accessor only reports state; the UI tiles are what actually toggle the radios.
 */
#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    bool ble_logical_on;          /* Bluetooth master toggled on (nocsif_ble_bt_enabled) — the tile on/off */
    bool ble_controller_resident; /* the ~31.7 KB controller block is claimed + held (boot reserve ran)    */
    bool ble_link_live;           /* a host is actually linked (ANCS connected/ready/linked) — an accent    */
    bool wifi_sta_on;             /* STA radio powered on (nocsif_wifi_enabled) — the tile on/off           */
    bool wifi_link_live;          /* associated + has IP (nocsif_wifi_connected) — an accent, not on        */
    bool wifi_parked;             /* §4.6 Governor P1: intent ON but the STA is stopped to save power — the
                                   * tile reads ON ("idle"); a tap wakes it (nocsif_gov_wifi_wake)          */
} nocsif_radio_state_t;

/* Fill *out with the current radio state snapshot. Safe to call from the LVGL task. */
void nocsif_radio_state(nocsif_radio_state_t *out);

#ifdef __cplusplus
}
#endif
