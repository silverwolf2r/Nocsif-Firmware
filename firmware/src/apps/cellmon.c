/*
 * NocSif — Cell-Band Monitor (lora.cellmon): low-band cellular occupancy / anomaly scoring + the steadiness probe.
 *
 * A UI app (ui_app.h): the screen's widgets, spectrum bar cache, smoothed levels, candidate rows and the
 * probe child's widgets live in PSRAM only while the screen is open. Moved from ui.c as-is (UI apps plan,
 * Batch 2). The per-window LEARNED BASELINE (s_cm_base*) stays static: ui.c's background cell watch reads it
 * with the screen closed (nocsif_cellmon_band / _baseline / _base_dbm at the end of this file).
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

/* ==== Cell-Band Monitor (lora.cellmon) — Tier 1 occupancy/anomaly + Tier 2 steadiness probe ======= *
 * Reuses the SX1262 band-survey engine, pointed at cellular DOWNLINK windows that fall inside the radio's
 * 150–960 MHz range, and layers a LEARNED per-window baseline + anomaly flagging on top (Tier 1). Tapping a
 * flagged channel runs a carrier-steadiness probe (Tier 2, lora cellprobe) that classifies it as steady
 * (beacon-like) / bursty / quiet.
 *
 * HONEST SCOPE — the UI must never overstate this: the SX1262 cannot demodulate GSM/LTE/5G (no raw bits, no
 * IQ, one narrow channel at a time), so this reads identity-free RF ENERGY only. A baseline anomaly or a
 * STEADY verdict is CONSISTENT WITH a cell-site simulator but is NEVER a confirmation — a legitimate tower,
 * a new small cell, or a reflection reads the same. This is anomaly scoring, not detection. The board's
 * front-end is matched for 915 MHz, so the 900/850 windows read best and the lower bands read attenuated. */
typedef struct { const char *name; float lo, hi; } cm_band_t;
static const cm_band_t k_cm_bands[] = {
    { TRN("900 DL 925\xE2\x80\x93""960"),  925.0f, 960.0f },  /* GSM-900/E-GSM + LTE B8 / 5G n8 — best read (near 915) */
    { TRN("850 DL 869\xE2\x80\x93""894"),  869.0f, 894.0f },  /* GSM-850 + LTE B5 / B26 / n5 */
    { TRN("800 DL 791\xE2\x80\x93""821"),  791.0f, 821.0f },  /* LTE B20 / n20 */
    { TRN("700 DL 758\xE2\x80\x93""803"),  758.0f, 803.0f },  /* LTE B28 / n28 (+ B12/B17 edge) */
    { TRN("700 DL 729\xE2\x80\x93""768"),  729.0f, 768.0f },  /* LTE B12 / B13 / B14 / B17 */
    { TRN("600 DL 617\xE2\x80\x93""652"),  617.0f, 652.0f },  /* LTE B71 / n71 */
};
#define CM_NBANDS   ((int)(sizeof k_cm_bands / sizeof k_cm_bands[0]))
#define CM_SIG_ROWS 6            /* anomaly/carrier list rows */
#define CM_ANOM_DB  NOCSIF_CM_ANOM_DB   /* a bin this many dB over its learned baseline (and over the floor) is flagged (apps.h: ui.c's watch shares it) */
#define CM_PROBE_MS 1500u        /* steadiness-probe dwell */

/* the candidate rows the tick surfaced (frequency order — stable slots), so a row tap knows which frequency to probe */
typedef struct { int bin; int cur; int excess; bool anom; } cm_cand_t;

/* Per-open state (PSRAM, allocated by nocsif_app_open while the screen is open — ui_app.h). The steadiness
 * probe is a child pushed above the monitor, so its widgets live here too (the monitor root outlives it). */
typedef struct {
    lv_obj_t  *scr;
    lv_obj_t  *status, *band_lbl, *base_lbl, *watch_lbl;
    lv_obj_t  *bars[NOCSIF_LORA_SURVEY_BINS];
    uint8_t    bar_h[NOCSIF_LORA_SURVEY_BINS];
    uint8_t    bar_state[NOCSIF_LORA_SURVEY_BINS];
    lv_obj_t  *scale[3];
    live_row_t rows[CM_SIG_ROWS];   /* the carrier rows (were a permanent PSRAM pool) */
    /* Per-bin smoothed RSSI (EMA of the raw sweep). The raw per-sweep value is jumpy — especially in weak
     * service, where carriers hover at the detection edge and the list reshuffles every sweep. The list +
     * bars run off this EMA so a carrier holds a steady level, and the list is ordered by FREQUENCY (not
     * strength) so each carrier keeps a stable, tappable row. Re-seeded on a band change. */
    int        ema[NOCSIF_LORA_SURVEY_BINS];
    bool       ema_init;
    cm_cand_t  cand[CM_SIG_ROWS];
    int        ncand;
    /* steadiness-probe child screen */
    lv_obj_t  *cmp_scr, *cmp_status, *cmp_verdict, *cmp_stats, *cmp_hint, *cmp_meter;
    float      cmp_mhz;
    int        cmp_floor;
} cm_t;
static cm_t *s_cm;

/* learned per-window baseline (max-hold dBm per bin; int8). One baseline is resident at a time, for the
 * window s_cm_base_idx; persisted per band under NVS key "cm_bl<idx>" (CSV of 52 ints). */
static int8_t     s_cm_base[NOCSIF_LORA_SURVEY_BINS];
static bool       s_cm_base_have;
static int        s_cm_base_idx = -1;

static int cm_active_idx(void)
{
    int i = nocsif_settings_get_i32("cm_band", 0);
    if (i < 0 || i >= CM_NBANDS) i = 0;
    return i;
}

/* ---- per-window baseline persistence (CSV of 52 int8 under "cm_bl<idx>") -------------------------- */
static void cm_baseline_save(int idx)
{
    if (idx < 0 || idx >= CM_NBANDS) return;
    char *buf = (char *)heap_caps_malloc(NOCSIF_LORA_SURVEY_BINS * 5 + 8, MALLOC_CAP_SPIRAM);
    if (!buf) return;
    int off = 0;
    for (int i = 0; i < NOCSIF_LORA_SURVEY_BINS; i++)
        off += snprintf(buf + off, NOCSIF_LORA_SURVEY_BINS * 5 + 8 - off, "%d%s",
                        (int)s_cm_base[i], i + 1 < NOCSIF_LORA_SURVEY_BINS ? "," : "");
    char key[12]; snprintf(key, sizeof key, "cm_bl%d", idx);
    nocsif_settings_set_str(key, buf);
    heap_caps_free(buf);
}
static void cm_baseline_load(int idx)
{
    s_cm_base_idx  = idx;
    s_cm_base_have = false;
    for (int i = 0; i < NOCSIF_LORA_SURVEY_BINS; i++) s_cm_base[i] = -120;
    if (idx < 0 || idx >= CM_NBANDS) return;
    char *buf = (char *)heap_caps_malloc(NOCSIF_LORA_SURVEY_BINS * 5 + 8, MALLOC_CAP_SPIRAM);
    if (!buf) return;
    char key[12]; snprintf(key, sizeof key, "cm_bl%d", idx);
    if (nocsif_settings_get_str(key, buf, NOCSIF_LORA_SURVEY_BINS * 5 + 8, "") == ESP_OK && buf[0]) {
        int n = 0; char *p = buf;
        while (p && *p && n < NOCSIF_LORA_SURVEY_BINS) {
            int v = atoi(p);
            s_cm_base[n++] = (int8_t)(v < -128 ? -128 : (v > 127 ? 127 : v));
            char *c = strchr(p, ','); p = c ? c + 1 : NULL;
        }
        if (n == NOCSIF_LORA_SURVEY_BINS) s_cm_base_have = true;
    }
    heap_caps_free(buf);
}
/* Make the resident baseline the one for `idx` (reload only on a change — the array is touched only from
 * the LVGL task: the screen tick + the cell-watch tick, both header-tick context). */
static void cm_baseline_ensure(int idx)
{
    if (idx != s_cm_base_idx) cm_baseline_load(idx);
}

/* ---- anomaly scoring from a survey snapshot ------------------------------------------------------- *
 * A bin is a CARRIER when its current RSSI sits CM_ANOM_DB above the floor; it is an ANOMALY when, on top
 * of that, a baseline is learned AND the current RSSI sits CM_ANOM_DB above the bin's learned level. Fills
 * s_cm->cand[] strongest-excess first (anomalies rank above plain carriers). Returns the count. */
static int cm_collect(const nocsif_lora_survey_t *s, bool have_base)
{
    cm_cand_t tmp[NOCSIF_LORA_SURVEY_BINS]; int m = 0;   /* built in bin (frequency) order */
    int onfloor = s->floor + CM_ANOM_DB;
    for (int i = 0; i < s->n; i++) {
        int lvl = s_cm->ema[i];                               /* smoothed level — stable vs the jumpy raw sweep */
        if (lvl <= onfloor) continue;                        /* at/under the floor → nothing here */
        int base = have_base ? s_cm_base[i] : -120;
        bool anom = have_base && (lvl - base >= CM_ANOM_DB);
        tmp[m].bin = i; tmp[m].cur = lvl;
        tmp[m].excess = have_base ? (lvl - base) : (lvl - s->floor);
        tmp[m].anom = anom;
        m++;
    }
    /* Keep the strongest `keep` by level, but EMIT THEM IN FREQUENCY ORDER so each carrier holds a stable
     * row the user can tap — ranking by strength made the rows reshuffle every sweep (the reported churn). */
    int keep = m < CM_SIG_ROWS ? m : CM_SIG_ROWS;
    bool sel[NOCSIF_LORA_SURVEY_BINS];
    for (int i = 0; i < m; i++) sel[i] = false;
    for (int a = 0; a < keep; a++) {
        int best = -1;
        for (int b = 0; b < m; b++) { if (sel[b]) continue; if (best < 0 || tmp[b].cur > tmp[best].cur) best = b; }
        if (best >= 0) sel[best] = true;
    }
    int out = 0;
    for (int b = 0; b < m && out < keep; b++) if (sel[b]) s_cm->cand[out++] = tmp[b];   /* tmp is bin-ordered */
    s_cm->ncand = out;
    return out;
}

/* ---- Tier 2: steadiness-probe child screen ------------------------------------------------------- */
static const char *cm_cls_name(int cls)
{
    switch (cls) {
    case NOCSIF_CELLPROBE_STEADY: return TR("Steady carrier");
    case NOCSIF_CELLPROBE_BURSTY: return TR("Bursty / intermittent");
    default:                      return TR("No carrier");
    }
}
static const char *cm_cls_hint(int cls)
{
    switch (cls) {
    case NOCSIF_CELLPROBE_STEADY: return TR("flat constant carrier " NOCSIF_DOT " consistent with a cellular beacon (not a confirmation)");
    case NOCSIF_CELLPROBE_BURSTY: return TR("comes and goes " NOCSIF_DOT " looks like data / ISM traffic, not a beacon");
    default:                      return TR("energy near the noise floor");
    }
}
static void cm_probe_tick(lv_timer_t *t)
{
    (void)t;
    if (!s_cm || !s_cm->cmp_status) return;
    nocsif_lora_cellprobe_t p;
    bool have = nocsif_lora_cellprobe_snapshot(&p);
    if (!have) { nocsif_app_label_set(s_cm->cmp_status, TR("probing...")); return; }
    char st[48]; snprintf(st, sizeof st, TR("%.2f MHz " NOCSIF_DOT " %s"), (double)p.mhz, p.done ? TR("done") : TR("probing..."));
    if (strcmp(lv_label_get_text(s_cm->cmp_status), st) != 0) lv_label_set_text(s_cm->cmp_status, st);

    const char *v = cm_cls_name(p.cls);
    if (strcmp(lv_label_get_text(s_cm->cmp_verdict), v) != 0) lv_label_set_text(s_cm->cmp_verdict, v);
    lv_color_t vc = p.cls == NOCSIF_CELLPROBE_STEADY ? NOCSIF_GOLD
                  : p.cls == NOCSIF_CELLPROBE_BURSTY ? NOCSIF_VIOLET : NOCSIF_STEEL;
    lv_obj_set_style_text_color(s_cm->cmp_verdict, vc, 0);

    /* The numbers and the verdict's hint are two labels. They were one string in a 128-byte buffer, and with
     * the hint appended it ran to 128-149 bytes, so snprintf cut the tail: "...not a beac", and the steady
     * hint lost its "(not a confirmation)". The hint is a string literal set as-is, never formatted into a
     * fixed buffer; the numbers line is at most ~70 bytes. */
    char stats[96];
    snprintf(stats, sizeof stats,
             TR("mean %d dBm " NOCSIF_DOT " span %d dB " NOCSIF_DOT " sd %d.%d dB " NOCSIF_DOT " duty %d%%\n%d samples"),
             p.mean, p.span, p.stddev_x10 / 10, p.stddev_x10 % 10, p.duty, p.n);
    nocsif_app_label_set(s_cm->cmp_stats, stats);
    nocsif_app_label_set(s_cm->cmp_hint, cm_cls_hint(p.cls));

    if (s_cm->cmp_meter) {   /* duty bar: a steady carrier pins near 100 % */
        int w = p.duty; if (w < 0) w = 0; if (w > 100) w = 100;
        lv_obj_set_width(s_cm->cmp_meter, lv_pct(w));
        lv_obj_set_style_bg_color(s_cm->cmp_meter, vc, 0);
    }
}
static void cm_probe_deleted_cb(lv_event_t *e)
{
    lv_timer_t *timer = (lv_timer_t *)lv_event_get_user_data(e);
    if (timer) lv_timer_delete(timer);
    nocsif_lora_cellprobe_stop();
    if (s_cm) s_cm->cmp_scr = s_cm->cmp_status = s_cm->cmp_verdict = s_cm->cmp_stats = s_cm->cmp_hint = s_cm->cmp_meter = NULL;
}
static lv_obj_t *build_cm_probe(void)
{
    lv_obj_t *content;
    lv_obj_t *scr = nocsif_screen_scaffold(TR("Steadiness"), TR("parked RSSI " NOCSIF_DOT " steady vs bursty"), &content);
    s_cm->cmp_scr = scr;
    lv_obj_set_style_pad_hor(content, 26, 0);

    s_cm->cmp_status = lv_label_create(content);
    lv_obj_add_style(s_cm->cmp_status, &nocsif_style_font_caption, 0);
    lv_obj_set_style_text_color(s_cm->cmp_status, NOCSIF_STEEL, 0);
    lv_label_set_text(s_cm->cmp_status, TR("probing..."));
    lv_obj_set_style_pad_bottom(s_cm->cmp_status, 10, 0);

    s_cm->cmp_verdict = lv_label_create(content);
    lv_obj_add_style(s_cm->cmp_verdict, &nocsif_style_font_hero, 0);
    lv_obj_set_style_text_color(s_cm->cmp_verdict, NOCSIF_STEEL, 0);
    lv_label_set_text(s_cm->cmp_verdict, "...");

    /* duty meter */
    lv_obj_t *track = lv_obj_create(content);
    lv_obj_remove_style_all(track);
    lv_obj_set_width(track, lv_pct(100));
    lv_obj_set_height(track, 6);
    lv_obj_set_style_bg_opa(track, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(track, NOCSIF_EDGE, 0);
    lv_obj_set_style_radius(track, 3, 0);
    lv_obj_set_style_margin_top(track, 8, 0);
    lv_obj_clear_flag(track, LV_OBJ_FLAG_SCROLLABLE);
    s_cm->cmp_meter = lv_obj_create(track);
    lv_obj_remove_style_all(s_cm->cmp_meter);
    lv_obj_set_height(s_cm->cmp_meter, lv_pct(100));
    lv_obj_set_width(s_cm->cmp_meter, lv_pct(0));
    lv_obj_set_style_bg_opa(s_cm->cmp_meter, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(s_cm->cmp_meter, NOCSIF_STEEL, 0);
    lv_obj_set_style_radius(s_cm->cmp_meter, 3, 0);

    s_cm->cmp_stats = lv_label_create(content);
    lv_obj_add_style(s_cm->cmp_stats, &nocsif_style_font_caption, 0);
    lv_obj_set_style_text_color(s_cm->cmp_stats, NOCSIF_BONE, 0);
    lv_label_set_long_mode(s_cm->cmp_stats, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(s_cm->cmp_stats, lv_pct(100));
    lv_obj_set_style_pad_top(s_cm->cmp_stats, 10, 0);
    lv_label_set_text(s_cm->cmp_stats, "");

    s_cm->cmp_hint = lv_label_create(content);          /* the verdict's one-line meaning (wraps; see cm_probe_tick) */
    lv_obj_add_style(s_cm->cmp_hint, &nocsif_style_font_caption, 0);
    lv_obj_set_style_text_color(s_cm->cmp_hint, NOCSIF_BONE, 0);
    lv_label_set_long_mode(s_cm->cmp_hint, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(s_cm->cmp_hint, lv_pct(100));
    lv_label_set_text(s_cm->cmp_hint, "");

    nocsif_app_content_line(content,
        TR("Parks the radio here and measures how steady the carrier is. A cellular broadcast channel transmits "
        "continuously at constant power, so it reads STEADY (flat, high duty). Bursty energy is ordinary "
        "traffic. This reads energy only " NOCSIF_NDASH " STEADY is consistent with a cell-site simulator but never a "
        "confirmation (a real tower reads the same)."),
        &nocsif_mono_11, NOCSIF_ASH, 12);

    nocsif_lora_cellprobe_start(s_cm->cmp_mhz, s_cm->cmp_floor, CM_PROBE_MS);

    lv_timer_t *timer = lv_timer_create(cm_probe_tick, 200, NULL);
    lv_obj_add_event_cb(scr, cm_probe_deleted_cb, LV_EVENT_DELETE, timer);
    cm_probe_tick(timer);
    return scr;
}
static void cm_open_probe(float mhz, int floor_hint)
{
    if (mhz <= 0.0f || !s_cm) return;
    s_cm->cmp_mhz = mhz;
    s_cm->cmp_floor = floor_hint;
    nocsif_lora_init();                   /* the worker may have been freed under us (a closing Signal Hunt);
                                           * idempotent, and the probe start below is a post to its queue */
    nocsif_lora_set_survey(false);        /* hand the radio from the sweep to the probe */
    lv_obj_t *scr = build_cm_probe();
    if (scr) nocsif_nav_push(scr);
}
static void cm_row_tap_cb(lv_event_t *e)
{
    int i = (int)(intptr_t)lv_event_get_user_data(e);
    if (!s_cm || i < 0 || i >= s_cm->ncand) return;
    nocsif_lora_survey_t s; int floor = -110;
    if (nocsif_lora_survey_snapshot(&s)) floor = s.floor;
    cm_open_probe(nocsif_lora_survey_freq_mhz(s_cm->cand[i].bin), floor);
}

/* ---- band selector + learn/clear baseline -------------------------------------------------------- */
static void cm_apply_band(void)
{
    if (!s_cm) return;
    int idx = cm_active_idx();
    nocsif_lora_survey_set_range(k_cm_bands[idx].lo, k_cm_bands[idx].hi);
    nocsif_lora_survey_reset();
    cm_baseline_load(idx);
    s_cm->ema_init = false;   /* new window → re-seed the smoothing from the first fresh sweep */
    if (s_cm->band_lbl) nocsif_app_label_set(s_cm->band_lbl, TR(k_cm_bands[idx].name));
}
static void cm_band_cb(lv_event_t *e)   /* tap cycles to the next cellular window */
{
    (void)e;
    int idx = (cm_active_idx() + 1) % CM_NBANDS;
    nocsif_settings_set_i32("cm_band", idx);
    cm_apply_band();
}
static void cm_learn_cb(lv_event_t *e)  /* snapshot the current max-hold as "normal" for this window */
{
    (void)e;
    nocsif_lora_survey_t s;
    if (!nocsif_lora_survey_snapshot(&s)) return;
    for (int i = 0; i < NOCSIF_LORA_SURVEY_BINS && i < s.n; i++) {
        int v = s.peak[i];
        s_cm_base[i] = (int8_t)(v < -128 ? -128 : (v > 127 ? 127 : v));
    }
    s_cm_base_have = true;
    s_cm_base_idx  = cm_active_idx();
    cm_baseline_save(s_cm_base_idx);
}
static void cm_clear_cb(lv_event_t *e)  /* forget this window's baseline */
{
    (void)e;
    int idx = cm_active_idx();
    char key[12]; snprintf(key, sizeof key, "cm_bl%d", idx);
    nocsif_settings_set_str(key, "");
    s_cm_base_have = false;
    for (int i = 0; i < NOCSIF_LORA_SURVEY_BINS; i++) s_cm_base[i] = -120;
}
static const char *cm_watch_str(void)
{
    return !nocsif_settings_get_i32("cm_watch", 0) ? TR("off") : nocsif_mesh_on() ? TR("waits: Meshtastic") : TR("on");
}
static void cm_watch_cb(lv_event_t *e)  /* arm/disarm the background cellular-anomaly watch (needs a baseline) */
{
    (void)e;
    int on = !nocsif_settings_get_i32("cm_watch", 0);
    nocsif_settings_set_i32("cm_watch", on);
    if (on) nocsif_lora_init();
    if (s_cm && s_cm->watch_lbl) nocsif_app_label_set(s_cm->watch_lbl, cm_watch_str());
}

static void cbm_tick(lv_timer_t *t)
{
    (void)t;
    if (!s_cm || !s_cm->status) return;
    int idx = cm_active_idx();
    cm_baseline_ensure(idx);

    /* Re-arm the sweep when we're back on this screen with the radio free (a probe / Signal Hunt child took
     * it). Make sure the window is this screen's cellular preset (a background watch may have re-ranged it).
     * Through nocsif_lora_init(): a closing Signal Hunt frees the LoRa worker and its command queue, and
     * set_range / set_survey only post to that queue (a silent no-op once it is gone). init is idempotent and
     * PSRAM-only (task + queue); the radio comes up lazily on the first command. Same as Band Survey's tick. */
    if (nocsif_nav_top() == s_cm->scr && !nocsif_lora_surveying() && !nocsif_lora_hunting() &&
        !nocsif_lora_carrier_active() && !nocsif_lora_cellprobe_active() && nocsif_lora_init() == ESP_OK) {
        float lo = nocsif_lora_survey_lo_mhz(), hi = nocsif_lora_survey_hi_mhz();
        if (fabsf(lo - k_cm_bands[idx].lo) > 0.05f || fabsf(hi - k_cm_bands[idx].hi) > 0.05f)
            nocsif_lora_survey_set_range(k_cm_bands[idx].lo, k_cm_bands[idx].hi);
        nocsif_lora_set_survey(true);
    }

    nocsif_lora_survey_t s;
    bool have = nocsif_lora_survey_snapshot(&s);
    if (have) {                                  /* smooth each bin (EMA ~0.3) so the list + bars stop jumping */
        for (int i = 0; i < s.n && i < NOCSIF_LORA_SURVEY_BINS; i++) {
            if (!s_cm->ema_init) s_cm->ema[i] = s.cur[i];
            else                s_cm->ema[i] += (s.cur[i] - s_cm->ema[i]) * 3 / 10;
        }
        s_cm->ema_init = true;
    }
    int ncand = have ? cm_collect(&s, s_cm_base_have) : 0;
    int nanom = 0; for (int i = 0; i < ncand; i++) if (s_cm->cand[i].anom) nanom++;

    char buf[112];
    if (!have)                 snprintf(buf, sizeof buf, TR("scanning the band..."));
    else if (!s_cm_base_have)  snprintf(buf, sizeof buf, TR("%lu sweeps " NOCSIF_DOT " floor %d dBm " NOCSIF_DOT " learn a baseline"),
                                        (unsigned long)s.sweeps, s.floor);
    else                       snprintf(buf, sizeof buf, TR("%lu sweeps " NOCSIF_DOT " floor %d dBm " NOCSIF_DOT " %d anomal%s"),
                                        (unsigned long)s.sweeps, s.floor, nanom, nanom == 1 ? "y" : "ies");
    if (strcmp(lv_label_get_text(s_cm->status), buf) != 0) lv_label_set_text(s_cm->status, buf);

    if (s_cm->base_lbl) {
        const char *bl = s_cm_base_have ? TR("learned") : TR("not learned");
        if (strcmp(lv_label_get_text(s_cm->base_lbl), bl) != 0) lv_label_set_text(s_cm->base_lbl, bl);
    }

    /* max-hold spectrum (bar height); colour from the SMOOTHED level so it doesn't flicker — gold when the
     * bin is an anomaly over baseline, violet when just a live carrier. */
    int onfloor = have ? s.floor + CM_ANOM_DB : -110;
    for (int i = 0; i < NOCSIF_LORA_SURVEY_BINS; i++) {
        lv_obj_t *b = s_cm->bars[i];
        if (!b) continue;
        int pk  = have ? s.peak[i]  : -120;
        int lvl = have ? s_cm->ema[i] : -120;
        int h = nocsif_app_spectrum_bar_h(pk);
        uint8_t st = 0;
        if (have && lvl > onfloor) {
            bool anom = s_cm_base_have && (lvl - s_cm_base[i] >= CM_ANOM_DB);
            st = anom ? 2 : 1;
        }
        if ((uint8_t)h != s_cm->bar_h[i]) { s_cm->bar_h[i] = (uint8_t)h; lv_obj_set_height(b, h); }
        if (st != s_cm->bar_state[i]) {
            s_cm->bar_state[i] = st;
            lv_obj_set_style_bg_color(b, st == 2 ? NOCSIF_GOLD : st == 1 ? NOCSIF_VIOLET : NOCSIF_STEEL, 0);
        }
    }

    /* candidate list (anomalies first): freq hero + cur/excess meta + strength bars; tap → steadiness probe. */
    for (int i = 0; i < CM_SIG_ROWS; i++) {
        live_row_t *r = &s_cm->rows[i];
        if (!r->row) continue;
        if (i < ncand) {
            lv_obj_clear_flag(r->row, LV_OBJ_FLAG_HIDDEN);
            char nm[24]; snprintf(nm, sizeof nm, TR("%.2f MHz"), (double)nocsif_lora_survey_freq_mhz(s_cm->cand[i].bin));
            if (strcmp(lv_label_get_text(r->name), nm) != 0) lv_label_set_text(r->name, nm);
            char meta[72];
            int cbin = s_cm->cand[i].bin;
            if (s_cm->cand[i].anom) {
                int over = s_cm->cand[i].cur - s_cm_base[cbin];   /* over the learned baseline */
                snprintf(meta, sizeof meta, TR("%d dBm " NOCSIF_DOT " +%d dB over baseline " NOCSIF_DOT " anomaly"),
                         s_cm->cand[i].cur, over);
            } else {
                int over = s_cm->cand[i].cur - (have ? s.floor : -120);   /* over the noise floor */
                if (over < 0) over = 0;
                snprintf(meta, sizeof meta, TR("%d dBm " NOCSIF_DOT " +%d dB over floor " NOCSIF_DOT " carrier"),
                         s_cm->cand[i].cur, over);
            }
            if (strcmp(lv_label_get_text(r->meta), meta) != 0) lv_label_set_text(r->meta, meta);
            nocsif_app_live_row_bars(r, (int8_t)s_cm->cand[i].cur);
        } else {
            lv_obj_add_flag(r->row, LV_OBJ_FLAG_HIDDEN);
        }
    }
}
static void cbm_deleted_cb(lv_event_t *e)
{
    lv_timer_t *timer = (lv_timer_t *)lv_event_get_user_data(e);
    if (timer) lv_timer_delete(timer);
    nocsif_lora_set_survey(false);
    if (!s_cm) return;   /* (the state itself is freed right after this handler) */
    s_cm->status = s_cm->band_lbl = s_cm->base_lbl = s_cm->watch_lbl = NULL;
    s_cm->scr = NULL;
    for (int i = 0; i < 3; i++) s_cm->scale[i] = NULL;
    for (int i = 0; i < NOCSIF_LORA_SURVEY_BINS; i++) s_cm->bars[i] = NULL;
    for (int i = 0; i < CM_SIG_ROWS; i++) s_cm->rows[i].row = NULL;
}
static lv_obj_t *cellmon_enter(void *arg)
{
    (void)arg;
    nocsif_lora_init();

    lv_obj_t *content;
    lv_obj_t *scr = nocsif_screen_scaffold(
        TR("Cell-Band Monitor"), TR("sx1262 " NOCSIF_DOT " low-band cellular " NOCSIF_DOT " energy only"), &content);
    s_cm->scr = scr;
    lv_obj_set_style_pad_hor(content, 26, 0);
    lv_obj_clear_flag(content, LV_OBJ_FLAG_SCROLL_ELASTIC | LV_OBJ_FLAG_SCROLL_MOMENTUM);

    s_cm->status = lv_label_create(content);
    lv_obj_add_style(s_cm->status, &nocsif_style_font_caption, 0);
    lv_obj_set_style_text_color(s_cm->status, NOCSIF_STEEL, 0);
    lv_label_set_text(s_cm->status, TR("starting..."));
    lv_obj_set_style_pad_bottom(s_cm->status, 6, 0);

    int idx = cm_active_idx();
    lv_obj_t *br = nocsif_app_action_row(content, TR("Band"), NOCSIF_VIOLET, TR(k_cm_bands[idx].name), &s_cm->band_lbl, cm_band_cb, NULL);
    lv_obj_set_width(br, lv_pct(100));
    lv_obj_t *lr = nocsif_app_action_row(content, TR("Baseline"), NOCSIF_GOLD, "", &s_cm->base_lbl, NULL, NULL);
    lv_obj_set_width(lr, lv_pct(100));
    lv_obj_t *wr = nocsif_app_action_row(content, TR("Background watch"), NOCSIF_GOLD,
                                 cm_watch_str(), &s_cm->watch_lbl, cm_watch_cb, NULL);
    lv_obj_set_width(wr, lv_pct(100));
    /* The background watch posts Cell alerts; this was the one alert type with no settings entry. */
    lv_obj_t *acr = nocsif_app_action_row(content, TR("Alert settings"), NOCSIF_VIOLET, "", NULL,
                                  nocsif_app_open_cell_alert_cfg, NULL);
    lv_obj_set_width(acr, lv_pct(100));
    lv_obj_set_style_pad_bottom(acr, 6, 0);

    /* dense max-hold spectrum (52 bars, updated in place) */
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
        lv_obj_remove_flag(b, LV_OBJ_FLAG_CLICKABLE);   /* decoration: presses pass through to the content */
        s_cm->bars[i] = b;
        s_cm->bar_h[i] = 4;
        s_cm->bar_state[i] = 0;
    }

    /* frequency scale (window edges + centre) */
    lv_obj_t *scale = lv_obj_create(content);
    lv_obj_remove_style_all(scale);
    lv_obj_set_width(scale, lv_pct(100));
    lv_obj_set_height(scale, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(scale, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(scale, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_clear_flag(scale, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_pad_top(scale, 3, 0);
    float sc_ticks[3] = { k_cm_bands[idx].lo, (k_cm_bands[idx].lo + k_cm_bands[idx].hi) / 2.0f, k_cm_bands[idx].hi };
    for (int i = 0; i < 3; i++) {
        lv_obj_t *l = lv_label_create(scale);
        char tb[12]; snprintf(tb, sizeof tb, "%.0f", (double)sc_ticks[i]);
        lv_label_set_text(l, tb);
        s_cm->scale[i] = l;
        lv_obj_add_style(l, &nocsif_style_font_caption, 0);
        lv_obj_set_style_text_color(l, NOCSIF_ASH, 0);
    }

    lv_obj_t *cap = lv_label_create(content);
    lv_label_set_text(cap, TR("strong / anomalous carriers " NOCSIF_DOT " tap to probe steadiness"));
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
    for (int i = 0; i < CM_SIG_ROWS; i++) {
        nocsif_app_live_row(list, &s_cm->rows[i]);
        lv_obj_add_flag(s_cm->rows[i].row, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_style(s_cm->rows[i].row, &nocsif_style_row_press, LV_STATE_PRESSED);
        lv_obj_add_event_cb(s_cm->rows[i].row, cm_row_tap_cb, LV_EVENT_SHORT_CLICKED, (void *)(intptr_t)i);
    }

    nocsif_app_lora_pill(content, TR("Learn baseline (here = normal)"), cm_learn_cb);
    nocsif_app_lora_pill(content, TR("Clear baseline"), cm_clear_cb);

    nocsif_app_content_line(content,
        TR("Pointed at a cellular downlink band, this shows energy per channel and " NOCSIF_NDASH " once you LEARN a baseline "
        "where things are normal " NOCSIF_NDASH " flags a channel that rises above it (gold). A new strong low-band carrier "
        "is CONSISTENT WITH a cell-site simulator but also with a real tower; this reads energy only and "
        "cannot read cell identity, so it scores anomalies, it does not confirm. Tap a carrier to probe "
        "whether it is a steady beacon-like carrier or bursty traffic."),
        &nocsif_mono_11, NOCSIF_ASH, 10);

    cm_apply_band();                 /* set the survey window to the saved band + load its baseline */
    nocsif_lora_set_survey(true);

    lv_timer_t *timer = lv_timer_create(cbm_tick, 500, NULL);
    lv_obj_add_event_cb(scr, cbm_deleted_cb, LV_EVENT_DELETE, timer);
    cbm_tick(timer);
    return scr;
}

/* ---- app descriptor + the model API ui.c's background watch uses ---------------------------------------- */
const nocsif_app_desc_t nocsif_app_cellmon = {
    .id = "lora.cellmon", .title = "Cell-Band Monitor", .icon = NOCSIF_ICON_MON,
    .enter = cellmon_enter, .exit = NULL, .state_size = sizeof(cm_t), .state = (void **)&s_cm,
};

int nocsif_cellmon_band(float *lo, float *hi)
{
    int idx = cm_active_idx();
    if (lo) *lo = k_cm_bands[idx].lo;
    if (hi) *hi = k_cm_bands[idx].hi;
    return idx;
}
bool nocsif_cellmon_baseline(int idx) { cm_baseline_ensure(idx); return s_cm_base_have; }
int  nocsif_cellmon_base_dbm(int bin)
{
    return (bin >= 0 && bin < NOCSIF_LORA_SURVEY_BINS) ? s_cm_base[bin] : -120;
}
/* The monitor or its probe is the top screen (the background LoRa watches stand down: ui.c lora_fg_owns_radio). */
bool nocsif_cellmon_fg(void)
{
    const lv_obj_t *top = nocsif_nav_top();
    return s_cm && ((s_cm->scr && top == s_cm->scr) || (s_cm->cmp_scr && top == s_cm->cmp_scr));
}
