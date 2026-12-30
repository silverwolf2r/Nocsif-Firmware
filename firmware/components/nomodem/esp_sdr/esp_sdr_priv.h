/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Based on ESPARGOS esp-sdr (github.com/ESPARGOS/esp-sdr), via the esp-sdr-zephyr port; rewritten and extended here.
 *
 * Internals shared by esp_sdr.c, esp_sdr_rx.c and esp_sdr_rx_span.c.
 */

#ifndef ESP_SDR_PRIV_H_
#define ESP_SDR_PRIV_H_

#include "sdr_os.h"

#include <esp_sdr/esp_sdr.h>
#include <soc/soc.h>
#include <soc/sensitive_reg.h>

/* Undocumented Wi-Fi MAC dump engine; layout from upstream. */
#define DUMP_CTRL_REG     0x60033d5cU
#define DUMP_CTRL_RUN     BIT(31)
#define DUMP_CTRL_TRIGGER BIT(19)
#define DUMP_CTRL_DONE    BIT(18)
#define DUMP_CTRL_16MSPS  BIT(16)
#define DUMP_CTRL_40MSPS  BIT(15)
#define DUMP_CTRL_COUNT   GENMASK(13, 0)
#define DUMP_CONFIG_REG   0x60033d90U
/* Four 6-bit lane selectors on sources 0..3: receive I/Q. */
#define DUMP_CONFIG_IQ    0x000c2040U
#define DUMP_TIMEOUT_US   20000U

/* The dump engine writes one of four 64 KiB banks, one-hot in MAC_DUMP_USAGE. */
#define DUMP_BANK0_ADDR 0x3fcb0000U
#define DUMP_BANK_SIZE  0x10000U
#define DUMP_BANKS      3U /* bank 3 also holds ROM data: only its lower part is used, by long spans */
#define DUMP_USAGE_REG  SENSITIVE_INTERNAL_SRAM_USAGE_3_REG
#define DUMP_USAGE_M    SENSITIVE_INTERNAL_SRAM_MAC_DUMP_USAGE_M
#define DUMP_USAGE_S    SENSITIVE_INTERNAL_SRAM_MAC_DUMP_USAGE_S

/* BBTOP analog baseband: I/Q low-pass capacitor codes in registers 4 and 5. */
#define BBTOP_BLOCK    0x67U
#define BBTOP_HOST     0U
#define BBTOP_LPF_REG  4U
#define BBTOP_LPF_DCAP GENMASK(5, 0)

/* Wi-Fi AGC: forced index 31:24, force 23, largest calibrated index 14:8. */
#define AGC_FORCE_REG      0x6001c02cU
#define AGC_GAIN_MAX       GENMASK(14, 8)
/* Larger maxima on the S3 point at uncalibrated table slots. */
#define AGC_GAIN_MAX_VALID 82U

/* Circular mode: bit 17 with count 16384 (bit 14); the ring stays 16384 words. */
#define DUMP_CTRL_CIRCULAR (BIT(17) | BIT(14))

#define DUMP_USAGE_READ()   REG_READ(DUMP_USAGE_REG)
#define DUMP_USAGE_WRITE(v) REG_WRITE(DUMP_USAGE_REG, (v))

#define SENTINEL 0xa5a0055aU

/* Index upstream passes while the hardware AGC is in charge. */
#define AGC_DEFAULT_INDEX  40U

/* Default calibration channel for direct PLL tuning. */
#define CAL_CHANNEL_MHZ 2412U

extern void rom_pbus_workmode(void);
extern void rom_pbus_xpd_rx_on(unsigned int en);
extern void rom_pbus_xpd_tx_off(void);
extern void rom_set_rxclk_en(unsigned int en);
extern void set_chanfreq(unsigned int mhz, unsigned int bw);
/* xtal selects the crystal divisor: 1 = 26 MHz, 2 = 32 MHz, other = 40 MHz (0 on the XIAO). */
extern void set_rf_freq_offset(unsigned int xtal, unsigned int mhz, int khz);
extern void stop_tx_tone(unsigned int en);
#define phy_pbus_workmode   rom_pbus_workmode
#define phy_pbus_xpd_rx_on  rom_pbus_xpd_rx_on
#define phy_pbus_xpd_tx_off rom_pbus_xpd_tx_off
#define phy_set_rxclk_en    rom_set_rxclk_en
#define phy_stop_tx_tone    stop_tx_tone
/* librftest.a: force, index, bt (0 selects the Wi-Fi AGC). */
extern void force_rx_gain(unsigned int force, unsigned int index, unsigned int bt);
/* librftest.a: en sets the front end's force-TX-on bit (0x60006000 bit 1); here it is only ever cleared. */
extern void force_txon_mode(unsigned int en, unsigned int mode, unsigned int ofs);

/* The vendor PHY's analog I2C lock; every rom_chip_i2c_* sequence of ours takes it too. */
void regi2c_enter_critical(void);
void regi2c_exit_critical(void);

/* Two whole dump banks, NocSif's in an LTE mode boot (nomodem_mem.c): capture, and the second one, which holds the
 * scan's work memory between the long captures (esp_sdr_rx_span.c). */
#define ESP_SDR_BANK_CAPTURE_ADDR 0x3fcd0000U
#define ESP_SDR_BANK_SECOND_ADDR  0x3fcc0000U
#define __esp_sdr_bank_start  ((uint32_t *)ESP_SDR_BANK_CAPTURE_ADDR)

/* Radio state, guarded by esp_sdr_lock (esp_sdr.c). */
extern sdr_mutex_t esp_sdr_lock;
extern uint32_t esp_sdr_freq_mhz;
extern int32_t esp_sdr_fofs_khz;
/* Crystal correction (esp_sdr_set_freq_corr_ppb()). */
extern int32_t esp_sdr_corr_ppb;

/* Tune the LO to esp_sdr_freq_mhz (plus offset). */
void esp_sdr_tune(void);
/* The LO plan puts esp_sdr_freq_mhz behind the 5/6 divider (below 2210 MHz). */
bool esp_sdr_lo_divided(void);
/* Back to the resting RX-ready state after a tuning change; lock held. */
int esp_sdr_retune(void);
/* MAC_DUMP_USAGE one-hot bits of the capture bank. */
int esp_sdr_bank_usage(uint32_t *usage);
/* Settling after a retune (PLL lock). */
#define SDR_RETUNE_SETTLE_US 3000U

/* Front end to RX after a retune, at the current gain; lock held. */
void esp_sdr_rx_prepare(void);
/* Re-force a fixed receive gain last applied more than 20 ms ago; lock held. Returns whether it did. */
bool esp_sdr_rx_gain_refresh(void);
/* Point the dump engine at the receive I/Q; returns the usage to restore with esp_sdr_dump_disarm(). Lock held. */
uint32_t esp_sdr_dump_arm(uint32_t usage);
void esp_sdr_dump_disarm(uint32_t saved);

#endif /* ESP_SDR_PRIV_H_ */
