/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Based on ESPARGOS esp-sdr (github.com/ESPARGOS/esp-sdr), via the esp-sdr-zephyr port; rewritten and extended here.
 *
 * Span capture (esp_sdr_rx.h) in NocSif: one gapless burst that is longer than a dump bank. LTE mode has only two whole banks
 * (nomodem_mem.c), so the engine starts in bank 3, below the ROM's data, where NocSif's heap is. That memory is borrowed: the
 * other core stalls, interrupts are off and no DMA runs from the copy to PSRAM until it is as before, some 7 ms. The samples end
 * up in one PSRAM buffer.
 *
 * The CPUs cannot reach a bank while the engine has it. So nothing they use meanwhile may lie in banks 1 to 3: the scan task's stack
 * is behind them (NOMODEM_STACK_START), static data and what the stalled core waits on are below (src/lte_banks.ld).
 */

#include <errno.h>
#include <string.h>

#include "esp_cpu.h"
#include "esp_ipc_isr.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "hal/gdma_ll.h"
#include "rom/cache.h"

#include "esp_sdr_priv.h"
#include "nomodem_mem.h"

#define DUMP_WRITE_INDEX_REG 0x60033d60U
#define RING_WORDS 16384U
#define RING_MASK  (RING_WORDS - 1U)
/* Sentinels before a change of banks and after it: how late it may come (3 us at 80 MS/s; the loop below takes one). */
#define SPAN_LEAD  16U
#define SPAN_LATE  256U
/* What the borrowing takes before the first sample, at most, and how long to wait for the DMA to be idle. */
#define SPAN_SETUP_US 4200U
#define SPAN_DMA_US   2000U

/* The banks in turn: the engine's bit, and the sample at which the next one takes over. Word n of a bank is sample n modulo 16384. */
enum { UNITS = 3 };
static const struct unit { uint32_t *bank; uint32_t bit, end; } unit[UNITS] = {
	{(uint32_t *)0x3fce0000U, 3, 13504},	/* with SPAN_LATE up to 0x3fced700: the ROM's data begins at 0x3fced710 */
	{(uint32_t *)ESP_SDR_BANK_CAPTURE_ADDR, 2, 29616},	/* 272 words stay empty: the sentinels of the change after it */
	{(uint32_t *)ESP_SDR_BANK_SECOND_ADDR, 1, ESP_SDR_RX_SPAN_MAX},
};
#define TOP_WORDS (13504U + SPAN_LATE)
_Static_assert(29616 + SPAN_LATE <= 13504 - SPAN_LEAD + RING_WORDS && ESP_SDR_RX_SPAN_MAX + SPAN_LEAD + SPAN_LATE <= 29616 + RING_WORDS, "a bank runs full");

static uint32_t *g_out, *g_keep;	/* PSRAM, for good: the samples; what was in the borrowed memory and in bank 1 */

/* What the last one took, in us (diagnosis). */
struct esp_sdr_span_times esp_sdr_span_times;

static ALWAYS_INLINE uint32_t write_index(void)
{
	return REG_READ(DUMP_WRITE_INDEX_REG) & RING_MASK;
}

static ALWAYS_INLINE void select_bank(uint32_t saved, unsigned int k)
{
	DUMP_USAGE_WRITE((saved & ~DUMP_USAGE_M) | (BIT(unit[k].bit) << DUMP_USAGE_S));
}

static void mark(uint32_t *bank, uint32_t at, uint32_t count)
{
	for (uint32_t j = 0; j < count; j++) bank[(at + j) & RING_MASK] = SENTINEL;
}

/* No GDMA channel is on its way through memory. */
static bool dma_idle(void)
{
	for (uint32_t c = 0; c < SOC_GDMA_PAIRS_PER_GROUP_MAX; c++) {
		if (!gdma_ll_rx_is_desc_fsm_idle(&GDMA, c) || !gdma_ll_tx_is_desc_fsm_idle(&GDMA, c)) return false;
	}
	return true;
}

/* The engine through units banks, from its word 0 on; seam[k]: the first sample in bank k. In IRAM: a cache miss moved t0
 * against the start by ~80 samples. */
IRAM_ATTR __attribute__((noinline)) static int span_run(uint32_t ctrl, uint32_t count, unsigned int units, uint64_t at_cycle, uint64_t *t0)
{
	uint32_t bits[UNITS], end[UNITS], saved, start, seen, n;
	const uint32_t limit = 20000U * SDR_CYCLES_PER_US;	/* longer than any span at 16 MS/s */
	int ret = 0;

	saved = DUMP_USAGE_READ();
	for (unsigned int k = 0; k < units; k++) {
		bits[k] = (saved & ~DUMP_USAGE_M) | (BIT(unit[k].bit) << DUMP_USAGE_S);
		end[k] = k + 1U < units ? unit[k].end : count + SPAN_LEAD;
	}
	while (sdr_cycles64() < at_cycle) {
	}
	REG_WRITE(DUMP_CTRL_REG, 0);
	REG_WRITE(DUMP_CONFIG_REG, DUMP_CONFIG_IQ);
	REG_WRITE(DUMP_CTRL_REG, ctrl);
	DUMP_USAGE_WRITE(bits[0]);
	*t0 = sdr_cycles64();
	REG_WRITE(DUMP_CTRL_REG, ctrl | DUMP_CTRL_RUN);
	start = sdr_cycles32();
	n = seen = write_index();
	for (unsigned int k = 0; k < units && ret == 0; k++) {
		while (n < end[k]) {
			const uint32_t w = write_index();

			n += (w - seen) & RING_MASK;
			seen = w;
			if (sdr_cycles32() - start > limit) {
				ret = -ETIMEDOUT;
				break;
			}
		}
		if (k + 1U < units) DUMP_USAGE_WRITE(bits[k + 1U]);
	}
	REG_WRITE(DUMP_CTRL_REG, 0);
	DUMP_USAGE_WRITE(saved);
	return ret;
}

/* The engine starts at word 0: the borrowed part of bank 3 rests on that (ROM data lies at its end), so it is seen in the
 * capture bank first. */
static int starts_at_zero(uint32_t ctrl)
{
	uint32_t *const bank = __esp_sdr_bank_start;
	const uint32_t saved = DUMP_USAGE_READ();
	uint32_t n = 0;

	mark(bank, 0, RING_WORDS);
	REG_WRITE(DUMP_CTRL_REG, 0);
	REG_WRITE(DUMP_CONFIG_REG, DUMP_CONFIG_IQ);
	REG_WRITE(DUMP_CTRL_REG, ctrl);
	select_bank(saved, 1);
	REG_WRITE(DUMP_CTRL_REG, ctrl | DUMP_CTRL_RUN);
	sdr_busy_wait_us(20);
	REG_WRITE(DUMP_CTRL_REG, 0);
	esp_sdr_dump_disarm(saved);
	while (n < RING_WORDS && bank[n] != SENTINEL) n++;
	if (n < 64U || n > 4096U) return -EIO;
	for (uint32_t j = n; j < RING_WORDS; j++) if (bank[j] != SENTINEL) return -EIO;
	return 0;
}

/* Samples from .. to of bank k into the buffer. */
static void take(unsigned int k, uint32_t from, uint32_t to)
{
	while (from < to) {
		const uint32_t w = from & RING_MASK, n = MIN(to - from, RING_WORDS - w);

		memcpy(g_out + from, unit[k].bank + w, n * sizeof(uint32_t));
		from += n;
	}
}

/* The change to bank k: the last bank's words end exactly where this one's begin. */
static int seam(unsigned int k, uint32_t *at)
{
	const uint32_t from = unit[k - 1U].end - SPAN_LEAD;
	uint32_t j = 0;

	while (j < SPAN_LEAD + SPAN_LATE && unit[k].bank[(from + j) & RING_MASK] == SENTINEL) j++;
	if (j == 0U || j == SPAN_LEAD + SPAN_LATE) return -EIO;
	if (unit[k - 1U].bank[(from + j) & RING_MASK] != SENTINEL || unit[k - 1U].bank[(from + j - 1U) & RING_MASK] == SENTINEL) return -EIO;
	*at = from + j;
	return 0;
}

int esp_sdr_rx_capture_span_at(enum esp_sdr_rate rate, size_t count, uint64_t at_cycle,
			       uint32_t max_wait_us, struct esp_sdr_rx_span *span)
{
	static bool checked;
	uint32_t ctrl = DUMP_CTRL_CIRCULAR, at[UNITS + 1] = {0};
	unsigned int units = 1, key;
	uint32_t *const top = unit[0].bank;
	int ret = 0;

	switch (rate) {
	case ESP_SDR_RATE_40MSPS: ctrl |= DUMP_CTRL_40MSPS; break;
	case ESP_SDR_RATE_16MSPS: ctrl |= DUMP_CTRL_16MSPS; break;
	case ESP_SDR_RATE_80MSPS: break;
	default: return -EINVAL;
	}
	if (count < ESP_SDR_SAMPLES_MIN || count > ESP_SDR_RX_SPAN_MAX) return -EINVAL;
	if (esp_cpu_get_sp() != NULL && ((uintptr_t)esp_cpu_get_sp() >> 16) - (ESP_SDR_BANK_SECOND_ADDR >> 16) < UNITS) return -EFAULT;	/* the caller's stack is in a bank */
	{
		const uint64_t now = sdr_cycles64();

		if (at_cycle > now && at_cycle - now > (uint64_t)max_wait_us * SDR_CYCLES_PER_US) return -EINVAL;
	}
	if (g_out == NULL) g_out = nomodem_big(ESP_SDR_RX_SPAN_MAX * sizeof(uint32_t));
	if (g_keep == NULL) g_keep = nomodem_big((TOP_WORDS + RING_WORDS) * sizeof(uint32_t));
	if (g_out == NULL || g_keep == NULL) return -ENOMEM;
	while (count > unit[units - 1U].end) units++;

	sdr_mutex_lock(&esp_sdr_lock);
	if (!esp_sdr_ready) {
		sdr_mutex_unlock(&esp_sdr_lock);
		return -EAGAIN;
	}
	if (!checked) {
		ret = starts_at_zero(ctrl);
		if (ret != 0) goto out;
		checked = true;
	}
	(void)esp_sdr_rx_gain_refresh();
	uint32_t *const keep_work = g_keep + TOP_WORDS;
	const bool work = units == UNITS;	/* bank 1 holds the scan's work memory */

	if (work) memcpy(keep_work, unit[2].bank, RING_WORDS * sizeof(uint32_t));
	for (unsigned int k = 1; k < units; k++) {
		mark(unit[k].bank, unit[k - 1U].end - SPAN_LEAD, SPAN_LEAD + SPAN_LATE);
		if (k + 1U < units) mark(unit[k].bank, unit[k].end - SPAN_LEAD, SPAN_LEAD + SPAN_LATE);
	}
	/* What NocSif cannot do meanwhile it does before: the watch stands still for no longer than it must. */
	while (at_cycle != 0U && sdr_cycles64() + (SPAN_SETUP_US + SPAN_DMA_US) * SDR_CYCLES_PER_US < at_cycle) {
	}
	/* The display and the SD card may be at it: their DMA ends within some ms. */
	const uint32_t t_wait = sdr_cycles32();

	for (;;) {
		esp_ipc_isr_stall_other_cpu();
		key = sdr_irq_mask();
		if (dma_idle()) break;
		sdr_irq_restore(key);
		esp_ipc_isr_release_other_cpu();
		if (sdr_cycles32() - t_wait > SPAN_DMA_US * SDR_CYCLES_PER_US ||
		    (at_cycle != 0U && sdr_cycles64() + SPAN_SETUP_US * SDR_CYCLES_PER_US > at_cycle)) {
			ret = -EBUSY;
			goto put_back;
		}
		sdr_busy_wait_us(50);
	}
	const uint32_t t_stall = sdr_cycles32();

	memcpy(g_keep, top, TOP_WORDS * sizeof(uint32_t));
	mark(top, 0, 64);
	if (units > 1U) mark(top, unit[0].end - SPAN_LEAD, SPAN_LEAD + SPAN_LATE);
	const uint32_t t_saved = sdr_cycles32();

	ret = span_run(ctrl, (uint32_t)count, units, at_cycle, &span->t0);
	const uint32_t t_ran = sdr_cycles32();

	at[units] = (uint32_t)count;
	if (ret == 0 && top[0] == SENTINEL) ret = -EIO;
	for (unsigned int k = 1; k < units && ret == 0; k++) ret = seam(k, &at[k]);
	if (ret == 0) take(0, 0, at[1]);
	memcpy(top, g_keep, TOP_WORDS * sizeof(uint32_t));
	const uint32_t t_end = sdr_cycles32();

	sdr_irq_restore(key);
	esp_ipc_isr_release_other_cpu();
	esp_sdr_span_times = (struct esp_sdr_span_times){
		.wait = sdr_cycles_to_us(t_stall - t_wait), .save = sdr_cycles_to_us(t_saved - t_stall),
		.run = sdr_cycles_to_us(t_ran - t_saved), .restore = sdr_cycles_to_us(t_end - t_ran),
	};
	if (ret == 0) {
		for (unsigned int k = 1; k < units; k++) take(k, at[k], at[k + 1U]);
		span->segs = 1;
		span->seg[0].words = g_out;
		span->seg[0].count = span->count = (uint32_t)count;
		span->late = 0;
		for (unsigned int k = 1; k < units; k++) span->late = MAX(span->late, at[k] - MIN(at[k], unit[k - 1U].end));
	}
put_back:
	if (work) memcpy(unit[2].bank, keep_work, RING_WORDS * sizeof(uint32_t));
out:
	sdr_mutex_unlock(&esp_sdr_lock);
	return ret;
}

/* ---- the stream: LTE mode's two banks by turns ---- */

/* Run c (samples c * RUN .. (c + 1) * RUN, both later by what the changes came late) lies in unit 1 + c % 2 at its sample numbers modulo the
 * ring. Before the engine comes into a bank, sentinels are laid where it will begin and where it should leave; when it has left they tell the
 * run's first word and its last.
 *
 * NoModem locks the interrupts from the start to the end. Here that would stop the watch: the system's clock ticks on this core. So
 * the time that fn leaves over belongs to the others, up to STREAM_LEAD_US before the next change is due, and a little of every run in
 * any case. A change may come late, by LATE samples: the engine goes on in its bank until then, and the next run is that much shorter. So what
 * counts is fn's time on the average, not the worst run's. The code lies in flash (internal RAM is every boot's): a flash write, which stops the
 * cache for up to 50 ms, needs a task on this core, so it can only begin in the others' time; the stream then ends with -EIO. What can wait
 * with its write does so (esp_sdr_streaming). */
enum { STREAM_LEAD_US = 20, STREAM_PRIO = 21 /* just below the timers' task, which has work of some us */ };
struct esp_sdr_stream_times esp_sdr_stream_times;
volatile bool esp_sdr_streaming;

/* mark() for many. at, count: divisible by 16. */
void esp_sdr_fill(uint32_t *p, const uint32_t four[4], uint32_t count);
static ESP_SDR_HOT void mark_many(uint32_t *bank, uint32_t at, uint32_t count)
{
	static const uint32_t sentinel[4] __attribute__((aligned(16))) = {SENTINEL, SENTINEL, SENTINEL, SENTINEL};
	for (at &= RING_MASK; count != 0U; at = 0) {
		const uint32_t n = MIN(count, RING_WORDS - at);

		esp_sdr_fill(bank + at, sentinel, n / 16U);
		count -= n;
	}
}

/* The code of a stream into the instruction cache, to stay there (or no longer): 16 KB for both cores, of which this takes less than half. */
extern const uint32_t _lte_hot_start[], _lte_hot_end[];
static void hold_code(bool hold)
{
	enum { LINE = 32 };
	const uint32_t from = (uint32_t)_lte_hot_start & ~(LINE - 1U), lines = ((uint32_t)_lte_hot_end - from + LINE - 1U) / LINE;

	if (!hold) {
		Cache_Unlock_ICache_Items(from, lines);
		return;
	}
	for (uint32_t a = from; a < from + lines * LINE; a += LINE) {
		const unsigned int key = sdr_irq_mask();

		(void)*(const volatile uint32_t *)a;	/* only what is in the cache can be held */
		Cache_Lock_ICache_Items(a, 1);
		sdr_irq_restore(key);
	}
}

ESP_SDR_HOT __attribute__((noinline)) static int stream_run(uint32_t ctrl, uint32_t per, uint64_t *t0, esp_sdr_rx_stream_fn_t fn, void *user)
{
	enum { RUN = ESP_SDR_RX_STREAM_RUN, LATE = ESP_SDR_RX_STREAM_LATE, LEAD = SPAN_LEAD };
	struct esp_sdr_stream_times *const s = &esp_sdr_stream_times;
	unsigned int key = sdr_irq_mask();
	uint32_t saved, start, seen, n, late = 0;

	_Static_assert(RUN + LATE + LEAD <= RING_WORDS && LATE + LEAD <= RUN, "the sentinels of a bank's two ends do not meet");
	mark_many(unit[1].bank, RING_WORDS - LEAD, LEAD);	/* the engine starts at word 0 */
	mark_many(unit[1].bank, RUN, LATE);
	mark_many(unit[2].bank, RUN - LEAD, LEAD + LATE);
	mark_many(unit[2].bank, 0, LATE);
	saved = DUMP_USAGE_READ();
	REG_WRITE(DUMP_CTRL_REG, 0);
	REG_WRITE(DUMP_CONFIG_REG, DUMP_CONFIG_IQ);
	REG_WRITE(DUMP_CTRL_REG, ctrl);
	select_bank(saved, 1);
	*t0 = sdr_cycles64();
	REG_WRITE(DUMP_CTRL_REG, ctrl | DUMP_CTRL_RUN);
	start = sdr_cycles32();
	n = seen = write_index();
	for (uint32_t c = 0;; c++) {
		uint32_t *const bank = unit[1U + c % 2U].bank;
		const uint32_t at = (c + 1U) * RUN, from = (at - RUN + late) & RING_MASK;
		uint32_t end = 0, moved = sdr_cycles32();
		int rc = 0;

		do {
			const uint32_t w = write_index();

			if (w != seen) moved = sdr_cycles32();
			else if (sdr_cycles32() - moved > RING_WORDS * per) rc = -ETIMEDOUT;
			n += (w - seen) & RING_MASK;
			seen = w;
		} while (rc == 0 && (int32_t)(n - at) < 0);
		select_bank(saved, 1U + (c + 1U) % 2U);
		if (rc == 0) {
			/* Its first word is where the last bank's words ended (c = 0: word 0) ... */
			if (bank[(from - 1U) & RING_MASK] != SENTINEL || bank[from] == SENTINEL) rc = -EIO;
			/* ... and its last one some words after the index that was read just before the change. */
			end = MIN(n - at, LATE);
			while (end > 0U && bank[(at + end - 1U) & RING_MASK] == SENTINEL) end--;
			while (end < LATE && bank[(at + end) & RING_MASK] != SENTINEL) end++;
			if (end == LATE) rc = -EIO;
		}
		s->runs = c + 1U;
		s->late = MAX(s->late, end);
		if (rc == 0) {
			const uint32_t count = RUN - late + end, first = MIN(count, RING_WORDS - from);
			const uint32_t due = start + (at + RUN) * per - STREAM_LEAD_US * SDR_CYCLES_PER_US, t = sdr_cycles32();
			const bool enough = fn(user, bank + from, first, bank, count - first);

			s->work += sdr_cycles32() - t;
			s->time += count * per;
			if (!enough) {
				/* This bank again, for the run after the next. */
				mark_many(bank, at + RUN - LEAD, LEAD + LATE);
				mark_many(bank, at, LATE);
				late = end;
				if ((int32_t)(due - sdr_cycles32()) <= 0) s->full++;
				do {
					const uint32_t t_away = sdr_cycles32();

					sdr_irq_restore(key);
					sdr_busy_wait_us(1);
					key = sdr_irq_mask();
					s->away = MAX(s->away, sdr_cycles32() - t_away);
				} while ((int32_t)(due - sdr_cycles32()) > 0);
				continue;
			}
		}
		REG_WRITE(DUMP_CTRL_REG, 0);
		esp_sdr_dump_disarm(saved);
		sdr_irq_restore(key);
		return rc;
	}
}

int esp_sdr_rx_stream(uint64_t *t0, esp_sdr_rx_stream_fn_t fn, void *user)
{
	const UBaseType_t prio = uxTaskPriorityGet(NULL);
	int ret;

	if (esp_cpu_get_sp() != NULL && ((uintptr_t)esp_cpu_get_sp() >> 16) - (ESP_SDR_BANK_SECOND_ADDR >> 16) < UNITS) return -EFAULT;
	if (g_keep == NULL) g_keep = nomodem_big((TOP_WORDS + RING_WORDS) * sizeof(uint32_t));
	if (g_keep == NULL) return -ENOMEM;
	sdr_mutex_lock(&esp_sdr_lock);
	if (!esp_sdr_ready) {
		sdr_mutex_unlock(&esp_sdr_lock);
		return -EAGAIN;
	}
	(void)esp_sdr_rx_gain_refresh();
	esp_sdr_stream_times = (struct esp_sdr_stream_times){0};
	memcpy(g_keep + TOP_WORDS, unit[2].bank, RING_WORDS * sizeof(uint32_t));	/* the scan's work memory */
	esp_sdr_streaming = true;
	vTaskPrioritySet(NULL, STREAM_PRIO);
	hold_code(true);
	ret = stream_run(DUMP_CTRL_CIRCULAR | DUMP_CTRL_16MSPS, 15U, t0, fn, user);
	hold_code(false);
	vTaskPrioritySet(NULL, prio);
	esp_sdr_streaming = false;
	memcpy(unit[2].bank, g_keep + TOP_WORDS, RING_WORDS * sizeof(uint32_t));
	sdr_mutex_unlock(&esp_sdr_lock);
	return ret;
}

void esp_sdr_rx_span_copy(const struct esp_sdr_rx_span *span, size_t from, size_t count,
			  uint32_t *out)
{
	for (unsigned int s = 0; s < span->segs && count != 0U; s++) {
		size_t n = span->seg[s].count;

		if (from >= n) {
			from -= n;
			continue;
		}
		n = MIN(n - from, count);
		memcpy(out, span->seg[s].words + from, n * sizeof(uint32_t));
		out += n;
		count -= n;
		from = 0;
	}
}
