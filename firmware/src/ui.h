/*
 * LVGL v9 UI layer (M3).
 *
 * Brings up espressif/esp_lvgl_port on top of the CO5300 esp_lcd panel and
 * the CST9217 touch controller, then shows a minimal demo — a button plus a
 * label tracking live touch coordinates — to prove the display and input
 * stack end-to-end.
 *
 * Preconditions (call order in main): nocsif_display_init() and
 * nocsif_touch_init() must both have already succeeded — this binds LVGL to
 * the display panel/IO handles and makes the LVGL input device the sole
 * reader of the CST9217 (there must be no other touch-polling task, or
 * reports will race).
 */
#pragma once

#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Initializes esp_lvgl_port (tick/task/mutex), registers the CO5300 display and a pointer input device fed by nocsif_touch_read, and builds the menu-first shell. Safe to call more than once. Returns ESP_OK once the UI is running on the LVGL port task. */
esp_err_t nocsif_ui_init(void);

/* Brings the shell to a screen by its stable app id (e.g. "wifi",
 * "usb", "system"). The single launch-by-id entry point, so later bindings
 * — the FN side-button, peek-screen planets, gestures — can target any
 * app; menu rows already resolve through it too. A disabled stub or
 * unknown id is a logged no-op. Must run on the LVGL task, holding the
 * port lock — today it's only called from LVGL row callbacks. */
void nocsif_app_launch(const char *id);

/* ---- physical-button actions (UI-shell P4.4) ---- *
 * Called from the button worker task (buttons.c) when it decodes an
 * event. Each of these marshals the work onto the LVGL task
 * (lvgl_port_lock plus lv_async_call) and returns immediately — buttons.c
 * must never touch LVGL widgets directly, since LVGL is single-threaded
 * behind esp_lvgl_port. Safe to call before the UI is up; they no-op
 * until nocsif_ui_init completes. Named by the button event; the handler
 * in ui.c maps each to an action.
 *   pwr_short : dismisses the power menu, wakes if asleep, pops to Home
 *               in a submenu, or turns the screen off at Home
 *   pwr_long  : opens the power menu (Power off / Restart)
 *   pwr_double: launches the bound PWR double-press shortcut (from
 *               settings; a no-op if unbound)
 *   fn_short  : goes back one screen (a user-requested FN mapping, 2026-08-10)
 *   fn_double : launches the FN shortcut app (from settings; default "wifi") */
void nocsif_ui_btn_pwr_short(void);
void nocsif_ui_btn_pwr_long(void);
void nocsif_ui_btn_pwr_double(void);
void nocsif_ui_btn_fn_short(void);
void nocsif_ui_btn_fn_double(void);

/* Do Not Disturb or Movie mode is on (the Control Center moon / Life row, or Movie mode). Modules that
 * make sounds outside the UI (the boot chime, the USB-plug chime) skip them while this is true. Two
 * cached bools — no NVS, no LVGL; safe from any task. False until the UI has loaded its settings. */
bool nocsif_ui_quiet(void);

/* Bench hook for the bridge `test` command: post a sample Alert-Center alert of `kind` (an alert_kind_t
 * index: 1 Phone, 4 Battery, 5 Weather, 6 Signal, 7 Wi-Fi, 8 Tracker, 13 Cell, ...) through the real
 * notify path, or with ring=true start the alarm ring (kind 3 = the timer ring). Marshalled onto the
 * LVGL task; false if the UI is not up. The result is logged ("alert <type>: ..." / "ring <type>: ..."). */
bool nocsif_ui_test_alert(int kind, bool ring);

/* ---- boot splash bring-up log (UI-shell P5) ---------------------------------- *
 * The boot splash reveals an honest bring-up log; two of its lines (storage, usb) reflect results
 * that aren't known when nocsif_ui_init returns. app_main calls these AFTER init, once each result
 * is in, to resolve those lines. Off the LVGL task (they only publish a small buffer + flag the
 * reveal timer polls). Safe to call even if the UI never came up or the splash already finished
 * (no-op). `detail` is a short honest token, e.g. "ready" / "no card" (storage) or "detached" (usb);
 * pass NULL to let storage fall back to ok?"ready":"no card". */
void nocsif_ui_boot_report_storage(bool ok, const char *detail);
void nocsif_ui_boot_report_usb(const char *label);

/* ---- section 4.15 desktop bridge: one complete frame of the
 * active screen ---- * Fills `out` (RGB565, little-endian; *w x *h is
 * the panel's own 410x502, 411,640 bytes) by forcing a full repaint
 * through the mirror's flush tap. Runs on the caller's task, under the
 * LVGL port lock, roughly 30-60ms; safe from any task once the UI is
 * up. Returns false if the UI isn't ready, `out` is too small, or the
 * lock can't be taken within 500ms. */
#include <stddef.h>
#include <stdint.h>
#define NOCSIF_UI_MIRROR_W 410
#define NOCSIF_UI_MIRROR_H 502
bool nocsif_ui_screenshot(uint8_t *out, size_t out_len, int *w, int *h);

/* ---- §4.15 live view over USB — poll the changed part of the mirror ------------------------------ *
 * Copies the rectangle of the mirror buffer that changed since the previous poll (union of every
 * flushed region, RGB565-LE rows of `*w` pixels, `*h` rows) into `out`, resets the dirty box, bumps
 * *seq, and re-arms the flush tap for ~2 s (so polling keeps it alive at zero cost when idle). `full`
 * (or a tap that had lapsed) forces a complete repaint and returns the whole frame. `scale` 1 = the
 * panel's pixels (*x/*y/*w/*h in panel coordinates); 2 = every other pixel and row (coordinates
 * halved) for a slower link. `*delta` in = the viewer keeps every rectangle it receives and wants
 * XOR-against-last-sent deltas (far fewer bytes when a large area is redrawn but few pixels change);
 * out = whether THIS rectangle is such a delta (a full frame, a half-res frame, or the first frame
 * after a resync is always plain). Returns 1 with a rectangle written, 0 when nothing changed (no
 * bytes written), or -1 when the UI is busy / not ready (the caller must NOT treat that as "no change":
 * a requested full frame was not delivered). Every poll counts as viewer activity (keeps the watch
 * awake while the panel is on) and the first poll after the panel wakes forces a full frame. Runs on
 * the caller's task under the port lock; safe from any task once the UI is up. */
int nocsif_ui_mirror_poll(bool full, int scale, bool *delta, uint8_t *out, size_t out_len, int *x, int *y,
                          int *w, int *h, uint32_t *seq);

/* The viewer-facing flags a mirror reply carries: the panel is asleep (DISPOFF — the viewer shows
 * black), the panel is blanked by the viewer ("cast": emission off, LVGL keeps rendering into the
 * mirror), a watch text field is focused (the viewer may raise its keyboard). Cached scalars, no lock. */
void nocsif_ui_mirror_flags(bool *asleep, bool *blank, bool *focused);

/* §4.8a web remote — the change grid. The flush tap compares every captured pixel with the mirror buffer
 * and marks the 16×8 tiles whose pixels actually changed (LVGL redraws whole object areas; on the animated
 * Home ring ~38 % of the screen is redrawn per frame while ~11 % of the tiles change). One u32 column mask
 * per tile row; bit tx = tile (tx, ty). */
#define NOCSIF_MIR_TILE_W  16
#define NOCSIF_MIR_TILE_H  8
#define NOCSIF_MIR_TCOLS   26                       /* ceil(410 / 16) */
#define NOCSIF_MIR_TROWS   63                       /* ceil(502 / 8)  */

/* §4.8a web remote — the mirror task's frame source. Takes the changed tiles accumulated by the flush tap
 * since the previous take (the grid resets atomically — nothing is skipped) together with the live full-res
 * RGB565-LE buffer + dims; tiles[NOCSIF_MIR_TROWS] receives the column masks (every tile after a black-on-sleep
 * push). Returns false when nothing changed. Safe from any task (a short spinlock around the grid; the pixels
 * are read unlocked — a capture landing mid-read re-marks its tiles, so the next frame repairs it). */
bool nocsif_ui_mirror_take(const uint8_t **fb, int *w, int *h, uint32_t tiles[NOCSIF_MIR_TROWS]);
/* Hand the frame back once it has been read: call after every take. ui.c frees the buffer when nobody watches,
 * but never while it is on loan. */
void nocsif_ui_mirror_release(void);

/* §4.8a pull capture: with a phone viewer connected the flush tap copies pixels only during a refresh the
 * mirror asks for. The mirror task calls this when it has a frame buffer free. may_arm = the pacer allows
 * another capture: the tap is armed for the next refresh (re-rendering what flushed while it was cold, or
 * catching the next change as it renders) and *armed says so. Returns true when there is something to
 * encode now — captured tiles, or a current buffer for a keyframe; false = wait (the UI kicks the mirror,
 * nocsif_wifi_companion_frame_ready, when a capture lands). Safe from any task. */
bool     nocsif_ui_mirror_fresh(bool may_arm, bool *armed);
uint32_t nocsif_ui_mirror_captures(void);   /* capture refreshes completed since boot (telemetry) */
/* LVGL-task time spent in the flush tap (pixel convert + compare), µs per second over the last ~2 s. */
uint32_t nocsif_ui_mirror_tap_us(void);
/* Bridge A/B knobs (non-persisted, -1 = unchanged): diff 0 = mark every flushed tile (no pixel compare);
 * early 0 = arm a capture only from the 50 ms tick (the pre-2026-10-12 pull), 1 = also at the next refresh
 * start and while the mirror idles. */
void     nocsif_ui_mirror_knobs(int diff, int early);
/* §4.8a tap-to-picture probe: stage times (esp_timer µs) of the LAST remote release, each recorded once and
 * only after the stage before it — RX (uplink handed the release over), READ (LVGL consumed it), FLUSH (first
 * flush after that), CAP (first capture ending after it), TAKE / ENC (mirror took / encoded), SENT (a frame
 * finished sending). Any task; approximate by design (telemetry, not control). */
enum { NOCSIF_RL_RX, NOCSIF_RL_READ, NOCSIF_RL_FLUSH, NOCSIF_RL_CAP, NOCSIF_RL_TAKE, NOCSIF_RL_ENC, NOCSIF_RL_SENT, NOCSIF_RL_N };
bool     nocsif_ui_rlat_mark(int stage);               /* true when this call recorded the stage */
void     nocsif_ui_rlat_get(int64_t out[NOCSIF_RL_N]);
void     nocsif_ui_mirror_knob_state(int *diff, int *early);

/* LVGL-task lag gauge (see companion_mirror_tick): the EMA (x10 ms) and the recent maximum of the actual
 * interval between runs of a 50 ms LVGL timer. 50-60 ms = idle watch; a late timer = the watch itself is
 * lagging. Plain cached scalars, safe from any task. */
void nocsif_ui_lvgl_tick_stats(uint32_t *avg_x10, uint32_t *max_ms);

/* Home fps: carousel planet icons drawn from a cached bitmap (default on). nocsif_ui_home_snap rebuilds both
 * carousels — LVGL task only (bridge `home snap=0|1` posts it there). */
void nocsif_ui_home_snap(bool on);
bool nocsif_ui_home_snap_on(void);

/* Render profile since the last reset (always on, LVGL display events; see ui.c "Render profile"). All us
 * are window sums: divide by frames. loop_us spans frames-1 gaps. Any task (plain scalars, torn reads OK). */
typedef struct {
    uint32_t frames, rects, px, px_max;        /* refreshes that painted; dirty rects / pixels summed */
    uint32_t refr_us, refr_max_us;             /* whole refresh (layout + draw + flush hand-offs)      */
    uint32_t layout_us;                        /* REFR_START -> RENDER_START (layout + area join)      */
    uint32_t flush_cb_us, flush_wait_us;       /* synchronous flush call / blocked on the previous DMA */
    uint32_t loop_us, win_us;                  /* refresh-to-refresh wall time / window length        */
} nocsif_ui_render_prof_t;
void nocsif_ui_render_prof(nocsif_ui_render_prof_t *out, bool reset);

/* Home render A/B (bridge `home`): parts hidden to isolate their cost. LVGL task only. lbl = the lifted
 * planet names, ic = the planet icons, bg = the wallpaper canvas (opaque void instead). Not persisted. */
void nocsif_ui_home_ab(int lbl_off, int ic_off, int bg_off);

/* Bridge `lal` (apps/sigalert.c): Signal Alerts as JSON object MEMBERS (no surrounding braces). w < 0: the time per
 * state, counters and the list [number, on, lo kHz, hi kHz, ms per pass, alerts]; else one watch in detail. RAM only,
 * no NVS, any task. _cmd asks the UI's next tick (~0.5 s) for en | saver | add | on | del | reset; false = one is waiting. */
void nocsif_ui_lal_json(char *out, size_t n, int w);
bool nocsif_ui_lal_cmd(const char *a, int w, int lo_khz, int hi_khz, int thr, int v, const char *name);
/* Bridge `mesh` (apps/mesh.c), likewise. INT32_MIN leaves a number as it is, pname NULL the private channel. */
void nocsif_ui_mesh_json(char *out, size_t n);
bool nocsif_ui_mesh_cmd(int on, int preset, int hops, int dbm, int alert, const char *pname, const char *pkey);

#ifdef __cplusplus
}
#endif
