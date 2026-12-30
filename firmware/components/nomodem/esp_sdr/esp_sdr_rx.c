/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Based on ESPARGOS esp-sdr (github.com/ESPARGOS/esp-sdr), via the esp-sdr-zephyr port; rewritten and extended here.
 *
 * Receive: gain, analog low-pass, burst and decimated capture.
 */

#include <errno.h>

/* Upstream helpers, used unmodified. */
#include "rx_bandwidth.h"
#include "rx_lo.h"

#include "esp_sdr_priv.h"

/* A burst's words, past the engine's settling ones. */
#define BURST_WORDS __esp_sdr_bank_start

static int lpf_code = ESP_SDR_RX_LPF_AUTO;
static int gain_index = ESP_SDR_RX_GAIN_AUTO;
static uint32_t lpf_saved[2];

static unsigned int gain_max(void)
{
	unsigned int max = FIELD_GET(AGC_GAIN_MAX, REG_READ(AGC_FORCE_REG));

	return max <= AGC_GAIN_MAX_VALID ? max : 0U;
}

static int64_t gain_applied_ms;

static void lpf_apply(void);

static void gain_apply(void)
{
	bool manual = gain_index >= 0;
	unsigned int index = manual ? MIN((unsigned int)gain_index, gain_max())
				    : MIN(AGC_DEFAULT_INDEX, gain_max());

	/* Releasing the force (manual false) hands control back to the AGC. */
	force_rx_gain(manual, index, 0);
	gain_applied_ms = sdr_uptime_ms();
}

/* A forced gain is occasionally lost (after some thousand transmissions; the AGC then raises the noise floor
 * by up to 30 dB): re-force it at a capture when last applied more than 20 ms ago. */
#define GAIN_REFRESH_MS 20

bool esp_sdr_rx_gain_refresh(void)
{
	if (gain_index >= 0 && sdr_uptime_ms() - gain_applied_ms > GAIN_REFRESH_MS) {
		gain_apply();
		return true;
	}
	return false;
}

static void rx_front_end(bool retune, uint32_t settle_us)
{
	if (retune) esp_sdr_tune();
	phy_stop_tx_tone(1);
	force_txon_mode(0, 0, 0);
	phy_pbus_workmode();
	phy_pbus_xpd_tx_off();
	phy_pbus_xpd_rx_on(1);
	phy_set_rxclk_en(1);
	gain_apply();
	/* The 5/6 LO divider is selected after RX setup, as upstream. */
	regi2c_enter_critical();
	rx_lo_select(esp_sdr_lo_divided());
	regi2c_exit_critical();
	lpf_apply();
	sdr_busy_wait_us(settle_us);
}

void esp_sdr_rx_prepare(void)
{
	rx_front_end(true, esp_sdr_retune_settle_us());   /* short when fast-lock is on */
}

/* The filter code is written at front-end setup and on change only (each I2C access costs tens of us). */
static bool lpf_forced;

static void lpf_apply_locked(void);

static void lpf_apply(void)
{
	regi2c_enter_critical();
	lpf_apply_locked();
	regi2c_exit_critical();
}

static void lpf_apply_locked(void)
{
	if (lpf_code < 0) {
		if (lpf_forced) {
			for (unsigned int j = 0; j < ARRAY_SIZE(lpf_saved); j++) {
				rom_chip_i2c_writeReg(BBTOP_BLOCK, BBTOP_HOST, BBTOP_LPF_REG + j,
						      lpf_saved[j]);
			}
			lpf_forced = false;
		}
		return;
	}
	for (unsigned int j = 0; j < ARRAY_SIZE(lpf_saved); j++) {
		unsigned int reg = BBTOP_LPF_REG + j;

		if (!lpf_forced) lpf_saved[j] = rom_chip_i2c_readReg(BBTOP_BLOCK, BBTOP_HOST, reg);
		rom_chip_i2c_writeReg(BBTOP_BLOCK, BBTOP_HOST, reg,
				      (lpf_saved[j] & ~BBTOP_LPF_DCAP) | (unsigned int)lpf_code);
	}
	lpf_forced = true;
}

int esp_sdr_rx_set_gain(int index)
{
	int ret;

	if (index < ESP_SDR_RX_GAIN_AUTO) return -EINVAL;
	sdr_mutex_lock(&esp_sdr_lock);
	if (index > (int)gain_max()) {
		ret = -EINVAL;
	} else {
		/* As upstream: a forced index alone can leave stale RX state. */
		gain_index = index;
		ret = esp_sdr_retune();
	}
	sdr_mutex_unlock(&esp_sdr_lock);
	return ret;
}

int esp_sdr_rx_set_lpf(int code)
{
	if (code < ESP_SDR_RX_LPF_AUTO || code > ESP_SDR_RX_LPF_MAX) return -EINVAL;
	sdr_mutex_lock(&esp_sdr_lock);
	lpf_code = code;
	if (esp_sdr_ready) lpf_apply();
	sdr_mutex_unlock(&esp_sdr_lock);
	return 0;
}

uint32_t esp_sdr_rx_rate_hz(enum esp_sdr_rate rate)
{
	switch (rate) {
	case ESP_SDR_RATE_80MSPS:
		return 80000000U;
	case ESP_SDR_RATE_40MSPS:
		return 40000000U;
	case ESP_SDR_RATE_16MSPS:
		return 16000000U;
	default:
		return 0U;
	}
}

static uint32_t rate_bits(enum esp_sdr_rate rate)
{
	switch (rate) {
	case ESP_SDR_RATE_40MSPS:
		return DUMP_CTRL_40MSPS;
	case ESP_SDR_RATE_16MSPS:
		return DUMP_CTRL_16MSPS;
	default:
		return 0U;
	}
}

IRAM_ATTR uint32_t esp_sdr_dump_arm(uint32_t usage)
{
	uint32_t saved = DUMP_USAGE_READ();

	REG_WRITE(DUMP_CTRL_REG, 0);
	REG_WRITE(DUMP_CONFIG_REG, DUMP_CONFIG_IQ);
	DUMP_USAGE_WRITE((saved & ~DUMP_USAGE_M) | usage);
	return saved;
}

void esp_sdr_dump_disarm(uint32_t saved)
{
	REG_WRITE(DUMP_CTRL_REG, 0);
	DUMP_USAGE_WRITE(saved);
}

/* One capture into the bank; caller holds esp_sdr_lock. t0: cycle count at arming. */

static uint64_t wait_for_capture(uint64_t at_cycle)
{
	uint64_t now;
	do {
		now = sdr_cycles64();
	} while (now < at_cycle);
	return now;
}

IRAM_ATTR __attribute__((noinline))
static int capture_locked(enum esp_sdr_rate rate, size_t count, volatile uint32_t *words,
			  uint32_t usage, uint64_t at_cycle, uint64_t *t0)
{
	uint32_t saved, ctrl, start, elapsed;
	bool done;

	/* The engine fills the bank in order: a sentinel left in the first or last word means a short capture. */
	words[0] = SENTINEL;
	words[count - 1] = SENTINEL;

	/* Reapplying forced gain can use the entire lead of a short LTE capture. */
	(void)esp_sdr_rx_gain_refresh();
	(void)wait_for_capture(at_cycle);
	saved = esp_sdr_dump_arm(usage);

	ctrl = DUMP_CTRL_RUN | rate_bits(rate) | FIELD_PREP(DUMP_CTRL_COUNT, count);
	REG_WRITE(DUMP_CTRL_REG, ctrl);
	/* t0 just before the trigger, as the callers read it. */
	*t0 = sdr_cycles64();
	start = (uint32_t)*t0;
	REG_WRITE(DUMP_CTRL_REG, ctrl | DUMP_CTRL_TRIGGER);
	REG_WRITE(DUMP_CTRL_REG, ctrl);
	do {
		done = (REG_READ(DUMP_CTRL_REG) & DUMP_CTRL_DONE) != 0U;
		elapsed = sdr_cycles_to_us(sdr_cycles32() - start);
	} while (!done && elapsed < DUMP_TIMEOUT_US);

	esp_sdr_dump_disarm(saved);

	if (!done) return -ETIMEDOUT;
	if (words[0] == SENTINEL || words[count - 1] == SENTINEL) return -ETIMEDOUT;
	return 0;
}

/* Timed capture: spin with interrupts locked until at_cycle, then trigger; *t0_out just before the trigger.
 * A past at_cycle captures at once; -EINVAL if further than max_wait_us. */
int esp_sdr_rx_capture_at(enum esp_sdr_rate rate, size_t count, struct esp_sdr_rx_burst *burst,
			  uint64_t at_cycle, uint32_t max_wait_us, uint64_t *t0_out)
{
	uint32_t usage;
	uint64_t t0, now;
	unsigned int key;
	int ret;

	if (esp_sdr_rx_rate_hz(rate) == 0U || count < ESP_SDR_SAMPLES_MIN ||
	    count > ESP_SDR_SAMPLES_MAX || esp_sdr_bank_usage(&usage) != 0) {
		return -EINVAL;
	}
	now = sdr_cycles64();
	if (at_cycle > now &&
	    at_cycle - now > (uint64_t)max_wait_us * (sdr_cycles_per_sec() / 1000000U)) {
		return -EINVAL;
	}
	sdr_mutex_lock(&esp_sdr_lock);
	if (!esp_sdr_ready) {
		sdr_mutex_unlock(&esp_sdr_lock);
		return -EAGAIN;
	}
	key = sdr_irq_mask();
	ret = capture_locked(rate, count, __esp_sdr_bank_start, usage, at_cycle, &t0);
	sdr_irq_restore(key);
	if (ret == 0) {
		burst->words = BURST_WORDS;
		burst->count = count;
		if (t0_out != NULL) *t0_out = t0;
	}
	sdr_mutex_unlock(&esp_sdr_lock);
	return ret;
}

uint32_t *esp_sdr_rx_burst_words(void)
{
	return (uint32_t *)BURST_WORDS;
}
