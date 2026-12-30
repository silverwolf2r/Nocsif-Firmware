/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Based on ESPARGOS esp-sdr (github.com/ESPARGOS/esp-sdr), via the esp-sdr-zephyr port; rewritten and extended here. */

/* ESP-SDR receive: gain, low-pass, burst and decimated capture of raw baseband I/Q (undocumented debug path). */

#ifndef ESP_SDR_ESP_SDR_RX_H_
#define ESP_SDR_ESP_SDR_RX_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <esp_sdr/esp_sdr.h>

/** Gain index that selects the hardware AGC. */
#define ESP_SDR_RX_GAIN_AUTO (-1)

/** Low-pass filter code that restores the PHY-calibrated setting. */
#define ESP_SDR_RX_LPF_AUTO (-1)
/** Largest raw low-pass filter capacitor code (six bits). */
#define ESP_SDR_RX_LPF_MAX 63

/** Result of one burst capture. */
struct esp_sdr_rx_burst {
	/** Raw words, Q in bits 9:0 and I in bits 19:10 (signed). Valid until the next capture. */
	uint32_t *words;
	/** Number of complex samples. */
	size_t count;
};

/** Hardware AGC (ESP_SDR_RX_GAIN_AUTO) or a fixed gain table index (not dB). 0, -EINVAL, -EAGAIN. */
int esp_sdr_rx_set_gain(int index);

/** Raw low-pass capacitor code 0 (widest) to ESP_SDR_RX_LPF_MAX, or ESP_SDR_RX_LPF_AUTO. 0 or -EINVAL. */
int esp_sdr_rx_set_lpf(int code);

/** @return Start of the burst words (the last capture's, until the next capture). */
uint32_t *esp_sdr_rx_burst_words(void);

/** Capture when the cycle counter reaches @p at_cycle, interrupts locked while waiting (<= @p max_wait_us) and
 * capturing; @p t0_out: cycle count just before the trigger (may be NULL). */
int esp_sdr_rx_capture_at(enum esp_sdr_rate rate, size_t count, struct esp_sdr_rx_burst *burst,
			  uint64_t at_cycle, uint32_t max_wait_us, uint64_t *t0_out);

/** The most samples a span capture takes (three banks' worth). */
#define ESP_SDR_RX_SPAN_MAX 45000U

/** One gapless capture longer than a bank: runs of raw words in time order (one, but for a caller's own). */
struct esp_sdr_rx_span {
	struct {
		const uint32_t *words;
		uint32_t count;
	} seg[2];
	unsigned int segs;
	/** Samples in all runs. */
	uint32_t count;
	/** Cycle count just before the engine started (the first sample, to a few samples). */
	uint64_t t0;
	/** The latest bank change, in samples after its nominal point (diagnosis). */
	uint32_t late;
};

/** Capture @p count gapless samples; the words lie in PSRAM until the next span capture. The whole chip stands still for some 10 ms
 * around it (esp_sdr_rx_span.c): @p at_cycle must be at least ESP_SDR_RX_SPAN_LEAD_US ahead (0: at once), at most @p max_wait_us.
 * 0, -EINVAL, -EAGAIN, -ENOMEM, -ENOSPC, -EBUSY (DMA in the borrowed memory), -ETIMEDOUT, -EIO (not gapless). */
#define ESP_SDR_RX_SPAN_LEAD_US 14000U
int esp_sdr_rx_capture_span_at(enum esp_sdr_rate rate, size_t count, uint64_t at_cycle,
			       uint32_t max_wait_us, struct esp_sdr_rx_span *span);
extern struct esp_sdr_span_times { uint32_t wait, save, run, restore; } esp_sdr_span_times;

/** For what runs in a stream, @p fn and all that it calls: linker.lf puts it together, and it stays in the instruction cache as long as a stream runs.
 * Without that, what the other core draws on the screen drives it out, and each time it comes back from the flash. */
#ifdef ESP_PLATFORM
#define ESP_SDR_HOT __attribute__((section(".lte_hot.text")))
#else
#define ESP_SDR_HOT
#endif

/** A capture at 16 MS/s without holes and without end, read while it runs: the engine changes between LTE mode's two banks every
 * ESP_SDR_RX_STREAM_RUN samples (512 us), and after each change @p fn gets what it wrote into the bank it left: @p count words, then
 * @p more_count words (the bank's end and beginning), in time order; sample 0 is the first word of the first call. true from @p fn:
 * enough. @p fn runs with interrupts locked; what it leaves of the 512 us belongs to interrupts and the timers' task, no other task of this
 * core runs meanwhile. A change may come late: @p fn then gets up to ESP_SDR_RX_STREAM_LATE words more, and the next time that many
 * fewer. So @p fn may need longer now and then, but not on the average. Later than that loses some: -EIO. The scans' work memory (scan_work[]) lies in one of
 * the banks: it is put away meanwhile, and @p fn must not touch it. @p t0: the cycle count just before the engine started.
 * 0, -EAGAIN, -ENOMEM, -EFAULT (the stack is in a bank), -EIO, -ETIMEDOUT (the engine stands still). */
#define ESP_SDR_RX_STREAM_RUN 8192U
#define ESP_SDR_RX_STREAM_LATE 7168U	/* 448 us: more than the write of one flash page takes */
typedef bool (*esp_sdr_rx_stream_fn_t)(void *user, const uint32_t *words, uint32_t count, const uint32_t *more, uint32_t more_count);
int esp_sdr_rx_stream(uint64_t *t0, esp_sdr_rx_stream_fn_t fn, void *user);
/** The last one: runs, the latest change in samples, runs that left no time to the others, the longest that the others took at once (cycles);
 * the cycles that fn took, and those that there were. */
extern struct esp_sdr_stream_times { uint32_t runs, late, full, away; uint64_t work, time; } esp_sdr_stream_times;
/** One runs: a flash write would break it. */
extern volatile bool esp_sdr_streaming;

/** Copy @p count words of @p span from sample @p from into @p out (fewer when the span ends). */
void esp_sdr_rx_span_copy(const struct esp_sdr_rx_span *span, size_t from, size_t count,
			  uint32_t *out);

/** @return Capture sample rate in Hz, or 0 for an unknown rate. */
uint32_t esp_sdr_rx_rate_hz(enum esp_sdr_rate rate);

/* Receive words carry Q in the low field (checked against a known carrier); transmit words the other way round. */

/** @return In-phase component of a raw receive word, -512 to 511. */
static inline int16_t esp_sdr_rx_i(uint32_t word)
{
	return (int16_t)((int32_t)(word << 12) >> 22);
}

/** @return Quadrature component of a raw receive word, -512 to 511. */
static inline int16_t esp_sdr_rx_q(uint32_t word)
{
	return (int16_t)((int32_t)(word << 22) >> 22);
}

#endif /* ESP_SDR_ESP_SDR_RX_H_ */
