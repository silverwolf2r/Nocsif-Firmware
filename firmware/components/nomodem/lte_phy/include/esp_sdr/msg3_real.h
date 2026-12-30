/*
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * On-device real-time PUSCH encoder (msg3_real_encode.c): the RAR grant differs every attempt. Also the PUCCH
 * format 1a renderer (pucch1a.c) and the PRACH bank staging (prach_stage.c).
 */
#ifndef ESP_SDR_MSG3_REAL_H_
#define ESP_SDR_MSG3_REAL_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <esp_sdr/esp_sdr.h>

/* Allocate the PHY's working blocks once (27 KB arena, Msg3 stream state); call before the first radio command.
 * 0, or -ENOMEM. */
int lte_phy_mem_init(void);

struct esp_sdr_pusch_allocation {
	uint16_t rnti;
	uint16_t tbs_bytes; /* Inherited transport-block size for DCI MCS 29–31, or zero. */
	uint32_t rb_start, rb_count, mcs, slot, pci, bandwidth_prbs, rv;
	/* CQI/PMI on this PUSCH (36.212 5.2.2.6.4, 5.2.2.7). cqi_len: payload size O (1..56, 0 none; > 11 with CRC8
	 * and the convolutional code); cqi_bits right-aligned, o_0 in bit O-1 (CQI 7 + PMI 1 at O = 6: (7 << 2) | 1).
	 * beta_cqi_index: 2..15 (36.213 table 8.6.3-3). The data is rate-matched around the CQI. MCS 29 with
	 * cqi_len: CQI (and RI) only, no transport block (36.213 8.6.2). ri_len 1: the 1-bit RI ri_bit, beta
	 * betaOffset-RI-Index beta_ri_index (36.213 table 8.6.3-2). */
	uint8_t cqi_len, beta_cqi_index, ri_len, ri_bit, beta_ri_index;
	uint64_t cqi_bits;
	/* DCI 0 "cyclic shift for DMRS" field (0..7; 0 for Msg3). DMRS uses n_DMRS^(2) (36.211 table 5.5.2.1.1-1);
	 * PHICH uses the raw field (36.213 table 9.1.2-2). */
	uint8_t n_dmrs;
	/* One HARQ-ACK bit on this PUSCH (36.212 5.2.2.6, 5.2.2.8), beta 15.875, puncturing the data next to the
	 * DMRS. 0 or 1; not with cqi_len. */
	uint8_t ack_len;
	bool nack; /* the bit says NACK */
};

int esp_sdr_pusch_block_size(const struct esp_sdr_pusch_allocation *grant);
/* Prepare one localized, non-hopping PUSCH block with CQI or one HARQ-ACK (no RI); the MAC PDU must match the
 * grant's TBS. */
int esp_sdr_pusch_encode_staged(const struct esp_sdr_pusch_allocation *grant,
			       const uint8_t *mac_pdu, size_t mac_size);

int msg3_real_prepare_rach_request(const uint8_t *ccch);
int msg3_real_encode_request(const struct esp_sdr_pusch_allocation *grant, const uint8_t *ccch);
/* Warm the slot-dependent pilots before the RAR arrives. */
int msg3_real_prepare_dmrs(uint32_t l_crbs, uint32_t slot, uint32_t pci);
/* Save and restore the bank-0 prefix across a bounded RX capture; a finished frame may use bank 1's render
 * scratch. */
int msg3_real_stage_begin(float cfo_hz);
void msg3_real_stage_until(uint32_t limit_cycle);
int msg3_real_stage_save_rx(size_t words);
void msg3_real_stage_restore_rx(size_t words);
void msg3_real_stage_cancel(void);
int msg3_real_stage_finish(void);
/* Change the DMRS cyclic shift of a finished staged frame: re-render symbols 3 and 10 (bit-identical to staging
 * with that field). Call after msg3_real_stage_finish() and _restore_rx(), before any RB shift. 0 done or
 * unchanged; -EAGAIN, -EBUSY, -EINVAL. Any error unstages the frame. */
int msg3_real_stage_set_dmrs(unsigned n_dmrs);
/* Symbol render times msg3_real_stage_finish() still needs with both CPUs. */
int msg3_real_stage_finish_steps(void);
/* After a bounded RX capture of this many words into bank 0, CPU1 renders the rest of bank 0 while CPU0
 * decodes. msg3_real_stage_save_rx() returns -EAGAIN until CPU0 rendered symbols 0-2. */
void msg3_real_stage_capture_done(size_t words);
/* Reposition a finished PUSCH waveform after restoring any saved RX prefix. */
int msg3_real_stage_shift_rb(int delta_rb);
/* 20 MHz cell: move slots 0 and 1 of a PUCCH frame by their own RB counts (+-49). 0, -EBUSY, -EINVAL, -ENOSPC. */
int msg3_real_bank_shift_slots(int delta_rb0, int delta_rb1);
/* Rotate the first symbols on CPU0 and leave the rest running on CPU1.
 * msg3_real_fire_staged_at() and msg3_real_stage_cancel() join it. */
int msg3_real_stage_shift_rb_async(int delta_rb);
/* Rotate symbols 0-2 on CPU0, the rest on CPU1 in DAC play order; the fire joins afterwards. -ETIME (frame
 * unstaged) when CPU1 could not keep ahead of the DAC for a burst at target_cycle. */
int msg3_real_stage_shift_rb_deadline(int delta_rb, uint32_t target_cycle);
/* Wait for a running deadline shift on CPU1. */
void msg3_real_stage_shift_join(void);
int msg3_real_fire_staged_at(uint32_t target_cycle, uint32_t frequency_mhz);

/* ---- PUCCH format 1a (pucch1a.c) ---- */

/* PUCCH format 1a, normal CP, full slots; resource includes n1PUCCH-AN and the DL grant's first CCE. */
struct esp_sdr_pucch1a_config {
	uint16_t pci;
	uint16_t resource;
	uint8_t bandwidth_prbs;
	uint8_t cqi_prbs;
	uint8_t cyclic_shifts;
	uint8_t delta_shift;
	uint8_t subframe;
	bool group_hopping;
};

/* The PRB of config->resource in slots 0 and 1 (no rendering). */
int esp_sdr_pucch1a_prb(const struct esp_sdr_pucch1a_config *config, unsigned prb[2]);

/* Render a 1 ms burst into the three DAC banks (radio mode unchanged); the caller owns the banks until the next
 * RX or TX operation. */
int esp_sdr_pucch1a_stage(const struct esp_sdr_pucch1a_config *config, bool ack,
			  float cfo_hz, size_t counts[3]);

/* ---- PRACH: a preamble in flash and its staging into the three TX banks (prach_stage.c): both cells' PRACH. ---- */

/* A PRACH preamble in flash: three chunks, one per TX bank. */
struct lte_prach_fixture {
	const uint32_t *const *chunks;
	const size_t *lengths;
	unsigned rapid;
};

/* Copy a three-chunk waveform into the three TX banks, shifted by offset_hz; skips[2] (or NULL):
 * words left out after banks 0 and 1. 0, -EINVAL or -ENOSPC. */
int lte_stage_waveform(const uint32_t *const chunks[3], const size_t counts[3], float offset_hz,
		       const size_t skips[2], size_t output_counts[3]);

#endif /* ESP_SDR_MSG3_REAL_H_ */
