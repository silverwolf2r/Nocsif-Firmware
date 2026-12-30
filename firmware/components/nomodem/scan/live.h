/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* The live picture: the radio's side (live_dsp.h has the rest). */
#ifndef LIVE_H_
#define LIVE_H_

#include <stdbool.h>
#include <stdint.h>

#include "live_dsp.h"

void live_run(void);		/* sweeps the view watch_live() names until it has enough */
struct phone;
struct phone_seen;
struct phone_span;
/* Listens for phones where phone_where[where] says, or only for one of those seen, until watch_phone() or watch_hunting() has enough. carrier: phone_uplink()s. */
void phone_run(int where, const struct phone_seen *only, const struct phone_span *carrier, int ncarriers);
/* nocsif/engine.c: before the first sweep (l NULL) and after each: takes the picture, says which view is next. True: stop. */
bool watch_live(const struct live *l, int *view);
/* After each of its sweeps; between: only whether to go on. */
bool watch_phone(const struct phone *p);
bool watch_hunting(void);
#endif
