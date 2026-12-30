/*
 * ltewatch.h — LTE Mode's "Watch for changes": learns which cell towers are usual here (the baseline), then keeps searching and says
 * what is not as usual: a tower that is new, odd, or gone. docs/design/lte-mode.md.
 *
 * This is the loop, the storage and the state; what counts as a change is nomodem's base.h, the screen is apps/lte_watch.c, the
 * alerts are the shell's. It searches one kind of cells after the other whenever nobody else wants the receiver: it gives way
 * at once to a search, a hunt or Live Radio, and goes on some seconds after them. What could not be searched completely is never taken for
 * "nothing there": while learning it is searched again, while watching nothing of it counts as gone.
 *
 * Kept (NVS, namespace "ltebase"): the baseline, until the user has it forgotten. Not kept: what a search finds, the list of changes.
 * Any task may call; only nocsif_ltewatch_tick() and _flush() write to the flash, never while the receiver streams.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "base.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum { LTEWATCH_OFF, LTEWATCH_LEARN, LTEWATCH_WATCH } ltewatch_mode_t;

/* What to tell the user; the ones from END on have ended it. */
typedef enum {
    LTEWATCH_NONE,
    LTEWATCH_ODD,            /* worth a look: the only strong one */
    LTEWATCH_LOST,           /* most of the usual towers are gone: another place? */
    LTEWATCH_CHANGE,         /* a new tower, or one that is gone */
    LTEWATCH_LEARNED,        /* and now it watches */
    LTEWATCH_END,
    LTEWATCH_END_UNHEARD = LTEWATCH_END,    /* learning: too much could not be searched, the earlier baseline is kept */
    LTEWATCH_END_DEAF,       /* the receiver gives nothing any more: LTE Mode must be entered again */
    LTEWATCH_END_BATTERY,
    LTEWATCH_NEWS,
} ltewatch_news_t;

typedef struct {
    uint8_t mode, ended;     /* ltewatch_mode_t; why it stopped by itself (ltewatch_news_t), 0 = it did not */
    bool    have;            /* there is a baseline */
    bool    made_up;         /* a bench session: fed towers instead of the radio, kept apart from the real baseline */
    bool    paused;          /* somebody else has the receiver */
    bool    listening;       /* the job that runs is this one's */
    bool    lost;
    bool    unsaved;
    uint8_t kinds, lte_band, nr_band;       /* CELLSCAN_KIND_*, _BAND_*: of what runs, else of the baseline */
    uint8_t known;           /* towers in the baseline */
    uint8_t round;           /* complete ones so far */
    uint8_t done;            /* the kinds of the present round that are through */
    uint8_t now_kind;        /* its next or present part */
    uint8_t holes;           /* kinds of which the last search left something out */
    uint8_t changes, odd;    /* in the list */
    uint32_t seq;            /* counts changes of the list and of the baseline */
} ltewatch_t;
void nocsif_ltewatch_get(ltewatch_t *to);

/* The list of changes, odd ones first, then the newest; how many. to: CELLSCAN_CELLS of them. */
int nocsif_ltewatch_changes(cellscan_cell_t *to);
void nocsif_ltewatch_base(struct base *to);

/* All of these: false = it cannot be done now. made_up: see above; a real session must be stopped before one of those begins. */
bool nocsif_ltewatch_learn(int kinds, int lte_band, int nr_band, bool made_up);
bool nocsif_ltewatch_start(bool made_up);       /* watch with the baseline there is */
void nocsif_ltewatch_stop(void);
bool nocsif_ltewatch_accept(const cellscan_cell_t *cell);    /* "this is normal"; NULL: all of the list */
void nocsif_ltewatch_forget(void);              /* the baseline (of a made-up session: that one's, and the session ends) */

/* The shell's half-second tick, LTE Mode only. The next thing to tell, or LTEWATCH_NONE; cell: the one an _ODD or _CHANGE is about. */
ltewatch_news_t nocsif_ltewatch_tick(cellscan_cell_t *cell);
/* Before a wanted restart, once the receiver has stopped. */
void nocsif_ltewatch_flush(void);

/* The bench: one kind's search, made up. Only in a made-up session. */
bool nocsif_ltewatch_feed(int kind, const cellscan_cell_t *c, int n, bool whole);
/* The same from a recording (nomodem_play()), which this takes over. */
bool nocsif_ltewatch_play(void *recording, size_t bytes, int32_t khz);

#ifdef __cplusplus
}
#endif
