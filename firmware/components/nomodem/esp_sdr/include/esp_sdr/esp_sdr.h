/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Based on ESPARGOS esp-sdr (github.com/ESPARGOS/esp-sdr), via the esp-sdr-zephyr port; rewritten and extended here. */

/* ESP-SDR: raw I/Q receive on the ESP32-S3 Wi-Fi radio (port of ESPARGOS esp-sdr). One user at a time, all calls may sleep. */

#ifndef ESP_SDR_ESP_SDR_H_
#define ESP_SDR_ESP_SDR_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/** Limits of one capture in complex samples (one dump bank). */
#define ESP_SDR_SAMPLES_MIN 256U
#define ESP_SDR_SAMPLES_MAX 16380U

/** Radians per turn. */
#define ESP_SDR_TAU 6.28318530717958647692

/** Native dump engine rates (upstream rate indices). */
enum esp_sdr_rate {
	ESP_SDR_RATE_80MSPS = 0,
	ESP_SDR_RATE_40MSPS = 1,
	ESP_SDR_RATE_16MSPS = 6,
};

/** Bring the radio up and tune the default frequency (safe to repeat). 0, -ENODEV (no Wi-Fi driver), -EIO. */
int esp_sdr_init(void);

/** NocSif: switch the radio off between two jobs (it draws as much as Wi-Fi does while receiving), and on again as it was: frequency,
 * gain, filter. 0 or -EAGAIN (never brought up). */
int esp_sdr_rest(bool rest);

/* true once esp_sdr_init() has brought the radio up. Read only (diagnostics that need the radio). */
extern bool esp_sdr_ready;

/** Tune the shared LO (below 2210 MHz the PLL runs at 6/5 behind the 5/6 divider). 0, -EINVAL, -EAGAIN, or
 * -ERANGE: tuned but the VCO ended outside its window (still locks ~12 MHz beyond). */
int esp_sdr_set_freq(uint32_t mhz);

/** @return Current LO frequency in MHz. */
uint32_t esp_sdr_get_freq(void);

/** Largest crystal correction esp_sdr_set_freq_corr_ppb() takes, 50 ppm. */
#define ESP_SDR_FREQ_CORR_MAX_PPB 50000

/** Correct every tuning for the crystal error (ppb, positive when the LO runs high) and retune; non-zero forces
 * direct PLL tuning. 0 (also before esp_sdr_init()), -EINVAL beyond the max, -ERANGE as esp_sdr_set_freq(). */
int esp_sdr_set_freq_corr_ppb(int32_t ppb);

/** @return The crystal correction in force in ppb (the model's at the last retune, if any). */
int32_t esp_sdr_get_freq_corr_ppb(void);

/* PLL fast-lock for quick DL/UL retunes: forget the learned PLL words (after a new crystal correction), switch it
 * on or off, query it, and set the settle time after a retune (us, max 3000; esp_sdr_retune_settle_us() reads it). */
void esp_sdr_fastlock_reset(void);
void esp_sdr_fastlock_enable(int on);
int esp_sdr_fastlock_is_on(void);
void esp_sdr_fastlock_set_settle(uint32_t us);
uint32_t esp_sdr_retune_settle_us(void);

/** The LO's offset from the frequency asked for (Hz at the RF): the vendor call takes whole kHz and its PLL word
 * steps by 458 Hz, so up to 730 Hz remains at the PLL (esp_sdr_pll.h). */
int32_t esp_sdr_get_lo_residual_hz(void);
/** The offset a tune to @p mhz (no kHz offset) leaves at the current crystal correction, as above, without tuning. */
int32_t esp_sdr_lo_residual_at_hz(uint32_t mhz);

#include <esp_sdr/esp_sdr_rx.h>

#endif /* ESP_SDR_ESP_SDR_H_ */
