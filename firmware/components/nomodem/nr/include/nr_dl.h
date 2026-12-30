/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* 5G downlink on CORESET 0 (48 blocks x 1 symbol): a slot's PDCCH (DCI 1_0, 0_0) and its PDSCH (QPSK, one code block). */
#ifndef NR_DL_H_
#define NR_DL_H_
#include <stdbool.h>
#include <stdint.h>

#include "srsran.h"

#include "nr_code.h"
#include "nr_sib1.h"

#define NR_CORESET0_PRB 48
#define NR_DCI_BITS 44		/* of DCI 1_0 and 0_0, at most: 28 and the block field, 11 for 48 blocks, 13 for 106 */
#define NR_TONES (12 * NR_CORESET0_PRB)
#define NR_DL_MEM 32000		/* bytes the calls work in, 16-byte aligned */
#define NR_SOFT (52 * 384)	/* the soft bits of a block (52 z of nr_ldpc_plan()): up to 3824 bits, all that base graph 2 is for */
#define NR_BLOCK (3824 / 8 + 2)	/* bytes of the largest block with its checksum */
#define NR_REACH 490		/* tones to either side of the LO that 16 MS/s hold */
#define NR_ROOM (2 * 1024)	/* int16 a transform works in, 16-byte aligned */

/* What a phone's own settings change for its blocks; -1: the cell's number. */
struct nr_sch {
	int more;			/* additional pilot symbols: 0 to 2 */
	int32_t pilots[2], data;	/* identities: of the pilots (the order says which), of the scrambling */
};
struct nr_dl_slot {
	int count, start;	/* words of the capture at 16 MS/s; the slot's first sample at 15.36 MS/s */
	uint32_t first;		/* word 0's place in the ring of ESP_SDR_RX_RING words */
	int pci, slot;
	int32_t lo_khz;
	float cfo_hz, dc_i, dc_q;	/* to take away */
	int shift;		/* the samples x 32 << shift (nr_front_level()) */
	int tone0;		/* CORESET 0's lowest tone, from the LO */
	int block0;		/* its lowest block, from point A (SIB1's point_a less the CORESET table's offset); not for SIB1 */
	int down_prbs, down_prb;	/* 0: CORESET 0; else a control region of the phone's own there, 48 blocks x 1 symbol: a block field counts in
				 * a bandwidth part this wide, from this block (from point A) on */
	int up_prbs;		/* the uplink bandwidth part's blocks: an uplink order's blocks count in it */
	int first_pilot;	/* the MIB's dmrs-TypeA-Position: 2 or 3 */
	const struct nr_sch *sch;	/* NULL: the common settings, two additional pilot symbols */
	const struct nr_time *times;	/* SIB1's list, NULL: the default table */
	int ntimes;
	int16_t (*tones)[2 * NR_TONES];	/* [14]: CORESET 0's tones of each symbol, from nr_dl_tones() */
};
/* nr_front.c. nr_front_init() once. Symbol l of the slot in the ring `words`: into tones; room: NR_ROOM int16.
 * nr_symbol_end(): the words that must be there for it. */
void nr_front_init(void);
void nr_front_level(struct nr_dl_slot *s, const uint32_t *words, int count);
void nr_front_shift(struct nr_dl_slot *s, const uint32_t *words);
int nr_symbol_end(const struct nr_dl_slot *s, int l);
void nr_dl_tones(const struct nr_dl_slot *s, const uint32_t *words, int l, int16_t *room, int16_t *tones);

enum nr_kind { NR_SI, NR_RA, NR_TC, NR_PG };	/* SIB1, the random access response, Msg4 (and all of a connection), paging */
struct nr_dci {
	bool uplink;		/* DCI 0_0: prb, prbs, row, mcs, ndi, rv, tpc count; prb: in the uplink bandwidth part */
	bool ndi, hop;		/* ndi: turns over with every new block */
	int row;		/* of SIB1's time list */
	int cce, cces;
	int prb, prbs, symbol, symbols, mcs, rv, tbs;	/* prb: from tone0's block on. tbs 0: not a block this receiver reads */
	int harq, tpc, pucch, k1;	/* Msg4's answer: resource indicator, slots */
	int k0k2;		/* an order of the phone's own space: slots to its block (up) */
	int seed;		/* which of the pilots' identities */
	bool dense;		/* data between the pilots */
	float strength;		/* its pilots' power over the noise around them; 0: not measured */
	uint8_t bits[NR_DCI_BITS];
};
/* A DCI with this RNTI, on 8 or 4 CCEs: 1, or 0. Needs the tones of symbol 0. */
int nr_dl_control(const struct nr_dl_slot *s, uint16_t rnti, enum nr_kind kind, uint8_t *mem, struct nr_dci *d);

/* A slot as jobs for both cores while it arrives: each call of nr_run_step() does one that can be done now. The caller fills in
 * s, rnti, kind, words, soft (cleared before the first copy) and mem, zeroes the rest, and moves arrived on. */
#define NR_LATE 32	/* a prefix has 72, and a ring changes its bank in the middle of one */
struct nr_run {
	struct nr_dl_slot *s;	/* the slot's first symbol sets shift, and moves start by up to NR_LATE */
	uint16_t rnti;
	enum nr_kind kind;
	const uint32_t *words[14];	/* the bank symbol l lies in */
	const uint32_t *open;		/* guarded: only this bank can be read now (NULL: none), */
	bool (*closed)(void);		/* and by the core that does not change the banks only while this says no */
	bool guarded;
	int8_t *soft;			/* NULL: the block is known, only its order matters */
	uint8_t *mem;			/* NR_DL_MEM */
	uint8_t *whole;			/* 65536 bytes that hold mem and the tones, for a big block once all its symbols are there; NULL: none */
	long arrived, claimed, done;	/* symbols there; jobs */
	int held;			/* 1 + the new-data bit + 2 x the process of the block soft holds bits of: another one clears it; 0: never */
	/* NULL, or another way to the order: reads words[0] once symbol 0 is there, in mem, and sets d and s: tone0, block0, start. */
	bool (*look)(struct nr_run *r);
	void *user;
	int found, npilot, data;	/* found: once NR_CONTROL is done; data: half symbols with data */
	struct nr_dci d;
	uint8_t pilot[3];
	int until;			/* the block's symbols before this one are read: a response is repeated so often that its first ones are mostly enough */
	bool one;			/* the block repeats bits: one core at a time adds them */
	bool quiet;			/* no message in the slot: not searched for, but for SIB1, which has time */
	float scale;
	float late;			/* samples (15.36 MS/s) the slot came later than s->start said; 0 also without a message */
	struct nr_ldpc p;
};
enum { NR_CONTROL = 14 };		/* the bit of the control channel in done */
enum nr_step { NR_NOTHING, NR_DID, NR_OVER };	/* over: no such DCI, or all soft bits are there */
/* room: this core's; tones_only: only transforms (a caller with little time), of what lies in bank `left`. */
enum nr_step nr_run_step(struct nr_run *r, int16_t *room, bool tones_only);
/* After NR_OVER: the block into out (d.tbs / 8 + 2 bytes). At most `rounds` (12); those used, 0: failed (keep soft for the
 * next copy). If nr_run_rest() then says true, there are more symbols: nr_run_step() up to NR_OVER, and again. */
bool nr_run_rest(struct nr_run *r);
int nr_run_block(struct nr_run *r, int rounds, uint8_t *out);
/* What is left of the offset after cfo_hz (Hz, up to +-1.4 kHz), by the pilots of the block just read, or (soft NULL: transforms one
 * symbol more in room) of its order; 0: cannot tell. */
float nr_run_offset(struct nr_run *r, int16_t *room);
/* A run whose block is known without a control channel. */
void nr_run_known(struct nr_run *r, const struct nr_dci *d);

/* Shared with the uplink: the pilots' sequence (38.211 7.4.1.1.1, 6.4.1.1.1.1) from pilot skip on; the pilot symbols of a block
 * (one symbol, type A, `more` additional ones, table 7.4.1.1.2-3); a block's size (38.214 5.1.3.2), QPSK, scale: 1/1, 1/2, 1/4. */
void nr_pilots_start(srsran_sequence_state_t *q, int id, int seed, int slot, int l, int skip);
static inline void nr_pilot_sequence(srsran_sequence_state_t *q, int pci, int slot, int l, int skip) { nr_pilots_start(q, pci, 0, slot, l, skip); }
bool nr_is_pilot_of(int more, int first, int symbol, int symbols, int l);
static inline bool nr_is_pilot(int first, int symbol, int symbols, int l) { return nr_is_pilot_of(2, first, symbol, symbols, l); }
static inline int nr_mcs_bits(int mcs) { return mcs > 9 && mcs != 29 ? 4 : 2; }	/* a tone carries: QPSK, 16QAM; 29, 30: a block sent before, its size known */
int nr_block_bits(int mcs, int prbs, int tones, int scale);	/* tones with data in a block of 12 (at most 156 count) */
static inline int nr_block_size(int mcs, int prbs, int data_symbols, int scale) { return nr_block_bits(mcs, prbs, 12 * data_symbols, scale); }
#endif
