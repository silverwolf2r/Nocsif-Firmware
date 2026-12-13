/*
 * NocSif — DRV2605L haptic driver (M11 watch-core, slice A2).
 *
 * TI DRV2605L on I2C 0x5A drives the ERM vibration motor — the watch's on-wrist touch feedback and
 * (alongside the speaker) an alerting channel. Its enable pin is XL9555 IO6 (the authoritative LilyGo
 * T-Watch Ultra map, docs/HARDWARE.md), asserted HIGH at boot by main.c (nocsif_xl9555_haptic_enable).
 * It does NOT depend on the IMU. Init checks the chip answers; its register config is LAZY — done on
 * the first play — and play is mutex-protected so any task can request a buzz.
 *
 * ⚠ A DRV2605 that does not answer is not necessarily dead: the chip can get into a state where it
 * stops acknowledging on I2C, and only a real power cycle of the always-on 3.3 V rail clears it (no
 * reset of the SoC does). See haptic.c and nocsif_haptic_boot_recover().
 *
 * This module mirrors audio.c (the speaker-cue sibling): an NVS-backed master enable ("haptic_en",
 * default on) gates the feedback plays, while a raw test path (nocsif_haptic_test) bypasses the gate
 * so the Diagnostics screen can verify the motor regardless of the setting.
 *
 * THREADING: nocsif_haptic_play() takes a short mutex and issues a few I2C register writes, then
 * returns — the DRV2605 plays the effect autonomously. Safe to call from the LVGL task, a button
 * task, etc. A contended/failed play is silently skipped (haptics are non-critical feedback). If the
 * chip does not answer at init — or stops answering later (two failed plays in a row, logged once as
 * an error) — "absent" is latched and every later call is a cheap no-op until the next boot.
 */
#pragma once

#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* DRV2605 ROM effect ids (ERM waveform library 1) — a few useful ones. Full list: TI DRV2605L
 * datasheet, "Waveform Library Effects List". Any raw 1..123 id also works. */
#define NOCSIF_HAPTIC_CLICK    1    /* Strong Click 100% — crisp, short (a UI tick / wake)      */
#define NOCSIF_HAPTIC_DOUBLE   10   /* Double Click 100% — two taps (sleep)                     */
#define NOCSIF_HAPTIC_TICK     24   /* Sharp Tick 1 100% — very light (button press / toggle)   */
#define NOCSIF_HAPTIC_ALERT    15   /* 750 ms Alert 100% — long + obvious (test / notification) */

/* Set up the haptic driver: create the lock, register the DRV2605 on the shared I2C bus, check it
 * answers (address probe + STATUS read) and read the persisted "haptic_en" master enable. The chip's
 * register init is deferred to the first play (the enable line is already HIGH from boot). Idempotent.
 * Requires nocsif_i2c_init() and nocsif_settings_init(). */
esp_err_t nocsif_haptic_init(void);

/* Boot-time recovery for a DRV2605 that did not answer at init. Call once, right after
 * nocsif_haptic_init(), early in boot (before the radios and the UI). If the chip is silent, `allow`
 * is true, and no restart has been spent on this episode yet, it asks the PMU for ONE rail restart
 * (nocsif_power_pmu_restart) — the watch power-cycles and boots again, and this does not return.
 * The one shot is tracked in NVS ("hap_por"), written before the restart and cleared the next time the
 * chip answers, so a chip that is really gone costs exactly one extra power cycle, never a boot loop.
 * Skipped while an OTA image is still pending confirmation (the reboot would read as a failed update).
 * Pass allow = false in safe mode / a charge-first boot. Needs nocsif_power_init(). */
void nocsif_haptic_boot_recover(bool allow);

/* True once nocsif_haptic_init() has registered the device (so a status row can show "n/a" if the
 * driver never came up). Does not imply the chip answered — see nocsif_haptic_ready(). */
bool nocsif_haptic_available(void);

/* Play a DRV2605 ROM effect (a NOCSIF_HAPTIC_* id or a raw 1..123), gated by the master enable. The
 * chip plays it autonomously, so this returns immediately. No-op (no error) when haptics are disabled,
 * the driver isn't ready, or the chip is absent. Safe from any task. This is the UI-feedback path. */
void nocsif_haptic_play(uint8_t effect);

/* Play an effect IGNORING the master-enable gate — the on-demand hardware test (Diagnostics "Test
 * buzz"), the haptic analogue of nocsif_audio_tone. Still a no-op if the chip is absent. Any task. */
void nocsif_haptic_test(uint8_t effect);

/* True once the DRV2605 has been probed + configured (a play has succeeded). Cache-only; any task. */
bool nocsif_haptic_ready(void);

/* ---- master enable (persisted "haptic_en", default on; mirrors nocsif_audio_set_muted) --------- *
 * The user-facing Haptics on/off switch. set persists immediately to NVS. Cached — the getter touches
 * no flash and is safe on the LVGL task. Disabling silences nocsif_haptic_play (not _test). */
void nocsif_haptic_set_enabled(bool on);
bool nocsif_haptic_enabled(void);

#ifdef __cplusplus
}
#endif
