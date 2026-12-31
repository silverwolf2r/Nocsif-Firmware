/*
 * NocSif — LTE Mode: "Watch for changes" (lte.watch), the screen of ltewatch.h: learn which towers are usual here, watch, and the list of
 * what is not as usual, with a reason for each.
 *
 * The searching goes on without this screen and with the display off (nocsif_lte_watch_tick(), from the shell's header tick, which also
 * raises the alerts). Its words stay careful: a tower can be "worth a look", more than that nobody can tell by listening.
 */
#include <errno.h>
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
#include "ltewatch.h"
#include "nomodem.h"
#include "ui_nav.h"
#include "lvgl.h"

static const struct { uint8_t kind; const char *name; } k_learn[] = {
    { CELLSCAN_KIND_LTE, TRN("4G towers") }, { CELLSCAN_KIND_BOTH, "4G + 5G" }, { CELLSCAN_KIND_OLD, "2G + 3G" }, { CELLSCAN_KIND_LTE | CELLSCAN_KIND_OLD, TRN("2G to 4G") },
    { CELLSCAN_KIND_ALL, TRN("Everything") },
};
enum { NLEARN = sizeof k_learn / sizeof k_learn[0], TAP_AGAIN_MS = 4000 };
enum { ARM_NONE, ARM_FORGET, ARM_ALL };      /* what a second tap would do */

typedef struct {
    lv_obj_t  *test, *head, *sub, *ended;
    lv_obj_t  *busy, *bar, *left, *at;                     /* learning or watching */
    lv_obj_t  *base, *again, *old, *forget;                /* a baseline, and nothing runs */
    lv_obj_t  *learn, *intro, *est[NLEARN], *slow, *only;  /* what should it learn? */
    lv_obj_t  *listed, *all, *hint;
    lte_list_t list;
    ltewatch_t s;
    cellscan_cell_t cells[CELLSCAN_CELLS];
    int        n;
    uint32_t   seq, armed_ms;
    uint8_t    armed;
    bool       filled, relearn;
} wa_t;
static wa_t *s_wa;

/* ---- words ----------------------------------------------------------------------------------------------- */

static const char *kind_name(int kind) { return kind == CELLSCAN_KIND_GSM ? "2G" : kind == CELLSCAN_KIND_UMTS ? "3G" : kind == CELLSCAN_KIND_NR ? "5G" : "4G"; }

static const char *ended_text(int why)
{
    switch (why) {
    case LTEWATCH_END_UNHEARD: return TR("stopped: some places could not be searched. try again");
    case LTEWATCH_END_DEAF:    return TR("stopped: the radio is silent. enter LTE Mode again");
    case LTEWATCH_END_BATTERY: return TR("stopped: the battery is low");
    default:                   return "";
    }
}

static int took_s(const ltewatch_t *s, int kinds, const struct nomodem_now *n) { return lte_search_in(kinds, s->lte_band, s->nr_band, n->xtal_known); }

/* How far: per mille of the present round, or of all the learning. Weighted by how long each kind takes. *left_s: -1 = not known yet. */
static int progress(const ltewatch_t *s, const struct nomodem_now *n, int *left_s)
{
    const int turns = s->mode == LTEWATCH_LEARN ? BASE_ROUNDS : 1, one = took_s(s, s->kinds, n);
    int32_t did = took_s(s, s->done, n);
    if (s->mode == LTEWATCH_LEARN) did += s->round * one;
    if (s->listening && n->job == NOMODEM_LISTEN && n->part > 0) did += took_s(s, n->now_kind, n) * n->part / 1000;
    const int32_t all = one * turns;
    *left_s = did > 3 ? all - did : -1;
    return all ? (int)(1000LL * did / all) : 0;
}

const char *nocsif_lte_watch_tag(void)
{
    static char t[16];
    ltewatch_t s;
    nocsif_ltewatch_get(&s);
    if (s.mode == LTEWATCH_LEARN) {
        struct nomodem_now n;
        int left;
        nomodem_now(&n);
        snprintf(t, sizeof t, TR("learning %d%%"), progress(&s, &n, &left) / 10);
        return t;
    }
    if (s.mode == LTEWATCH_OFF) return "";
    if (s.odd)       return TR("take a look");
    if (s.lost)      return TR("moved?");
    if (!s.changes)  return s.paused ? TR("paused") : TR("on");
    snprintf(t, sizeof t, TR("%u change%s"), s.changes, s.changes == 1 ? "" : "s");
    return t;
}

int nocsif_lte_watch_tick(char *title, size_t ntitle, char *body, size_t nbody)
{
    cellscan_cell_t c = {0};
    const ltewatch_news_t what = nocsif_ltewatch_tick(&c);
    if (what == LTEWATCH_NONE) return 0;
    char name[40];
    cellscan_name(&c, name, sizeof name);
    const char *why = TR(cellscan_reason(c.why, 0));
    title[0] = body[0] = 0;
    switch (what) {
    case LTEWATCH_ODD:
        snprintf(title, ntitle, TR("A tower worth a look"));
        snprintf(body, nbody, "%s, %s: %s", name, TR(cellscan_gen(c.flags)), why ? why : TR("not as usual"));
        break;
    case LTEWATCH_CHANGE:
        snprintf(title, ntitle, "%s", c.why & CELLSCAN_WHY_GONE ? TR("A tower is gone") : c.why & CELLSCAN_WHY_NEW ? TR("A new tower") : TR("A tower changed"));
        if (c.why == CELLSCAN_WHY_NEW) snprintf(body, nbody, TR("%s, %s, %s signal"), name, TR(cellscan_gen(c.flags)), TR(cellscan_strength(c.snr_x10)));
        else                           snprintf(body, nbody, "%s, %s: %s", name, TR(cellscan_gen(c.flags)), why ? why : TR("not as usual"));
        break;
    case LTEWATCH_LOST:
        snprintf(title, ntitle, TR("The usual towers are gone"));
        snprintf(body, nbody, TR("Are you somewhere else? Then let it learn again there."));
        break;
    case LTEWATCH_LEARNED: {
        ltewatch_t s;
        nocsif_ltewatch_get(&s);
        snprintf(title, ntitle, TR("Watching for changes"));
        snprintf(body, nbody, TR("It has learned: %u tower%s usual here."), s.known, s.known == 1 ? " is" : "s are");
        break;
    }
    default:
        snprintf(title, ntitle, what == LTEWATCH_END_UNHEARD ? TR("Learning ended") : TR("Watching ended"));
        snprintf(body, nbody, "%s", what == LTEWATCH_END_UNHEARD ? TR("Some places could not be searched. Try again.")
                                    : what == LTEWATCH_END_DEAF ? TR("The radio is silent. Enter LTE Mode again.") : TR("The battery is low."));
        break;
    }
    return what == LTEWATCH_ODD ? 2 : 1;
}

/* ---- the screen ------------------------------------------------------------------------------------------- */

static void wa_known_text(const ltewatch_t *s, char *t, size_t n)     /* "34 towers are usual here (4G + 5G)" */
{
    char kinds[24] = "";
    size_t at = 0;
    static const uint8_t in_turn[] = { CELLSCAN_KIND_GSM, CELLSCAN_KIND_UMTS, CELLSCAN_KIND_LTE, CELLSCAN_KIND_NR };
    for (int i = 0; i < BASE_GENS; i++)
        if (s->kinds & in_turn[i] && at < sizeof kinds) at += (size_t)snprintf(kinds + at, sizeof kinds - at, "%s%s", at ? " " : "", kind_name(in_turn[i]));
    if (s->known) snprintf(t, n, TR("%u tower%s usual here (%s)"), s->known, s->known == 1 ? " is" : "s are", kinds);
    else          snprintf(t, n, TR("no towers here (%s)"), kinds);
}

static void wa_tick(lv_timer_t *timer)
{
    (void)timer;
    if (!s_wa) return;
    ltewatch_t *s = &s_wa->s;
    struct nomodem_now n;
    nocsif_ltewatch_get(s);
    nomodem_now(&n);
    char t[80], v[16];
    if (s_wa->armed && lv_tick_elaps(s_wa->armed_ms) >= TAP_AGAIN_MS) s_wa->armed = ARM_NONE;
    if (!s_wa->filled || s->seq != s_wa->seq) {
        s_wa->filled = true, s_wa->seq = s->seq;
        s_wa->n = nocsif_ltewatch_changes(s_wa->cells);
        lte_list_cells(&s_wa->list, s_wa->cells, s_wa->n);
    }
    const bool learning = s->mode == LTEWATCH_LEARN, on = s->mode != LTEWATCH_OFF, choose = !on && (!s->have || s_wa->relearn);
    if (on) s_wa->relearn = false;

    /* the state, in one line, and the baseline */
    lv_color_t col = NOCSIF_WHITE;
    if (learning)                      snprintf(t, sizeof t, TR("learning what is usual here"));
    else if (!s->have)                 snprintf(t, sizeof t, TR("first it has to learn"));
    else if (s->odd)                   snprintf(t, sizeof t, TR("%u worth a look"), s->odd), col = NOCSIF_GOLD;
    else if (s->lost)                  snprintf(t, sizeof t, TR("the usual towers are gone")), col = NOCSIF_GOLD;
    else if (s->changes)               snprintf(t, sizeof t, TR("%u change%s"), s->changes, s->changes == 1 ? "" : "s");
    else if (on && s->round + s->done) snprintf(t, sizeof t, TR("all as usual"));
    else                               snprintf(t, sizeof t, on ? TR("watching") : TR("ready to watch"));
    nocsif_app_label_set(s_wa->head, t);
    lv_obj_set_style_text_color(s_wa->head, col, 0);
    if (learning)      snprintf(t, sizeof t, TR("round %u of %d"), s->round + 1, BASE_ROUNDS);
    else if (!s->have) t[0] = 0;
    else               wa_known_text(s, t, sizeof t);
    nocsif_app_label_set(s_wa->sub, t);
    lte_show(s_wa->sub, t[0]);
    nocsif_app_label_set(s_wa->ended, on ? "" : ended_text(s->ended));
    lte_show(s_wa->ended, !on && s->ended);
    lte_show(s_wa->test, s->made_up);

    if (on) {
        int left;
        const char *w = s->listening ? NULL : lte_trouble(&n);
        lv_bar_set_value(s_wa->bar, progress(s, &n, &left), LV_ANIM_OFF);
        if (s->paused)                snprintf(t, sizeof t, TR("paused: another tool has the receiver"));
        else if (n.rc)                snprintf(t, sizeof t, "%s", w ? w : "");
        else if (s->made_up)          snprintf(t, sizeof t, TR("waiting for made-up towers"));
        else if (learning && left > 0) lte_span_text(left, v, sizeof v), snprintf(t, sizeof t, TR("about %s left"), v);
        else if (learning)            snprintf(t, sizeof t, TR("it takes some minutes"));
        else                          snprintf(t, sizeof t, TR("round %u"), s->round + 1);
        nocsif_app_label_set(s_wa->left, t);
        if (!s->listening)       snprintf(t, sizeof t, " ");
        else if (n.naming)       snprintf(t, sizeof t, TR("found one: reading its name"));
        else if (n.khz)          snprintf(t, sizeof t, TR("%s, now at %ld.%ld MHz"), kind_name(n.now_kind), (long)(n.khz / 1000), (long)(n.khz % 1000 / 100));
        else                     snprintf(t, sizeof t, TR("tuning"));
        nocsif_app_label_set(s_wa->at, t);
    }
    if (choose) {
        for (int i = 0; i < NLEARN; i++) {
            lte_span_text(BASE_ROUNDS * lte_search_s(k_learn[i].kind, n.xtal_known), v, sizeof v);
            snprintf(t, sizeof t, TR("about %s"), v);
            nocsif_app_label_set(s_wa->est[i], t);
        }
        lte_show(s_wa->slow, !n.xtal_known);
        const bool some = lte_bands_text(t, sizeof t);
        nocsif_app_label_set(s_wa->only, t);
        lte_show(s_wa->only, some);
    }
    nocsif_app_label_set(s_wa->again, choose ? TR("keep the old") : "");
    nocsif_app_label_set(s_wa->forget, s_wa->armed == ARM_FORGET ? TR("tap again") : "");
    nocsif_app_label_set(s_wa->all, s_wa->armed == ARM_ALL ? TR("tap again") : "");
    nocsif_app_label_set(s_wa->hint, learning ? TR("stay about here meanwhile. it goes on when you leave this screen.") :
                         s->lost ? TR("are you somewhere else? stop it, and let it learn again there.") :
                         on ? TR("it goes on when you leave this screen, and buzzes when something changes.") : "");
    lte_show(s_wa->hint, on);
    lte_show(s_wa->busy, on);
    lte_show(s_wa->base, !on && s->have);
    lte_show(s_wa->old, !choose);
    lte_show(s_wa->learn, choose);
    lte_show(s_wa->intro, !s->have);
    lte_show(s_wa->listed, s_wa->n > 0 && !learning);
}

static bool wa_twice(int what)       /* true: the second tap */
{
    if (s_wa->armed == what) { s_wa->armed = ARM_NONE; return true; }
    s_wa->armed = (uint8_t)what, s_wa->armed_ms = lv_tick_get();
    return false;
}

static void wa_free_receiver(void)       /* as every tool does it: what the user asks for last is what runs */
{
    struct nomodem_now n;
    nomodem_now(&n);
    if (n.job != NOMODEM_IDLE && n.job != NOMODEM_LISTEN) nomodem_stop();
}

static void wa_learn_cb(lv_event_t *e)
{
    if (!s_wa) return;
    int lte, nr;
    lte_bands(&lte, &nr);
    wa_free_receiver();
    nocsif_ltewatch_stop();
    (void)nocsif_ltewatch_learn((int)(intptr_t)lv_event_get_user_data(e), lte, nr, false);
    wa_tick(NULL);
}
static void wa_start_cb(lv_event_t *e)
{
    (void)e;
    if (!s_wa) return;
    wa_free_receiver();
    (void)nocsif_ltewatch_start(s_wa->s.made_up);
    wa_tick(NULL);
}
static void wa_stop_cb(lv_event_t *e) { (void)e; nocsif_ltewatch_stop(); wa_tick(NULL); }
static void wa_again_cb(lv_event_t *e) { (void)e; if (s_wa) s_wa->relearn = !s_wa->relearn, wa_tick(NULL); }
static void wa_forget_cb(lv_event_t *e)
{
    (void)e;
    if (s_wa && wa_twice(ARM_FORGET)) nocsif_ltewatch_forget();
    wa_tick(NULL);
}
static void wa_all_cb(lv_event_t *e)
{
    (void)e;
    if (s_wa && wa_twice(ARM_ALL)) (void)nocsif_ltewatch_accept(NULL);
    wa_tick(NULL);
}
static void wa_row_cb(lv_event_t *e)
{
    const int i = (int)(intptr_t)lv_event_get_user_data(e);
    if (s_wa && i < s_wa->n) lte_tower_open(&s_wa->cells[i]);
}

static lv_obj_t *wa_enter(void *arg)
{
    (void)arg;
    lv_obj_t *content;
    lv_obj_t *scr = lte_scaffold(TR("Changes"), TR("cell towers: new, odd, gone"), &content);     /* its whole name leaves no room for the clock */
    if (!scr) return NULL;
    s_wa->test = lte_caption(content, TR("a test with made-up towers"), NOCSIF_GOLD, 4, 0);
    s_wa->head = lte_caption(content, " ", NOCSIF_WHITE, 4, 0);
    lv_obj_add_style(s_wa->head, &nocsif_style_row_name, 0);
    s_wa->sub   = lte_caption(content, " ", NOCSIF_STEEL, 2, 0);
    s_wa->ended = lte_caption(content, "", NOCSIF_GOLD, 6, 0);

    s_wa->busy = lte_column(content);
    s_wa->bar  = lte_bar(s_wa->busy);
    s_wa->left = lte_caption(s_wa->busy, " ", NOCSIF_WHITE, 8, 0);
    s_wa->at   = lte_caption(s_wa->busy, " ", NOCSIF_ASH, 0, 0);
    nocsif_app_lora_pill(s_wa->busy, TR("Stop"), wa_stop_cb);

    s_wa->base = lte_column(content);
    nocsif_app_lora_pill(s_wa->base, TR("Start watching"), wa_start_cb);
    lte_row(s_wa->base, TR("Learn again"), "", &s_wa->again, wa_again_cb, NULL);
    s_wa->old = lte_column(s_wa->base);
    lte_row(s_wa->old, TR("Forget what is usual"), "", &s_wa->forget, wa_forget_cb, NULL);

    s_wa->learn = lte_column(content);
    s_wa->intro = lte_caption(s_wa->learn, TR("it searches twice for the towers that are usual here. then it keeps looking, and tells you when one is new, odd or gone."),
                              NOCSIF_BONE, 4, 6);
    lte_caption(s_wa->learn, TR("learn, and watch:"), NOCSIF_GOLD, 6, 0);
    for (int i = 0; i < NLEARN; i++) lte_row(s_wa->learn, TR(k_learn[i].name), "", &s_wa->est[i], wa_learn_cb, (void *)(intptr_t)k_learn[i].kind);
    s_wa->slow = lte_caption(s_wa->learn, TR("the first round is slower: the radio could not tune itself yet, and does it on a 4G tower."), NOCSIF_ASH, 8, 0);
    s_wa->only = lte_caption(s_wa->learn, "", NOCSIF_GOLD, 8, 0);

    s_wa->listed = lte_column(content);
    lte_caption(s_wa->listed, TR("not as usual: tap one to see more"), NOCSIF_STEEL, 14, 0);
    lte_list_begin(&s_wa->list, s_wa->listed, wa_row_cb);
    lte_row(s_wa->listed, TR("All of this is normal"), "", &s_wa->all, wa_all_cb, NULL);

    s_wa->hint = lte_caption(content, "", NOCSIF_ASH, 10, 0);
    lte_row(content, TR("Alert settings"), "", NULL, nocsif_app_open_tower_alert_cfg, NULL);
    nocsif_app_content_line(content,
        TR("Networks change their towers too: a change is no proof of anything. What it learned stays on the watch until you have it forgotten. "
        "It can tell where you were."), &nocsif_mono_11, NOCSIF_ASH, 12);
    wa_tick(NULL);
    lte_ticks(scr, wa_tick, 500);
    return scr;
}
const nocsif_app_desc_t nocsif_app_lte_watch = {
    .id = "lte.watch", .title = "Watch for changes", .icon = NOCSIF_ICON_BELL, .enter = wa_enter, .state_size = sizeof(wa_t), .state = (void **)&s_wa,
};
