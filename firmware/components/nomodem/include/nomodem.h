/* SPDX-License-Identifier: AGPL-3.0-or-later */
/*
 * nomodem: the cell scanner (2G to 5G) of NoModem (see README.md) as a part of NocSif. Receive only.
 *
 * It uses the Wi-Fi radio itself as a receiver, so it runs only in a boot without Wi-Fi and Bluetooth, which also gives it the
 * memory it needs (nomodem_mem.c). In such a boot nomodem_start() brings up one task that does one thing at a time; the
 * screens ask for things and read how far they are. All calls are for tasks and return at once.
 */
#ifndef NOMODEM_H_
#define NOMODEM_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "base.h"
#include "cellscan_box.h"
#include "live_dsp.h"
#include "phone_dsp.h"

#ifdef __cplusplus
extern "C" {
#endif

/* This boot is LTE mode's. Asking for one: the next restart of any kind is (once). */
bool nomodem_boot(void);
void nomodem_request_boot(void);

/* What NocSif gives. */
struct nomodem_host {
	bool xtal_known;			/* the crystal's error, measured by an earlier scan */
	int32_t xtal_ppb;
	void (*xtal_save)(bool known, int32_t ppb);	/* in the scan task (internal stack: flash is fine) */
	bool (*heading)(float *deg);		/* where the watch faces; false: not known */
	bool (*low_power)(bool on);		/* 2G and 3G below 1 GHz: the LoRa chip's supply and antenna; NULL: there is none */
	bool (*low_bus)(bool take);		/* and the SPI bus it shares with the SD card */
	void (*started)(bool ok);		/* once: the receiver runs, or is deaf: a new start of the mode helps then. NULL: nobody asks */
	void (*said)(const char *line);		/* the scanner's report, line by line; NULL: only the log */
	/* The other chips' turn (docs/design/lte-coexistence.md); NULL: there are none. held(): one is at something that takes long and must not be
	 * disturbed: a search waits. quiet(): true when none is in the middle of an exchange, and none begins one before loud(); false after ms. */
	bool (*held)(void);
	bool (*quiet)(uint32_t ms);
	void (*loud)(void);
};
/* Once, in an LTE mode boot, before anything else here. 0 or -errno; the radio itself starts behind it: nomodem_now().rc. */
int nomodem_start(const struct nomodem_host *host);

enum nomodem_job { NOMODEM_IDLE, NOMODEM_SCAN, NOMODEM_METER, NOMODEM_LIVE, NOMODEM_PHONES, NOMODEM_TEST, NOMODEM_LISTEN };

/* false: it is busy, or the radio did not start. */
/* kind: CELLSCAN_KIND_*, one or several; bands (4G and 5G): CELLSCAN_BAND_ALL, _ALL_FDD (4G) or a number; khz: this frequency +-1 MHz instead, or 0. */
bool nomodem_scan(int kind, int lte_band, int nr_band, int32_t khz);
/* One kind over one band choice, as a scan would, but into a list of its own (nomodem_heard()): for "Watch for changes". The list of the last
 * scan and its mailbox stay as they are. */
bool nomodem_listen(int kind, int band);
bool nomodem_meter(const cellscan_cell_t *cell, bool hunt);	/* hunt: more rounds, and nomodem_readings() */
bool nomodem_live(int view);			/* live_views[] */
void nomodem_live_view(int view);		/* another one while it runs */
/* where: phone_where[]. only: one of nomodem_phones_seen(), to hear nothing else; NULL: whatever sends there. */
bool nomodem_phones(int where, const struct phone_seen *only);
bool nomodem_test(void);
bool nomodem_diag(int32_t khz);			/* one 4G raster point, every step in the report */
bool nomodem_forget_xtal(void);
void nomodem_stop(void);			/* the present job ends within about a second */
void nomodem_close(void);			/* before a wanted restart: waits for that, and marks the list as complete */

struct nomodem_now {
	uint8_t job;		/* enum nomodem_job */
	int16_t rc;		/* the radio: 1 it starts, 0 it runs, else -errno */
	bool stopping;
	uint8_t now_kind;	/* a scan: the part it is in, one CELLSCAN_KIND_* */
	bool naming;		/* reading a network's name */
	bool waits;		/* a scan: for another chip (nomodem_host.held) */
	int32_t khz;		/* where */
	int16_t part;		/* per mille of this part, -1: not known */
	uint32_t took_ms;	/* the job so far */
	uint32_t part_ms;	/* and this part of a scan */
	bool have;		/* the meter: the cell was heard in the last round */
	int16_t snr_x10, signal_x10;
	uint32_t rounds;
	uint16_t done, of, wrong;	/* the self-test; it stays after its end */
	bool low_missed;	/* the last search for 2G or 3G had to do without the LoRa chip (busy, or no answer): nothing below 1 GHz */
	bool ready;		/* the phones: what is always there is known */
	int32_t phone_khz;
	uint32_t live_seq;	/* counts the live picture's sweeps */
	bool xtal_known;
	bool xtal_rough;	/* by the LoRa chip, not yet by a tower: 5G searches take longer */
	int32_t xtal_ppb;
	uint32_t list_seq;	/* counts changes of the list */
	uint16_t found;		/* a scan, or listening: the cells of the present job so far */
	uint32_t heard_seq;	/* counts the ends of nomodem_listen() */
};
void nomodem_now(struct nomodem_now *to);

/* The cells found: the mailbox's contents, which outlive a restart. */
void nomodem_cells(cellscan_box_t *to);

/* What nomodem_listen() heard: valid once it has ended (heard_seq). */
enum { NOMODEM_HEARD = 64 };
struct nomodem_heard {
	uint8_t kind, band;
	bool whole;		/* all of it was searched, by a radio that worked to the end. Else what is not in here may be there all the same */
	bool stopped;		/* by nomodem_stop() */
	uint16_t missed;	/* places that could not be searched */
	uint16_t n;
	struct base_cover cover;	/* where it searched */
	cellscan_cell_t cell[NOMODEM_HEARD];
};
void nomodem_heard(struct nomodem_heard *to);
/* What nomodem_listen(kind, band) would cover. */
void nomodem_cover(int kind, int band, struct base_cover *to);

/* The phones heard lately, in no order; the list stays when the job ends. to: PHONE_SEEN of them. ms: as in the readings. */
int nomodem_phones_seen(struct phone_seen *to);

/* What a hunt heard, for NocSif's Signal Hunt: each round of the meter and each sweep for phones that heard something. */
struct nomodem_reading {
	uint32_t ms;		/* when: esp_timer's */
	float heading;		/* where the watch faced then, < 0: not known */
	float db;		/* how loud, for the direction: any zero, the same all through a hunt */
	uint8_t score;		/* how close: 1 .. 100 */
};
/* Those since the last call with this cursor, the oldest first, and at most max; to NULL: skips them. Returns how many. */
int nomodem_readings(uint32_t *cursor, struct nomodem_reading *to, int max);
/* The live picture between these two calls; NULL: none yet (nothing to unlock then). */
const struct live *nomodem_live_lock(void);
void nomodem_live_unlock(void);

/* Diagnosis: a long capture by itself, and what the memory looks like. In the report. */
bool nomodem_span_test(int32_t khz, int msps, int samples);
void nomodem_report_memory(void);
bool nomodem_streaming(void);                             /* a 2G or 3G stream runs, for some seconds at most: a flash write would break it */
bool nomodem_speed(void);			/* do the 2G and 3G streams keep up? */
/* A made-up 2G or 3G tower (old/play.h) through the readers, for a tower at khz, instead of the radio. The list then has it; watch: nomodem_heard() has it instead. The
 * recording (PSRAM) belongs to the engine from here on, also when this says false. */
bool nomodem_play(void *recording, size_t bytes, int32_t khz, bool watch);

#ifdef __cplusplus
}
#endif
#endif
