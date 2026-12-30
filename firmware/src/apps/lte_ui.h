/*
 * NocSif — what LTE Mode's screens share: the list of towers and a tower's page, and for apps/lte_watch.c the parts a screen is made of.
 * apps/lte.c has them; the door to the mode (apps/ltescan.c) shows the last search with them in a normal boot. LVGL task.
 */
#pragma once

#include <stdbool.h>

#include "cellscan_box.h"
#include "ltemode.h"
#include "ui_app.h"

/* A wrapped line in the caption font. */
lv_obj_t *lte_caption(lv_obj_t *content, const char *text, lv_color_t color, int pad_top, int pad_bottom);

/* The towers of a mailbox as rows, made when first needed and refilled in place. cb: a row's LV_EVENT_SHORT_CLICKED, user data = its number. */
typedef struct {
    lv_obj_t     *list;
    lv_event_cb_t cb;
    int           made;
    uint32_t      gold;        /* a bit per row: its name is */
    live_row_t    rows[CELLSCAN_CELLS];
} lte_list_t;
void lte_list_begin(lte_list_t *l, lv_obj_t *parent, lv_event_cb_t cb);
void lte_list_fill(lte_list_t *l, const cellscan_box_t *box);
void lte_list_cells(lte_list_t *l, const cellscan_cell_t *cells, int n);      /* any others; an odd one's name (CELLSCAN_WHY_ODD) in gold */

/* The options, as rows. Before the mode the door has them, in it LTE Settings; one of the two is open at a time. Tick: refreshes the rows. */
typedef struct { lv_obj_t *b4, *b5, *where, *one, *xtal; uint32_t armed_ms; bool forget; /* the crystal */ } lte_opts_t;
void lte_opts_make(lte_opts_t *o, lv_obj_t *content);
void lte_opts_tick(lte_opts_t *o);
int32_t lte_one_khz(void);           /* towers: search only here; 0 = everywhere */
int  lte_where(const cellscan_box_t *box);      /* where phones send: phone_where[]; as chosen, else by the country of these towers */
const char *lte_where_name(void);               /* that in words */
void lte_where_next(void);                      /* the user chooses the next one */

/* For Signal Hunt (apps/hunt_lte.c). */
struct nomodem_now;
const char *lte_trouble(const struct nomodem_now *n);           /* why the receiver does not do it, NULL = it could */
bool lte_receiver_free(const struct nomodem_now *n);            /* it can begin; else what it does is told to stop */
void lte_tower_name(const cellscan_cell_t *c, char *t, size_t n);
void lte_tower_row(live_row_t *r, const cellscan_cell_t *c);
void lte_row_bars(live_row_t *r, int bars);                     /* 0..4 */

/* apps/ltescan.c: restarts the watch into the mode. Returns only if that is not possible now: why. */
const char *lte_mode_go(const nocsif_ltemode_plan_t *plan);

/* What a tower tells, on a screen of its own (pushed). It can be hunted from there; in a normal boot the watch restarts for that. One of the list of
 * changes: also why it is in there, and "this is normal". */
void lte_tower_open(const cellscan_cell_t *cell);

/* Only in LTE Mode, for apps/lte_watch.c. */
struct nomodem_now;
lv_obj_t *lte_scaffold(const char *title, const char *caption, lv_obj_t **content);
lv_obj_t *lte_column(lv_obj_t *parent);
lv_obj_t *lte_row(lv_obj_t *parent, const char *name, const char *acc, lv_obj_t **out_acc, lv_event_cb_t cb, void *ud);
lv_obj_t *lte_bar(lv_obj_t *parent);
void lte_show(lv_obj_t *o, bool on);
void lte_ticks(lv_obj_t *scr, lv_timer_cb_t cb, uint32_t ms);      /* a timer that ends with the screen */
const char *lte_trouble(const struct nomodem_now *n);              /* why the receiver does not do it, NULL = it could */
void lte_span_text(int s, char *t, size_t n);                      /* "50 s", "11 min" */
void lte_bands(int *lte_band, int *nr_band);                       /* the user's choice, as nomodem_scan() wants it */
int  lte_search_in(int kinds, int lte_band, int nr_band, bool known);
int  lte_search_s(int kinds, bool known);                          /* about how long these take there; known: the crystal is */
bool lte_bands_text(char *t, size_t n);                            /* that choice in words; false: it is "everywhere" */
