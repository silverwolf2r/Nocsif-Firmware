/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* The watch's LoRa chip (SX1262, 150 to 960 MHz) as a plain receiver: how strong a frequency is, and the endless stream of bits its FSK
 * demodulator makes of it. A driver of its own, because it must not be able to send: the chip's commands for that (0x83, 0xD1, 0xD2, 0x0E, 0x95,
 * 0x8E) do not occur here, and command() refuses them. */
#ifndef SUB_RX_H_
#define SUB_RX_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct sub_board {	/* what the host does for it */
	bool (*power)(bool on);		/* the chip's supply and its antenna switch */
	bool (*bus)(bool take);		/* the SPI bus is shared with the SD card and NFC */
};

enum sub_bw { SUB_BW_4K8 = 0x1F, SUB_BW_9K7 = 0x1E, SUB_BW_19K5 = 0x1D, SUB_BW_39K = 0x1C, SUB_BW_117K = 0x0B, SUB_BW_156K = 0x1A, SUB_BW_187K = 0x12, SUB_BW_234K = 0x0A, SUB_BW_312K = 0x19,
	      SUB_BW_373K = 0x11, SUB_BW_467K = 0x09 };

int sub_open(const struct sub_board *b, int spi_hz);	/* 0 or -errno; again: only the clock changes */
void sub_close(void);
int sub_version(char s[17]);

/* Receiving at `hz` with this filter; the FSK demodulator runs at br bits/s: 600 to 300000 by the data sheet, and in fact to 1083000 at least (then it
 * says several times in a symbol whether the frequency is above or below the middle, and whose symbols they are is left to the software). */
int sub_tune(uint32_t hz, enum sub_bw bw, uint32_t br, uint32_t fdev);
double sub_rate(uint32_t br);	/* what it really makes of br: steps of 488 bits/s */
int sub_rssi_x2(void);		/* now, in half dB (dBm); 0: it does not answer */

int sub_peek(uint16_t at, uint8_t *to, int n);	/* the chip's registers */
int sub_poke(uint16_t at, uint8_t v);

struct sub_poll { uint32_t us, bytes; };	/* when it was asked, and the bytes it had then */
struct sub_stream {
	uint8_t *out;		/* the bits, the first one in the highest bit */
	uint32_t want, have;	/* bytes */
	uint32_t wait_ms;	/* at most, for the start */
	uint8_t sync[8];
	uint8_t sync_bits;
	struct sub_poll *log;	/* or NULL */
	uint32_t log_max, logged;
	bool (*poked)(void);
	/* what it was like */
	int64_t t0_us;		/* the start was seen */
	uint32_t polls, most_new, most_us, irq;	/* most_new: bytes at once (at 256 the oldest are lost); most_us: one look's time */
};
/* 0, -ETIMEDOUT (no start), -EIO (it broke: too late, or the chip ended it), 1 (poked). The task needs a priority above whatever may keep it from
 * running for 7 ms. */
int sub_stream(struct sub_stream *s);
/* How far this chip's (the CPU's) crystal is off, against the LoRa chip's better one (a TCXO: 1 or 2 ppm): the bits that come in a second or two. ppb,
 * > 0: it runs fast. Needs no signal. 0, or as sub_stream(). */
int sub_xtal(uint8_t *bits, uint32_t nbytes, int32_t *ppb);
#endif
