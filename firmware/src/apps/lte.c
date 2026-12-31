/*
 * NocSif — LTE Mode's tools (ltemode.h) in Cyber > LTE Mode: Find Towers, Live Radio, LTE Settings. Its Signal Hunt is everybody's (apps/hunt.c, hunt_lte.c).
 *
 * UI apps (ui_app.h) in front of the receiver (components/nomodem), which does one thing at a time in a task of its own. Each
 * screen asks for its job when it opens and reads the progress on a timer; what else runs then is stopped first. A tower search goes on
 * when its screen is left (it takes minutes) and tells when it is done; the others end with their screens.
 *
 * It decodes what a tower broadcasts to every phone (MIB, SIB1; in 2G and 3G the like): network, area, cell. Of phones only how loud they are is measured,
 * where only phones send. Nothing is sent, and no phone's identity can be seen. The towers stay in RAM: they say where the watch was.
 */
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "i18n.h"
#include "apps/apps.h"
#include "apps/lte_ui.h"
#define CELLSCAN_DOT NOCSIF_DOT
#include "ui_theme.h"
#include "cellscan_text.h"
#include "display.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "haptic.h"
#include "hot.h"
#include "imu.h"
#include "ltemode.h"
#include "ltewatch.h"
#include "nomodem.h"
#include "settings.h"
#include "ui.h"
#include "ui_nav.h"
#include "lvgl.h"

#define K_BAND4 "lte_b4g"    /* the band to search: its number, or CELLSCAN_BAND_* */
#define K_BAND5 "lte_b5g"
#define K_WHERE "lte_where"  /* where phones send: phone_where[]; -1 = by the country of the towers found */

#define AWAKE_US (10LL * 60 * 1000000)   /* a picture that is watched keeps the screen on, this long after the last touch on it */

/* The bands in reach (nomodem's bands.h, nr_scan.c). MHz: of their downlink; how long a search takes: lte_seconds(), nr_seconds(). */
static const struct { uint8_t band; const char *name; uint16_t mhz; } k_lte[] = {
    { CELLSCAN_BAND_ALL_FDD, TRN("everywhere"), 466 }, { CELLSCAN_BAND_ALL, TRN("everywhere + TDD"), 868 }, { 1, "B1 2100", 60 }, { 2, TRN("B2 1900 PCS"), 60 },
    { 3, TRN("B3 1800 part"), 40 }, { 4, TRN("B4 AWS"), 45 }, { 7, "B7 2600", 70 }, { 23, "B23 2180", 20 }, { 25, "B25 1900", 65 }, { 30, TRN("B30 2300 WCS"), 10 },
    { 34, TRN("B34 2000 TDD"), 15 }, { 38, TRN("B38 2600 TDD"), 50 }, { 39, TRN("B39 1900 TDD"), 40 }, { 40, TRN("B40 2300 TDD"), 100 }, { 41, TRN("B41 2500 TDD"), 194 },
    { 66, TRN("B66 AWS"), 90 }, { 70, "B70 2000", 25 },
}, k_nr[] = {
    { CELLSCAN_BAND_ALL, TRN("everywhere"), 0 }, { 1, "n1 2100", 60 }, { 3, TRN("n3 1800 part"), 40 }, { 7, "n7 2600", 70 }, { 25, "n2 / n25 1900", 65 },
    { 30, "n30 2300", 10 }, { 34, "n34 2000", 15 }, { 38, "n38 2600", 50 }, { 39, "n39 1900", 40 }, { 40, "n40 2300", 100 }, { 41, "n41 2500", 194 },
    { 66, TRN("n66 AWS"), 90 }, { 70, "n70 2000", 25 },
};
enum { NLTE = sizeof k_lte / sizeof k_lte[0], NNR = sizeof k_nr / sizeof k_nr[0], KHZ_MIN = 1840000, KHZ_MAX = 2780000 };
/* Below 1 GHz the LoRa chip listens, for 2G and 3G only: what their towers send on there. */
static bool khz_low(int32_t khz) { return (khz >= 869200 && khz <= 893800) || (khz >= 925200 && khz <= 959800); }
static int32_t s_one_khz = -1;   /* search only here; 0 = off. Until the restart; what was chosen before the mode's comes along (-1: ask for it) */
int32_t lte_one_khz(void)
{
    if (s_one_khz < 0) s_one_khz = nocsif_ltemode_plan()->one_khz;
    return s_one_khz;
}

static int band_at(bool nr)      /* the chosen one's place in its table */
{
    const int b = nocsif_settings_get_i32(nr ? K_BAND5 : K_BAND4, nr ? CELLSCAN_BAND_ALL : CELLSCAN_BAND_ALL_FDD);
    for (int i = 0; i < (nr ? NNR : NLTE); i++) if ((nr ? k_nr[i].band : k_lte[i].band) == b) return i;
    return 0;
}

/* ---- shared ---------------------------------------------------------------------------------------- */

lv_obj_t *lte_caption(lv_obj_t *content, const char *text, lv_color_t color, int pad_top, int pad_bottom)
{
    lv_obj_t *l = lv_label_create(content);
    lv_obj_add_style(l, &nocsif_style_font_caption, 0);
    lv_obj_set_style_text_color(l, color, 0);
    lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(l, lv_pct(100));
    lv_obj_set_style_pad_top(l, pad_top, 0);
    lv_obj_set_style_pad_bottom(l, pad_bottom, 0);
    lv_label_set_text(l, text);
    return l;
}

static lv_obj_t *column(lv_obj_t *parent)
{
    lv_obj_t *o = lv_obj_create(parent);
    lv_obj_remove_style_all(o);
    lv_obj_set_width(o, lv_pct(100));
    lv_obj_set_height(o, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(o, LV_FLEX_FLOW_COLUMN);
    lv_obj_clear_flag(o, LV_OBJ_FLAG_SCROLLABLE);
    return o;
}

static lv_obj_t *act_row(lv_obj_t *parent, const char *name, const char *acc, lv_obj_t **out_acc, lv_event_cb_t cb, void *ud)
{
    lv_obj_t *r = nocsif_app_action_row(parent, name, cb ? NOCSIF_VIOLET : NOCSIF_STEEL, acc, out_acc, cb, ud);
    lv_obj_set_width(r, lv_pct(100));
    return r;
}

static lv_obj_t *progress_bar(lv_obj_t *parent)
{
    lv_obj_t *bar = lv_bar_create(parent);
    lv_obj_set_size(bar, lv_pct(100), 6);
    lv_bar_set_range(bar, 0, 1000);
    lv_obj_set_style_margin_top(bar, 8, 0);
    lv_obj_set_style_bg_color(bar, NOCSIF_EDGE, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_radius(bar, 3, LV_PART_MAIN);
    lv_obj_set_style_bg_color(bar, NOCSIF_VIOLET, LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, LV_PART_INDICATOR);
    lv_obj_set_style_radius(bar, 3, LV_PART_INDICATOR);
    return bar;
}

static void show(lv_obj_t *o, bool on)
{
    if (o && lv_obj_has_flag(o, LV_OBJ_FLAG_HIDDEN) == on) {
        if (on) lv_obj_remove_flag(o, LV_OBJ_FLAG_HIDDEN);
        else    lv_obj_add_flag(o, LV_OBJ_FLAG_HIDDEN);
    }
}

static lv_obj_t *scaffold(const char *title, const char *caption, lv_obj_t **content)
{
    lv_obj_t *scr = nocsif_screen_scaffold(title, caption, content);
    if (!scr) return NULL;
    lv_obj_set_style_pad_hor(*content, 26, 0);
    lv_obj_set_style_pad_top(*content, 6, 0);
    lv_obj_clear_flag(*content, LV_OBJ_FLAG_SCROLL_ELASTIC | LV_OBJ_FLAG_SCROLL_MOMENTUM);
    return scr;
}

static void timer_deleted_cb(lv_event_t *e)
{
    lv_timer_t *t = (lv_timer_t *)lv_event_get_user_data(e);
    if (t) lv_timer_delete(t);
}
static void ticks(lv_obj_t *scr, lv_timer_cb_t cb, uint32_t ms) { lv_obj_add_event_cb(scr, timer_deleted_cb, LV_EVENT_DELETE, lv_timer_create(cb, ms, NULL)); }

/* The receiver, if it is not doing what the screen is for. */
const char *lte_trouble(const struct nomodem_now *n)
{
    static char s[48];
    if (n->rc == 1) return TR("starting the receiver");
    if (n->rc == -EIO) return TR("the radio is silent: enter LTE Mode again");     /* engine.c, hears() */
    if (n->rc != 0) { snprintf(s, sizeof s, TR("the receiver did not start (%d)"), n->rc); return s; }
    return n->job == NOMODEM_LISTEN ? TR("Watch for changes makes room") : n->job != NOMODEM_IDLE ? TR("finishing something else") : NULL;
}

/* For a screen that has yet to begin: true when the receiver is free. What runs is told to stop. */
bool lte_receiver_free(const struct nomodem_now *n)
{
    if (n->rc != 0) return false;
    if (n->job == NOMODEM_IDLE) return true;
    if (!n->stopping) nomodem_stop();
    return false;
}

static void span_text(int s, char *t, size_t n)      /* "50 s", "11 min" */
{
    if (s < 90) snprintf(t, n, "%d s", (s + 9) / 10 * 10);
    else        snprintf(t, n, TR("%d min"), (s + 59) / 60);
}

/* apps/lte_watch.c's (lte_ui.h) */
lv_obj_t *lte_scaffold(const char *title, const char *caption, lv_obj_t **content) { return scaffold(title, caption, content); }
lv_obj_t *lte_column(lv_obj_t *parent) { return column(parent); }
lv_obj_t *lte_row(lv_obj_t *parent, const char *name, const char *acc, lv_obj_t **out_acc, lv_event_cb_t cb, void *ud) { return act_row(parent, name, acc, out_acc, cb, ud); }
lv_obj_t *lte_bar(lv_obj_t *parent) { return progress_bar(parent); }
void lte_show(lv_obj_t *o, bool on) { show(o, on); }
void lte_ticks(lv_obj_t *scr, lv_timer_cb_t cb, uint32_t ms) { ticks(scr, cb, ms); }
void lte_span_text(int s, char *t, size_t n) { span_text(s, t, n); }
void lte_bands(int *lte_band, int *nr_band) { *lte_band = k_lte[band_at(false)].band, *nr_band = k_nr[band_at(true)].band; }

/* The LoRa chip measures the crystal before a search; when it could not, the search looks further around each point. */
static int lte_seconds(int i, bool known) { return 4 + k_lte[i].mhz * (known ? 7 : 100) / 100; }
static int nr_seconds(int i, bool known) { return (k_nr[i].mhz ? 4 + k_nr[i].mhz / 5 : 150) * (known ? 1 : 4); }

int lte_search_in(int kinds, int lte_band, int nr_band, bool known)
{
    enum { GSM_S = 40, UMTS_S = 50 };
    int l = NLTE - 1, r = NNR - 1;
    while (l && k_lte[l].band != lte_band) l--;
    while (r && k_nr[r].band != nr_band) r--;
    return (kinds & CELLSCAN_KIND_LTE ? lte_seconds(l, known) : 0) + (kinds & CELLSCAN_KIND_NR ? nr_seconds(r, known) : 0) +
           (kinds & CELLSCAN_KIND_GSM ? GSM_S : 0) + (kinds & CELLSCAN_KIND_UMTS ? UMTS_S : 0);
}

int lte_search_s(int kinds, bool known)
{
    int l, r;
    lte_bands(&l, &r);
    return lte_search_in(kinds, l, r, known);
}

bool lte_bands_text(char *t, size_t n)
{
    const int l = band_at(false), r = band_at(true);
    snprintf(t, n, TR("4G: %s, 5G: %s (LTE Settings)"), TR(k_lte[l].name), TR(k_nr[r].name));
    return l || r;
}

/* A picture that goes straight into a canvas: RGB888, PSRAM. */
typedef struct { lv_obj_t *obj; uint8_t *px; uint32_t stride; int w, h; } pic_t;
static bool pic_make(pic_t *p, lv_obj_t *parent, int w, int h)
{
    p->w = w, p->h = h;
    p->stride = lv_draw_buf_width_to_stride(w, LV_COLOR_FORMAT_RGB888);     /* NocSif draws no RGB565 (sdkconfig: LV_DRAW_SW_SUPPORT_*) */
    p->px = heap_caps_aligned_calloc(64, 1, (size_t)p->stride * h, MALLOC_CAP_SPIRAM);
    if (!p->px) return false;
    p->obj = lv_canvas_create(parent);
    lv_canvas_set_buffer(p->obj, p->px, w, h, LV_COLOR_FORMAT_RGB888);
    return true;
}
static inline lv_color_t *pic_row(const pic_t *p, int y) { return (lv_color_t *)(void *)(p->px + (size_t)p->stride * y); }

/* Bars: their fill, and the accent on top. */
NOCSIF_HOT static void pic_bars(const pic_t *p, int y0, int h, const uint8_t *bar)
{
    const lv_color_t bg = lv_color_hex(0x0A0A0C), fill = NOCSIF_VIOLET_DK, top = NOCSIF_VIOLET;
    for (int y = 0; y < h; y++) {
        lv_color_t *d = pic_row(p, y0 + y);
        const int up = h - y;                 /* 1 = the lowest line */
        for (int x = 0; x < p->w; x++) d[x] = bar[x] < up ? bg : bar[x] < up + 2 ? top : fill;
    }
}

/* ---- the list of towers --------------------------------------------------------------------------- */

void lte_list_begin(lte_list_t *l, lv_obj_t *parent, lv_event_cb_t cb)
{
    memset(l, 0, sizeof *l);
    l->cb = cb;
    l->list = column(parent);
}

void lte_row_bars(live_row_t *r, int bars)
{
    static const int8_t dbm[5] = { -99, -80, -70, -60, -50 };    /* as the shared row wants them */
    nocsif_app_live_row_bars(r, dbm[bars]);
}
void lte_tower_name(const cellscan_cell_t *c, char *t, size_t n) { cellscan_name(c, t, n); }
void lte_tower_row(live_row_t *r, const cellscan_cell_t *c)
{
    char t[64];
    cellscan_name(c, t, sizeof t);
    nocsif_app_label_set(r->name, t);
    cellscan_meta(c, t, sizeof t);
    nocsif_app_label_set(r->meta, t);
    lte_row_bars(r, c->why & CELLSCAN_WHY_GONE ? 0 : cellscan_bars(c->snr_x10));
}

void lte_list_fill(lte_list_t *l, const cellscan_box_t *box) { lte_list_cells(l, box->cells, (int)(box->ncells < CELLSCAN_CELLS ? box->ncells : CELLSCAN_CELLS)); }

void lte_list_cells(lte_list_t *l, const cellscan_cell_t *cells, int n)
{
    for (int i = 0; i < n; i++) {
        const cellscan_cell_t *c = &cells[i];
        live_row_t *r = &l->rows[i];
        if (i == l->made) {
            nocsif_app_live_row(l->list, r);
            if (l->cb) {
                lv_obj_add_flag(r->row, LV_OBJ_FLAG_CLICKABLE);
                lv_obj_add_style(r->row, &nocsif_style_row_press, LV_STATE_PRESSED);
                lv_obj_add_event_cb(r->row, l->cb, LV_EVENT_SHORT_CLICKED, (void *)(intptr_t)i);
            }
            l->made++;
        }
        lte_tower_row(r, c);
        const bool gold = c->why & CELLSCAN_WHY_ODD;
        if (gold != (l->gold >> i & 1)) l->gold ^= 1u << i, lv_obj_set_style_text_color(r->name, gold ? NOCSIF_GOLD : NOCSIF_BONE, 0);
        show(r->row, true);
    }
    for (int i = n; i < l->made; i++) show(l->rows[i].row, false);
}

/* ---- one tower -------------------------------------------------------------------------------------- */

typedef struct { cellscan_cell_t cell; lv_obj_t *why; } lw_t;
static lw_t *s_lw;

static void lw_hunt_cb(lv_event_t *e)
{
    (void)e;
    if (!s_lw) return;
    if (nocsif_ltemode_active()) nocsif_hunt_tower(&s_lw->cell);
    else nocsif_app_label_set(s_lw->why, lte_mode_go(&(nocsif_ltemode_plan_t){ .one_khz = lte_one_khz(), .hunt = true, .cell = s_lw->cell }));
}
static void lw_normal_cb(lv_event_t *e)
{
    (void)e;
    if (!s_lw) return;
    nocsif_app_toast(nocsif_ltewatch_accept(&s_lw->cell) ? TR("OK, that is normal here") : TR("no longer in the list"));
    nocsif_nav_back();
}

static lv_obj_t *lw_enter(void *arg)
{
    s_lw->cell = *(const cellscan_cell_t *)arg;
    lv_obj_t *content;
    lv_obj_t *scr = scaffold(TR("Tower"), TR("what it tells every phone"), &content);
    if (!scr) return NULL;
    const char *key, *why;
    char v[48];
    for (int i = 0; (why = TR(cellscan_reason(s_lw->cell.why, i))); i++) lte_caption(content, why, NOCSIF_GOLD, i ? 0 : 4, 0);
    if (s_lw->cell.why)
        lte_caption(content, s_lw->cell.why & CELLSCAN_WHY_ODD ? TR("worth a look, but no proof: networks rebuild their towers as well")
                                                               : TR("networks do that all the time"), NOCSIF_ASH, 2, 8);
    for (int nerd = 0; nerd < 2; nerd++) {
        if (nerd) lte_caption(content, TR("nerd details"), NOCSIF_GOLD, 16, 0);
        for (int k = 0; cellscan_detail(&s_lw->cell, nerd, k, &key, v, sizeof v); k++) act_row(content, key, v, NULL, NULL, NULL);
        if (nerd) continue;
        if (s_lw->cell.why && nocsif_ltemode_active()) nocsif_app_lora_pill(content, TR("This is normal"), lw_normal_cb);
        if (s_lw->cell.why & CELLSCAN_WHY_GONE) continue;
        const bool in = nocsif_ltemode_active();
        nocsif_app_lora_pill(content, in ? TR("Hunt this tower") : TR("Hunt it in LTE Mode"), lw_hunt_cb);
        if (!in) s_lw->why = lte_caption(content, TR("the watch restarts, then open Signal Hunt"), NOCSIF_ASH, 4, 0);
    }
    return scr;
}
static const nocsif_app_desc_t k_app_tower = { .id = "lte.tower", .title = "Tower", .enter = lw_enter, .state_size = sizeof(lw_t), .state = (void **)&s_lw };

void lte_tower_open(const cellscan_cell_t *cell)
{
    lv_obj_t *root = nocsif_app_open(&k_app_tower, (void *)cell);
    if (root) nocsif_nav_push(root);
}

/* ---- Find Towers ------------------------------------------------------------------------------------- */

static const struct { uint8_t kind; const char *name; } k_find[] = {
    { CELLSCAN_KIND_LTE, TRN("4G towers") }, { CELLSCAN_KIND_NR, TRN("5G towers") }, { CELLSCAN_KIND_BOTH, "4G + 5G" }, { CELLSCAN_KIND_OLD, "2G + 3G" },
    { CELLSCAN_KIND_ALL, TRN("Everything") },
};
enum { NFIND = sizeof k_find / sizeof k_find[0] };
typedef struct {
    lv_obj_t      *status, *idle, *est[NFIND], *only, *slow, *busy, *bar, *left, *at, *stop, *sum, *hint;
    lte_list_t     list;
    cellscan_box_t box;
    uint32_t       seq;
    bool           filled;
    int            want;       /* CELLSCAN_KIND_*: begin it as soon as the receiver is free */
} lf_t;
static lf_t *s_lf;

static void lf_estimates(bool known)
{
    char t[16], v[24];
    for (int i = 0; i < NFIND; i++) {
        const int kind = k_find[i].kind;
        if (khz_low(lte_one_khz()) && !(kind & CELLSCAN_KIND_OLD)) snprintf(v, sizeof v, TR("not there"));
        else if (s_one_khz)                  snprintf(v, sizeof v, TR("some seconds"));
        else if (kind == CELLSCAN_KIND_NR && !known) snprintf(v, sizeof v, TR("do 4G first"));
        else {
            span_text(lte_search_s(kind, known), t, sizeof t);
            snprintf(v, sizeof v, TR("about %s"), t);
        }
        nocsif_app_label_set(s_lf->est[i], v);
    }
    char o[72];
    if (lte_one_khz())                     snprintf(o, sizeof o, TR("only around %ld.%ld MHz (LTE Settings)"), (long)(s_one_khz / 1000), (long)(s_one_khz % 1000 / 100));
    else if (!lte_bands_text(o, sizeof o)) o[0] = 0;
    nocsif_app_label_set(s_lf->only, o);
    show(s_lf->only, o[0]);
    show(s_lf->slow, !known);
}

static void lf_tick(lv_timer_t *t)
{
    (void)t;
    if (!s_lf) return;
    struct nomodem_now n;
    nomodem_now(&n);
    if (s_lf->want && lte_receiver_free(&n) &&
        nomodem_scan(s_lf->want, k_lte[band_at(false)].band, k_nr[band_at(true)].band, lte_one_khz())) {
        s_lf->want = 0;
        nomodem_now(&n);
    }
    const bool busy = n.job == NOMODEM_SCAN;
    if (!s_lf->filled || n.list_seq != s_lf->seq) {
        s_lf->filled = true;
        s_lf->seq = n.list_seq;
        nomodem_cells(&s_lf->box);
        lte_list_fill(&s_lf->list, &s_lf->box);
    }
    char s[64], v[16];
    if (busy) {
        snprintf(s, sizeof s, TR("searching for %s"), n.now_kind == CELLSCAN_KIND_GSM ? "2G" : n.now_kind == CELLSCAN_KIND_UMTS ? "3G" : n.now_kind == CELLSCAN_KIND_NR ? "5G" : "4G");
        nocsif_app_label_set(s_lf->status, n.stopping ? TR("stopping") : n.waits ? TR("waiting: NFC or Sub-GHz is busy") : n.naming ? TR("found one: reading its name") : s);
        if (n.part >= 0) lv_bar_set_value(s_lf->bar, n.part, LV_ANIM_OFF);
        const unsigned took = (unsigned)(n.took_ms / 1000), here = (unsigned)(n.part_ms / 1000);      /* the time left: of this part */
        if (n.part >= 30 && here >= 5 && !n.stopping) {
            span_text((int)((int64_t)here * (1000 - n.part) / n.part), v, sizeof v);
            snprintf(s, sizeof s, TR("%d%% " NOCSIF_DOT " about %s left"), n.part / 10, v);
        } else snprintf(s, sizeof s, "%u:%02u", took / 60, took % 60);
        nocsif_app_label_set(s_lf->left, s);
        if (n.khz) snprintf(s, sizeof s, TR("now at %ld.%ld MHz"), (long)(n.khz / 1000), (long)(n.khz % 1000 / 100));
        else       snprintf(s, sizeof s, TR("tuning"));
        nocsif_app_label_set(s_lf->at, s);
        nocsif_app_label_set(s_lf->stop, n.stopping ? TR("Stopping") : TR("Stop"));
        const unsigned k = (unsigned)s_lf->box.ncells;
        if (k) snprintf(s, sizeof s, TR("%u tower%s so far"), k, k == 1 ? "" : "s");
        else   snprintf(s, sizeof s, TR("no tower yet"));
        nocsif_app_label_set(s_lf->sum, s);
        nocsif_app_label_set(s_lf->hint, TR("it goes on when you leave this screen"));
    } else {
        const char *w = n.job == NOMODEM_LISTEN && !s_lf->want ? NULL : lte_trouble(&n);
        nocsif_app_label_set(s_lf->status, w ? w : s_lf->want ? TR("starting") : TR("what should it look for?"));
        lf_estimates(n.xtal_known);
        cellscan_summary(&s_lf->box, s, sizeof s);
        const bool deaf = n.rc < 0 && !s_lf->box.ncells;      /* then "no towers found" would be wrong */
        nocsif_app_label_set(s_lf->sum, deaf ? "" : s);
        nocsif_app_label_set(s_lf->hint, deaf ? "" : n.low_missed ? TR("not at 850 and 900 MHz: the LoRa chip was busy") : s_lf->box.ncells ? TR("tap one to see more") : s_lf->box.kind != CELLSCAN_KIND_NONE ? TR("try near a window, or go outside") : "");
    }
    show(s_lf->busy, busy);
    show(s_lf->idle, !busy);
}

static void lf_go_cb(lv_event_t *e)
{
    const int kind = (int)(intptr_t)lv_event_get_user_data(e);
    if (!s_lf) return;
    if (khz_low(lte_one_khz()) && !(kind & CELLSCAN_KIND_OLD)) return;     /* its row says so */
    s_lf->want = kind;
    lf_tick(NULL);
}
static void lf_stop_cb(lv_event_t *e) { (void)e; nomodem_stop(); if (s_lf) lf_tick(NULL); }
static void lf_row_cb(lv_event_t *e)
{
    const uint32_t i = (uint32_t)(intptr_t)lv_event_get_user_data(e);
    if (s_lf && i < s_lf->box.ncells) lte_tower_open(&s_lf->box.cells[i]);
}

static lv_obj_t *lf_enter(void *arg)
{
    (void)arg;
    lv_obj_t *content;
    lv_obj_t *scr = scaffold(TR("Find Towers"), TR("2G to 5G cell towers"), &content);
    if (!scr) return NULL;
    s_lf->status = lte_caption(content, " ", NOCSIF_STEEL, 0, 2);

    s_lf->idle = column(content);
    for (int i = 0; i < NFIND; i++) act_row(s_lf->idle, TR(k_find[i].name), "", &s_lf->est[i], lf_go_cb, (void *)(intptr_t)k_find[i].kind);
    s_lf->only = lte_caption(s_lf->idle, "", NOCSIF_GOLD, 10, 0);
    s_lf->slow = lte_caption(s_lf->idle, TR("the first 4G search is slow: the radio tunes itself on a tower. after that all are faster."), NOCSIF_ASH, 10, 0);

    s_lf->busy = column(content);
    s_lf->bar  = progress_bar(s_lf->busy);
    s_lf->left = lte_caption(s_lf->busy, " ", NOCSIF_WHITE, 8, 0);
    s_lf->at   = lte_caption(s_lf->busy, " ", NOCSIF_ASH, 0, 0);
    s_lf->stop = nocsif_app_lora_pill(s_lf->busy, TR("Stop"), lf_stop_cb);

    s_lf->sum  = lte_caption(content, " ", NOCSIF_GOLD, 14, 0);
    s_lf->hint = lte_caption(content, " ", NOCSIF_ASH, 0, 0);
    lte_list_begin(&s_lf->list, content, lf_row_cb);
    lf_tick(NULL);
    ticks(scr, lf_tick, 300);
    return scr;
}
const nocsif_app_desc_t nocsif_app_lte_find = {
    .id = "lte.find", .title = "Find Towers", .icon = NOCSIF_ICON_PHONE, .enter = lf_enter, .state_size = sizeof(lf_t), .state = (void **)&s_lf,
};

const char *nocsif_lte_tag(void)
{
    if (!nocsif_ltemode_active()) return "";
    const char *t = nocsif_lte_find_tag();
    return t[0] ? t : nocsif_lte_watch_tag();
}

const char *nocsif_lte_find_tag(void)       /* the menu row's */
{
    static char s[24];
    struct nomodem_now n;
    nomodem_now(&n);
    if (n.job == NOMODEM_SCAN) { snprintf(s, sizeof s, n.part >= 0 ? "%d%%" : TR("busy"), n.part / 10); return s; }
    return n.rc < 0 ? "n/a" : "";
}

/* ---- where phones send ---------------------------------------------------------------------------------- */

int lte_where(const cellscan_box_t *box)
{
    const int w = nocsif_settings_get_i32(K_WHERE, -1);
    if (w >= 0 && w < phone_nwhere) return w;
    for (uint32_t i = 0; i < box->ncells && i < CELLSCAN_CELLS; i++)
        if (box->cells[i].flags & CELLSCAN_F_SIB1 && box->cells[i].mcc) return phone_guess(box->cells[i].mcc);
    return 0;
}
/* ---- Live Radio ------------------------------------------------------------------------------------------ */

enum { FALL_GAP = 2, FALL_H = 2 * LIVE_ROWS, PIC_H = LIVE_H + FALL_GAP + FALL_H };
typedef struct {
    lv_obj_t *view_lbl, *name_lbl, *from, *to, *what, *who, *mark;
    pic_t     pic;
    int       view, at;        /* at: the column asked about, -1 = none */
    uint32_t  seq;
    int64_t   touched_us;
    bool      begun;
    lv_color_t shade[16];
} lr_t;
static lr_t *s_lr;

static void lr_texts(void)
{
    char s[24];
    const struct live_view *k = &live_views[s_lr->view];
    nocsif_app_label_set(s_lr->name_lbl, k->name);
    snprintf(s, sizeof s, TR("%d of %d"), s_lr->view + 1, live_nviews);
    nocsif_app_label_set(s_lr->view_lbl, s);
    snprintf(s, sizeof s, "%ld", (long)(k->from / 1000));
    nocsif_app_label_set(s_lr->from, s);
    snprintf(s, sizeof s, TR("%ld MHz"), (long)(k->to / 1000));
    nocsif_app_label_set(s_lr->to, s);
}

NOCSIF_HOT static void lr_paint(const struct live *l)
{
    const pic_t *p = &s_lr->pic;
    pic_bars(p, 0, LIVE_H, l->bar);
    for (int r = 0; r < LIVE_ROWS; r++) {
        const uint8_t *src = l->fall + (size_t)((l->top + r) % LIVE_ROWS) * LIVE_W;
        lv_color_t *d = pic_row(p, LIVE_H + FALL_GAP + 2 * r);
        for (int x = 0; x < LIVE_W; x++) d[x] = s_lr->shade[src[x] & 15];
        memcpy(pic_row(p, LIVE_H + FALL_GAP + 2 * r + 1), d, LIVE_W * sizeof *d);
    }
    lv_obj_invalidate(p->obj);
}

static void lr_tick(lv_timer_t *t)
{
    (void)t;
    if (!s_lr) return;
    struct nomodem_now n;
    nomodem_now(&n);
    if (!s_lr->begun) {
        const char *w = lte_trouble(&n);
        s_lr->seq = n.live_seq;
        if (lte_receiver_free(&n)) s_lr->begun = nomodem_live(s_lr->view);
        else nocsif_app_label_set(s_lr->what, w ? w : " ");
        return;
    }
    if (n.job != NOMODEM_LIVE) { s_lr->begun = false; return; }       /* it ended by itself: again, or the reason */
    if (nocsif_nav_top() == lv_screen_active() && !nocsif_display_is_asleep() && esp_timer_get_time() - s_lr->touched_us < AWAKE_US)
        lv_display_trigger_activity(NULL);
    if (n.live_seq == s_lr->seq || !s_lr->pic.px) return;
    s_lr->seq = n.live_seq;
    const struct live *l = nomodem_live_lock();
    if (!l) return;
    const struct live_view *k = &live_views[s_lr->view];
    if (l->from != k->from || l->to != k->to || !l->any) { nomodem_live_unlock(); return; }      /* still the last one's */
    lr_paint(l);
    const int32_t khz = s_lr->at >= 0 ? live_khz(l, s_lr->at) : l->peak_khz;
    const int up = s_lr->at >= 0 ? (int)(l->level[s_lr->at] - l->floor) : l->peak_db;
    nomodem_live_unlock();
    char s[64];
    if (!khz) {
        nocsif_app_label_set(s_lr->what, TR("all quiet right now"));
        nocsif_app_label_set(s_lr->who, TR("tap the picture to ask what is there"));
        return;
    }
    snprintf(s, sizeof s, TR("%s %ld MHz, %s"), s_lr->at >= 0 ? TR("here:") : TR("loudest:"), (long)(khz / 1000), up < 6 ? TR("quiet") : up < 15 ? TR("weak") : up < 28 ? TR("loud") : TR("very loud"));
    nocsif_app_label_set(s_lr->what, s);
    live_what(khz, s, sizeof s);
    nocsif_app_label_set(s_lr->who, s);
}

static void lr_mark(int at)
{
    s_lr->at = at;
    show(s_lr->mark, at >= 0);
    if (at >= 0) lv_obj_set_x(s_lr->mark, at);
    lv_obj_set_style_text_color(s_lr->what, at >= 0 ? NOCSIF_GOLD : NOCSIF_WHITE, 0);
}
static void lr_view_cb(lv_event_t *e)
{
    (void)e;
    if (!s_lr) return;
    s_lr->touched_us = esp_timer_get_time();
    s_lr->view = (s_lr->view + 1) % live_nviews;
    lr_mark(-1);
    lr_texts();
    nocsif_app_label_set(s_lr->what, TR("listening"));
    nocsif_app_label_set(s_lr->who, " ");
    nomodem_live_view(s_lr->view);
}
static void lr_tap_cb(lv_event_t *e)
{
    lv_indev_t *in = lv_indev_active();
    if (!s_lr || !in) return;
    s_lr->touched_us = esp_timer_get_time();
    lv_point_t p;
    lv_indev_get_point(in, &p);
    lv_area_t a;
    lv_obj_get_coords(lv_event_get_current_target_obj(e), &a);
    const int at = LV_CLAMP(0, p.x - a.x1, LIVE_W - 1);
    lr_mark(s_lr->at >= 0 && LV_ABS(at - s_lr->at) < 12 ? -1 : at);         /* on the mark: away with it */
}
static void lr_exit(void *state)
{
    lr_t *v = state;
    if (v->begun) nomodem_stop();
    heap_caps_free(v->pic.px);
}
static lv_obj_t *lr_enter(void *arg)
{
    (void)arg;
    s_lr->at = -1;
    s_lr->touched_us = esp_timer_get_time();
    for (int i = 0; i < 16; i++)
        s_lr->shade[i] = i < 12 ? lv_color_mix(NOCSIF_VIOLET, lv_color_hex(0x0A0A0C), (uint8_t)(i * 255 / 12))
                                : lv_color_mix(lv_color_hex(0xF0F0F0), NOCSIF_VIOLET, (uint8_t)((i - 11) * 52));
    lv_obj_t *content;
    lv_obj_t *scr = scaffold(TR("Live Radio"), TR("what's in the air right now"), &content);
    if (!scr) return NULL;
    lv_obj_t *row = nocsif_app_action_row(content, "", NOCSIF_VIOLET, "", &s_lr->view_lbl, lr_view_cb, NULL);
    lv_obj_set_width(row, lv_pct(100));
    s_lr->name_lbl = lv_obj_get_child(row, 0);
    if (!pic_make(&s_lr->pic, content, LIVE_W, PIC_H)) return scr;
    memset(s_lr->pic.px, 0, (size_t)s_lr->pic.stride * PIC_H);
    lv_obj_set_style_margin_top(s_lr->pic.obj, 8, 0);
    lv_obj_add_flag(s_lr->pic.obj, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_add_event_cb(s_lr->pic.obj, lr_tap_cb, LV_EVENT_CLICKED, NULL);
    s_lr->mark = lv_obj_create(s_lr->pic.obj);
    lv_obj_remove_style_all(s_lr->mark);
    lv_obj_set_size(s_lr->mark, 1, PIC_H);
    lv_obj_set_style_bg_color(s_lr->mark, NOCSIF_WHITE, 0);
    lv_obj_set_style_bg_opa(s_lr->mark, LV_OPA_COVER, 0);
    lv_obj_add_flag(s_lr->mark, LV_OBJ_FLAG_HIDDEN);
    lv_obj_t *ends = lv_obj_create(content);
    lv_obj_remove_style_all(ends);
    lv_obj_set_size(ends, lv_pct(100), LV_SIZE_CONTENT);
    lv_obj_clear_flag(ends, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_flex_flow(ends, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(ends, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_t **const end[2] = { &s_lr->from, &s_lr->to };
    for (int i = 0; i < 2; i++) {
        *end[i] = lv_label_create(ends);
        lv_obj_add_style(*end[i], &nocsif_style_font_caption, 0);
        lv_obj_set_style_text_color(*end[i], NOCSIF_ASH, 0);
    }
    s_lr->what = lte_caption(content, TR("listening"), NOCSIF_WHITE, 8, 0);
    lv_obj_remove_style(s_lr->what, &nocsif_style_font_caption, 0);
    lv_obj_add_style(s_lr->what, &nocsif_style_font_name, 0);
    lv_obj_set_style_text_align(s_lr->what, LV_TEXT_ALIGN_CENTER, 0);
    s_lr->who = lte_caption(content, " ", NOCSIF_STEEL, 2, 0);
    lv_obj_set_style_text_align(s_lr->who, LV_TEXT_ALIGN_CENTER, 0);
    lr_texts();
    lr_tick(NULL);
    ticks(scr, lr_tick, 60);
    return scr;
}
const nocsif_app_desc_t nocsif_app_lte_live = {
    .id = "lte.live", .title = "Live Radio", .icon = NOCSIF_ICON_MON, .enter = lr_enter, .exit = lr_exit, .state_size = sizeof(lr_t), .state = (void **)&s_lr,
};

/* ---- the options (lte_ui.h) and LTE Settings: the bands, one frequency, the crystal, the self-test ----------- */

typedef struct { lte_opts_t o; lv_obj_t *test; bool want; /* the test, as soon as the receiver is free */ } lm_t;
static lm_t *s_lm;

static bool xtal_now(int32_t *ppb)      /* also before the mode */
{
    if (!nocsif_ltemode_active()) return nocsif_ltemode_xtal(ppb);
    struct nomodem_now n;
    nomodem_now(&n);
    *ppb = n.xtal_ppb;
    return n.xtal_known;
}

static bool s_pick_nr;
static void lb_pick_cb(lv_event_t *e)
{
    const int i = (int)(intptr_t)lv_event_get_user_data(e);
    nocsif_settings_set_i32(s_pick_nr ? K_BAND5 : K_BAND4, s_pick_nr ? k_nr[i].band : k_lte[i].band);
    s_one_khz = 0;
    nocsif_nav_back();
}
static void lm_band_cb(lv_event_t *e)
{
    s_pick_nr = lv_event_get_user_data(e) != NULL;
    lv_obj_t *content;
    lv_obj_t *scr = scaffold(s_pick_nr ? TR("5G Bands") : TR("4G Bands"), TR("look in one band only: faster"), &content);
    if (!scr) return;
    int32_t ppb;
    const bool known = xtal_now(&ppb);
    const int now = band_at(s_pick_nr);
    for (int i = 0; i < (s_pick_nr ? NNR : NLTE); i++) {
        char v[16] = "";
        span_text(s_pick_nr ? nr_seconds(i, known) : lte_seconds(i, known), v, sizeof v);
        lv_obj_set_width(nocsif_app_action_row(content, TR(s_pick_nr ? k_nr[i].name : k_lte[i].name), i == now ? NOCSIF_VIOLET : NOCSIF_BONE, v, NULL,
                                               lb_pick_cb, (void *)(intptr_t)i), lv_pct(100));
    }
    nocsif_nav_push(scr);
}

typedef struct { lv_obj_t *shown, *hint, *use; char typed[8]; } lq_t;
static lq_t *s_lq;
static int32_t typed_khz(const char *s)      /* 0: neither radio gets there */
{
    int32_t khz = 0;
    for (; *s && *s != '.'; s++) khz = khz * 10 + (*s - '0') * 1000;
    if (*s == '.' && s[1]) khz += (s[1] - '0') * 100;
    return (khz >= KHZ_MIN && khz <= KHZ_MAX) || khz_low(khz) ? khz : 0;
}
static void lq_show(void)
{
    const bool ok = typed_khz(s_lq->typed) != 0;
    lv_label_set_text(s_lq->shown, s_lq->typed[0] ? s_lq->typed : "2140.0");
    lv_obj_set_style_text_color(s_lq->shown, s_lq->typed[0] ? NOCSIF_WHITE : NOCSIF_ASH, 0);
    nocsif_app_label_set(s_lq->hint, strlen(s_lq->typed) < 4 || ok ? TR("looks 1 MHz to either side of it") : TR("1840 to 2780; for 2G and 3G also 870 to 893 and 926 to 959"));
    show(lv_obj_get_parent(s_lq->use), ok);
}
static void lq_key_cb(lv_event_t *e)
{
    lv_obj_t *kp = lv_event_get_target_obj(e);
    const char *k = lv_buttonmatrix_get_button_text(kp, lv_buttonmatrix_get_selected_button(kp));
    if (!s_lq || !k) return;
    char *const t = s_lq->typed;
    const size_t n = strlen(t);
    const char *dot = strchr(t, '.');
    if (!strcmp(k, "del")) { if (n) t[n - 1] = 0; }
    else if (k[0] == '.' ? !dot && n >= 3 : dot ? !dot[1] : n < 4) t[n] = k[0], t[n + 1] = 0;          /* 2140.5 */
    lq_show();
}
static void lq_use_cb(lv_event_t *e)
{
    (void)e;
    const int32_t khz = s_lq ? typed_khz(s_lq->typed) : 0;
    if (!khz) return;
    s_one_khz = khz;
    nocsif_nav_back();
}
static lv_obj_t *lq_enter(void *arg)
{
    (void)arg;
    lv_obj_t *content;
    lv_obj_t *scr = scaffold(TR("Frequency"), TR("in MHz"), &content);
    if (!scr) return NULL;
    s_lq->shown = lv_label_create(content);
    lv_obj_set_width(s_lq->shown, lv_pct(100));
    lv_obj_set_style_text_align(s_lq->shown, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_add_style(s_lq->shown, &nocsif_style_font_hero, 0);
    s_lq->hint = lte_caption(content, " ", NOCSIF_STEEL, 2, 6);
    lv_obj_set_style_text_align(s_lq->hint, LV_TEXT_ALIGN_CENTER, 0);
    static const char *map[] = { "1", "2", "3", "\n", "4", "5", "6", "\n", "7", "8", "9", "\n", ".", "0", "del", "" };
    lv_obj_t *kp = lv_buttonmatrix_create(content);
    lv_buttonmatrix_set_map(kp, map);
    lv_obj_set_size(kp, lv_pct(100), 208);
    lv_obj_set_style_bg_opa(kp, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(kp, 0, 0);
    lv_obj_set_style_pad_all(kp, 4, 0);
    lv_obj_set_style_bg_color(kp, NOCSIF_KEY, LV_PART_ITEMS);
    lv_obj_set_style_bg_opa(kp, LV_OPA_COVER, LV_PART_ITEMS);
    lv_obj_set_style_text_color(kp, NOCSIF_BONE, LV_PART_ITEMS);
    lv_obj_add_style(kp, &nocsif_style_row_name, LV_PART_ITEMS);
    lv_obj_set_style_radius(kp, 4, LV_PART_ITEMS);
    lv_obj_set_style_border_width(kp, 0, LV_PART_ITEMS);
    lv_obj_add_flag(kp, LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_add_event_cb(kp, lq_key_cb, LV_EVENT_VALUE_CHANGED, NULL);
    s_lq->use = nocsif_app_lora_pill(content, TR("Use it"), lq_use_cb);
    lq_show();
    return scr;
}
static const nocsif_app_desc_t k_app_freq = { .id = "lte.freq", .title = "Frequency", .enter = lq_enter, .state_size = sizeof(lq_t), .state = (void **)&s_lq };

static void lm_one_cb(lv_event_t *e)
{
    (void)e;
    if (lte_one_khz()) { s_one_khz = 0; return; }    /* it was on: off. The tick shows it */
    lv_obj_t *root = nocsif_app_open(&k_app_freq, NULL);
    if (root) nocsif_nav_push(root);
}
static void lm_xtal_cb(lv_event_t *e)
{
    lte_opts_t *const o = lv_event_get_user_data(e);
    int32_t ppb;
    if (!xtal_now(&ppb)) return;
    if (!o->armed_ms || lv_tick_elaps(o->armed_ms) >= 4000) { o->armed_ms = lv_tick_get() | 1; return; }
    o->armed_ms = 0;
    if (nocsif_ltemode_active()) o->forget = true;      /* the tick: as soon as the receiver is free */
    else nocsif_ltemode_forget_xtal();
}

static int where_shown(void)      /* by the last search's towers, unless it was chosen */
{
    int w = nocsif_settings_get_i32(K_WHERE, -1);
    cellscan_box_t *b = w >= 0 && w < phone_nwhere ? NULL : lv_malloc_zeroed(sizeof *b);
    if (!b) return w >= 0 && w < phone_nwhere ? w : 0;
    if (nocsif_ltemode_active()) nomodem_cells(b);
    else if (!cellscan_box_read(b)) b->ncells = 0;
    w = lte_where(b);
    lv_free(b);
    return w;
}
const char *lte_where_name(void) { return phone_where[where_shown()].name; }
void lte_where_next(void) { nocsif_settings_set_i32(K_WHERE, (where_shown() + 1) % phone_nwhere); }
static void lm_where_cb(lv_event_t *e)
{
    lte_opts_t *const o = lv_event_get_user_data(e);
    lte_where_next();
    nocsif_app_label_set(o->where, lte_where_name());
}

void lte_opts_make(lte_opts_t *o, lv_obj_t *content)
{
    act_row(content, TR("4G bands"), "", &o->b4, lm_band_cb, NULL);
    act_row(content, TR("5G bands"), "", &o->b5, lm_band_cb, (void *)1);
    act_row(content, TR("One frequency"), "", &o->one, lm_one_cb, NULL);
    act_row(content, TR("Where you are"), lte_where_name(), &o->where, lm_where_cb, o);
    lte_caption(content, TR("phones send on other frequencies in other countries: for hunting them"), NOCSIF_ASH, 4, 4);
    act_row(content, TR("Radio tuning"), "", &o->xtal, lm_xtal_cb, o);
    lte_caption(content, TR("by the LoRa chip or a 4G tower: makes searches faster"), NOCSIF_ASH, 4, 4);
    lte_opts_tick(o);
}

void lte_opts_tick(lte_opts_t *o)
{
    char s[40];
    int32_t ppb;
    const int32_t khz = lte_one_khz();
    if (o->forget) {
        struct nomodem_now n;
        nomodem_now(&n);
        if (lte_receiver_free(&n) && nomodem_forget_xtal()) o->forget = false;
    }
    nocsif_app_label_set(o->b4, TR(k_lte[band_at(false)].name));
    nocsif_app_label_set(o->b5, TR(k_nr[band_at(true)].name));
    if (khz) snprintf(s, sizeof s, TR("%ld.%ld MHz " NOCSIF_DOT " tap: off"), (long)(khz / 1000), (long)(khz % 1000 / 100));
    nocsif_app_label_set(o->one, khz ? s : TR("off"));
    if (o->armed_ms && lv_tick_elaps(o->armed_ms) >= 4000) o->armed_ms = 0;
    const bool known = xtal_now(&ppb);
    snprintf(s, sizeof s, TR("%+.1f ppm"), ppb / 1000.0);
    nocsif_app_label_set(o->xtal, !known ? TR("not yet") : o->armed_ms ? TR("tap again: forget") : s);
}

static void lm_test_cb(lv_event_t *e)
{
    (void)e;
    struct nomodem_now n;
    nomodem_now(&n);
    if (n.job == NOMODEM_TEST) nomodem_stop();
    else if (s_lm) s_lm->want = true;
}
static void lm_tick(lv_timer_t *t)
{
    (void)t;
    if (!s_lm) return;
    struct nomodem_now n;
    nomodem_now(&n);
    if (s_lm->want && lte_receiver_free(&n) && nomodem_test()) s_lm->want = false, nomodem_now(&n);
    char s[40];
    lte_opts_tick(&s_lm->o);
    if (n.job == NOMODEM_TEST)    snprintf(s, sizeof s, n.stopping ? TR("stopping") : TR("%d of %d " NOCSIF_DOT " tap: stop"), n.done, n.of);
    else if (n.rc)                snprintf(s, sizeof s, "%s", n.rc == 1 ? TR("starting") : TR("no receiver"));
    else if (n.of && n.wrong)     snprintf(s, sizeof s, TR("%d of %d wrong"), n.wrong, n.done);
    else if (n.of)                snprintf(s, sizeof s, n.done == n.of ? TR("passed (%d)") : TR("stopped at %d"), n.done);
    else                          snprintf(s, sizeof s, TR("run"));
    nocsif_app_label_set(s_lm->test, s);
}
static lv_obj_t *lm_enter(void *arg)
{
    (void)arg;
    lv_obj_t *content;
    lv_obj_t *scr = scaffold(TR("LTE Settings"), TR("bands " NOCSIF_DOT " tuning " NOCSIF_DOT " self-test"), &content);
    if (!scr) return NULL;
    lte_opts_make(&s_lm->o, content);
    act_row(content, TR("Self-test"), "", &s_lm->test, lm_test_cb, NULL);
    lte_caption(content, TR("decodes made-up towers, and is it fast enough?"), NOCSIF_ASH, 4, 4);
    nocsif_app_content_line(content,
        TR("It only listens and never sends. Calls and texts are encrypted: it can't read those. "
        "The receiver is based on github.com/jonathanmuller/NoModem (AGPL-3.0)."), &nocsif_mono_11, NOCSIF_ASH, 12);
    lm_tick(NULL);
    ticks(scr, lm_tick, 300);
    return scr;
}
const nocsif_app_desc_t nocsif_app_lte_settings = {
    .id = "lte.settings", .title = "LTE Settings", .icon = NOCSIF_ICON_SYS, .enter = lm_enter, .state_size = sizeof(lm_t), .state = (void **)&s_lm,
};

/* ---- in the background ------------------------------------------------------------------------------------ */

const char *nocsif_lte_bg_tick(void)
{
    static bool was;
    static char s[48];
    struct nomodem_now n;
    nomodem_now(&n);
    const bool scan = n.job == NOMODEM_SCAN, ended = was && !scan;
    was = scan;
    if (!ended || s_lf) return NULL;
    cellscan_box_t *b = lv_malloc(sizeof *b);
    if (!b) return NULL;
    nomodem_cells(b);
    const bool stopped = b->stopped;                /* by the user, or for another tool */
    char t[40];
    cellscan_summary(b, t, sizeof t);
    lv_free(b);
    if (stopped) return NULL;
    snprintf(s, sizeof s, TR("LTE: %s"), n.rc < 0 ? TR("the radio went silent") : t);
    return s;
}
