/*
 * NocSif audio output — drives the MAX98357A I2S speaker (M11 watch-core, slice E1·1).
 *
 * The T-Watch Ultra has a MAX98357A mono Class-D amp on I2S (BCLK=GPIO9, WCLK/LRCK=GPIO10,
 * DOUT=GPIO11), powered from the AXP2101 BLDO2 rail. This module owns an I2S TX channel in
 * standard mode and plays short synthesized tones and named cues. Since the DRV2605 haptic driver
 * is dead on this unit, audio doubles as the alert channel — a chime stands in for the buzz.
 *
 * THREADING (same pattern as wifi.c / imu.c): a worker task owns every blocking action — the I2S
 * writes and the amp rail. Callers only post a tone/cue to its queue, so nothing blocks the LVGL
 * task. Bring-up is lazy (the I2S channel opens on first use) and the amp rail powers up only for
 * the duration of a sound, so boot stays fast and idle current stays low.
 *
 * The mic (PDM RX, slice E1·2) uses a separate I2S port and rail, so it composes freely with this.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Named sound cues. Each expands to one or more back-to-back tone segments played with the amp rail
 * up for the whole cue (so a multi-tone chime is one clean power cycle). Cues are gated by the mute
 * flag (nocsif_audio_set_muted), as is nocsif_audio_tone; only nocsif_audio_test_tone ignores it. */
typedef enum {
    NOCSIF_AUDIO_BOOT = 0,   /* rising two-tone chime heard right after boot        */
    NOCSIF_AUDIO_WAKE,       /* short high blip when the panel wakes                */
    NOCSIF_AUDIO_SLEEP,      /* short falling blip when the panel sleeps            */
    NOCSIF_AUDIO_TICK,       /* brief tick for a toggled setting                    */
    NOCSIF_AUDIO_ALERT,      /* attention cue for notifications/alarms/self-tests   */
    NOCSIF_AUDIO_USB,        /* short two-tone cue for a USB power connect          */
} nocsif_audio_cue_t;

/* Creates the audio worker task and its command queue, and loads the persisted mute setting.
 * Doesn't touch I2S or the amp rail yet (both open lazily on first play). Idempotent; safe to call
 * before the UI exists. */
esp_err_t nocsif_audio_init(void);

/* True once the worker task exists, so a status display can report "n/a" if audio never came up. */
bool nocsif_audio_available(void);

/* Self-test hook: true once the worker has confirmed its own task stack lives in PSRAM. Only used
 * behind the compile-time NOCSIF_PSRAM_STACK_SELFTEST flag. */
bool nocsif_audio_stack_is_psram(void);

/* Claims the I2S TX DMA descriptors from the pristine boot memory pool before it fragments, so a
 * boot chime can still play later. Call once from app_main, after nocsif_ble_boot_reserve() and
 * before nocsif_ui_init(). Skipped by safe-mode boots. Returns ESP_OK if the channel got its DMA. */
esp_err_t nocsif_audio_boot_reserve(void);

/* True only once the I2S TX channel has actually claimed DMA (via the boot reserve or a later lazy
 * open). Gate a UI sound toggle on this rather than nocsif_audio_available(), which is true even if
 * I2S never came up. */
bool nocsif_audio_tx_ready(void);

/* I2S feed telemetry (loudness pass): how often the TX DMA ring ran dry this session (the worker was
 * away longer than the ring's 60 ms — a starved task or a long /sd wait — so auto_clear played silence:
 * an audible dropout), and the longest inter-write gap of the LAST play in ms. A play that sounded wrong
 * with 0 dry runs is an analogue problem (level / rail), not a feed problem. Cached; any task. */
void nocsif_audio_feed_stats(uint32_t *dry_total, uint32_t *worst_gap_ms_last);

/* Queue a single synthesized tone: sine at freq_hz for ms milliseconds at volume_pct (0..100).
 * Non-blocking (played on the worker). volume_pct is relative: it is SCALED by the master volume
 * (like a cue) and GATED by the master Sounds switch (mute), so every feature tone — alert chimes, NFC
 * read tones, Probe / Signal Hunt beeps, the tuner reference — follows System > Sound / the Control
 * Center slider. Duration is clamped to a sane ceiling; a zero freq/ms/volume is dropped. */
void nocsif_audio_tone(uint32_t freq_hz, uint32_t ms, uint8_t volume_pct);
/* The same tone IGNORING the mute and the master volume (plays at exactly volume_pct) — the on-demand
 * hardware test only (Diagnostics "Test tone", the bridge `tone` tool, compile-gated self-tests).
 * Nothing user-facing should call this. */
void nocsif_audio_test_tone(uint32_t freq_hz, uint32_t ms, uint8_t volume_pct);

/* Queues a named cue. Non-blocking; a no-op while muted. */
void nocsif_audio_cue(nocsif_audio_cue_t cue);

/* Mute/unmute the cue layer AND nocsif_audio_tone (persists to the "sound_en" NVS setting) — the
 * user's master Sounds switch. Does not affect an already-queued sound, file playback (Audio Player /
 * voice memos: media you start yourself) or the nocsif_audio_test_tone hardware test. */
void nocsif_audio_set_muted(bool muted);

/* Current mute state, read from a cached flag. */
bool nocsif_audio_muted(void);

/* ---- master speaker volume (E1·2) ----------------------------------------- *
 * A 0..255 scalar applied to CUES, nocsif_audio_tone (alert chimes, tool tones) and voice-memo
 * playback (NOT to nocsif_audio_test_tone, the hardware test, which plays at its requested level). Persisted to the "spk_vol" setting.
 * This is the watch's own speaker level; the Control-Center media slider is a SEPARATE, phone-facing
 * control. Default is full (no change to the shipped cue loudness). */
void    nocsif_audio_set_volume(uint8_t vol_0_255);
uint8_t nocsif_audio_volume(void);

/* ---- boot / USB-plug sound toggles (E1·2) --------------------------------- *
 * Independent on/off flags (persisted, default on) that sit under the master mute — a cue only
 * plays when unmuted AND its own flag is on. Use these gated helpers rather than calling
 * nocsif_audio_cue directly for the boot/USB/shake events. */
void nocsif_audio_set_boot_sound(bool on);
bool nocsif_audio_boot_sound(void);
void nocsif_audio_set_usb_sound(bool on);
bool nocsif_audio_usb_sound(void);
void nocsif_audio_set_shake_sound(bool on);   /* gates the shake wake/sleep blips */
bool nocsif_audio_shake_sound(void);

/* Plays the boot chime if unmuted and boot-sound is on. Called once at boot from main.c. */
void nocsif_audio_boot_cue(void);

/* Plays the USB-connect cue if unmuted and USB-sound is on. Called on a VBUS rising edge from
 * buttons.c. Non-blocking; safe to call from any task. */
void nocsif_audio_usb_cue(void);

/* Plays a shake wake/sleep blip if unmuted and shake-sound is on. Called from the shake gesture
 * handler in ui.c. */
void nocsif_audio_shake_cue(nocsif_audio_cue_t cue);

/* ---- file playback (Phase B: Carts; also voice memos) ---------------------- *
 * Play ANY PCM WAV (8/16/24/32-bit integer or 32-bit float, mono or stereo (downmixed), 8–48 kHz) or an
 * MP3 (minimp3; MPEG-1/2 layer III, any bitrate incl. VBR, mono/stereo; ID3 tags skipped) from /sd
 * through the amp — by extension (.mp3 = MP3, anything else = WAV). The I2S clock is reconfigured per file
 * (tones/cues restore their own 16 kHz). STREAMED from the card in 16 KB blocks under short /sd locks: no
 * whole-file buffer, any length. Scaled by the master volume; `makeup_x100` is an extra gain in percent through the
 * peak limiter (100 = unity for published/normalised tones; voice memos use 300 — they leave mic.c
 * leveled with their loud syllables near -16 dBFS, and the limiter rides the top of each one). Non-blocking:
 * the path is copied and the worker plays it. A request while another file is playing STOPS that one and
 * plays this (tap-to-switch). Path length is bounded. */
void nocsif_audio_play_file(const char *path, uint16_t makeup_x100);

/* Voice-memo convenience: nocsif_audio_play_file(path, 300) — the memo make-up gain (loudness pass). */
void nocsif_audio_play_wav(const char *path);

/* Stops whatever file is playing; a no-op if idle. Non-blocking — the worker finishes within one
 * chunk. */
void nocsif_audio_stop(void);

/* True while a file is playing, so the UI can show a "playing…" state. Cached. */
bool nocsif_audio_playing(void);

/* Copies the path of the currently-playing file into out ("" when idle); also returns
 * nocsif_audio_playing(). Copy is spinlock-guarded, so safe to call from the LVGL task (used for
 * the Carts "now playing" line). */
bool nocsif_audio_playing_path(char *out, size_t out_len);

#ifdef __cplusplus
}
#endif
