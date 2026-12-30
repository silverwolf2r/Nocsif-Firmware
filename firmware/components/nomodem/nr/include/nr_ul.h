/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* 5G uplink of the first access (15 kHz): the tones of Msg3's PUSCH and of the PUCCH that answers Msg4. Only tones: nothing here
 * touches the radio. Blocks count from the uplink carrier's first (the first bandwidth part starts there). */
#ifndef NR_UL_H_
#define NR_UL_H_
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "nr_sib1.h"

struct nr_rar {	/* 38.321 6.2.3 and its grant, 38.213 8.2 */
	bool hop;
	int advance, prb, prbs, row, mcs, tpc, tc_rnti;
};
/* The answer to preamble rapid in the block of a random access response. 1: found; 0: none; -1: only a back-off. */
int nr_rar_find(const uint8_t *pdu, int bytes, int rapid, int up_prbs, struct nr_rar *r);

struct nr_pusch {
	int pci, slot, prb, prbs, symbol, symbols, first_pilot, mcs, rv, tbs;
	int base;	/* block 0 from point A, where the pilots' sequence starts */
	bool type_b, single;	/* single: one additional pilot symbol at most, not two */
	uint16_t rnti;
};
/* Msg3 as the grant wants it; tbs 0: not one this sender can do. */
struct nr_pusch nr_msg3(const struct nr_rar *r, const struct nr_sib1 *s, int pci, int first_pilot, int slot);
/* bits: the block's coded and scrambled bits, one a byte (nr_pusch_bits() of them). */
int nr_pusch_bits(const struct nr_pusch *p);
int nr_pusch_size(const struct nr_pusch *p);	/* the block's, tbs */
void nr_pusch_encode(const struct nr_pusch *p, const uint8_t *block, uint8_t *bits);
/* Symbol l: 12 x prbs tones (re, im), power 1 a data tone; false: an empty symbol. */
bool nr_pusch_symbol(const struct nr_pusch *p, const uint8_t *bits, int l, float *tones);

/* Msg4's answer before any own set-up (38.213 9.2.1, sets 11 to 14: format 1, 14 symbols, one hop in the middle): resource
 * r = 0..15, symbol l: its block (returned) and 12 tones. */
int nr_pucch_resource(int cce, int cces, int indicator);
/* own: a place of the phone's own instead of r (format 1, spreading sequence 0; prb2: from the middle on, the same without a hop); -1: silence in symbol l. No ack is also a scheduling request. */
struct nr_place { uint16_t prb, prb2; uint8_t shift, start, symbols; };
int nr_pucch_symbol(const struct nr_sib1 *s, int pci, int slot, int r, const struct nr_place *own, bool ack, int l, float tones[24]);

/* A slot into the three DAC banks by both cores (nr_frame.c); nothing is sent. source gives symbol 0..13 on core `worker` (0, 1), its
 * tones may lie in a buffer of that core; count 0: silence. As LTE's builder it puts half a tone (7.5 kHz) on top: give hz - 7500 and
 * turn the tones with nr_settle(). gain: x the unnormalised inverse DFT, in 1/64 DAC steps. 0 or -errno; counts: the banks' words. */
struct lte_ul_symbol;
typedef struct lte_ul_symbol (*nr_frame_fn)(void *user, int symbol, unsigned worker);
int nr_frame_stage(nr_frame_fn source, void *user, float gain, float hz, size_t counts[3]);
int nr_frame_open(nr_frame_fn source, void *user, float gain, float hz, size_t counts[3]);	/* the same, still being built */
#define NR_FRAME_WORDS {14292, 14278, 11402}
/* What it consists of: the banks, a room of 1112 words for each core behind the first and the last, the banks' words. */
int nr_frame_rooms(uint32_t *bank[3], int16_t *room[2], size_t counts[3]);
/* symbol(user, l, worker) for all 14 in order: the other core (worker 1) begins, this one helps, one symbol a call (false: none left), or goes to tune and
 * send: the banks behind the one that plays may still be built. nr_frame_join() before anything else: does and waits for the rest. */
void nr_frame_both(void (*symbol)(void *user, int l, unsigned worker), void *user);
bool nr_frame_help(unsigned worker);
int nr_frame_done(void);	/* symbols built so far */
int nr_frame_need(void);	/* so many before it goes out, the other core alone builds the rest: 7 (a bank of 5 symbols lasts 357 us, it makes 2 to 4 of them); 12 of the 1024 point way, 290 us each */
void nr_frame_sent(bool (*late)(int l));	/* from now on it goes out: late(l) says whether symbol l is already on its way */
int nr_frame_stale(void);	/* symbols built too late for it */
void nr_frame_join(void);
/* The same with a job that already runs on the other core: begin (NULL: nothing yet) and its symbols there, leave: this core has it as after nr_frame_both(). */
void nr_frame_begin(void (*symbol)(void *user, int l, unsigned worker), void *user);
void nr_frame_leave(void);
/* Part 0 .. NR_TOUCHES - 1 of its table into the cache, some 5 us each: what is to be sent soon is built 0.6 ms faster then. */
enum { NR_TOUCHES = 125 };
void nr_frame_touch(int part);
extern const int32_t nr_bank_at[3];
/* n phasors of size a from phase (turns), step apart. */
void nr_phasors(int16_t *out, int n, float a, float phase, float step);

/* Msg3 into the DAC banks; nothing is sent. up_khz: the lower edge of what the blocks count in, the uplink bandwidth part;
 * lo_khz: where the transmitter must be tuned (nr_pucch_lo() for an answer); hz: the offset to add. 0 or -errno. */
int nr_msg3_stage(const struct nr_pusch *p, const uint8_t *block, int32_t lo_khz, int32_t up_khz, float hz, uint8_t *mem, size_t counts[3]);
int32_t nr_pucch_lo(const struct nr_sib1 *s, int32_t up_khz);
#define NR_PUCCH_BASE (2 * (2 * 256 + 28))
struct nr_answer {
	const struct nr_sib1 *s;
	int pci, slot, r;
	const struct nr_place *own;	/* or NULL */
	const struct nr_place *set;	/* for nr_radio.h: own is set[the order's indicator], or set[sets] if bit K1 of request is set; sets 0: r */
	int sets;
	unsigned request;
	bool ack;
	int32_t up_khz, lo_khz, hz;
	uint32_t *bank[3];	/* esp_sdr_tx_loop_buf() */
	const int16_t *wave[2];	/* from here on: nr_pucch_begin() */
	int16_t base[2][NR_PUCCH_BASE];
};
/* Once slot and r are known; then nr_pucch_build(): symbol l of the answer into its bank (0: symbols 0 to 4, 1: 5 to 9, 2: the rest). room: NR_ROOM int16, 16-byte aligned. */
void nr_pucch_begin(struct nr_answer *a, int16_t *room);
void nr_pucch_build(const struct nr_answer *a, int l, int16_t *room);
/* n tones of symbol l for LTE's builder with the LO at lo_khz (also the cell's downlink). */
void nr_settle(float _Complex *t, int n, int l, int32_t lo_khz);
#define NR_MSG3_PRB 18	/* at most: what the phone's room behind the last bank holds */
#define NR_SMALL_PRB 4	/* up to here the quick way */
#define NR_UL_MEM (2 * 12 * NR_MSG3_PRB * 8 + 48 * 13 * NR_MSG3_PRB)
#endif
