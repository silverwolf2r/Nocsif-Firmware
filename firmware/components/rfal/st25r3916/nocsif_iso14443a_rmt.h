/*
 * NocSif — ISO14443-3A listener load-modulation waveform on the ESP32-S3 RMT peripheral.
 *
 * Faithful port of the Flipper Zero transparent-mode card reply (same ST25R3916 frontend):
 *   flipper: digital_signal.c + presets/nfc/iso14443_3a_signal.c  (STM32 timer+DMA edge list)
 *   here:    the identical (level,duration) edge list, generated on the S3's RMT peripheral.
 *
 * The chip is put in TRANSPARENT_MODE (rfal_rfst25r3916.cpp) so the MCU drives the load
 * modulation directly on the SPI MOSI pad; this module plays the subcarrier burst pattern
 * (fc/16 = 847.5 kHz, 128 carrier cycles per bit) for a data+parity frame onto that pad,
 * then hands the pad back to the SPI peripheral.
 *
 * Bit cell (one ISO14443A bit = 128/fc = 9.44 us):
 *   '1' : subcarrier burst in the first half,  quiet (low) in the second
 *   '0' : quiet (low) in the first half, subcarrier burst in the second
 * Frame = SOF('1') + for each byte { 8 data bits LSB-first, 1 parity bit }.
 */
#pragma once

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Create the RMT TX channel + copy encoder and build the waveform constants, then hand the
 * MOSI pad back to the SPI peripheral (the channel exists but does not drive the pad until a
 * tx). Call once at Classic-emu session start, on the ST25R3916 MOSI GPIO. Returns false on
 * any allocation/clock failure (caller then falls back to the FIFO reply). Idempotent. */
bool nocsif_iso14443a_rmt_init(int mosi_gpio, int sck_gpio);

/* After an emu session, where internal RAM is short: gives the frame's 3.6 KB back until the next init(). */
void nocsif_iso14443a_rmt_rest(void);

/* Release the channel/encoder. Safe if never inited. The MOSI pad's output is off afterwards: only when the bus is not used any more. */
void nocsif_iso14443a_rmt_deinit(void);

/* True once init() has succeeded and a tx can be played. */
bool nocsif_iso14443a_rmt_ready(void);

/* Play one load-modulated frame. `data` = nbytes payload bytes (already encrypted for the
 * encrypted replies), `parity` = one parity bit (0/1) per byte, sent after that byte. Reroutes
 * the MOSI pad to the RMT output, transmits the SOF+bytes waveform, blocks until it has clocked
 * out (idle-low tail), then restores the pad to the SPI MOSI signal. The chip must already be in
 * transparent mode. Returns false if not ready or the frame does not fit the channel memory.
 * Convenience wrapper = prepare()+fire()+finish(); the FDT-critical path uses the split calls. */
bool nocsif_iso14443a_rmt_tx(const uint8_t *data, const uint8_t *parity, size_t nbytes);

/* --- Split FDT-critical path (Flipper-faithful: do the slow work BEFORE the frame-delay grid, so
 * the only thing left at the grid edge is a deterministic fire). --------------------------------
 *
 * prepare(): build the frame, load it into the RMT channel memory, hand the MOSI pad to the RMT
 *   output and release SCK, and arm the channel. Everything slow/jittery happens here. Call this
 *   BEFORE the FDT busy-wait gate (the chip must already be in transparent mode, i.e. after the
 *   TRANSPARENT_MODE command). Returns false if not ready or the frame overflows the channel
 *   memory (caller then skips fire/finish and the pad stays on SPI). */
bool nocsif_iso14443a_rmt_prepare(const uint8_t *data, const uint8_t *parity, size_t nbytes);

/* prebuild(): build + arm the waveform ONLY — no MOSI pad hand-off, no transparent-mode assumption. For
 *   arming a reply ahead of its FDT window while the chip is still on SPI (the READ reply, pre-built
 *   during the {at}'s follow-RX idle). Fire it later: enter transparent mode, call arm_pad(), gate,
 *   then fire()/finish(). Returns false if the build fails. */
bool nocsif_iso14443a_rmt_prebuild(const uint8_t *data, const uint8_t *parity, size_t nbytes);

/* arm_pad(): hand MOSI to the RMT output + release SCK for an already-armed (prebuilt) frame. Call at
 *   fire time, after entering transparent mode, in place of prepare()'s build step. Returns false if no
 *   frame is armed (prebuild failed) so the caller skips fire/finish. */
bool nocsif_iso14443a_rmt_arm_pad(void);

/* fire(): start the armed waveform. When the bare-metal path is active this is two register writes
 *   (conf_update + tx_start) with sub-microsecond, jitter-free latency — the point of the split;
 *   otherwise it falls back to the IDF rmt_transmit dispatch. Call AT the FDT grid edge. Returns
 *   false if prepare() did not arm. */
bool nocsif_iso14443a_rmt_fire(void);

/* finish(): block until the waveform has clocked out (idle-low tail), restore SCK to the SPI clock
 *   and hand the MOSI pad back to SPI3. Always call after prepare(), even if fire() returned false. */
void nocsif_iso14443a_rmt_finish(void);

/* True once init() derived a usable TX channel with the whole frame resident in channel memory, so
 * the deterministic bare-metal fire is possible (else fire() uses the IDF rmt_transmit fallback). */
bool nocsif_iso14443a_rmt_baremetal_available(void);

/* Runtime A/B (bench `atfire`): enable/disable the bare-metal deterministic fire. When disabled (or
 * unavailable) fire() uses the IDF rmt_transmit path. Default enabled. Returns the effective state
 * (available && enabled). */
void nocsif_iso14443a_rmt_set_baremetal(bool enable);
bool nocsif_iso14443a_rmt_get_baremetal(void);

/* Long-frame (encrypted READ reply, > channel memory) transmit path. When true (DEFAULT) a frame too
 * big for the one-shot uses the IDF ISR-driven rmt_transmit — its threshold ISR refills each drained
 * half at interrupt priority, immune to the task preemption that corrupts the hand-rolled busy-poll
 * stream on the loaded firmware. When false, uses the hand-rolled bare-metal stream (bench/door A/B).
 * The {at} one-shot bare-metal fire is unaffected. */
void nocsif_iso14443a_rmt_set_stream_transmit(bool prefer_transmit);
bool nocsif_iso14443a_rmt_get_stream_transmit(void);

/* Diagnostics: the fire path the LAST armed frame used (0 none, 1 one-shot bare-metal, 2 bare-metal
 * stream, 3 rmt_transmit) and its symbol count — for correlating a corrupt reply with a path. */
int      nocsif_iso14443a_rmt_last_fire_path(void);
uint32_t nocsif_iso14443a_rmt_last_nsym(void);

/* Bench diagnostic (bridge `attime`): split the reader-independent {at} transport cost into the
 * waveform build (`build_us`) and the RMTMEM symbol load (`load_us`), plus the symbol count
 * (`nsym_out`), using synthetic data — no reader needed. Writes 0s if the RMT path isn't up. MIN over
 * a few iterations (preemption only inflates). Idle-only: shares the static build buffers with a live
 * {at}, so run with no reader near the watch. Any out-pointer may be NULL. us assumes 240 MHz. */
void nocsif_iso14443a_rmt_profile(const uint8_t *data, const uint8_t *parity, size_t nbytes,
                                  uint32_t *build_us, uint32_t *load_us, uint32_t *nsym_out);

#ifdef __cplusplus
}
#endif
