/*
 * ltemode.h — LTE Mode (NocSif): the ESP32-S3's own radio as a receiver for cell towers, 2G to 5G (components/nomodem). docs/design/lte-mode.md.
 *
 * A boot of its own, like Travel Router mode, but never a saved one: the request lies in RTC RAM and one boot uses it up. In it
 * the Wi-Fi / Bluetooth radio and the memory of both belong to the receiver; Cyber > LTE Mode holds the LTE tools, everything else is
 * NocSif as always, with the same settings. ANY restart (leaving, a crash, a hang, RST, a dead battery) is a normal NocSif again.
 * It only listens: nothing that could send on this radio is linked for it (tools/check_receive_only.py).
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "cellscan_box.h"

#ifdef __cplusplus
extern "C" {
#endif

/* This boot is LTE Mode's. From the first line of app_main() on, any task. */
bool nocsif_ltemode_active(void);

/* Wi-Fi and Bluetooth must not start in this boot: safe mode, or LTE Mode. */
bool nocsif_radios_off(void);

/* main.c, before anything starts the radio. Every boot: puts the receiver's oscillator back to normal if LTE Mode left it divided.
 * Below 2210 MHz it runs behind a 5/6 divider (nomodem's rx_lo.h), and that analog setting outlives a restart and a reset
 * over USB. The Wi-Fi / Bluetooth driver does not know it: it would listen a sixth too low, hear nothing, and save a
 * calibration measured that way. */
void nocsif_ltemode_radio_back(void);

/* main.c, where the other boots give Bluetooth its memory: starts the receiver. No-op outside the mode. */
void nocsif_ltemode_start(void);

/* main.c, once the SD card and the bus it shares with the LoRa chip are up (or there is no card). */
void nocsif_ltemode_bus_up(void);

/* What the mode is to begin with. Chosen before the restart into it and kept over that one restart only (RTC RAM). */
typedef struct {
    int32_t         one_khz;    /* towers: search only here; 0 = everywhere */
    bool            hunt;       /* Signal Hunt, the first time it is opened, hunts this one: */
    cellscan_cell_t cell;
} nocsif_ltemode_plan_t;

/* Restart into the mode (plan NULL: nothing special) / back to normal NocSif. LVGL task. Does not return. */
void nocsif_ltemode_enter(const nocsif_ltemode_plan_t *plan);
void nocsif_ltemode_leave(void);

/* This boot's plan; all zero without one. */
const nocsif_ltemode_plan_t *nocsif_ltemode_plan(void);

/* The crystal's error as measured on a tower; false: not yet. In every boot. */
bool nocsif_ltemode_xtal(int32_t *ppb);
void nocsif_ltemode_forget_xtal(void);       /* outside the mode; in it: nomodem_forget_xtal() */

/* A tower search runs: its 3G part has some memory that is given back after it. */
bool nocsif_ltemode_searching(void);

/* The app id has nothing to work with in the mode: it needs Wi-Fi or Bluetooth. false outside of it. */
bool nocsif_ltemode_app_paused(const char *app_id);

#ifdef __cplusplus
}
#endif
