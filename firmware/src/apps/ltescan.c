/*
 * NocSif — LTE Mode (ltescan): the mode's options, the way into it, and the towers its last search found.
 *
 * A UI app (ui_app.h) of the normal boot. The mode (ltemode.h) is the same watch without Wi-Fi and Bluetooth: their radio
 * becomes a receiver for cell towers (2G to 5G), and Cyber > LTE Mode is the menu of its tools (apps/lte.c). "Enter LTE Mode" restarts the watch into it; any
 * restart is the way back. The towers stay in RTC RAM until the power is off, never in flash: they say where the watch was.
 *
 * Unlike the Cell-Band Monitor (SX1262, below 960 MHz, energy only) this decodes what a tower broadcasts to
 * everybody: its MIB and SIB1, so the network, tracking area and cell ID. Reach: about 1840 to 2780 MHz.
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#include "i18n.h"
#include "apps/apps.h"
#include "apps/lte_ui.h"
#include "ui_theme.h"
#define CELLSCAN_DOT NOCSIF_DOT
#include "cellscan_text.h"
#include "ltemode.h"
#include "ota.h"
#include "reliability.h"
#include "ui_nav.h"
#include "lvgl.h"

/* Per-open state (PSRAM, ui_app.h). */
typedef struct {
    lv_obj_t      *status;
    lte_opts_t     opts;
    lte_list_t     list;
    cellscan_box_t box;          /* what LTE Mode left, read once on open */
} ls_t;
static ls_t *s_ls;

const char *lte_mode_go(const nocsif_ltemode_plan_t *plan)
{
    const nocsif_ota_state_t st = nocsif_ota_state();
    if (st == NOCSIF_OTA_RUNNING || st == NOCSIF_OTA_SCANNING || nocsif_ota_web_busy()) return TR("the updater is busy " NOCSIF_DOT " try later");
    if (nocsif_reliability_safe_mode()) return TR("not in safe mode " NOCSIF_DOT " restart first");
    nocsif_ltemode_enter(plan);
    return TR("restarting");
}

static void ls_go_cb(lv_event_t *e)      /* a single tap: the status says that the watch restarts */
{
    (void)e;
    if (s_ls) nocsif_app_label_set(s_ls->status, lte_mode_go(&(nocsif_ltemode_plan_t){ .one_khz = lte_one_khz() }));
}

static void ls_tick(lv_timer_t *t) { (void)t; if (s_ls) lte_opts_tick(&s_ls->opts); }
static void ls_timer_deleted_cb(lv_event_t *e)
{
    lv_timer_t *t = lv_event_get_user_data(e);
    if (t) lv_timer_delete(t);
}

static void ls_row_cb(lv_event_t *e)
{
    const uint32_t i = (uint32_t)(intptr_t)lv_event_get_user_data(e);
    if (s_ls && i < s_ls->box.ncells) lte_tower_open(&s_ls->box.cells[i]);
}

static lv_obj_t *ltescan_enter(void *arg)
{
    (void)arg;
    lv_obj_t *content;
    lv_obj_t *scr = nocsif_screen_scaffold(TR("LTE Mode"), TR("cell towers and radio signals"), &content);
    if (!scr) return NULL;
    lv_obj_set_style_pad_hor(content, 26, 0);
    lv_obj_clear_flag(content, LV_OBJ_FLAG_SCROLL_ELASTIC | LV_OBJ_FLAG_SCROLL_MOMENTUM);

    const bool have = cellscan_box_read(&s_ls->box) && s_ls->box.kind != CELLSCAN_KIND_NONE;
    s_ls->status = lte_caption(content, have && s_ls->box.state == CELLSCAN_ST_RUNNING ? TR("a restart ended LTE Mode") : TR("the watch restarts for it"), NOCSIF_STEEL, 0, 0);
    nocsif_app_lora_pill(content, TR("Enter LTE Mode"), ls_go_cb);
    lte_caption(content, TR("options"), NOCSIF_GOLD, 14, 0);
    lte_opts_make(&s_ls->opts, content);
    lv_obj_add_event_cb(scr, ls_timer_deleted_cb, LV_EVENT_DELETE, lv_timer_create(ls_tick, 300, NULL));
    if (have) {
        char t[64];
        cellscan_summary(&s_ls->box, t, sizeof t);
        lte_caption(content, t, NOCSIF_GOLD, 14, 0);
        if (s_ls->box.ncells) lte_caption(content, TR("tap one to see more"), NOCSIF_ASH, 0, 0);
        lte_list_begin(&s_ls->list, content, ls_row_cb);
        lte_list_fill(&s_ls->list, &s_ls->box);
    }

    static const char *const what[] = {
        TRN("find towers: which cell networks (2G to 5G) are here, and how strong"),
        TRN("watch for changes: it learns which towers are usual here, and tells you when one is new, odd or gone"),
        TRN("signal hunt: an arrow to a tower you pick, or to a phone that is sending"),
        TRN("live radio: watch Wi-Fi, Bluetooth and phone signals move"),
    };
    for (size_t i = 0; i < sizeof what / sizeof what[0]; i++) lte_caption(content, TR(what[i]), NOCSIF_BONE, i ? 6 : 16, 0);
    nocsif_app_content_line(content,
        TR("WiFi and Bluetooth are off in LTE Mode, since it uses their radio. NFC, Sub-GHz, USB, GPS, Life, System and all your settings are the same. "
        "Leave LTE Mode, or any restart, brings everything back. "
        "The LTE receiver only listens and never sends. Calls and texts are encrypted: it can't read those."),
        &nocsif_mono_11, NOCSIF_ASH, 14);
    nocsif_app_content_line(content,
        TR("The towers it found are forgotten when the watch is switched off; what Watch for changes learned stays until you have it forgotten. "
        "Based on github.com/jonathanmuller/NoModem (AGPL-3.0)."),
        &nocsif_mono_11, NOCSIF_ASH, 8);
    return scr;
}

const nocsif_app_desc_t nocsif_app_ltescan = {
    .id = "ltescan", .title = "LTE Mode", .icon = NOCSIF_ICON_PHONE,
    .enter = ltescan_enter, .exit = NULL, .state_size = sizeof(ls_t), .state = (void **)&s_ls,
};
