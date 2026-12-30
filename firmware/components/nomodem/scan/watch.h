/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* The scans' hooks into NocSif (nocsif/engine.c). */
#ifndef WATCH_H_
#define WATCH_H_

#include <stdbool.h>
#include <stdint.h>

#include "scan.h"
#include "sdr_os.h"

/* Before each point (cells: what is found so far, or NULL: not a 4G one, or its search still looks around), after each round of the signal meter (c: the cell, or NULL) and
 * after each case of the self-test. True: stop. */
bool watch_scan_point(int32_t khz, const struct cell *cells, int n);
bool watch_meter(const struct cell *c);
bool watch_level(bool is, float signal_db, float over_db);	/* the meter for 2G and 3G: the carrier's strength, and over the floor */
bool watch_poked(void);	/* within a stream: stop */
bool watch_test(int done, int of, int wrong);
bool watch_alive(void);	/* within a long point: the same, without news */
void watch_rest(uint32_t us);	/* between two rounds of the meter: at most this long */
/* Around a long capture (esp_sdr_rx_capture_span_at()), which stops both cores for some ms: watch_quiet() waits until NFC, LoRa and the SD card are between two
 * exchanges and keeps them there until watch_loud(), so not for long. Work out the capture's time after it. False: stop (no watch_loud()). */
bool watch_quiet(void);
void watch_loud(void);
#endif
