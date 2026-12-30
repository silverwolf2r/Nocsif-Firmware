/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Based on ESPARGOS esp-sdr (github.com/ESPARGOS/esp-sdr), via the esp-sdr-zephyr port; rewritten and extended here.
 *
 * Radio core (from esp-sdr receiver.c/chip.h): bring-up, the shared LO and the dump bank.
 */

#include <errno.h>
#include <string.h>

#include <esp_phy_init.h>
#include <esp_private/periph_ctrl.h>

/* Upstream helpers, used unmodified. */
#include "rx_lo.h"
#include "rx_tuning.h"

#include "esp_sdr_pll.h"
#include "esp_sdr_priv.h"

/* NocSif: the dump banks are ordinary heap, except in an LTE mode boot: nomodem_mem.c. */

SDR_MUTEX_DEFINE(esp_sdr_lock);
bool esp_sdr_ready;
uint32_t esp_sdr_freq_mhz = CAL_CHANNEL_MHZ;
int32_t esp_sdr_fofs_khz;
int32_t esp_sdr_corr_ppb;

static bool is_channel(uint32_t mhz)
{
	return (mhz >= 2412U && mhz <= 2472U && (mhz - 2412U) % 5U == 0U) || mhz == 2484U;
}

bool esp_sdr_lo_divided(void)
{
	return esp_sdr_freq_mhz < LO_DIVIDER_BELOW_MHZ;
}

/* RF PLL status after calibration (I2C block 0x62): bits 3:2 = 0 inside the VCO window, 1 below, 2 above (the
 * PLL may still lock ~12 MHz outside). */
#define RFPLL_BLOCK       0x62U
#define RFPLL_STATUS_REG  12U
#define RFPLL_STATUS_VCO  0x0cU

static bool pll_in_window(void)
{
	unsigned int status;

	regi2c_enter_critical();
	status = rx_lo_read(RFPLL_BLOCK, RX_LO_HOST, RFPLL_STATUS_REG);
	regi2c_exit_critical();
	return (status & RFPLL_STATUS_VCO) == 0U;
}

/* Fast-lock: cache per frequency the RFPLL cap code (0x62:1, 0x62:2 bit 4) and SDM word (0x63:3/4/5) after a tune,
 * and restore them in ~us instead of the ~1.15 ms VCO cap search. Opt-in. */
#define FL_NSLOT 4
struct esp_sdr_fastlock {
	uint8_t  on;
	uint8_t  n;
	uint16_t settle_us;
	uint16_t mhz[FL_NSLOT];
	uint8_t  valid[FL_NSLOT];
	uint8_t  r62[FL_NSLOT][16];
	uint8_t  r63[FL_NSLOT][8];
};
static struct esp_sdr_fastlock g_fl;

void esp_sdr_fastlock_reset(void) { memset(&g_fl, 0, sizeof(g_fl)); g_fl.settle_us = 300U; }
void esp_sdr_fastlock_enable(int on) { g_fl.on = on ? 1 : 0; if (g_fl.settle_us == 0) g_fl.settle_us = 300U; }
int  esp_sdr_fastlock_is_on(void) { return g_fl.on; }
void esp_sdr_fastlock_set_settle(uint32_t us) { g_fl.settle_us = (uint16_t)(us > 3000U ? 3000U : us); }
/* Retune settle: short with fast-lock, else the conservative default. */
uint32_t esp_sdr_retune_settle_us(void)
{
	return g_fl.on ? (uint32_t)g_fl.settle_us : SDR_RETUNE_SETTLE_US;
}

static int fl_slot(uint32_t mhz)
{
	for (int i = 0; i < g_fl.n; i++) if (g_fl.mhz[i] == (uint16_t)mhz) return i;
	return -1;
}

/* Save the just-tuned RFPLL registers for mhz. */
void esp_sdr_pll_prof_save(uint32_t mhz)
{
	int s = fl_slot(mhz);
	if (s < 0) {
		if (g_fl.n >= FL_NSLOT) return;
		s = g_fl.n++; g_fl.mhz[s] = (uint16_t)mhz;
	}
	regi2c_enter_critical();
	for (int r = 0; r < 16; r++) g_fl.r62[s][r] = (uint8_t)rx_lo_read(0x62U, RX_LO_HOST, r);
	for (int r = 0; r < 8; r++)  g_fl.r63[s][r] = (uint8_t)rx_lo_read(0x63U, RX_LO_HOST, r);
	regi2c_exit_critical();
	g_fl.valid[s] = 1;
}

/* Write the cached cap + SDM back. 0 if applied, -1 if no profile. */
int esp_sdr_pll_fast_restore(uint32_t mhz)
{
	int s = fl_slot(mhz);
	if (s < 0 || !g_fl.valid[s]) return -1;
	regi2c_enter_critical();
	rx_lo_write(0x62U, RX_LO_HOST, 1U, g_fl.r62[s][1]);
	rx_lo_write(0x62U, RX_LO_HOST, 2U, g_fl.r62[s][2]);
	/* SDM word with its latch sequence (0x63:0 = 0x07 then 0x17) */
	rx_lo_write(0x63U, RX_LO_HOST, 0U, 0x07U);
	rx_lo_write(0x63U, RX_LO_HOST, 3U, g_fl.r63[s][3]);
	rx_lo_write(0x63U, RX_LO_HOST, 4U, g_fl.r63[s][4]);
	rx_lo_write(0x63U, RX_LO_HOST, 5U, g_fl.r63[s][5]);
	rx_lo_write(0x63U, RX_LO_HOST, 0U, 0x17U);
	regi2c_exit_critical();
	return 0;
}

/* Where the last tuning left the LO (Hz at the RF); read without the lock. */
static int32_t lo_residual_hz;

int32_t esp_sdr_get_lo_residual_hz(void)
{
	return lo_residual_hz;
}

int32_t esp_sdr_lo_residual_at_hz(uint32_t mhz)
{
	uint32_t pll_khz;
	int32_t khz;

	return esp_sdr_pll_plan(mhz, 0, esp_sdr_corr_ppb, &pll_khz, &khz);
}

void esp_sdr_tune(void)
{
	uint32_t pll_khz;
	int32_t khz;

	lo_residual_hz = esp_sdr_pll_plan(esp_sdr_freq_mhz, esp_sdr_fofs_khz, esp_sdr_corr_ppb, &pll_khz, &khz);
	rx_lo_plan_t plan = {pll_khz / 1000U, (int)(pll_khz % 1000U) + khz, esp_sdr_lo_divided()};
	bool channel = khz == 0 && esp_sdr_fofs_khz == 0 && is_channel(esp_sdr_freq_mhz);

	regi2c_enter_critical();
	rx_lo_select(false);
	regi2c_exit_critical();
	if (g_fl.on && esp_sdr_pll_fast_restore(esp_sdr_freq_mhz) == 0) {
	} else {
		set_chanfreq(channel ? esp_sdr_freq_mhz : CAL_CHANNEL_MHZ, 0);
		if (!channel) set_rf_freq_offset(0, plan.mhz, plan.offset_khz);
		if (g_fl.on) {
			esp_sdr_pll_prof_save(esp_sdr_freq_mhz);   /* cache for next time */
		}
	}
}

int esp_sdr_bank_usage(uint32_t *usage)
{
	uintptr_t base = (uintptr_t)__esp_sdr_bank_start;
	uintptr_t bank = (base - DUMP_BANK0_ADDR) / DUMP_BANK_SIZE;

	if (base < DUMP_BANK0_ADDR || (base - DUMP_BANK0_ADDR) % DUMP_BANK_SIZE != 0U ||
	    bank >= DUMP_BANKS) {
		return -ENOMEM;
	}
	*usage = BIT(bank) << DUMP_USAGE_S;
	return 0;
}

/* The Wi-Fi driver's power-up (wifi_init.c, esp_adapter.c) without the driver. */
static int radio_up(void)
{
	esp_wifi_bt_power_domain_on();
	/* Built with CONFIG_ESP_WIFI_ENABLED, which stays on without the driver. */
	wifi_module_enable();
	esp_phy_enable(PHY_MODEM_WIFI);
	phy_wifi_enable_set(1);
	return 0;
}

int esp_sdr_init(void)
{
	uint32_t usage;
	int ret = 0;

	if (esp_sdr_bank_usage(&usage) != 0) {
		SDR_LOGE("capture bank %p is not a dump bank", (void *)__esp_sdr_bank_start);
		return -ENOMEM;
	}

	sdr_mutex_lock(&esp_sdr_lock);
	if (esp_sdr_ready) goto out;
	ret = radio_up();
	if (ret != 0) goto out;
	esp_sdr_rx_prepare();
	esp_sdr_ready = true;
	SDR_LOGI("receiver ready, bank %p", (void *)__esp_sdr_bank_start);
out:
	sdr_mutex_unlock(&esp_sdr_lock);
	return ret;
}

int esp_sdr_rest(bool rest)
{
	static bool resting;
	int ret = 0;

	sdr_mutex_lock(&esp_sdr_lock);
	if (!esp_sdr_ready && !resting) {
		ret = -EAGAIN;
	} else if (rest && !resting) {
		esp_sdr_ready = false;
		resting = true;
		esp_phy_disable(PHY_MODEM_WIFI);
	} else if (!rest && resting) {
		esp_phy_enable(PHY_MODEM_WIFI);
		phy_wifi_enable_set(1);
		esp_sdr_rx_prepare();
		resting = false;
		esp_sdr_ready = true;
	}
	sdr_mutex_unlock(&esp_sdr_lock);
	return ret;
}

int esp_sdr_retune(void)
{
	if (!esp_sdr_ready) return -EAGAIN;
	esp_sdr_rx_prepare();
	return 0;
}

int esp_sdr_set_freq(uint32_t mhz)
{
	int ret;

	if (!rx_frequency_valid(mhz)) return -EINVAL;
	sdr_mutex_lock(&esp_sdr_lock);
	esp_sdr_freq_mhz = mhz;
	ret = esp_sdr_retune();
	if (ret == 0 && !pll_in_window()) ret = -ERANGE;
	sdr_mutex_unlock(&esp_sdr_lock);
	return ret;
}

uint32_t esp_sdr_get_freq(void)
{
	return esp_sdr_freq_mhz;
}

int esp_sdr_set_freq_corr_ppb(int32_t ppb)
{
	int ret;

	if (ppb < -ESP_SDR_FREQ_CORR_MAX_PPB || ppb > ESP_SDR_FREQ_CORR_MAX_PPB) return -EINVAL;
	sdr_mutex_lock(&esp_sdr_lock);
	esp_sdr_corr_ppb = ppb;
	ret = esp_sdr_ready ? esp_sdr_retune() : 0;
	if (ret == 0 && esp_sdr_ready && !pll_in_window()) ret = -ERANGE;
	sdr_mutex_unlock(&esp_sdr_lock);
	return ret;
}

int32_t esp_sdr_get_freq_corr_ppb(void)
{
	return esp_sdr_corr_ppb;
}
