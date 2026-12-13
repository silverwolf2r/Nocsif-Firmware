/*
 * NocSif — the app descriptors that live in src/apps/ (UI apps framework, ui_app.h).
 *
 * ui.c's registry (k_screens) lists each one with APP_DESC(...) in the slot its old build fn had, so menu
 * order, the shortcut picker and the companion mirror are unchanged. Add a line here per migrated app.
 */
#pragma once

#include "ui_app.h"
#include "ble.h"   /* nocsif_ble_dev_t (Signal Hunt kit below) */

/* apps/omit.c — Signal Hunt omit lists */
extern const nocsif_app_desc_t nocsif_app_ble_omit;      /* ble.omit   — Omitted Devices */
extern const nocsif_app_desc_t nocsif_app_wifi_omit;     /* wifi.omit  — Omitted WiFi    */
extern const nocsif_app_desc_t nocsif_app_lora_omit;     /* lora.omit  — Omitted Signals */

/* apps/tuner.c — mic pitch tuners */
extern const nocsif_app_desc_t nocsif_app_tuner;         /* tuner      — instrument picker -> tuner */
extern const nocsif_app_desc_t nocsif_app_piano_tuner;   /* pianotuner — chromatic tuner            */

/* apps/hunt.c — Signal Hunt (BLE / WiFi / LoRa pointing) */
extern const nocsif_app_desc_t nocsif_app_hunt;          /* hunt       — Signal Hunt                */

/* Open Signal Hunt pre-aimed (the root is returned, not pushed; NULL if PSRAM is exhausted). */
lv_obj_t *nocsif_hunt_open_wifi_ap(const uint8_t bssid[6], const char *name, uint8_t channel);  /* Live Networks */
lv_obj_t *nocsif_hunt_open_lora(float mhz);              /* Band Survey / a LoRa detail panel */
/* Hand-offs from the detail panels the hunt opens (and from alerts, for BLE). Safe while it is closed. */
bool nocsif_hunt_is_open(void);
void nocsif_hunt_pin_ble(const uint8_t addr[6], uint8_t addr_type);   /* + nocsif_ble_hunt_set_target */
void nocsif_hunt_pin_wifi(uint8_t kind, int idx);        /* a WiFi detail's Hunt (the hunt is beneath it) */
void nocsif_hunt_repin_lora(float mhz);                  /* a LoRa detail's Hunt (the hunt is beneath it) */
/* Radio arbitration for the background watchers (false while closed). */
bool nocsif_hunt_wifi_hold(void);   /* hunting on WiFi: the background BLE detector scan stands down */
bool nocsif_hunt_lora_fg(void);     /* hunting on LoRa with the hunt on top: the LoRa watches stand down */

/* apps/lora_survey.c — Band Survey (SX1262 fine sweep + detected signals) */
extern const nocsif_app_desc_t nocsif_app_lora_survey;   /* lora.survey  — Band Survey       */
bool nocsif_band_survey_fg(void);   /* Band Survey is the top screen: the LoRa watches stand down */

/* apps/cellmon.c — Cell-Band Monitor + steadiness probe. The per-window learned baseline is a static model
 * there (not app state): ui.c's background cell watch reads it with the screen closed. */
extern const nocsif_app_desc_t nocsif_app_cellmon;       /* lora.cellmon — Cell-Band Monitor */
#define NOCSIF_CM_ANOM_DB 8          /* dB over the learned baseline (and the floor) that flags a bin */
int  nocsif_cellmon_band(float *lo, float *hi);   /* the chosen cellular window: index + edges (MHz) */
bool nocsif_cellmon_baseline(int idx);            /* make idx's baseline resident; true if one is learned */
int  nocsif_cellmon_base_dbm(int bin);            /* the resident baseline level of a bin (dBm) */
bool nocsif_cellmon_fg(void);       /* the monitor or its probe is the top screen: the LoRa watches stand down */

/* ui.c screens + rows Signal Hunt opens / fills (app kit, radio-specific) */
/* Which passive WiFi table a target lives in (a WiFi detail panel's `kind`; Signal Hunt's WiFi pin). */
typedef enum { WH_AP = 0, WH_STA = 1, WH_PROBE = 2 } wh_kind_t;
void nocsif_app_ble_row_fill(live_row_t *r, const nocsif_ble_dev_t *d);                     /* ble_dev_row_fill */
void nocsif_app_ble_devinfo_open(const uint8_t addr[6], uint8_t addr_type, const char *name);   /* BLE detail */
void nocsif_app_wifi_devinfo_open(uint8_t kind, const uint8_t mac[6], const char *name);       /* WiFi detail */
void nocsif_app_lora_devinfo_open(float mhz, bool from_hunt);                                 /* LoRa detail */
void nocsif_app_lora_range_open_cb(lv_event_t *e);       /* LoRa survey-window picker (an event cb) */
lv_obj_t *nocsif_app_lora_pill(lv_obj_t *parent, const char *label, lv_event_cb_t cb);   /* lora_pill: full-width action pill */
int  nocsif_app_spectrum_bar_h(int rssi);               /* RSSI -> spectrum bar height (Band Survey / Cell-Band) */
void nocsif_app_open_cell_alert_cfg(lv_event_t *e);     /* "Alert settings" for the Cell-Band alert type */
