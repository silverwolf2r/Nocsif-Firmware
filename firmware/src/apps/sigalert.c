/*
 * NocSif — Signal Alerts (lora.alert): up to 8 watches on Sub-GHz frequencies, all running in the background.
 *
 * A watch is one frequency or a range, a strength to alert at (stronger = closer) and a name. While "Background
 * watch" is on, the LoRa worker goes through all of them in turn (lora.h: nocsif_lora_watch_*) and the shell's
 * header tick calls nocsif_sigalert_tick() every ~0.5 s, screen on or off. A CATCH is a reading at or above the
 * watch's strength AND 10 dB above the quiet level there; one is enough, because short bursts are only ever seen
 * once. Each watch then holds its own alert back for 2 minutes. The omit list (known local carriers) counts for
 * ranges only: a frequency somebody entered by itself is meant.
 *
 * The radio is shared: everything in nocsif_lora_hold_t pauses the watches, the Cell-Band watch gets one window a
 * minute, and Meshtastic excludes them (turning one on turns the other off). Settings: la_en, la_saver, la_dist,
 * and one string per watch, la_w0..la_w7: "on|lo kHz|hi kHz|sensitivity|dBm|name". The single watch of older
 * versions (la_lo, la_hi, la_sens, la_rssi, la_name) becomes the first one; its keys are left alone.
 */
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "i18n.h"
#include "apps/apps.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "lora.h"
#include "coex.h"
#include "lvgl.h"
#include "settings.h"
#include "ui.h"
#include "ui_nav.h"
#include "ui_theme.h"

#define WATCHES       NOCSIF_LORA_WATCHES
#define NAME_MAX_     24
#define SEC           1000000LL
#define BOOT_GRACE_US (25 * SEC)    /* settle after boot before the first listening */
#define PERIOD_US     (30 * SEC)    /* battery saver: from one listening to the next ... */
#define SAMPLE_US     (6 * SEC)     /* ... which lasts this long */
#define RESUME_US     (2 * SEC)     /* go on this long after whatever had the radio */
#define CELL_EVERY_US (60 * SEC)    /* the Cell-Band watch's turn, while both are on */
#define REARM_US      (120 * SEC)   /* per watch: one emitter does not spam */
#define GUARD_DB      10            /* a catch is also this far above the quiet level */
#define FEW_BINS      8             /* a range with at least this many places has its median as the quiet level */
#define THR_MIN       (-120)
#define THR_MAX       (-20)

/* What the watch is doing. From ST_HOLD on: nocsif_lora_hold_t + ST_HOLD - 1. */
enum { ST_OFF, ST_LISTEN, ST_IDLE, ST_HOLD, ST_DMA = ST_HOLD + NOCSIF_HOLD_N - 1, ST_EMPTY, ST_N };
static const char *const k_st_key[ST_N] = { "off", "listen", "idle", "boot", "trmode", "usb_msc", "download", "safe", "fg", "cell", "dma", "empty" };

typedef struct {
    bool     used, on;
    uint8_t  sens;                  /* 0 near, 1 medium, 2 far, 3 own */
    int16_t  thr;                   /* dBm */
    int32_t  lo, hi;                /* kHz */
    char     name[NAME_MAX_];       /* "" = its frequency is its name */
} watch_t;

typedef struct {                    /* RAM only */
    int64_t  cool_us, catch_us, top_us;
    float    quiet;                 /* dBm, 0 = not known yet */
    int      top;                   /* strongest reading of the last 10 s, dBm */
    int      catch_dbm, catch_khz, max_dbm;
    int      pend_dbm, pend_khz;
    bool     pend;                  /* an alert to give out */
    uint32_t catches, alerts, held, passes, pass_ms, unread;
} watch_run_t;

typedef struct {
    watch_t     w[WATCHES];
    watch_run_t r[WATCHES];
    bool        loaded, en, saver, dist;
    bool        changed;            /* the list is different from what the radio goes through */
    uint8_t     state;
    uint32_t    plan;               /* what the worker was asked to watch, 0 = nothing */
    uint8_t     map[WATCHES];       /* window of the plan -> watch */
    int         nmap;
    int64_t     next_us, end_us, sess_us, last_us, cell_us;
    nocsif_lora_watch_read_t rd;
    /* counters (bridge `lal`) */
    uint32_t    ms[ST_N], sessions, stalls, backoffs, dma_min, cell_turns;
    int64_t     since_us;
    /* a request of the bridge, taken by the next tick */
    volatile bool req;
    char        req_a[8], req_name[NAME_MAX_];
    int         req_w, req_lo, req_hi, req_thr, req_v;
} sigalert_t;
static sigalert_t *A;               /* PSRAM, from the first tick on */

static bool model(void)
{
    if (!A && (A = heap_caps_calloc(1, sizeof *A, MALLOC_CAP_SPIRAM)) != NULL) {
        A->dma_min  = UINT32_MAX;
        A->since_us = esp_timer_get_time();
    }
    return A != NULL;
}

/* ---- the list ---- */
static int preset_dbm(int sens) { return sens == 0 ? -55 : sens == 1 ? -75 : -95; }
static const char *sens_name(int s) { return s == 0 ? TR("near") : s == 1 ? TR("medium") : s == 2 ? TR("far") : TR("own"); }

static void khz_text(int32_t khz, char *out, size_t n)
{
    const int f = khz % 1000;
    if (f == 0)           snprintf(out, n, "%d", (int)(khz / 1000));
    else if (f % 10 == 0) snprintf(out, n, "%d.%02d", (int)(khz / 1000), f / 10);
    else                  snprintf(out, n, "%d.%03d", (int)(khz / 1000), f);
}
static void window_text(const watch_t *w, char *out, size_t n)
{
    char a[12], b[12];
    khz_text(w->lo, a, sizeof a);
    khz_text(w->hi, b, sizeof b);
    if (w->lo == w->hi) snprintf(out, n, TR("%s MHz"), a);
    else                snprintf(out, n, TR("%s\xE2\x80\x93%s MHz"), a, b);
}
static void name_text(const watch_t *w, char *out, size_t n)
{
    if (w->name[0]) snprintf(out, n, "%s", w->name);
    else            window_text(w, out, n);
}

/* "433.92", or "902-928" */
static bool window_parse(const char *s, int32_t *lo, int32_t *hi)
{
    char *end;
    const float a = strtof(s, &end);
    if (end == s) return false;
    while (*end == ' ') end++;
    float b = a;
    if (*end == '-') {
        const char *q = end + 1;
        b = strtof(q, &end);
        if (end == q) return false;
        while (*end == ' ') end++;
    }
    if (*end) return false;
    const float l = a < b ? a : b, h = a < b ? b : a;
    if (!(l >= NOCSIF_LORA_RANGE_MIN_MHZ && h <= NOCSIF_LORA_RANGE_MAX_MHZ)) return false;
    *lo = (int32_t)lroundf(l * 1000.0f);
    *hi = (int32_t)lroundf(h * 1000.0f);
    return true;
}

static void watch_save(int i)
{
    char key[8], v[72];
    snprintf(key, sizeof key, "la_w%d", i);
    const watch_t *w = &A->w[i];
    if (!w->used) { nocsif_settings_erase(key); return; }
    snprintf(v, sizeof v, "%d|%d|%d|%d|%d|%s", w->on, (int)w->lo, (int)w->hi, w->sens, w->thr, w->name);
    nocsif_settings_set_str(key, v);
}

static void watch_changed(int i)    /* its place in the plan and what was learned about it are void */
{
    memset(&A->r[i], 0, sizeof A->r[i]);
    A->r[i].top = A->r[i].max_dbm = -999;
    A->changed = true;
    watch_save(i);
}

static int watch_add(int32_t lo, int32_t hi, int sens, int thr, const char *name)
{
    for (int i = 0; i < WATCHES; i++) {
        if (A->w[i].used) continue;
        A->w[i] = (watch_t){ .used = true, .on = true, .sens = (uint8_t)sens, .thr = (int16_t)thr, .lo = lo, .hi = hi };
        snprintf(A->w[i].name, sizeof A->w[i].name, "%s", name);
        watch_changed(i);
        return i;
    }
    return -1;
}

static void load(void)
{
    A->loaded = true;
    A->en    = nocsif_settings_get_i32("la_en", 0) != 0;
    A->saver = nocsif_settings_get_i32("la_saver", 0) != 0;
    A->dist  = nocsif_settings_get_i32("la_dist", 0) != 0;
    if (nocsif_settings_get_i32("la_ver", 0) < 2) {            /* the one watch of older versions, if there was one */
        const int32_t lo = nocsif_settings_get_i32("la_lo", -1), hi = nocsif_settings_get_i32("la_hi", -1);
        if (A->en || lo > 0 || hi > 0) {
            char nm[NAME_MAX_];
            nocsif_settings_get_str("la_name", nm, sizeof nm, "Signal alert");
            const int32_t a = (lo > 0 ? lo : 90200) * 10, b = (hi > 0 ? hi : 92800) * 10;
            watch_add(a < b ? a : b, a < b ? b : a, (int)nocsif_settings_get_i32("la_sens", 1) & 3,
                      (int)nocsif_settings_get_i32("la_rssi", -75), nm);
        }
        nocsif_settings_set_i32("la_ver", 2);
        return;
    }
    for (int i = 0; i < WATCHES; i++) {
        char key[8], v[72];
        snprintf(key, sizeof key, "la_w%d", i);
        nocsif_settings_get_str(key, v, sizeof v, "");
        int on, lo, hi, sens, thr, at = 0;
        A->r[i].top = A->r[i].max_dbm = -999;
        if (sscanf(v, "%d|%d|%d|%d|%d|%n", &on, &lo, &hi, &sens, &thr, &at) < 5 || at == 0) continue;
        if (lo < 150000 || hi > 960000 || hi < lo) continue;
        A->w[i] = (watch_t){ .used = true, .on = on != 0, .sens = (uint8_t)(sens & 3), .thr = (int16_t)thr, .lo = lo, .hi = hi };
        snprintf(A->w[i].name, sizeof A->w[i].name, "%s", v + at);
    }
    A->changed = true;
}

static int count(bool on_only)
{
    int n = 0;
    for (int i = 0; i < WATCHES; i++) n += A->w[i].used && (A->w[i].on || !on_only);
    return n;
}

bool nocsif_sigalert_on(void) { return A && A->en; }
bool nocsif_sigalert_sampling(void) { return A && A->plan != 0; }
void nocsif_sigalert_set(bool on)
{
    if (!model()) return;
    if (!A->loaded) load();
    if (A->en == on) return;
    A->en = on;
    nocsif_settings_set_i32("la_en", on);
    A->next_us = esp_timer_get_time();              /* the user waits for it: at once */
    if (on && nocsif_mesh_on()) {
        nocsif_mesh_set(false);
        nocsif_app_toast(TR("Meshtastic is off now: both need the radio"));
    }
}

/* ---- in the background ---- */
static void release(void)
{
    if (A->plan || nocsif_lora_watching()) nocsif_lora_watch_stop();
    A->plan = 0;
}

static int cmp_i16(const void *a, const void *b) { return *(const int16_t *)a - *(const int16_t *)b; }

/* A step hears half its bandwidth to either side, so a known carrier anywhere in there explains the reading. */
static bool omitted(float mhz, float half)
{
    return nocsif_lora_omit_contains(mhz) || nocsif_lora_omit_contains(mhz - half) || nocsif_lora_omit_contains(mhz + half);
}

/* What was read at one watch since the last tick. */
static void evaluate(int i, int64_t now)
{
    const watch_t *w = &A->w[i];
    watch_run_t   *r = &A->r[i];
    const nocsif_lora_watch_read_t *d = &A->rd;
    r->passes = d->passes, r->pass_ms = d->pass_ms, r->unread = d->unread;

    float quiet;
    if (d->bins >= FEW_BINS) {
        int16_t v[NOCSIF_LORA_WATCH_BINS];
        int n = 0;
        for (int k = 0; k < d->bins; k++) if (d->cur_x2[k] != NOCSIF_LORA_WATCH_NONE) v[n++] = d->cur_x2[k];
        if (!n) return;
        qsort(v, n, sizeof v[0], cmp_i16);
        quiet = v[n / 2] / 2.0f;
        r->quiet = r->quiet == 0 ? quiet : r->quiet + (quiet - r->quiet) / 8;
        if (quiet > r->quiet) quiet = r->quiet;                /* a wide burst lifts one round's median */
    } else {                                                   /* few places: follow the low readings, slowly upwards. A sender that */
        float low = 0;                                         /* never pauses must not become "quiet", so -98 dBm is the most */
        for (int k = 0; k < d->bins; k++)
            if (d->cur_x2[k] != NOCSIF_LORA_WATCH_NONE && (low == 0 || d->cur_x2[k] / 2.0f < low)) low = d->cur_x2[k] / 2.0f;
        if (low == 0) return;
        r->quiet = r->quiet == 0 ? low : r->quiet + (low - r->quiet) / (low < r->quiet ? 4 : 64);
        if (r->quiet > -98) r->quiet = -98;
        quiet = r->quiet;
    }

    const float need = w->thr > quiet + GUARD_DB ? w->thr : quiet + GUARD_DB;
    int best = -999, best_khz = 0, top = -999;
    for (int k = 0; k < d->bins; k++) {
        if (d->max_x2[k] == NOCSIF_LORA_WATCH_NONE) continue;
        const int dbm = (int)lroundf(d->max_x2[k] / 2.0f);
        if (dbm > top) top = dbm;
        if (dbm < need || dbm <= best) continue;
        const float f = d->mhz0 + (float)k * d->step_mhz;
        if (d->bins > 1 && omitted(f, d->bw_khz / 2000.0f)) continue;
        best = dbm, best_khz = (int)lroundf(f * 1000.0f);
    }
    if (top > r->max_dbm) r->max_dbm = top;
    if (top >= r->top || now - r->top_us > 10 * SEC) r->top = top, r->top_us = now;
    if (best == -999) return;
    r->catches++;
    r->catch_us = now, r->catch_dbm = best, r->catch_khz = best_khz;
    if (now < r->cool_us) { r->held++; return; }
    r->cool_us = now + REARM_US;
    r->alerts++;
    r->pend = true, r->pend_dbm = best, r->pend_khz = best_khz;
}

/* A crude distance: assumes -35 dBm at 1 m and an exponent of 2.7. The sender's real power is not known, so this
 * is a ballpark figure and is labelled as one wherever it shows. */
static void distance_text(int dbm, char *out, size_t n)
{
    const double d = pow(10.0, (-35.0 - dbm) / 27.0);
    if      (d < 1.0)    snprintf(out, n, "<1 m");
    else if (d < 1000.0) snprintf(out, n, "~%d m", (int)(d + 0.5));
    else                 snprintf(out, n, TR("~%.1f km"), d / 1000.0);
}

static bool alert_out(char *title, size_t nt, char *body, size_t nb, float *lo, float *hi)
{
    for (int i = 0; i < WATCHES; i++) {
        watch_run_t *r = &A->r[i];
        const watch_t *w = &A->w[i];
        if (!r->pend) continue;
        r->pend = false;
        if (!w->used) continue;
        char f[12], d[16] = "";
        khz_text(r->pend_khz / 10 * 10, f, sizeof f);
        name_text(w, title, nt);
        if (A->dist) distance_text(r->pend_dbm, d, sizeof d);
        snprintf(body, nb, TR("%d dBm at %s MHz%s%s%s"), r->pend_dbm, f, d[0] ? " " NOCSIF_DOT " " : "", d, d[0] ? TR(" (rough)") : "");
        *lo = w->lo / 1000.0f, *hi = w->hi / 1000.0f;           /* a tap opens Band Survey there */
        if (*hi - *lo < 2.0f) {
            const float mid = (*lo + *hi) / 2;
            *lo = mid - 1 < NOCSIF_LORA_RANGE_MIN_MHZ ? NOCSIF_LORA_RANGE_MIN_MHZ : mid - 1;
            *hi = *lo + 2 > NOCSIF_LORA_RANGE_MAX_MHZ ? NOCSIF_LORA_RANGE_MAX_MHZ : *lo + 2;
        }
        return true;
    }
    return false;
}

static void take_request(void)
{
    const char *a = A->req_a;
    const int   i = A->req_w;
    const bool  have = i >= 0 && i < WATCHES && A->w[i].used;
    if      (!strcmp(a, "en"))    nocsif_sigalert_set(A->req_v != 0);
    else if (!strcmp(a, "saver")) nocsif_settings_set_i32("la_saver", A->saver = A->req_v != 0);
    else if (!strcmp(a, "add") && A->req_lo >= 150000 && A->req_hi <= 960000 && A->req_hi >= A->req_lo)
        (void)watch_add(A->req_lo, A->req_hi, 3, A->req_thr, A->req_name);
    else if (!strcmp(a, "on") && have)  { A->w[i].on = A->req_v != 0; watch_changed(i); }
    else if (!strcmp(a, "del") && have) { A->w[i].used = false; watch_changed(i); }
    else if (!strcmp(a, "reset")) {
        memset(A->ms, 0, sizeof A->ms);
        A->sessions = A->stalls = A->backoffs = A->cell_turns = 0;
        A->dma_min  = UINT32_MAX;
        A->since_us = esp_timer_get_time();
        for (int k = 0; k < WATCHES; k++) {
            watch_run_t *r = &A->r[k];
            r->catches = r->alerts = r->held = 0, r->max_dbm = -999, r->catch_us = 0;
        }
    }
    A->req = false;
}

static int step(nocsif_lora_hold_t hold, int64_t now)    /* -> the new state */
{
    if (!A->en) { release(); A->next_us = 0; return ST_OFF; }
    if (hold != NOCSIF_HOLD_NONE) { release(); A->next_us = now + RESUME_US; return ST_HOLD + (int)hold - 1; }
    if (!count(true)) { release(); return ST_EMPTY; }
    if (A->next_us == 0) A->next_us = now + BOOT_GRACE_US;

    if (A->plan && !A->changed) {
        if (nocsif_lora_watching() != A->plan) {
            if (now - A->sess_us < 3 * SEC) return ST_LISTEN;  /* the worker is still getting there */
            A->stalls++;                                       /* it was torn down, or another mode was quicker */
            release();
            A->next_us = now + RESUME_US;
            return ST_IDLE;
        }
        for (int k = 0; k < A->nmap; k++)
            if (nocsif_lora_watch_drain(k, &A->rd)) evaluate(A->map[k], now);
        if (A->saver && now >= A->end_us) {
            release();
            A->next_us = now + (PERIOD_US - SAMPLE_US);
            return ST_IDLE;
        }
        if (!A->saver && now >= A->cell_us && nocsif_settings_get_i32("cm_watch", 0)) {
            release();
            A->cell_us = now + CELL_EVERY_US;
            A->cell_turns++;
            A->next_us = now + RESUME_US;
            return ST_HOLD + NOCSIF_HOLD_CELL - 1;
        }
        return ST_LISTEN;
    }
    if (!A->plan && now < A->next_us) return A->state == ST_DMA ? ST_DMA : ST_IDLE;

    if (!nocsif_lora_available()) {
        const uint32_t lg = (uint32_t)nocsif_int_dma_largest();
        if (lg < A->dma_min) A->dma_min = lg;
    }
    nocsif_lora_win_t win[WATCHES];
    A->nmap = 0;
    for (int i = 0; i < WATCHES; i++)
        if (A->w[i].used && A->w[i].on) {
            win[A->nmap] = (nocsif_lora_win_t){ A->w[i].lo / 1000.0f, A->w[i].hi / 1000.0f };
            A->map[A->nmap++] = (uint8_t)i;
        }
    A->plan = nocsif_app_lora_bg_ready() ? nocsif_lora_watch_start(win, A->nmap) : 0;
    if (!A->plan) { A->backoffs++; A->next_us = now + 5 * SEC; return ST_DMA; }
    A->changed = false;
    A->sess_us = now;
    A->end_us  = now + SAMPLE_US;
    if (A->cell_us < now) A->cell_us = now + CELL_EVERY_US;
    A->sessions++;
    return ST_LISTEN;
}

bool nocsif_sigalert_tick(nocsif_lora_hold_t hold, char *title, size_t nt, char *body, size_t nb, float *lo, float *hi)
{
    if (!model()) return false;
    const int64_t now = esp_timer_get_time();
    if (A->last_us && now - A->last_us < 10 * SEC) A->ms[A->state] += (uint32_t)((now - A->last_us) / 1000);
    A->last_us = now;
    if (hold == NOCSIF_HOLD_BOOT) { A->state = ST_HOLD; return false; }
    if (!A->loaded) load();
    if (A->req) take_request();
    A->state = (uint8_t)step(hold, now);
    return A->en && alert_out(title, nt, body, nb, lo, hi);
}

/* ---- bridge `lal` (any task: reads the PSRAM block only, a torn read is harmless) ---- */
void nocsif_ui_lal_json(char *out, size_t n, int i)
{
    if (!A) { snprintf(out, n, "\"note\":\"not started yet\""); return; }
    const int64_t now = esp_timer_get_time();
    if (i >= 0) {
        if (i >= WATCHES || !A->w[i].used) { snprintf(out, n, "\"w\":%d,\"used\":0", i); return; }
        const watch_t *w = &A->w[i];
        const watch_run_t *r = &A->r[i];
        snprintf(out, n, "\"w\":%d,\"used\":1,\"on\":%d,\"lo_khz\":%d,\"hi_khz\":%d,\"thr\":%d,\"quiet\":%.1f,\"top\":%d,\"max\":%d,"
                 "\"passes\":%u,\"pass_ms\":%u,\"unread\":%u,\"catches\":%u,\"alerts\":%u,\"held\":%u,\"catch\":{\"dbm\":%d,\"khz\":%d,\"ago_s\":%d}",
                 i, w->on, (int)w->lo, (int)w->hi, w->thr, (double)r->quiet, r->top, r->max_dbm, (unsigned)r->passes, (unsigned)r->pass_ms,
                 (unsigned)r->unread, (unsigned)r->catches, (unsigned)r->alerts, (unsigned)r->held, r->catch_dbm, r->catch_khz,
                 r->catch_us ? (int)((now - r->catch_us) / SEC) : -1);
        return;
    }
    int o = snprintf(out, n, "\"en\":%d,\"saver\":%d,\"state\":\"%s\",\"watches\":%d,\"on\":%d,\"settle_ms\":%d,\"for_s\":%d,\"t_s\":{",
                     A->en, A->saver, k_st_key[A->state < ST_N ? A->state : 0], count(false), count(true),
                     nocsif_lora_watch_settle_ms(0), (int)((now - A->since_us) / SEC));
    for (int k = 0, c = 0; k < ST_N && o < (int)n; k++)
        if (A->ms[k] >= 1000) o += snprintf(out + o, n - o, "%s\"%s\":%u", c++ ? "," : "", k_st_key[k], (unsigned)(A->ms[k] / 1000));
    if (o < (int)n) o += snprintf(out + o, n - o, "},\"sessions\":%u,\"stalls\":%u,\"backoffs\":%u,\"dma_min\":%d,\"cell_turns\":%u,\"list\":[",
                  (unsigned)A->sessions, (unsigned)A->stalls, (unsigned)A->backoffs, A->dma_min == UINT32_MAX ? -1 : (int)A->dma_min, (unsigned)A->cell_turns);
    for (int k = 0, c = 0; k < WATCHES && o < (int)n; k++)
        if (A->w[k].used) o += snprintf(out + o, n - o, "%s[%d,%d,%d,%d,%u,%u]", c++ ? "," : "", k, A->w[k].on, (int)A->w[k].lo, (int)A->w[k].hi,
                                        (unsigned)A->r[k].pass_ms, (unsigned)A->r[k].alerts);
    if (o < (int)n) snprintf(out + o, n - o, "]");
}

bool nocsif_ui_lal_cmd(const char *a, int w, int lo_khz, int hi_khz, int thr, int v, const char *name)
{
    if (!A || A->req) return false;
    snprintf(A->req_a, sizeof A->req_a, "%s", a);
    snprintf(A->req_name, sizeof A->req_name, "%s", name);
    A->req_w = w, A->req_lo = lo_khz, A->req_hi = hi_khz, A->req_v = v;
    A->req_thr = thr < THR_MIN ? THR_MIN : thr > THR_MAX ? THR_MAX : thr;
    A->req = true;
    return true;
}

/* ---- one watch ---- */
typedef struct {
    int       i;
    lv_obj_t *status, *name, *freq, *on, *pre[3], *own, *del;
    uint32_t  del_ms;               /* armed at, 0 = not */
} edit_t;
static edit_t *E;
static int s_edit = -1;             /* what the keyboard edits; -1 = a new watch */

static void apply_window(const char *v)
{
    int32_t lo, hi;
    if (!window_parse(v, &lo, &hi)) { nocsif_app_toast(TR("One frequency, or a range like 902-928. From 150 to 960 MHz")); return; }
    if (s_edit < 0) {
        if (watch_add(lo, hi, 1, preset_dbm(1), "") < 0) nocsif_app_toast(TR("The list is full"));
        else if (!A->en) nocsif_app_toast(TR("Added. Turn on Background watch to use it"));
        return;
    }
    if (!A->w[s_edit].used) return;
    A->w[s_edit].lo = lo, A->w[s_edit].hi = hi;
    watch_changed(s_edit);
}
static void apply_name(const char *v)
{
    if (s_edit < 0 || !A->w[s_edit].used) return;
    snprintf(A->w[s_edit].name, sizeof A->w[s_edit].name, "%s", v);
    watch_save(s_edit);
}
static void apply_dbm(const char *v)
{
    int d = abs(atoi(v));                                     /* typed without the minus sign */
    if (s_edit < 0 || !A->w[s_edit].used || d == 0) return;
    A->w[s_edit].thr  = (int16_t)(d < -THR_MAX ? THR_MAX : d > -THR_MIN ? THR_MIN : -d);
    A->w[s_edit].sens = 3;
    watch_changed(s_edit);
}

static void edit_window(const char *title, const char *cur)
{
    nocsif_app_edit_text(title, TR("one frequency in MHz, like 433.92, or a range, like 902-928"), cur, 16, NOCSIF_APP_KB_NUMBER, TR("Save"), apply_window);
}
static void ed_freq_cb(lv_event_t *e)
{
    (void)e;
    if (!E) return;
    char a[12], b[12], t[26];
    khz_text(A->w[E->i].lo, a, sizeof a);
    khz_text(A->w[E->i].hi, b, sizeof b);
    const bool one = A->w[E->i].lo == A->w[E->i].hi;
    snprintf(t, sizeof t, "%s%s%s", a, one ? "" : "-", one ? "" : b);
    s_edit = E->i;
    edit_window(TR("Frequency"), t);
}
static void ed_name_cb(lv_event_t *e)
{
    (void)e;
    if (!E) return;
    s_edit = E->i;
    nocsif_app_edit_text(TR("Name"), TR("shown in the list and as the alert's title"), A->w[E->i].name, NAME_MAX_ - 1, NOCSIF_APP_KB_NAME, TR("Save"), apply_name);
}
static void ed_own_cb(lv_event_t *e)
{
    (void)e;
    if (!E) return;
    char t[8];
    snprintf(t, sizeof t, "%d", -A->w[E->i].thr);
    s_edit = E->i;
    nocsif_app_edit_text(TR("Alert at"), TR("20 to 120: a 60 means -60 dBm. The smaller the number, the closer it must be"), t, 3, NOCSIF_APP_KB_NUMBER, TR("Save"), apply_dbm);
}
static void ed_refresh(void)
{
    if (!E || !A->w[E->i].used) return;
    const watch_t     *w = &A->w[E->i];
    const watch_run_t *r = &A->r[E->i];
    char t[112];
    name_text(w, t, sizeof t);
    nocsif_app_label_set(E->name, w->name[0] ? t : TR("none"));
    window_text(w, t, sizeof t);
    nocsif_app_label_set(E->freq, t);
    nocsif_app_label_set(E->on, w->on ? TR("on") : TR("off"));
    for (int s = 0; s < 3; s++) lv_obj_set_style_text_color(E->pre[s], w->sens == s ? NOCSIF_VIOLET : NOCSIF_STEEL, 0);
    if (w->sens == 3) snprintf(t, sizeof t, TR("%d dBm"), w->thr); else snprintf(t, sizeof t, TR("set\xE2\x80\xA6"));
    nocsif_app_label_set(E->own, t);
    lv_obj_set_style_text_color(E->own, w->sens == 3 ? NOCSIF_VIOLET : NOCSIF_STEEL, 0);
    if (E->del_ms && lv_tick_elaps(E->del_ms) > 4000) E->del_ms = 0;
    nocsif_app_label_set(E->del, E->del_ms ? TR("tap again") : "");

    if (A->state != ST_LISTEN || !w->on || !r->passes || r->top <= -999)
        snprintf(t, sizeof t, !A->en ? TR("Background watch is off") : !w->on ? TR("this watch is off") : TR("not listening right now"));
    else snprintf(t, sizeof t, TR("strongest just now %d dBm " NOCSIF_DOT " quiet level %d dBm " NOCSIF_DOT " looked at every %u.%02u s"), r->top,
                  (int)lroundf(r->quiet), (unsigned)(r->pass_ms / 1000), (unsigned)(r->pass_ms % 1000 / 10));
    nocsif_app_label_set(E->status, t);
}
static void ed_tick(lv_timer_t *t) { (void)t; ed_refresh(); }
static void ed_on_cb(lv_event_t *e)
{
    (void)e;
    if (!E) return;
    A->w[E->i].on = !A->w[E->i].on;
    watch_changed(E->i);
    ed_refresh();
}
static void ed_pre_cb(lv_event_t *e)
{
    if (!E) return;
    const int s = (int)(intptr_t)lv_event_get_user_data(e);
    A->w[E->i].sens = (uint8_t)s;
    A->w[E->i].thr  = (int16_t)preset_dbm(s);
    watch_changed(E->i);
    ed_refresh();
}
static void ed_del_cb(lv_event_t *e)
{
    (void)e;
    if (!E) return;
    if (!E->del_ms) { E->del_ms = lv_tick_get() | 1; ed_refresh(); return; }
    A->w[E->i].used = false;
    watch_changed(E->i);
    nocsif_nav_back();
}
static void timer_gone_cb(lv_event_t *e) { lv_timer_delete((lv_timer_t *)lv_event_get_user_data(e)); }

static lv_obj_t *text_line(lv_obj_t *content, const char *text, const lv_font_t *font, lv_color_t color, int pad_top)
{
    lv_obj_t *l = nocsif_app_content_line(content, text, font, color, pad_top);
    lv_obj_set_style_pad_hor(l, 0, 0);      /* the page has the inset already */
    return l;
}
static lv_obj_t *status_line(lv_obj_t *content)
{
    lv_obj_t *l = text_line(content, " ", &nocsif_mono_13, NOCSIF_STEEL, 0);
    lv_obj_set_style_pad_bottom(l, 6, 0);
    return l;
}
static lv_obj_t *page(const char *title, const char *caption, lv_obj_t **content)
{
    lv_obj_t *scr = nocsif_screen_scaffold(title, caption, content);
    if (!scr) return NULL;
    lv_obj_set_style_pad_hor(*content, NOCSIF_CONTENT_INSET, 0);
    lv_obj_clear_flag(*content, LV_OBJ_FLAG_SCROLL_ELASTIC | LV_OBJ_FLAG_SCROLL_MOMENTUM);
    return scr;
}

static lv_obj_t *ed_enter(void *arg)
{
    E->i = (int)(intptr_t)arg;
    lv_obj_t *content, *scr = page(TR("Watch"), TR("what it listens for"), &content);
    if (!scr) return NULL;
    E->status = status_line(content);
    nocsif_app_field_box(content, TR("Frequency " NOCSIF_DOT " tap to type"), &E->freq, ed_freq_cb);
    nocsif_app_field_box(content, TR("Name " NOCSIF_DOT " tap to type"), &E->name, ed_name_cb);
    nocsif_app_action_row(content, TR("This watch"), NOCSIF_GOLD, "", &E->on, ed_on_cb, NULL);
    text_line(content, TR("Alert at this strength or more. Stronger means closer."), &nocsif_mono_11, NOCSIF_ASH, 12);
    static const char *const k_name[3] = { TRN("Near"), TRN("Medium"), TRN("Far") };
    for (int s = 0; s < 3; s++) {
        char t[12];
        snprintf(t, sizeof t, TR("%d dBm"), preset_dbm(s));
        nocsif_app_action_row(content, TR(k_name[s]), NOCSIF_BONE, t, &E->pre[s], ed_pre_cb, (void *)(intptr_t)s);
    }
    nocsif_app_action_row(content, TR("Your own value"), NOCSIF_BONE, "", &E->own, ed_own_cb, NULL);
    nocsif_app_action_row(content, TR("Delete this watch"), NOCSIF_GOLD, "", &E->del, ed_del_cb, NULL);
    text_line(content,
        TR("One frequency hears 125 kHz to either side of it. A range is gone through in steps of half a MHz; more than 26 MHz "
        "leaves gaps. The antenna is made for 915 MHz: far from it, signals read weaker."), &nocsif_mono_11, NOCSIF_ASH, 10);
    ed_refresh();
    lv_obj_add_event_cb(scr, timer_gone_cb, LV_EVENT_DELETE, lv_timer_create(ed_tick, 500, NULL));
    return scr;
}
static const nocsif_app_desc_t k_app_edit = {
    .id = "lora.alert.edit", .title = "Watch", .icon = NOCSIF_ICON_BELL, .enter = ed_enter, .state_size = sizeof(edit_t), .state = (void **)&E,
};

/* ---- the list ---- */
typedef struct {
    lv_obj_t  *status, *en, *saver, *dist, *none, *add;
    live_row_t row[WATCHES];
} list_t;
static list_t *L;

static void show(lv_obj_t *o, bool on)
{
    if (on == !lv_obj_has_flag(o, LV_OBJ_FLAG_HIDDEN)) return;
    if (on) lv_obj_clear_flag(o, LV_OBJ_FLAG_HIDDEN); else lv_obj_add_flag(o, LV_OBJ_FLAG_HIDDEN);
}

static void list_status(char *t, size_t n)
{
    const int64_t now = esp_timer_get_time();
    const long wait = A->next_us > now ? (long)((A->next_us - now) / SEC) : 0;
    const int  on = count(true);
    uint32_t   slow = 0;
    for (int i = 0; i < WATCHES; i++) if (A->w[i].used && A->w[i].on && A->r[i].pass_ms > slow) slow = A->r[i].pass_ms;
    switch (A->state) {
    case ST_OFF:    snprintf(t, n, TR("off " NOCSIF_DOT " turn on Background watch to use the list")); break;
    case ST_EMPTY:  snprintf(t, n, TR("on, but there is nothing to watch")); break;
    case ST_LISTEN:
        if (!slow)         snprintf(t, n, TR("starting the radio"));
        else if (slow < 20) snprintf(t, n, TR("listening all the time%s"), A->saver ? TR(" (saver)") : "");
        else snprintf(t, n, TR("listening%s " NOCSIF_DOT " %d watch%s in turn, each frequency every %u.%02u s"), A->saver ? TR(" (saver)") : "", on,
                      on == 1 ? "" : "es", (unsigned)(slow / 1000), (unsigned)(slow % 1000 / 10));
        break;
    case ST_IDLE:   snprintf(t, n, TR("on%s " NOCSIF_DOT " listens again in %ld s"), A->saver ? TR(" (saver)") : "", wait); break;
    case ST_DMA:    snprintf(t, n, TR("paused " NOCSIF_DOT " low memory, tries again in %ld s"), wait); break;
    default:        snprintf(t, n, TR("paused " NOCSIF_DOT " %s"), TR(nocsif_lora_hold_text((nocsif_lora_hold_t)(A->state - ST_HOLD + 1)))); break;
    }
}

static void list_refresh(void)
{
    if (!L) return;
    char t[112], v[40];
    list_status(t, sizeof t);
    nocsif_app_label_set(L->status, t);
    nocsif_app_label_set(L->en, A->en ? TR("on") : TR("off"));
    nocsif_app_label_set(L->saver, A->saver ? TR("on") : TR("off"));
    nocsif_app_label_set(L->dist, A->dist ? TR("on") : TR("off"));
    const int n = count(false);
    show(L->none, n == 0);
    show(L->add, n < WATCHES);
    const int64_t now = esp_timer_get_time();
    for (int i = 0; i < WATCHES; i++) {
        const watch_t     *w = &A->w[i];
        const watch_run_t *r = &A->r[i];
        live_row_t *o = &L->row[i];
        show(o->row, w->used);
        if (!w->used) continue;
        name_text(w, t, sizeof t);
        nocsif_app_label_set(o->name, t);
        lv_obj_set_style_text_color(o->name, w->on ? NOCSIF_BONE : NOCSIF_ASH, 0);
        const int ago = r->catch_us ? (int)((now - r->catch_us) / SEC) : 999;
        if (w->name[0]) window_text(w, v, sizeof v); else snprintf(v, sizeof v, "%s", sens_name(w->sens));
        if (!w->on)        snprintf(t, sizeof t, TR("off " NOCSIF_DOT " %s"), v);
        else if (ago < 60) snprintf(t, sizeof t, TR("caught %d dBm, %d s ago"), r->catch_dbm, ago);
        else               snprintf(t, sizeof t, TR("%s " NOCSIF_DOT " at %d dBm"), v, w->thr);
        nocsif_app_label_set(o->meta, t);
        const bool live = w->on && A->state == ST_LISTEN && r->top > -128;
        nocsif_app_live_row_bars(o, (int8_t)(live ? r->top : -128));
    }
}
static void list_tick(lv_timer_t *t) { (void)t; list_refresh(); }

static void ls_en_cb(lv_event_t *e)    { (void)e; nocsif_sigalert_set(!A->en); list_refresh(); }
static void ls_saver_cb(lv_event_t *e) { (void)e; nocsif_settings_set_i32("la_saver", A->saver = !A->saver); A->end_us = esp_timer_get_time() + SAMPLE_US; list_refresh(); }
static void ls_dist_cb(lv_event_t *e)  { (void)e; nocsif_settings_set_i32("la_dist", A->dist = !A->dist); list_refresh(); }
static void ls_add_cb(lv_event_t *e)   { (void)e; s_edit = -1; edit_window(TR("New watch"), ""); }
static void ls_row_cb(lv_event_t *e)
{
    const int i = (int)(intptr_t)lv_event_get_user_data(e);
    if (!A->w[i].used) return;
    lv_obj_t *r = nocsif_app_open(&k_app_edit, (void *)(intptr_t)i);
    if (r) nocsif_nav_push(r);
}

static lv_obj_t *list_enter(void *arg)
{
    (void)arg;
    if (!model()) return NULL;
    if (!A->loaded) load();
    lv_obj_t *content, *scr = page(TR("Signal Alerts"), TR("sx1262 " NOCSIF_DOT " watch frequencies"), &content);
    if (!scr) return NULL;
    L->status = status_line(content);
    nocsif_app_action_row(content, TR("Background watch"), NOCSIF_GOLD, "", &L->en, ls_en_cb, NULL);
    L->none = text_line(content, TR("Nothing to watch yet."), &nocsif_mono_13, NOCSIF_BONE, 12);
    for (int i = 0; i < WATCHES; i++) {
        nocsif_app_live_row(content, &L->row[i]);
        lv_obj_add_flag(L->row[i].row, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_style(L->row[i].row, &nocsif_style_row_press, LV_STATE_PRESSED);
        lv_obj_add_event_cb(L->row[i].row, ls_row_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);
    }
    L->add = lv_obj_get_parent(nocsif_app_lora_pill(content, TR("Add a watch"), ls_add_cb));
    nocsif_app_action_row(content, TR("Battery saver"), NOCSIF_GOLD, "", &L->saver, ls_saver_cb, NULL);
    nocsif_app_action_row(content, TR("Rough distance"), NOCSIF_GOLD, "", &L->dist, ls_dist_cb, NULL);
    nocsif_app_action_row(content, TR("Alert settings"), NOCSIF_VIOLET, "", NULL, nocsif_app_open_signal_alert_cfg, NULL);
    text_line(content,
        TR("All watches run at the same time, with the screen off too. There is one radio, so it goes through them in turn: with a "
        "long list or wide ranges, a short burst can fall between two looks. Each watch alerts by itself, at most every 2 minutes. "
        "Battery saver listens 6 s of every 30 s. Other LoRa screens pause it; Meshtastic turns it off. The distance is a guess: "
        "nobody knows how strong the sender is."), &nocsif_mono_11, NOCSIF_ASH, 10);
    list_refresh();
    lv_obj_add_event_cb(scr, timer_gone_cb, LV_EVENT_DELETE, lv_timer_create(list_tick, 500, NULL));
    return scr;
}
const nocsif_app_desc_t nocsif_app_lora_alert = {
    .id = "lora.alert", .title = "Signal Alerts", .icon = NOCSIF_ICON_BELL, .enter = list_enter, .state_size = sizeof(list_t), .state = (void **)&L,
};
