/*
 * ltewatch.c — LTE Mode's "Watch for changes" (see ltewatch.h).
 */
#include <string.h>

#ifndef LTEWATCH_TEST            /* components/nomodem/tests/watch_test.c has its own */
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs.h"

#include "flash_safe.h"
#include "ltemode.h"
#include "nomodem.h"
#include "power.h"
#endif

#include "ltewatch.h"

static const char *TAG = "ltewatch";

#define NS "ltebase"
enum { VER = 2 };                /* the blob: this, then struct base up to its last cell */
enum { GIVE_WAY_MS = 4000,       /* after somebody else's job: a screen that wants another one asks for it in that time */
       SAVE_MS = 5000, SAVE_LATE_MS = 180000,
       LEARN_TRIES = 5,          /* so often a part may be incomplete */
       BATT_LOW = 5, SIDES = 2 };

/* The short ones first, as Find Towers does it. */
static const uint8_t k_turn[BASE_GENS] = { CELLSCAN_KIND_GSM, CELLSCAN_KIND_UMTS, CELLSCAN_KIND_LTE, CELLSCAN_KIND_NR };

typedef struct {                 /* the real one, and the bench's */
    struct base_list x;
    struct base_run  run;
    const char      *key;
    bool             loaded, dirty;
    uint32_t         dirty_ms;
} side_t;

typedef struct { uint32_t ver; struct base base; } blob_t;

/* All of it is PSRAM, taken in LTE Mode only. */
typedef struct {
    side_t   side[SIDES], *s;    /* s: the one in use */
    uint8_t  mode, ended, round, done, holes, tries;
    uint8_t  kinds, lte_band, nr_band;
    bool     mine;               /* the receiver works for this ... */
    bool     drop;               /* ... but for a session that is over */
    uint32_t mine_seq;           /* heard_seq before it */
    uint32_t wait_from;          /* somebody else had the receiver then, 0 = nobody */
    bool     paused;
    uint32_t seq;
    uint16_t news;               /* bits, ltewatch_news_t */
    cellscan_cell_t about[LTEWATCH_CHANGE + 1];
    struct base         learned;
    struct base_cover   cover[BASE_GENS];
    cellscan_cell_t     cells[BASE_GENS * NOMODEM_HEARD];    /* the round that is being learned */
    int                 ncells;
    struct nomodem_heard heard;
    blob_t              blob;
} watch_t;

static watch_t          *w;
static SemaphoreHandle_t s_lock;

static uint32_t ms(void) { return (uint32_t)(esp_timer_get_time() / 1000) | 1; }

/* ---- storage ---------------------------------------------------------------------------------------- */

typedef struct { const char *key; blob_t *b; size_t len; } op_t;

static esp_err_t op_get(void *arg)
{
    op_t *o = arg;
    nvs_handle_t h;
    esp_err_t e = nvs_open(NS, NVS_READONLY, &h);
    if (e != ESP_OK) return e;
    o->len = sizeof *o->b;
    e = nvs_get_blob(h, o->key, o->b, &o->len);
    nvs_close(h);
    return e;
}

static esp_err_t op_set(void *arg)       /* len 0: forget it */
{
    const op_t *o = arg;
    nvs_handle_t h;
    esp_err_t e = nvs_open(NS, NVS_READWRITE, &h);
    if (e != ESP_OK) return e;
    e = o->len ? nvs_set_blob(h, o->key, o->b, o->len) : nvs_erase_key(h, o->key);
    if (e == ESP_ERR_NVS_NOT_FOUND) e = ESP_OK;
    if (e == ESP_OK) e = nvs_commit(h);
    nvs_close(h);
    return e;
}

static size_t blob_len(int n) { return offsetof(blob_t, base) + offsetof(struct base, cell) + (size_t)n * sizeof(struct base_known); }

static void load(side_t *s)
{
    if (s->loaded) return;
    s->loaded = true;
    memset(&w->blob, 0, sizeof w->blob);
    op_t o = { .key = s->key, .b = &w->blob };
    const esp_err_t e = nocsif_flash_safe_call(op_get, &o);
    const struct base *b = &w->blob.base;
    const bool good = e == ESP_OK && o.len >= blob_len(0) && w->blob.ver == VER && b->n <= BASE_KNOWN && o.len == blob_len(b->n) && b->rounds &&
                      b->kinds && !(b->kinds & ~CELLSCAN_KIND_ALL);
    if (good) s->x.base = *b, s->x.base.fresh = 0;
    ESP_LOGI(TAG, "baseline '%s': %s, %d towers", s->key, good ? "read" : e == ESP_OK ? "not readable: ignored" : "none", good ? b->n : 0);
}

static void save(side_t *s)
{
    op_t o = { .key = s->key, .b = &w->blob };
    if (s->x.base.rounds) {
        w->blob.ver = VER, w->blob.base = s->x.base, w->blob.base.fresh = 0;
        o.len = blob_len(s->x.base.n);
    }
    const esp_err_t e = nocsif_flash_safe_call(op_set, &o);
    s->dirty = false;            /* after an error too: the flash is not hammered; the next change tries again */
    ESP_LOGI(TAG, "baseline '%s': %s (%d), %u bytes", s->key, e != ESP_OK ? "NOT saved" : o.len ? "saved" : "forgotten", (int)e, (unsigned)o.len);
}

static void changed(side_t *s)
{
    if (!s->dirty) s->dirty = true, s->dirty_ms = ms();
    w->seq++;
}

/* Between two jobs best. In a job a write holds up both cores for some ten ms: a 4G or 5G search takes a lost capture again, a 2G or 3G stream would
 * break off, so that waits for a pause, however long. */
static void save_when_quiet(const struct nomodem_now *n)
{
    for (int i = 0; i < SIDES; i++) {
        side_t *s = &w->side[i];
        if (!s->dirty) continue;
        const uint32_t age = ms() - s->dirty_ms;
        const bool old = n->now_kind == CELLSCAN_KIND_GSM || n->now_kind == CELLSCAN_KIND_UMTS;
        if (n->job == NOMODEM_IDLE || (!nomodem_streaming() && age > (old ? SAVE_LATE_MS : SAVE_MS))) save(s);
    }
}

/* ---- the state -------------------------------------------------------------------------------------------- */

static bool begin(void)          /* under the lock; false: no memory */
{
    if (w) return true;
    w = heap_caps_calloc(1, sizeof *w, MALLOC_CAP_SPIRAM);
    if (!w) return false;
    w->side[0].key = "cells", w->side[1].key = "test";
    w->s = &w->side[0];
    load(w->s);
    return true;
}

static bool take(void)
{
    if (!nocsif_ltemode_active()) return false;
    if (!s_lock) {               /* the first call comes from the LVGL task's tick, long before anybody else's */
        SemaphoreHandle_t l = xSemaphoreCreateMutex();
        if (!l) return false;
        s_lock = l;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (begin()) return true;
    xSemaphoreGive(s_lock);
    return false;
}
static void give(void) { xSemaphoreGive(s_lock); }

static void tell(ltewatch_news_t what, const cellscan_cell_t *cell)
{
    w->news |= (uint16_t)(1u << what);
    if (cell && what <= LTEWATCH_CHANGE) w->about[what] = *cell;
}

static void drop_job(void)       /* what the receiver does for this is of no use any more */
{
    if (!w->mine || w->drop) return;
    w->drop = true;
    nomodem_stop();
}

static void end(int why)
{
    drop_job();
    w->mode = LTEWATCH_OFF, w->ended = (uint8_t)why;
    w->done = w->holes = w->tries = 0;
    w->paused = false, w->wait_from = 0;
    if (why) tell((ltewatch_news_t)why, NULL);
    w->seq++;
}

static void go(ltewatch_mode_t mode)
{
    end(0);
    w->news = 0;
    w->mode = (uint8_t)mode;
    w->round = 0;
    w->ncells = 0;
    memset(w->cover, 0, sizeof w->cover);
    memset(&w->learned, 0, sizeof w->learned);
}

/* Which part is next: 0 = the round is complete. */
static int next_kind(void)
{
    for (int i = 0; i < BASE_GENS; i++) if (w->kinds & k_turn[i] & ~w->done) return k_turn[i];
    return 0;
}
static int band_of(int kind) { return kind == CELLSCAN_KIND_LTE ? w->lte_band : kind == CELLSCAN_KIND_NR ? w->nr_band : 0; }

static void learned_round(void)
{
    struct base *b = &w->learned;
    if (!base_learn(b, w->cover, w->cells, w->ncells)) { end(LTEWATCH_END_UNHEARD); return; }    /* (cannot be: one session, one choice of bands) */
    w->round++;
    w->ncells = 0;
    if (b->rounds < BASE_ROUNDS) return;
    side_t *s = w->s;
    b->kinds = w->kinds, b->lte_band = w->lte_band, b->nr_band = w->nr_band;
    memset(&s->x, 0, sizeof s->x);
    memset(&s->run, 0, sizeof s->run);
    s->x.base = *b;
    changed(s);
    go(LTEWATCH_WATCH);
    tell(LTEWATCH_LEARNED, NULL);
}

/* One part's end, of the receiver or the bench. */
static void heard(int kind, const struct base_cover *cover, bool whole, const cellscan_cell_t *c, int n)
{
    side_t *s = w->s;
    if (w->mode == LTEWATCH_LEARN) {
        if (!whole) {
            if (++w->tries >= LEARN_TRIES) end(LTEWATCH_END_UNHEARD);
            return;
        }
        w->tries = 0;
        w->cover[base_gen(kind)] = *cover;
        memcpy(&w->cells[w->ncells], c, (size_t)n * sizeof *c);
        w->ncells += n;
    } else {
        const enum base_alert a = base_check(&s->run, &s->x, kind, cover, whole, c, n);
        w->holes = (uint8_t)(whole ? w->holes & ~kind : w->holes | kind);
        if (s->x.base.fresh) s->x.base.fresh = 0, changed(s);
        if (a == BASE_LOST) tell(LTEWATCH_LOST, NULL);
        else if (a == BASE_ODD) tell(LTEWATCH_ODD, &s->x.cells[0]);      /* the newest one is in front */
        else if (a == BASE_CHANGED) {
            uint32_t i = 0;
            while (i + 1 < s->x.ncells && (s->x.cells[i].why & CELLSCAN_WHY_ODD || (!(s->x.cells[i].why & CELLSCAN_WHY_GONE) && s->x.cells[i].snr_x10 < 70))) i++;
            tell(LTEWATCH_CHANGE, &s->x.cells[i]);
        }
        ESP_LOGI(TAG, "kind %d: %d heard%s, %u changes, alert %d%s", kind, n, whole ? "" : " (incomplete)", (unsigned)s->x.ncells, (int)a, s->x.lost ? ", most are gone" : "");
    }
    w->seq++;
    w->done |= (uint8_t)kind;
    if (next_kind()) return;
    w->done = 0;
    if (w->mode == LTEWATCH_LEARN) learned_round();
    else if (w->round < 255) w->round++;
}

/* ---- the loop ------------------------------------------------------------------------------------------------- */

static void loop(void)
{
    struct nomodem_now n;
    nomodem_now(&n);
    if (w->mine && n.heard_seq != w->mine_seq && n.job != NOMODEM_LISTEN) {
        const bool drop = w->drop;
        w->mine = w->drop = false;
        if (!drop && w->mode != LTEWATCH_OFF) {
            nomodem_heard(&w->heard);
            const struct nomodem_heard *h = &w->heard;
            struct base_cover all = { 0 };
            nomodem_cover(h->kind, band_of(h->kind), &all);
            if (w->s != &w->side[0]) w->heard.cover = all;       /* a recording covers one frequency, but stands for a whole search */
            /* Bands that a search had to leave out are not judged in it (base_check()), but a round that is learned has all of them. */
            const bool whole = h->whole && (w->mode != LTEWATCH_LEARN || !memcmp(&all, &h->cover, sizeof all));
            if (h->stopped) w->wait_from = ms();         /* somebody wants the receiver: this part again, later */
            else if (w->kinds & h->kind & ~w->done) heard(h->kind, &h->cover, whole, h->cell, h->n);
        }
    }
    save_when_quiet(&n);
    if (w->mode == LTEWATCH_OFF) return;
    if (n.rc < 0 && w->s == &w->side[0]) { end(LTEWATCH_END_DEAF); return; }
    const int batt = nocsif_power_batt_pct();
    if (batt >= 0 && batt <= BATT_LOW && nocsif_power_charging() == NOCSIF_CHG_DISCHARGING) { end(LTEWATCH_END_BATTERY); return; }
    if (n.job != NOMODEM_IDLE) {
        if (!w->mine) w->wait_from = ms();
        w->paused = !w->mine;
        return;
    }
    if (w->mine || n.rc != 0) return;                    /* it has yet to report, or it is starting */
    if (w->s != &w->side[0]) { w->paused = false; return; }      /* the bench brings the towers */
    if (w->wait_from && ms() - w->wait_from < GIVE_WAY_MS) return;
    w->wait_from = 0, w->paused = false;
    const int kind = next_kind();
    w->mine_seq = n.heard_seq;
    w->mine = nomodem_listen(kind, band_of(kind));
}

ltewatch_news_t nocsif_ltewatch_tick(cellscan_cell_t *cell)
{
    if (!take()) return LTEWATCH_NONE;
    loop();
    ltewatch_news_t what = LTEWATCH_NONE;
    for (int i = 1; i < LTEWATCH_NEWS && !what; i++) if (w->news >> i & 1) what = (ltewatch_news_t)i;
    w->news &= (uint16_t)~(1u << what);
    if (what == LTEWATCH_ODD) w->news &= (uint16_t)~(1u << LTEWATCH_CHANGE);    /* one alert for one round is enough */
    if (cell && what && what <= LTEWATCH_CHANGE) *cell = w->about[what];
    give();
    return what;
}

void nocsif_ltewatch_flush(void)
{
    if (!w || !take()) return;
    for (int i = 0; i < SIDES; i++) if (w->side[i].dirty) save(&w->side[i]);
    give();
}

/* ---- the user's side ---------------------------------------------------------------------------------------- */

void nocsif_ltewatch_get(ltewatch_t *to)
{
    memset(to, 0, sizeof *to);
    if (!take()) return;
    const struct base_list *x = &w->s->x;
    const bool on = w->mode != LTEWATCH_OFF;
    *to = (ltewatch_t){
        .mode = w->mode, .ended = w->ended, .have = x->base.rounds > 0, .made_up = w->s != &w->side[0], .paused = w->paused, .listening = w->mine && !w->drop,
        .lost = x->lost, .unsaved = w->s->dirty, .kinds = on ? w->kinds : x->base.kinds, .lte_band = on ? w->lte_band : x->base.lte_band,
        .nr_band = on ? w->nr_band : x->base.nr_band, .known = x->base.n, .round = w->round, .done = w->done, .now_kind = on ? (uint8_t)next_kind() : 0,
        .holes = w->holes, .changes = (uint8_t)x->ncells, .seq = w->seq,
    };
    for (uint32_t i = 0; i < x->ncells; i++) to->odd += (x->cells[i].why & CELLSCAN_WHY_ODD) != 0;
    give();
}

int nocsif_ltewatch_changes(cellscan_cell_t *to)
{
    if (!take()) return 0;
    const int n = (int)w->s->x.ncells;
    memcpy(to, w->s->x.cells, (size_t)n * sizeof *to);
    give();
    return n;
}

void nocsif_ltewatch_base(struct base *to)
{
    memset(to, 0, sizeof *to);
    if (!take()) return;
    *to = w->s->x.base;
    give();
}

/* The side a session is for. A real one that runs is not pushed aside by the bench, and the other way round neither. */
static bool side(bool made_up)
{
    side_t *s = &w->side[made_up];
    if (s != w->s && w->mode != LTEWATCH_OFF) return false;
    if (s != w->s) w->s = s, w->ended = 0, w->seq++;
    load(s);
    return true;
}

bool nocsif_ltewatch_learn(int kinds, int lte_band, int nr_band, bool made_up)
{
    if (!(kinds & CELLSCAN_KIND_ALL) || !take()) return false;
    const bool ok = side(made_up);
    if (ok) {
        w->kinds = (uint8_t)(kinds & CELLSCAN_KIND_ALL), w->lte_band = (uint8_t)lte_band, w->nr_band = (uint8_t)nr_band;
        go(LTEWATCH_LEARN);
        ESP_LOGI(TAG, "learning: kinds %d, bands %d / %d%s", kinds, lte_band, nr_band, made_up ? ", made-up towers" : "");
    }
    give();
    return ok;
}

bool nocsif_ltewatch_start(bool made_up)
{
    if (!take()) return false;
    load(&w->side[made_up]);
    const bool ok = w->side[made_up].x.base.rounds && side(made_up);
    if (ok) {
        const struct base *b = &w->s->x.base;
        w->kinds = b->kinds, w->lte_band = b->lte_band, w->nr_band = b->nr_band;
        w->s->x.lost = false;
        memset(&w->s->run, 0, sizeof w->s->run);         /* what was missed or half heard belongs to the last session */
        go(LTEWATCH_WATCH);
        ESP_LOGI(TAG, "watching: kinds %d, %d towers known%s", b->kinds, b->n, made_up ? ", made up" : "");
    }
    give();
    return ok;
}

void nocsif_ltewatch_stop(void)
{
    if (!take()) return;
    end(0);
    w->news = 0;
    give();
}

bool nocsif_ltewatch_accept(const cellscan_cell_t *cell)
{
    if (!take()) return false;
    side_t *s = w->s;
    bool any = false;
    for (int i = (int)s->x.ncells - 1; i >= 0; i--) {
        if (i >= (int)s->x.ncells || (cell && !base_same(&s->x.cells[i], cell))) continue;
        base_accept(&s->run, &s->x, i);
        any = true;
    }
    if (any) s->x.base.fresh = 0, changed(s);
    give();
    return any;
}

void nocsif_ltewatch_forget(void)
{
    if (!take()) return;
    side_t *s = w->s;
    go(LTEWATCH_OFF);
    memset(&s->x, 0, sizeof s->x);
    memset(&s->run, 0, sizeof s->run);
    changed(s);
    w->s = &w->side[0];
    give();
}

bool nocsif_ltewatch_feed(int kind, const cellscan_cell_t *c, int n, bool whole)
{
    if (kind != CELLSCAN_KIND_GSM && kind != CELLSCAN_KIND_UMTS && kind != CELLSCAN_KIND_LTE && kind != CELLSCAN_KIND_NR) return false;
    if (n < 0 || n > NOMODEM_HEARD || !take()) return false;
    /* While learning each kind once a round, as the loop would do it. */
    const bool ok = w->s != &w->side[0] && w->mode != LTEWATCH_OFF && w->kinds & kind && !(w->done & kind);
    if (ok) {
        struct base_cover cover;
        nomodem_cover(kind, band_of(kind), &cover);
        heard(kind, &cover, whole, c, n);
    }
    give();
    return ok;
}

bool nocsif_ltewatch_play(void *recording, size_t bytes, int32_t khz)
{
    bool ok = false;
    if (take()) {
        struct nomodem_now n;
        nomodem_now(&n);
        if (w->s != &w->side[0] && w->mode != LTEWATCH_OFF && !w->mine) {
            w->mine_seq = n.heard_seq;
            ok = w->mine = nomodem_play(recording, bytes, khz, true);
            recording = NULL;    /* the engine's now, either way */
        }
        give();
    }
    heap_caps_free(recording);
    return ok;
}
