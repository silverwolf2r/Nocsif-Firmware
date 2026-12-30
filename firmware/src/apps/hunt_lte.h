/*
 * NocSif — Signal Hunt's fourth radio: LTE Mode's receiver (components/nomodem). Its targets are the towers of the last search and, in the
 * mode, the phones it hears sending. apps/hunt.c has the screen, the needle and the map; this has the lists, the receiver's jobs and
 * how close the target is. In a normal boot there are only the towers, and hunting one restarts the watch into the mode.
 *
 * Of a phone only how loud it is and where in the band is known. What it sends and whose it is can not be told, nor which of
 * several phones on one tower's carrier it is. LVGL task.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "nomodem.h"
#include "ui_app.h"

/* A part of the hunt's per-open state (PSRAM, zeroed). */
typedef struct {
    /* the lists, as shown: the numbers of hunt_lte_list() are places in them */
    struct phone_seen seen[PHONE_SEEN];
    int               nseen;
    cellscan_box_t    box;
    uint32_t          seq;
    bool              filled;
    /* the target */
    bool              on, phone;       /* phone: who, else cell */
    struct phone_seen who;
    cellscan_cell_t   cell;
    char              name[40];
    /* the receiver is at what the screen is for */
    bool              begun;
    uint32_t          cursor;
    /* how the target is heard */
    float             pct, level;      /* 0..100; dB, any zero */
    int               peak, last;      /* dB */
    uint32_t          heard_ms;        /* lv_tick */
    uint32_t          gap_ms;          /* usual time between two readings; 0: not known yet */
    unsigned          readings;
    /* a normal boot: the row that a second tap restarts for */
    int               armed;           /* its number + 1 */
    uint32_t          armed_ms;
    const char       *why;             /* it could not restart now; NULL */
} hunt_lte_t;

/* The list: numbers into order[], the phones first, each the closest first. Returns how many. */
int hunt_lte_list(hunt_lte_t *h, uint8_t *order, int max);
void hunt_lte_row(const hunt_lte_t *h, int number, live_row_t *r);
/* What the list's status line says; *active: something is being listened for. */
const char *hunt_lte_status(const hunt_lte_t *h, bool *active);
const cellscan_cell_t *hunt_lte_tower(const hunt_lte_t *h, int number);      /* NULL: it is a phone */

/* A tap on a row. True: it is the target now. A normal boot: false, and the second tap restarts the watch. */
bool hunt_lte_pick(hunt_lte_t *h, int number);
void hunt_lte_aim(hunt_lte_t *h, const cellscan_cell_t *cell);
void hunt_lte_drop(hunt_lte_t *h);          /* no target: the list again */
void hunt_lte_end(hunt_lte_t *h);           /* another radio, or the screen closes */

/* While the screen is on top: gives the receiver its job, when it is free. A tower search goes on under the list, but not under a hunt. */
void hunt_lte_drive(hunt_lte_t *h);
/* The target's new readings (they count for pct and level then). */
int hunt_lte_read(hunt_lte_t *h, struct nomodem_reading *r, int max);
/* How strong it is, for the line under the percentage. */
void hunt_lte_level(const hunt_lte_t *h, char *s, size_t n);
/* The tower that LTE Mode was entered for, the first time it is asked; else NULL. */
const cellscan_cell_t *hunt_lte_planned(void);
/* Why there is nothing yet: in a few words, for the line under the name; short, for the dial. */
const char *hunt_lte_waits(const hunt_lte_t *h, bool dial);
