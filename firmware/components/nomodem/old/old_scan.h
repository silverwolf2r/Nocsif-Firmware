/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* The 2G (GSM) and 3G (WCDMA) towers around: where their carriers could be (spec.h), then who sends there (gsm.h; NoModem's WCDMA receiver
 * and umts_si.h). Receive only. The radio reaches GSM 1800 and 1900 and WCDMA bands 1, 2, 3, 4 and 9; the 850 and 900 MHz bands, where much of
 * what is left of both lives, are out of its reach. */
#ifndef OLD_SCAN_H_
#define OLD_SCAN_H_

#include <stdbool.h>
#include <stdint.h>

struct old_found {
	int32_t khz;
	bool umts;
	int code;		/* 2G: the colour code (BSIC); 3G: the scrambling code */
	float signal_db;	/* of full scale, in the channel */
	float snr_db;		/* over what is there between the carriers */
	bool named, barred;	/* named: mcc, mnc, lac are known */
	bool has_id;		/* and the cell's number */
	uint16_t mcc, mnc, lac;
	uint8_t mnc_digits;
	uint32_t cell_id;
};
enum { OLD_MAX = 48 };

/* The towers of all bands in reach, or (khz not 0) at khz +-1 MHz; printed. The number found; -1: no memory. */
int gsm_scan(int32_t khz);
int umts_scan(int32_t khz);
int old_scan_ranges(bool umts, const int32_t (**r)[2]);	/* the bands in reach, in kHz; how many */
/* The same with a recording in play.h instead of the radio, for a tower at khz. */
int old_scan_play(int32_t khz, bool umts);
const struct old_found *old_scan_found(int *n);	/* what the last one (also: the present one) found */
extern int old_scan_part;	/* how far the present one is, per mille */
extern unsigned old_scan_news;	/* counts what became known */
extern bool old_scan_naming;	/* a tower's name is being read just now */
extern bool old_scan_no_low;	/* the last search had to do without the LoRa chip */
/* Do the 2G and 3G streams keep up on this chip? The slower one's share of the time there is, in %; both are printed. Needs no signal. */
int old_scan_speed(void);
int old_scan_soak(void);	/* and with the radio, as long as the longest real ones: how many of the two did not hold */
/* Signal meter: the strength of the 2G or 3G carrier at khz, about four times a second, until watch_level() says stop. */
void old_lock(int32_t khz, bool umts);
#endif
