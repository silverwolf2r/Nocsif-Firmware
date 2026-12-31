/* hunt_lte.h */
#include "i18n.h"
#include "apps/hunt_lte.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#include "apps/lte_ui.h"
#include "esp_timer.h"
#include "ltemode.h"
#include "ui_theme.h"
#include "lvgl.h"

enum { TOWER = 32, ARMED_MS = 4000 };      /* the towers' numbers begin at it */
_Static_assert(PHONE_SEEN <= TOWER && TOWER + CELLSCAN_CELLS <= 256, "numbers fit order[]");

static uint32_t age_of(uint32_t ms) { return (uint32_t)(esp_timer_get_time() / 1000) - ms; }

static bool before(const hunt_lte_t *h, int a, int b)      /* a comes first */
{
    if ((a < TOWER) != (b < TOWER)) return a < TOWER;
    if (a >= TOWER) return h->box.cells[a - TOWER].snr_x10 > h->box.cells[b - TOWER].snr_x10;
    const struct phone_seen *p = &h->seen[a], *q = &h->seen[b];
    const bool p_now = age_of(p->ms) < 10000, q_now = age_of(q->ms) < 10000;
    return p_now != q_now ? p_now : p->score > q->score;
}

int hunt_lte_list(hunt_lte_t *h, uint8_t *order, int max)
{
    if (nocsif_ltemode_active()) {
        struct nomodem_now n;
        nomodem_now(&n);
        if (!h->filled || n.list_seq != h->seq) h->seq = n.list_seq, nomodem_cells(&h->box);
        h->nseen = nomodem_phones_seen(h->seen);
    } else if (!h->filled && !cellscan_box_read(&h->box)) h->box.ncells = 0;
    h->filled = true;
    int n = 0;
    for (int i = 0; i < h->nseen && n < max; i++) order[n++] = (uint8_t)i;
    for (uint32_t i = 0; i < h->box.ncells && i < CELLSCAN_CELLS && n < max; i++) order[n++] = (uint8_t)(TOWER + i);
    for (int i = 1; i < n; i++) {
        const uint8_t o = order[i];
        int k = i;
        for (; k > 0 && before(h, o, order[k - 1]); k--) order[k] = order[k - 1];
        order[k] = o;
    }
    return n;
}

const cellscan_cell_t *hunt_lte_tower(const hunt_lte_t *h, int number)
{
    return number >= TOWER && (uint32_t)(number - TOWER) < h->box.ncells ? &h->box.cells[number - TOWER] : NULL;
}

static void phone_name(const struct phone_seen *p, char *s, size_t n)
{
    const int32_t khz = p->carrier ? (p->at.from + p->at.to) / 2 : p->khz;      /* on a carrier its own place says nothing */
    snprintf(s, n, TR("%s %ld.%ld MHz"), p->carrier ? TR("phones on") : TR("phone at"), (long)(khz / 1000), (long)(khz % 1000 / 100));
}

static const char *near_word(int score) { return score < 15 ? TR("far away") : score < 35 ? TR("somewhere near") : score < 60 ? TR("close") : score < 85 ? TR("very close") : TR("right here"); }

void hunt_lte_row(const hunt_lte_t *h, int number, live_row_t *r)
{
    const cellscan_cell_t *c = hunt_lte_tower(h, number);
    if (c) lte_tower_row(r, c);
    else if (number < h->nseen) {
        const struct phone_seen *p = &h->seen[number];
        const unsigned s = age_of(p->ms) / 1000;
        const int score = p->score, bars = score < 8 ? 0 : score < 25 ? 1 : score < 45 ? 2 : score < 65 ? 3 : 4;
        char t[96], ago[24];
        snprintf(ago, sizeof ago, s >= 2 ? TR("%u s ago") : TR("now"), s);
        phone_name(p, t, sizeof t);
        nocsif_app_label_set(r->name, t);
        snprintf(t, sizeof t, "%s " NOCSIF_DOT " %s%s", near_word(score), ago, p->carrier ? TR(" " NOCSIF_DOT " a tower's carrier") : "");
        nocsif_app_label_set(r->meta, t);
        lte_row_bars(r, s < 10 ? bars : 0);
    } else return;
    lv_obj_remove_flag(r->row, LV_OBJ_FLAG_HIDDEN);
}

const char *hunt_lte_status(const hunt_lte_t *h, bool *active)
{
    static char s[80];
    const int towers = (int)h->box.ncells;
    *active = false;
    if (!nocsif_ltemode_active()) {
        if (h->armed && lv_tick_elaps(h->armed_ms) < ARMED_MS) return h->why ? h->why : TR("tap again: it restarts, then open Signal Hunt");
        return towers ? TR("towers of the last search " NOCSIF_DOT " tap one to hunt it in LTE Mode") : TR("no towers yet " NOCSIF_DOT " enter LTE Mode to find some");
    }
    struct nomodem_now n;
    nomodem_now(&n);
    if (n.rc != 0) return lte_trouble(&n);
    *active = true;
    int send = 0;
    for (int i = 0; i < h->nseen; i++) send += age_of(h->seen[i].ms) < 10000;
    if (n.job == NOMODEM_SCAN) {
        if (n.part >= 0) snprintf(s, sizeof s, TR("tower search: %d%% " NOCSIF_DOT " tap one to hunt it"), n.part / 10);
        else             snprintf(s, sizeof s, TR("tower search " NOCSIF_DOT " tap one to hunt it"));
    } else if (!h->begun || (n.job == NOMODEM_PHONES && !n.ready)) snprintf(s, sizeof s, TR("getting ready to hear phones"));
    else if (send) snprintf(s, sizeof s, TR("%d place%s where phones send " NOCSIF_DOT " tap one to hunt"), send, send == 1 ? "" : "s");
    else           snprintf(s, sizeof s, TR("listening for phones%s"), towers ? TR(" " NOCSIF_DOT " or tap a tower") : "");
    return s;
}

static void target_reset(hunt_lte_t *h)
{
    h->begun = false;                       /* another job than the present one */
    h->pct = h->level = 0;
    h->peak = h->last = 0;
    h->heard_ms = h->gap_ms = 0;
    h->readings = 0;
    h->armed = 0;
}

void hunt_lte_aim(hunt_lte_t *h, const cellscan_cell_t *cell)
{
    target_reset(h);
    h->cell = *cell, h->phone = false, h->on = true;
    lte_tower_name(cell, h->name, sizeof h->name);
}

bool hunt_lte_pick(hunt_lte_t *h, int number)
{
    const cellscan_cell_t *c = hunt_lte_tower(h, number);
    if (!nocsif_ltemode_active()) {
        if (!c) return false;
        const bool again = h->armed == number + 1 && lv_tick_elaps(h->armed_ms) < ARMED_MS;
        h->why = again ? lte_mode_go(&(nocsif_ltemode_plan_t){ .one_khz = lte_one_khz(), .hunt = true, .cell = *c }) : NULL;
        h->armed = number + 1, h->armed_ms = lv_tick_get();
        return false;
    }
    if (c) hunt_lte_aim(h, c);
    else if (number < h->nseen) {
        target_reset(h);
        h->who = h->seen[number], h->phone = true, h->on = true;
        phone_name(&h->who, h->name, sizeof h->name);
    }
    return h->on;
}

void hunt_lte_drop(hunt_lte_t *h) { target_reset(h); h->on = false; }

static bool ours(const hunt_lte_t *h, const struct nomodem_now *n)      /* the receiver does what the screen is for */
{
    return h->begun && n->job == (h->on && !h->phone ? NOMODEM_METER : NOMODEM_PHONES) && !n->stopping;
}

void hunt_lte_end(hunt_lte_t *h)
{
    struct nomodem_now n;
    nomodem_now(&n);
    if (n.job == NOMODEM_METER || n.job == NOMODEM_PHONES) nomodem_stop();      /* only this screen's; a tower search goes on */
    hunt_lte_drop(h);
}

void hunt_lte_drive(hunt_lte_t *h)
{
    if (!nocsif_ltemode_active()) return;
    struct nomodem_now n;
    nomodem_now(&n);
    if (ours(h, &n)) return;
    h->begun = false;
    if ((!h->on && n.job == NOMODEM_SCAN) || !lte_receiver_free(&n)) return;
    if (!h->filled) nomodem_cells(&h->box);                      /* for the country */
    (void)nomodem_readings(&h->cursor, NULL, 0);                 /* what is left is of another target */
    h->begun = h->on && !h->phone ? nomodem_meter(&h->cell, true) : nomodem_phones(lte_where(&h->box), h->on ? &h->who : NULL);
}

int hunt_lte_read(hunt_lte_t *h, struct nomodem_reading *r, int max)
{
    const int n = h->on && h->begun ? nomodem_readings(&h->cursor, r, max) : 0;
    for (int i = 0; i < n; i++) {
        const uint32_t at = lv_tick_get() - age_of(r[i].ms), gap = at - h->heard_ms;
        const float s = (float)r[i].score;
        if (!h->readings) h->pct = s, h->level = r[i].db;
        else {
            /* A phone's bursts differ: the loudest of the last moments counts, and it fades. A tower is there all the time: an average. */
            const float up = h->phone ? 0.6f : 0.3f, down = h->phone ? 1.0f - expf(-(float)gap / 1500.0f) : 0.3f;
            h->pct += (s - h->pct) * (s > h->pct ? up : down);
            h->level += (r[i].db - h->level) * (r[i].db > h->level ? up : down);
            if (gap >= 20 && gap <= 20000) h->gap_ms = h->gap_ms ? h->gap_ms + (uint32_t)(((int32_t)gap - (int32_t)h->gap_ms) / 4) : gap;
        }
        h->last = (int)lroundf(r[i].db);
        const int level = (int)lroundf(h->level);
        if (!h->readings || level > h->peak) h->peak = level;
        h->heard_ms = at;
        h->readings++;
    }
    return n;
}

const char *hunt_lte_waits(const hunt_lte_t *h, bool dial)
{
    struct nomodem_now n;
    nomodem_now(&n);
    if (n.rc != 0) return dial ? TR("no receiver") : lte_trouble(&n);
    if (!h->begun) return dial ? TR("one moment") : TR("the receiver makes room");
    if (h->phone && !n.ready) return dial ? TR("getting ready") : TR("learning what is always there");
    return h->phone ? dial ? TR("waiting for it to send") : TR("silent now " NOCSIF_DOT " it shows while it sends") : dial ? TR("listening for the tower") : TR("tuning to it");
}

void hunt_lte_level(const hunt_lte_t *h, char *s, size_t n)
{
    struct nomodem_now now;
    nomodem_now(&now);
    if (h->phone) snprintf(s, n, TR("%d dB " NOCSIF_DOT " peak %d"), (int)lroundf(h->level), h->peak);
    else          snprintf(s, n, TR("%d dB over noise"), (now.snr_x10 + (now.snr_x10 < 0 ? -5 : 5)) / 10);
}

const cellscan_cell_t *hunt_lte_planned(void)
{
    static bool used;
    const nocsif_ltemode_plan_t *p = nocsif_ltemode_plan();
    if (used || !p->hunt) return NULL;
    used = true;
    return &p->cell;
}
