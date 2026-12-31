/*
 * NocSif — Band Survey (lora.survey): the SX1262 fine RSSI sweep, max-hold spectrum and detected-signal list.
 *
 * A UI app (ui_app.h): the screen's widgets, spectrum bar cache, signal rows and drag state live in PSRAM
 * only while the screen is open. Moved from ui.c as-is (UI apps plan, Batch 2); ui.c keeps the shared
 * spectrum bar scale (nocsif_app_spectrum_bar_h), the signal detail panel and the range picker.
 */
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "i18n.h"
#include "apps/apps.h"
#include "ui.h"
#include "ui_theme.h"
#include "ui_nav.h"
#include "settings.h"
#include "lora.h"
#include "lvgl.h"
#include "esp_heap_caps.h"

/* ---- M9 LoRa Band Survey (lora.survey) -------------------------------------------- *
 * The deeper "see everything transmitting" view: the engine sweeps 52 contiguous 500 kHz bins across
 * 902–928 MHz (radio widened to BW500 for gap-free coverage) with per-bin max-hold + a hit counter,
 * a median noise floor, and a detected-signal list (contiguous bins that stick above the floor). This
 * screen paints a dense max-hold spectrum + the ranked signal list. Sees ANY transmitter's energy
 * regardless of modulation (it just can't decode non-LoRa/FSK content). Same read-snapshot / guarded-
 * bar-write discipline as the other radio spectrum screens. Auto-starts on enter, stops on exit; a Reset re-arms. */
#define BS_SIG_ROWS 6
/* Per-open state (PSRAM, allocated by nocsif_app_open while the screen is open — ui_app.h). */
typedef struct {
    lv_obj_t  *status;
    lv_obj_t  *scr;           /* screen root — top-of-stack guard so a pushed child (detail / carrier) owns the radio */
    lv_obj_t  *range_lbl;     /* "Range" row accessory — current survey window (tap → picker) */
    lv_obj_t  *scale[3];      /* freq-scale tick labels (lo / mid / hi) — track the window */
    lv_obj_t  *bars[NOCSIF_LORA_SURVEY_BINS];
    uint8_t    bar_h[NOCSIF_LORA_SURVEY_BINS];
    uint8_t    bar_state[NOCSIF_LORA_SURVEY_BINS];
    live_row_t rows[BS_SIG_ROWS];   /* the detected-signal rows (were a permanent PSRAM pool) */
    /* Press-hold-drag on the spectrum to pan the swept window (bs_drag_cb). While dragging, the range row +
     * freq scale preview the new window ("tick" live) and the tick's own label sync is suppressed; the radio
     * range is committed ONCE on release (each set_range re-arms the SX1262 + clears max-hold). */
    bool       dragging;
    int32_t    drag_x0;
    float      drag_base_lo, drag_base_hi;   /* window at press start */
    float      drag_lo, drag_hi;             /* live preview window */
} bs_t;
static bs_t *s_bs;

/* Long-press a Band-Survey signal row → open its detail panel (short-tap still hunts it directly). */
static void lora_survey_detail_cb(lv_event_t *e)
{
    int i = (int)(intptr_t)lv_event_get_user_data(e);
    nocsif_lora_survey_t s;
    if (!nocsif_lora_survey_snapshot(&s)) return;
    if (i < 0 || i >= s.nsig) return;
    float mhz = nocsif_lora_survey_freq_mhz(s.sig[i].bin);
    if (mhz > 0.0f) nocsif_app_lora_devinfo_open(mhz, false);
}

static void lora_survey_reset_cb(lv_event_t *e) { (void)e; nocsif_lora_survey_reset(); }

/* Tap a detected signal → direction-find it: hand its frequency to Signal Hunt (LoRa energy mode). */
static void lora_survey_hunt_cb(lv_event_t *e)
{
    int i = (int)(intptr_t)lv_event_get_user_data(e);
    nocsif_lora_survey_t s;
    if (!nocsif_lora_survey_snapshot(&s)) return;
    if (i < 0 || i >= s.nsig) return;
    float mhz = nocsif_lora_survey_freq_mhz(s.sig[i].bin);
    if (mhz <= 0.0f) return;
    lv_obj_t *scr = nocsif_hunt_open_lora(mhz);   /* enters the LoRa hunt on this freq */
    if (scr) nocsif_nav_push(scr);
}

static void lora_survey_tick(lv_timer_t *t)
{
    (void)t;
    if (!s_bs || s_bs->status == NULL) return;

    /* A Signal Hunt (or Signal Blast) launched from here takes the radio and stops the survey; when we're
     * back on this screen with the radio free again, resume surveying. Only re-arm while Band Survey is the
     * TOP screen — a pushed child (signal detail, Signal Blast, range picker) owns the radio, so re-arming
     * under it would clobber it (e.g. it was stopping a running carrier ~500 ms after Start). Idempotent.
     * Re-arm through nocsif_lora_init(): a closing Signal Hunt tears the whole worker down (nocsif_lora_deinit
     * frees the task + its command queue), and set_survey is only a post to that queue, so on its own it was a
     * silent no-op and the survey froze (sweep count stuck, Range / drag / Reset ignored). init returns at once
     * while the worker exists; otherwise it re-creates only the task + queue (both in PSRAM, nothing from the
     * internal-DMA pool) and the radio comes up lazily on this first command, as on entering the screen. */
    if (nocsif_nav_top() == s_bs->scr &&
        !nocsif_lora_surveying() && !nocsif_lora_hunting() && !nocsif_lora_carrier_active() &&
        nocsif_lora_init() == ESP_OK)
        nocsif_lora_set_survey(true);

    /* Keep the Range row + freq scale in sync with the configured window (it may have just changed via
     * the range picker, which returns here without rebuilding the screen). Skipped while a drag is previewing
     * a new window (bs_drag_cb owns the labels then, until it commits on release). */
    if (!s_bs->dragging) {
        float win_lo = nocsif_lora_survey_lo_mhz(), win_hi = nocsif_lora_survey_hi_mhz();
        if (s_bs->range_lbl) {
            char rb[40]; snprintf(rb, sizeof rb, TR("%.0f\xE2\x80\x93%.0f MHz"), (double)win_lo, (double)win_hi);
            if (strcmp(lv_label_get_text(s_bs->range_lbl), rb) != 0) lv_label_set_text(s_bs->range_lbl, rb);
        }
        float st[3] = { win_lo, (win_lo + win_hi) / 2.0f, win_hi };
        for (int i = 0; i < 3; i++) if (s_bs->scale[i]) {
            char tb[12]; snprintf(tb, sizeof tb, "%.0f", (double)st[i]);
            if (strcmp(lv_label_get_text(s_bs->scale[i]), tb) != 0) lv_label_set_text(s_bs->scale[i], tb);
        }
    }

    nocsif_lora_survey_t s;
    bool have = nocsif_lora_survey_snapshot(&s);
    char buf[96];

    if (have) snprintf(buf, sizeof buf, TR("%lu sweeps " NOCSIF_DOT " floor %d dBm " NOCSIF_DOT " %d signal%s"),
                       (unsigned long)s.sweeps, s.floor, s.nsig, s.nsig == 1 ? "" : "s");
    else      snprintf(buf, sizeof buf, TR("surveying the band\xE2\x80\xA6"));
    if (strcmp(lv_label_get_text(s_bs->status), buf) != 0) lv_label_set_text(s_bs->status, buf);

    /* Max-hold spectrum: bar height = peak (the envelope of energy ever seen); colour marks live
     * activity — violet where the current sweep is active, steel for the resting max-hold envelope.
     * (The reliable "what's really there" is the hit-filtered signal list below; max-hold of noise
     * drifts up over time, so it is NOT used to colour "detected" here.) */
    int thr = have ? s.floor + 10 : -110;
    for (int i = 0; i < NOCSIF_LORA_SURVEY_BINS; i++) {
        lv_obj_t *b = s_bs->bars[i];
        if (!b) continue;
        int pk = have ? s.peak[i] : -120;
        int cu = have ? s.cur[i]  : -120;
        int h = nocsif_app_spectrum_bar_h(pk);
        uint8_t st = (have && cu > thr) ? 1 : 0;
        if ((uint8_t)h != s_bs->bar_h[i]) {
            s_bs->bar_h[i] = (uint8_t)h;
            lv_obj_set_height(b, h);
        }
        if (st != s_bs->bar_state[i]) {
            s_bs->bar_state[i] = st;
            lv_obj_set_style_bg_color(b, st == 1 ? NOCSIF_VIOLET : NOCSIF_STEEL, 0);
        }
    }

    /* Detected-signals list (strongest first): freq hero, peak/width/hits meta, strength bars. */
    int n = have ? s.nsig : 0;
    if (n > BS_SIG_ROWS) n = BS_SIG_ROWS;
    for (int i = 0; i < BS_SIG_ROWS; i++) {
        live_row_t *r = &s_bs->rows[i];
        if (r->row == NULL) continue;
        if (i < n) {
            lv_obj_clear_flag(r->row, LV_OBJ_FLAG_HIDDEN);
            char name[24];
            snprintf(name, sizeof name, TR("%.2f MHz"), (double)nocsif_lora_survey_freq_mhz(s.sig[i].bin));
            if (strcmp(lv_label_get_text(r->name), name) != 0) lv_label_set_text(r->name, name);
            char meta[72];
            double wide = s.sig[i].span_bins * 0.5;
            snprintf(meta, sizeof meta, TR("%d dBm " NOCSIF_DOT " %.1f MHz " NOCSIF_DOT " %lu hits"),
                     s.sig[i].peak_rssi, wide, (unsigned long)s.sig[i].hits);
            if (strcmp(lv_label_get_text(r->meta), meta) != 0) lv_label_set_text(r->meta, meta);
            nocsif_app_live_row_bars(r, (int8_t)s.sig[i].peak_rssi);
        } else {
            lv_obj_add_flag(r->row, LV_OBJ_FLAG_HIDDEN);
        }
    }
}

static void lora_survey_deleted_cb(lv_event_t *e)
{
    lv_timer_t *timer = (lv_timer_t *)lv_event_get_user_data(e);
    if (timer) lv_timer_delete(timer);
    nocsif_lora_set_survey(false);   /* stop the survey + restore BW125 when leaving the screen */
    if (!s_bs) return;               /* (the state itself is freed right after this handler) */
    s_bs->status = NULL;
    s_bs->scr = NULL;
    s_bs->range_lbl = NULL;
    for (int i = 0; i < 3; i++) s_bs->scale[i] = NULL;
    for (int i = 0; i < NOCSIF_LORA_SURVEY_BINS; i++) s_bs->bars[i] = NULL;
    for (int i = 0; i < BS_SIG_ROWS; i++) s_bs->rows[i].row = NULL;
}

/* Press-and-hold the spectrum, then drag left / right to pan the swept frequency window. The band "lifts"
 * (magnifies + a faint violet wash) on press; the range row + freq scale tick live during the drag; the new
 * window is committed once on release (set_range re-arms the radio + wipes max-hold, so never per-frame). The
 * commit is guarded on Band Survey still being the top screen ([[gotcha]]: re-arming under a pushed child
 * clobbers it). Content follows the finger (drag right → lower frequencies); flip the d_mhz sign to reverse. */
static void bs_drag_cb(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    lv_obj_t *box = lv_event_get_current_target(e);
    lv_indev_t *indev = lv_indev_active();
    if (!indev || !box || !s_bs) return;
    lv_point_t p; lv_indev_get_point(indev, &p);

    if (code == LV_EVENT_PRESSED) {
        s_bs->drag_base_lo = nocsif_lora_survey_lo_mhz();
        s_bs->drag_base_hi = nocsif_lora_survey_hi_mhz();
        s_bs->drag_lo = s_bs->drag_base_lo; s_bs->drag_hi = s_bs->drag_base_hi;
        s_bs->drag_x0 = p.x;
        s_bs->dragging = true;
        lv_obj_set_style_transform_pivot_x(box, lv_pct(50), 0);   /* lift + magnify the band */
        lv_obj_set_style_transform_pivot_y(box, lv_pct(50), 0);
        lv_obj_set_style_transform_scale(box, 288, 0);            /* ~1.12x */
        lv_obj_set_style_radius(box, 6, 0);
        lv_obj_set_style_bg_color(box, NOCSIF_VIOLET, 0);
        lv_obj_set_style_bg_opa(box, LV_OPA_20, 0);
    } else if (code == LV_EVENT_PRESSING) {
        lv_area_t a; lv_obj_get_coords(box, &a);
        int w = lv_area_get_width(&a); if (w < 1) w = 1;
        float span  = s_bs->drag_base_hi - s_bs->drag_base_lo;
        float d_mhz = -(float)(p.x - s_bs->drag_x0) / (float)w * span;   /* content follows the finger */
        float lo = s_bs->drag_base_lo + d_mhz, hi = s_bs->drag_base_hi + d_mhz;
        if (lo < NOCSIF_LORA_RANGE_MIN_MHZ) { lo = NOCSIF_LORA_RANGE_MIN_MHZ; hi = lo + span; }
        if (hi > NOCSIF_LORA_RANGE_MAX_MHZ) { hi = NOCSIF_LORA_RANGE_MAX_MHZ; lo = hi - span; }
        s_bs->drag_lo = lo; s_bs->drag_hi = hi;
        if (s_bs->range_lbl) { char rb[40]; snprintf(rb, sizeof rb, TR("%.1f\xE2\x80\x93%.1f MHz"), (double)lo, (double)hi);
                              lv_label_set_text(s_bs->range_lbl, rb); }
        float st[3] = { lo, (lo + hi) / 2.0f, hi };
        for (int i = 0; i < 3; i++) if (s_bs->scale[i]) {
            char tb[12]; snprintf(tb, sizeof tb, "%.1f", (double)st[i]);
            lv_label_set_text(s_bs->scale[i], tb);
        }
    } else if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
        lv_obj_set_style_transform_scale(box, 256, 0);           /* drop the lift */
        lv_obj_set_style_bg_opa(box, LV_OPA_TRANSP, 0);
        bool changed = fabsf(s_bs->drag_lo - s_bs->drag_base_lo) > 0.05f;
        s_bs->dragging = false;
        if (changed && nocsif_nav_top() == s_bs->scr)
            nocsif_lora_survey_set_range(s_bs->drag_lo, s_bs->drag_hi);
    }
}

static lv_obj_t *survey_enter(void *arg)
{
    (void)arg;
    nocsif_lora_init();   /* lazy: create the worker on first entry */

    lv_obj_t *content;
    lv_obj_t *scr = nocsif_screen_scaffold(
        TR("Band Survey"), TR("sx1262 " NOCSIF_DOT " 902\xE2\x80\x93""928 MHz " NOCSIF_DOT " 500 kHz bins"), &content);
    s_bs->scr = scr;                  /* top-of-stack guard reference for the tick */
    lv_obj_set_style_pad_hor(content, 26, 0);
    lv_obj_clear_flag(content, LV_OBJ_FLAG_SCROLL_ELASTIC | LV_OBJ_FLAG_SCROLL_MOMENTUM);

    s_bs->status = lv_label_create(content);
    lv_obj_add_style(s_bs->status, &nocsif_style_font_caption, 0);
    lv_obj_set_style_text_color(s_bs->status, NOCSIF_STEEL, 0);
    lv_label_set_text(s_bs->status, TR("starting\xE2\x80\xA6"));
    lv_obj_set_style_pad_bottom(s_bs->status, 6, 0);

    /* Range row — the current survey window; tap to change band / zoom (presets + custom center/span). */
    { char rb[40]; snprintf(rb, sizeof rb, TR("%.0f\xE2\x80\x93%.0f MHz"),
                            (double)nocsif_lora_survey_lo_mhz(), (double)nocsif_lora_survey_hi_mhz());
      lv_obj_t *rr = nocsif_app_action_row(content, TR("Range"), NOCSIF_VIOLET, rb, &s_bs->range_lbl, nocsif_app_lora_range_open_cb, NULL);
      lv_obj_set_width(rr, lv_pct(100));
      lv_obj_set_style_pad_bottom(rr, 6, 0); }

    /* Dense max-hold spectrum: 52 thin bars (updated in place by the tick). */
    lv_obj_t *box = lv_obj_create(content);
    lv_obj_remove_style_all(box);
    lv_obj_set_width(box, lv_pct(100));
    lv_obj_set_height(box, 60);
    lv_obj_set_flex_flow(box, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(box, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_END);
    lv_obj_clear_flag(box, LV_OBJ_FLAG_SCROLLABLE);
    for (int i = 0; i < NOCSIF_LORA_SURVEY_BINS; i++) {
        lv_obj_t *b = lv_obj_create(box);
        lv_obj_remove_style_all(b);
        lv_obj_set_size(b, 5, 4);
        lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
        lv_obj_set_style_bg_color(b, NOCSIF_STEEL, 0);
        /* Not clickable (lv_obj_create's default is): a press that lands on a bar must hit-test through to the
         * drag box below, or the hold-drag retune only worked from the empty strip above the bars. */
        lv_obj_remove_flag(b, LV_OBJ_FLAG_CLICKABLE);
        s_bs->bars[i] = b;
        s_bs->bar_h[i] = 4;
        s_bs->bar_state[i] = 0;
    }
    /* Press-hold-drag the spectrum to pan the swept window (bs_drag_cb). Clickable + press-locked so the drag
     * sticks to the band; no gesture bubble so a horizontal drag retunes instead of swiping back. */
    lv_obj_add_flag(box, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(box, LV_OBJ_FLAG_PRESS_LOCK);
    lv_obj_remove_flag(box, LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_add_event_cb(box, bs_drag_cb, LV_EVENT_PRESSED,    NULL);
    lv_obj_add_event_cb(box, bs_drag_cb, LV_EVENT_PRESSING,   NULL);
    lv_obj_add_event_cb(box, bs_drag_cb, LV_EVENT_RELEASED,   NULL);
    lv_obj_add_event_cb(box, bs_drag_cb, LV_EVENT_PRESS_LOST, NULL);

    /* Frequency scale (band edges + centre). */
    lv_obj_t *scale = lv_obj_create(content);
    lv_obj_remove_style_all(scale);
    lv_obj_set_width(scale, lv_pct(100));
    lv_obj_set_height(scale, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(scale, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(scale, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_clear_flag(scale, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_pad_top(scale, 3, 0);
    float sc_lo = nocsif_lora_survey_lo_mhz(), sc_hi = nocsif_lora_survey_hi_mhz();
    float sc_ticks[3] = { sc_lo, (sc_lo + sc_hi) / 2.0f, sc_hi };
    for (int i = 0; i < 3; i++) {
        lv_obj_t *l = lv_label_create(scale);
        char tb[12]; snprintf(tb, sizeof tb, "%.0f", (double)sc_ticks[i]);
        lv_label_set_text(l, tb);
        s_bs->scale[i] = l;
        lv_obj_add_style(l, &nocsif_style_font_caption, 0);
        lv_obj_set_style_text_color(l, NOCSIF_ASH, 0);
    }

    lv_obj_t *drag_hint = lv_label_create(content);   /* discoverability: the band pans on a hold-drag */
    lv_label_set_text(drag_hint, TR("hold + drag the band to retune"));
    lv_obj_add_style(drag_hint, &nocsif_style_font_caption, 0);
    lv_obj_set_style_text_color(drag_hint, NOCSIF_ASH, 0);
    lv_obj_set_style_pad_top(drag_hint, 4, 0);

    lv_obj_t *cap = lv_label_create(content);
    lv_label_set_text(cap, TR("detected signals " NOCSIF_DOT " tap to hunt"));
    lv_obj_add_style(cap, &nocsif_style_font_caption, 0);
    lv_obj_set_style_text_color(cap, NOCSIF_STEEL, 0);
    lv_obj_set_style_pad_top(cap, 12, 0);

    lv_obj_t *list = lv_obj_create(content);
    lv_obj_remove_style_all(list);
    lv_obj_set_width(list, lv_pct(100));
    lv_obj_set_height(list, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(list, LV_FLEX_FLOW_COLUMN);
    lv_obj_clear_flag(list, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_pad_top(list, 6, 0);
    for (int i = 0; i < BS_SIG_ROWS; i++) {
        nocsif_app_live_row(list, &s_bs->rows[i]);
        lv_obj_add_flag(s_bs->rows[i].row, LV_OBJ_FLAG_CLICKABLE);   /* tap a signal to hunt it */
        lv_obj_add_style(s_bs->rows[i].row, &nocsif_style_row_press, LV_STATE_PRESSED);
        /* SHORT_CLICKED hunts it directly; a LONG_PRESS opens the identify/omit detail panel (the release
         * after a long press does NOT also fire SHORT_CLICKED, so the two gestures don't collide). */
        lv_obj_add_event_cb(s_bs->rows[i].row, lora_survey_hunt_cb, LV_EVENT_SHORT_CLICKED, (void *)(intptr_t)i);
        lv_obj_add_event_cb(s_bs->rows[i].row, lora_survey_detail_cb, LV_EVENT_LONG_PRESSED, (void *)(intptr_t)i);
    }

    nocsif_app_lora_pill(content, TR("Reset survey"), lora_survey_reset_cb);

    nocsif_lora_set_survey(true);   /* auto-start; stopped on exit */

    lv_timer_t *timer = lv_timer_create(lora_survey_tick, 500, NULL);
    lv_obj_add_event_cb(scr, lora_survey_deleted_cb, LV_EVENT_DELETE, timer);
    lora_survey_tick(timer);
    return scr;
}

/* ---- app descriptor + the one query ui.c needs ------------------------------------------------------ */
const nocsif_app_desc_t nocsif_app_lora_survey = {
    .id = "lora.survey", .title = "Band Survey", .icon = NOCSIF_ICON_MON,
    .enter = survey_enter, .exit = NULL, .state_size = sizeof(bs_t), .state = (void **)&s_bs,
};

/* Band Survey is the top screen (the background LoRa watches stand down: ui.c lora_fg_owns_radio). */
bool nocsif_band_survey_fg(void) { return s_bs && s_bs->scr && nocsif_nav_top() == s_bs->scr; }
