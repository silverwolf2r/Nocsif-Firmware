/*
 * NocSif app — the three Signal Hunt omit-list screens: Omitted Devices (ble.omit), Omitted WiFi
 * (wifi.omit), Omitted Signals (lora.omit).
 *
 * List the persisted omit entries; tap one to un-hide it (it can be discovered again), or "Clear all".
 * Not timer-driven — the list changes only by user action, so rows are built on open and hidden on
 * removal (no clean+recreate-on-a-timer churn).
 *
 * UI apps framework pilot (ui_app.h): each screen's row table + status label used to be a file static in
 * ui.c (s_om / s_wom / s_lom, ~900 B of internal .bss held all the time). They are now per-open state in
 * PSRAM, allocated when the screen opens and freed when it is popped. The omit lists themselves live in
 * ble.c / wifi.c / lora.cpp (they filter scans in the background) and are untouched.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "i18n.h"
#include "ui_app.h"
#include "ui_nav.h"
#include "ui_theme.h"
#include "ble.h"
#include "wifi.h"
#include "lora.h"

/* ---- shared row/list builders (the three screens were line-for-line mirrors of each other) ---------- */

static void omit_scaffold_style(lv_obj_t *content)
{
    lv_obj_set_style_pad_hor(content, 26, 0);
    lv_obj_clear_flag(content, LV_OBJ_FLAG_SCROLL_ELASTIC | LV_OBJ_FLAG_SCROLL_MOMENTUM);
}

static lv_obj_t *omit_status_label(lv_obj_t *content, const char *text)
{
    lv_obj_t *l = lv_label_create(content);
    lv_obj_set_width(l, lv_pct(100));
    nocsif_label_font_scaled(l, &nocsif_mono_12);
    lv_obj_set_style_text_color(l, NOCSIF_STEEL, 0);
    lv_label_set_text(l, text);
    lv_obj_set_style_pad_bottom(l, 8, 0);
    return l;
}

static lv_obj_t *omit_list(lv_obj_t *content)
{
    lv_obj_t *list = lv_obj_create(content);
    lv_obj_remove_style_all(list);
    lv_obj_set_width(list, lv_pct(100));
    lv_obj_set_height(list, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(list, LV_FLEX_FLOW_COLUMN);
    lv_obj_clear_flag(list, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_pad_top(list, 6, 0);
    return list;
}

/* One tappable entry: name (mono 13, bone) over a meta line (mono 11, ash). The labels are not clickable
 * (LVGL labels default to non-clickable), so the tap lands on the row. */
static lv_obj_t *omit_row(lv_obj_t *list, const char *name, const char *meta, lv_event_cb_t cb, int idx)
{
    lv_obj_t *row = lv_obj_create(list);
    lv_obj_remove_style_all(row);
    lv_obj_set_width(row, lv_pct(100));
    lv_obj_set_height(row, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_ver(row, 8, 0);
    lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_style(row, &nocsif_style_row_press, LV_STATE_PRESSED);
    lv_obj_add_event_cb(row, cb, LV_EVENT_CLICKED, (void *)(intptr_t)idx);

    lv_obj_t *nm = lv_label_create(row);
    lv_label_set_long_mode(nm, LV_LABEL_LONG_DOT);
    lv_obj_set_width(nm, lv_pct(100));
    nocsif_label_font_scaled(nm, &nocsif_mono_13);
    lv_obj_set_style_text_color(nm, NOCSIF_BONE, 0);
    lv_label_set_text(nm, name);

    lv_obj_t *mt = lv_label_create(row);
    lv_obj_set_width(mt, lv_pct(100));
    nocsif_label_font_scaled(mt, &nocsif_mono_11);
    lv_obj_set_style_text_color(mt, NOCSIF_ASH, 0);
    lv_label_set_text(mt, meta);
    return row;
}

static void omit_status_count(lv_obj_t *status, int n)
{
    char b[32];
    snprintf(b, sizeof b, TR("%d hidden"), n);
    nocsif_app_label_set(status, b);
}

/* ==== Omitted Devices (ble.omit) ============================================================== */
typedef struct {
    struct { uint8_t addr[6]; uint8_t type; lv_obj_t *row; } rows[NOCSIF_BLE_OMIT_MAX];
    lv_obj_t *status;
} ble_omit_t;
static ble_omit_t *s_bo;   /* per-open state (PSRAM) — NULL while the screen is closed */

static void ble_omit_remove_cb(lv_event_t *e)
{
    int i = (int)(intptr_t)lv_event_get_user_data(e);
    if (!s_bo || i < 0 || i >= NOCSIF_BLE_OMIT_MAX || s_bo->rows[i].row == NULL) return;
    nocsif_ble_omit_remove(s_bo->rows[i].addr, s_bo->rows[i].type);
    lv_obj_add_flag(s_bo->rows[i].row, LV_OBJ_FLAG_HIDDEN);
    s_bo->rows[i].row = NULL;
    omit_status_count(s_bo->status, nocsif_ble_omit_count());
}

static void ble_omit_clear_cb(lv_event_t *e)
{
    (void)e;
    if (!s_bo) return;
    nocsif_ble_omit_clear();
    for (int i = 0; i < NOCSIF_BLE_OMIT_MAX; i++) {
        if (s_bo->rows[i].row) { lv_obj_add_flag(s_bo->rows[i].row, LV_OBJ_FLAG_HIDDEN); s_bo->rows[i].row = NULL; }
    }
    nocsif_app_label_set(s_bo->status, TR("0 hidden"));
}

static lv_obj_t *ble_omit_enter(void *arg)
{
    (void)arg;
    nocsif_ble_init();
    lv_obj_t *content;
    lv_obj_t *scr = nocsif_screen_scaffold(TR("Omitted Devices"), NULL, &content);
    omit_scaffold_style(content);

    int n = nocsif_ble_omit_count();
    { char b[48]; snprintf(b, sizeof b, TR("%d hidden " NOCSIF_DOT " tap to un-hide"), n);
      s_bo->status = omit_status_label(content, b); }

    if (n > 0) {
        lv_obj_t *clr = nocsif_app_action_row(content, TR("Clear all"), NOCSIF_GOLD, NULL, NULL, ble_omit_clear_cb, NULL);
        lv_obj_set_width(clr, lv_pct(100));
    }

    lv_obj_t *list = omit_list(content);
    for (int i = 0; i < n && i < NOCSIF_BLE_OMIT_MAX; i++) {
        nocsif_ble_omit_t o;
        if (!nocsif_ble_omit_get(i, &o)) continue;
        memcpy(s_bo->rows[i].addr, o.addr, 6);
        s_bo->rows[i].type = o.addr_type;
        char mac[40];
        snprintf(mac, sizeof mac, TR("%02X:%02X:%02X:%02X:%02X:%02X " NOCSIF_DOT " tap to remove"),
                 o.addr[5], o.addr[4], o.addr[3], o.addr[2], o.addr[1], o.addr[0]);
        s_bo->rows[i].row = omit_row(list, o.name[0] ? o.name : TR("(unnamed)"), mac, ble_omit_remove_cb, i);
    }

    if (n == 0) {
        nocsif_app_content_line(content,
                                TR("nothing hidden yet " NOCSIF_DOT " long-press a device in Signal Hunt to omit it"),
                                &nocsif_mono_11, NOCSIF_ASH, 6);
    }
    return scr;
}

const nocsif_app_desc_t nocsif_app_ble_omit = {
    .id = "ble.omit", .title = "Omitted Devices", .icon = NOCSIF_ICON_SYS,
    .enter = ble_omit_enter, .state_size = sizeof(ble_omit_t), .state = (void **)&s_bo,
};

/* ==== Omitted WiFi (wifi.omit) ================================================================= */
typedef struct {
    struct { uint8_t mac[6]; lv_obj_t *row; } rows[NOCSIF_WIFI_OMIT_MAX];
    lv_obj_t *status;
} wifi_omit_t;
static wifi_omit_t *s_wo;   /* per-open state (PSRAM) */

static void wifi_omit_remove_cb(lv_event_t *e)
{
    int i = (int)(intptr_t)lv_event_get_user_data(e);
    if (!s_wo || i < 0 || i >= NOCSIF_WIFI_OMIT_MAX || s_wo->rows[i].row == NULL) return;
    nocsif_wifi_omit_remove(s_wo->rows[i].mac);
    lv_obj_add_flag(s_wo->rows[i].row, LV_OBJ_FLAG_HIDDEN);
    s_wo->rows[i].row = NULL;
    omit_status_count(s_wo->status, nocsif_wifi_omit_count());
}

static void wifi_omit_clear_cb(lv_event_t *e)
{
    (void)e;
    if (!s_wo) return;
    nocsif_wifi_omit_clear();
    for (int i = 0; i < NOCSIF_WIFI_OMIT_MAX; i++) {
        if (s_wo->rows[i].row) { lv_obj_add_flag(s_wo->rows[i].row, LV_OBJ_FLAG_HIDDEN); s_wo->rows[i].row = NULL; }
    }
    nocsif_app_label_set(s_wo->status, TR("0 hidden"));
}

static lv_obj_t *wifi_omit_enter(void *arg)
{
    (void)arg;
    nocsif_wifi_init();
    lv_obj_t *content;
    lv_obj_t *scr = nocsif_screen_scaffold(TR("Omitted WiFi"), NULL, &content);
    omit_scaffold_style(content);

    int n = nocsif_wifi_omit_count();
    { char b[56]; snprintf(b, sizeof b, TR("%d hidden " NOCSIF_DOT " tap to un-hide " NOCSIF_DOT " (not on Join)"), n);
      s_wo->status = omit_status_label(content, b); }

    if (n > 0) {
        lv_obj_t *clr = nocsif_app_action_row(content, TR("Clear all"), NOCSIF_GOLD, NULL, NULL, wifi_omit_clear_cb, NULL);
        lv_obj_set_width(clr, lv_pct(100));
    }

    lv_obj_t *list = omit_list(content);
    for (int i = 0; i < n && i < NOCSIF_WIFI_OMIT_MAX; i++) {
        nocsif_wifi_omit_t o;
        if (!nocsif_wifi_omit_get(i, &o)) continue;
        memcpy(s_wo->rows[i].mac, o.mac, 6);
        char mac[40];
        snprintf(mac, sizeof mac, TR("%02X:%02X:%02X:%02X:%02X:%02X " NOCSIF_DOT " tap to remove"),
                 o.mac[0], o.mac[1], o.mac[2], o.mac[3], o.mac[4], o.mac[5]);
        s_wo->rows[i].row = omit_row(list, o.name[0] ? o.name : TR("(unnamed)"), mac, wifi_omit_remove_cb, i);
    }

    if (n == 0) {
        nocsif_app_content_line(content,
                                TR("nothing hidden yet " NOCSIF_DOT " long-press a signal in Signal Hunt to omit it"),
                                &nocsif_mono_11, NOCSIF_ASH, 6);
    }
    return scr;
}

const nocsif_app_desc_t nocsif_app_wifi_omit = {
    .id = "wifi.omit", .title = "Omitted WiFi", .icon = NOCSIF_ICON_SYS,
    .enter = wifi_omit_enter, .state_size = sizeof(wifi_omit_t), .state = (void **)&s_wo,
};

/* ==== Omitted Signals (lora.omit) ============================================================== *
 * (The LoRa menu row's "N hidden" tag getter, lora_omit_tag_str, stays in ui.c with the LoRa menu.) */
typedef struct {
    struct { float mhz; lv_obj_t *row; } rows[NOCSIF_LORA_OMIT_MAX];
    lv_obj_t *status;
} lora_omit_t;
static lora_omit_t *s_lo;   /* per-open state (PSRAM) */

static void lora_omit_remove_cb(lv_event_t *e)
{
    int i = (int)(intptr_t)lv_event_get_user_data(e);
    if (!s_lo || i < 0 || i >= NOCSIF_LORA_OMIT_MAX || s_lo->rows[i].row == NULL) return;
    nocsif_lora_omit_remove(s_lo->rows[i].mhz);
    lv_obj_add_flag(s_lo->rows[i].row, LV_OBJ_FLAG_HIDDEN);
    s_lo->rows[i].row = NULL;
    omit_status_count(s_lo->status, nocsif_lora_omit_count());
}

static void lora_omit_clear_cb(lv_event_t *e)
{
    (void)e;
    if (!s_lo) return;
    nocsif_lora_omit_clear();
    for (int i = 0; i < NOCSIF_LORA_OMIT_MAX; i++) {
        if (s_lo->rows[i].row) { lv_obj_add_flag(s_lo->rows[i].row, LV_OBJ_FLAG_HIDDEN); s_lo->rows[i].row = NULL; }
    }
    nocsif_app_label_set(s_lo->status, TR("0 hidden"));
}

static lv_obj_t *lora_omit_enter(void *arg)
{
    (void)arg;
    lv_obj_t *content;
    lv_obj_t *scr = nocsif_screen_scaffold(TR("Omitted Signals"), NULL, &content);
    omit_scaffold_style(content);

    int n = nocsif_lora_omit_count();
    { char b[56]; snprintf(b, sizeof b, TR("%d hidden " NOCSIF_DOT " tap to un-hide"), n);
      s_lo->status = omit_status_label(content, b); }

    if (n > 0) {
        lv_obj_t *clr = nocsif_app_action_row(content, TR("Clear all"), NOCSIF_GOLD, NULL, NULL, lora_omit_clear_cb, NULL);
        lv_obj_set_width(clr, lv_pct(100));
    }

    lv_obj_t *list = omit_list(content);
    for (int i = 0; i < n && i < NOCSIF_LORA_OMIT_MAX; i++) {
        nocsif_lora_omit_t o;
        if (!nocsif_lora_omit_get(i, &o)) continue;
        s_lo->rows[i].mhz = o.mhz;
        char nmb[28], sub[64];
        snprintf(nmb, sizeof nmb, TR("%.2f MHz"), (double)o.mhz);
        snprintf(sub, sizeof sub, TR("%s%s\xC2\xB1%.0f kHz " NOCSIF_DOT " tap to remove"),
                 o.note[0] ? o.note : "", o.note[0] ? " " NOCSIF_DOT " " : "", (double)(o.tol_mhz * 1000.0f));
        s_lo->rows[i].row = omit_row(list, nmb, sub, lora_omit_remove_cb, i);
    }

    if (n == 0)
        nocsif_app_content_line(content,
                                TR("nothing hidden yet " NOCSIF_DOT " long-press a LoRa signal in Signal Hunt to omit it"),
                                &nocsif_mono_11, NOCSIF_ASH, 6);
    return scr;
}

const nocsif_app_desc_t nocsif_app_lora_omit = {
    .id = "lora.omit", .title = "Omitted Signals", .icon = NOCSIF_ICON_SYS,
    .enter = lora_omit_enter, .state_size = sizeof(lora_omit_t), .state = (void **)&s_lo,
};
