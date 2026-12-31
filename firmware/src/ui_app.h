/*
 * NocSif — UI apps framework: per-screen state that lives only while the screen is open.
 *
 * WHY. On the ESP32-S3 every byte of static .bss/.data comes out of the main internal heap one for one,
 * and that heap is the contiguous internal-DMA pool the radios fight over (docs/RAM-BUDGET.md, the
 * coex_budget.ld guard). ui.c used to keep every screen's widget handles, row tables and scratch as file
 * statics, so ~17.5 KB of internal DRAM was held whether or not the screen was open. An APP moves that
 * state into ONE struct that is heap_caps_calloc()'d in PSRAM when the screen opens and freed when the
 * screen root is deleted. What stays in internal RAM per app is one pointer.
 *
 * HOW IT PLUGS IN. This is not a second registry. An app is a nocsif_app_desc_t defined in its own file
 * under src/apps/; ui.c's existing app registry (k_screens / s_apps, launch-by-id, menu rows, the
 * companion mirror, the shortcut picker) carries a pointer to it via APP_DESC(desc). ui.c's app_ensure()
 * opens it through nocsif_app_open() instead of calling a bare build fn; everything else (nav push/pop,
 * pinning, the "free on pop" rule, the live-label registry) is unchanged. A screen that is pushed
 * directly rather than launched by id (a detail panel, a per-item child) uses nocsif_app_open() itself
 * and pushes the root — the same lifecycle without a registry entry.
 *
 * LIFECYCLE (all on the LVGL task):
 *   open   — calloc(state_size) in PSRAM (zeroed), publish it in *desc->state, call enter(arg).
 *            enter() builds and returns the screen root. A NULL root frees the state again.
 *   live   — the app's callbacks/timers reach the state through its file-static pointer (*desc->state).
 *   close  — on the root's LV_EVENT_DELETE: exit(state) if set, then the state is freed and *desc->state
 *            is cleared. The framework's DELETE handler is added AFTER enter() returns, so any DELETE
 *            callback the app put on its own root runs first, with the state still valid.
 *
 *   ⛔ LVGL v9 sends LV_EVENT_DELETE to a parent BEFORE its children (lv_obj_tree.c obj_delete_core).
 *   So a DELETE callback on a CHILD object runs after the state is gone and sees *desc->state == NULL.
 *   Do child cleanup from the root (or from exit()), and guard every callback with `if (!S) return;`.
 *
 * WHAT MUST NOT MOVE INTO APP STATE (keep it a static, in internal RAM):
 *   - hot per-frame render state (the Home/peek carousel dials, ring, s_hd_*) — LVGL drawing from PSRAM
 *     measured ~13% fps cost;
 *   - anything touched from an ISR or while the flash cache is disabled;
 *   - anything another task or a background watcher reads while the screen is closed (alert logs,
 *     baselines a background tick uses, a running stopwatch, a worker's result buffer);
 *   - DMA targets (PSRAM is not internal-DMA capable).
 *
 * ONE INSTANCE. An app's state slot holds one instance. Opening an app whose previous instance is still
 * alive logs a warning and re-points the slot at the new state (the old screen then shares it, exactly as
 * it shared the statics before); each root still frees only its own state, and the slot is cleared only if
 * it still points at the state being freed.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct nocsif_app_desc {
    const char *id;          /* registry id ("ble.omit") — also the log tag for this app               */
    const char *title;       /* registry title (shortcut picker, companion mirror); NULL = untitled    */
    const char *icon;        /* NOCSIF_ICON_* (informational, like app_t.icon)                          */
    /* Build the screen and return its root (a scaffolded, transparent screen as before). The state is
     * already allocated, zeroed and published in *state when this runs. `arg` is whatever the opener
     * passed (NULL for a launch-by-id). Return NULL on failure: the state is freed again. */
    lv_obj_t *(*enter)(void *arg);
    /* Optional: called on the root's LV_EVENT_DELETE, before the state is freed — stop workers, delete
     * timers, release radios. `state` is THIS instance's state (NULL when state_size == 0). */
    void      (*exit)(void *state);
    size_t      state_size;  /* bytes of per-open state (0 = none)                                      */
    void      **state;       /* the app's file-static pointer the framework publishes the state in      */
    bool        pin;         /* keep the screen alive when popped (rare — owns long-lived timers)       */
} nocsif_app_desc_t;

/* Open an app: allocate + publish its state, call enter(arg), and bind the state's release to the root's
 * deletion. Returns the root (not yet pushed) or NULL (stub, PSRAM exhausted, or enter() failed).
 * LVGL task only. Registry apps are opened by ui.c's app_ensure; call this directly only for screens that
 * are pushed without a registry id. */
lv_obj_t *nocsif_app_open(const nocsif_app_desc_t *desc, void *arg);

/* ---- app kit: the shared ui.c widgets apps build with ------------------------------------------------ *
 * Thin exports of helpers that live in ui.c (so the ~40 screens still in ui.c keep calling them by their
 * old names). Add one here when a migrated app needs it — do not copy the helper into the app. */

/* Set a label's text only if it changed (any label write repaints under full_refresh). NULL-safe. */
void      nocsif_app_label_set(lv_obj_t *label, const char *text);

/* A short message over the screen for about two seconds. ui.c's nocsif_toast. */
void      nocsif_app_toast(const char *msg);

/* One full-width tappable action row: [name .......... accessory]. *out_acc (if non-NULL) receives the
 * accessory label. cb/ud = LV_EVENT_CLICKED handler (NULL = not clickable). ui.c's wifi_menu_row. */
lv_obj_t *nocsif_app_action_row(lv_obj_t *parent, const char *name, lv_color_t name_col,
                                const char *acc, lv_obj_t **out_acc, lv_event_cb_t cb, void *ud);

/* An inset, wrapped content line (text in `font`/`color`, pad_top above it). ui.c's nocsif_content_line. */
lv_obj_t *nocsif_app_content_line(lv_obj_t *content, const char *text,
                                  const lv_font_t *font, lv_color_t color, int pad_top);

/* A caption and a box with a value under it; a tap calls cb. *val_out receives the value's label. ui.c's lora_range_box. */
void      nocsif_app_field_box(lv_obj_t *parent, const char *title, lv_obj_t **val_out, lv_event_cb_t cb);

/* Open the one-field keyboard screen. `action` is its button ("Save"); that calls apply with the text and closes it. */
enum { NOCSIF_APP_KB_NUMBER, NOCSIF_APP_KB_NAME, NOCSIF_APP_KB_TEXT };
void      nocsif_app_edit_text(const char *title, const char *hint, const char *cur, int maxlen, int kb,
                               const char *action, void (*apply)(const char *text));

/* A label-only bottom-row control button (equal-width flex child; CLICKED -> cb). *lbl_out (if non-NULL)
 * receives its label. ui.c's hunt_ctrl_btn (also the BLE / WiFi / LoRa detail panels' buttons). */
lv_obj_t *nocsif_app_ctrl_btn(lv_obj_t *parent, const char *txt, lv_event_cb_t cb, lv_obj_t **lbl_out);

/* One pooled live-list row: [signal bars] name / meta, plus the identity of what it shows. Built once,
 * hidden, then filled in place by a tick (never re-created: the render-WDT lesson). Shared with ui.c. */
typedef struct {
    lv_obj_t *row;
    lv_obj_t *bar[4];
    lv_obj_t *name;   /* hero line (mono 16) */
    lv_obj_t *meta;   /* detail line (mono 12) */
    int8_t    bars;   /* cached active-bar count (-1 = force the first paint) */
    /* Identity captured on each fill so a tap can open a detail screen without re-deriving from the
     * (paged) table. Used by Clients + Probe Requests (#2); harmless for the other live-list users. */
    uint8_t   id_mac[6];    /* the device: station MAC / probe requester            */
    uint8_t   id_bssid[6];  /* a station's associated AP (Clients)                   */
    char      id_ssid[33];  /* station's AP SSID, or the probe's requested SSID      */
    char      id_vendor[12];
    uint8_t   id_channel;
    int8_t    id_rssi;
    uint16_t  id_count;     /* station frames / probe count                          */
    bool      id_shown;     /* this row currently displays an entry                  */
} live_row_t;

/* Build one pooled row shell under `parent` (created hidden). ui.c's wifi_live_pool_row. */
void nocsif_app_live_row(lv_obj_t *parent, live_row_t *r);
/* Set the row's signal bars from an RSSI (repaints only on a level change). ui.c's wifi_live_set_bars. */
void nocsif_app_live_row_bars(live_row_t *r, int8_t rssi);

#ifdef __cplusplus
}
#endif
