/*
 * NocSif - Signal Hunt (registry id "hunt"): pin one BLE device, WiFi transmitter, LoRa frequency, cell tower or
 * sending phone (hunt_lte.h) and hunt it by live RSSI + the wrist's heading. In LTE Mode there are LTE and LoRa only.
 * UI apps framework, Batch 1 (docs/UI-APPS-PLAN.md): moved out of
 * ui.c as-is; the screen's state now lives in a PSRAM block that exists only while the screen is open (hunt_t
 * below) instead of internal-DRAM statics. Everything here runs on the LVGL task (two lv_timers, the event
 * callbacks, and the ui.c hand-offs in apps/apps.h); no ISR or other task touches the state.
 */
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "i18n.h"
#include "apps/apps.h"
#include "apps/hunt_lte.h"
#include "apps/lte_ui.h"
#include "ltemode.h"
#include "hot.h"            /* NOCSIF_HOT: this file is -Os; the needle rasteriser stays -O2 */
#include "ui.h"
#include "ui_theme.h"
#include "ui_nav.h"
#include "settings.h"
#include "reliability.h"
#include "coex.h"
#include "wifi.h"
#include "lora.h"
#include "gnss.h"
#include "ble.h"
#include "ble_labels.h"
#include "imu.h"
#include "audio.h"
#include "lvgl.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"

static const char *TAG = "ui";   /* same tag as when this lived in ui.c: log lines are unchanged */

/* ---- Signal Hunt screen (fills hunt, M7-P4·2) -------------------------------------- *
 * Pin one scanned device and hunt it by live RSSI gradient — the proximity score rises as you close
 * in ("closer / farther"). Two views into one screen: a device-pick list (tap to pin) and the hunt
 * meter. Reuses the P1 scan (the pinned target's adverts drive ble.c's EMA). The eyes-free HAPTIC
 * channel and the IMU rotation-sweep BEARING land with M11 — this is the visual gradient. Own space. */
#define HUNT_RSSI_MIN (-100)   /* maps to 0% proximity   */
/* Proximity scale tops (100 %) and knees (80 %), PER RADIO — what "touching it" actually reads on this
 * receiver: a 0 dBm BLE tag against the case ~-40 dBm, an access point ~-35, a sub-GHz transmitter ~-25.
 * (One fixed -30 top left BLE stuck at ~92 % with the tag in hand.) Below the knee the far field fills
 * 0..80 %; above it the last metres, where RSSI flattens, get their own 80..100 % so "closer" still reads. */
#define HUNT_RSSI_MAX_BLE  (-42)
#define HUNT_RSSI_MAX_WIFI (-38)
#define HUNT_RSSI_MAX_LORA (-30)
#define HUNT_RSSI_NEAR_BLE  (-60)
#define HUNT_RSSI_NEAR_WIFI (-56)
#define HUNT_RSSI_NEAR_LORA (-55)
#define HUNT_PICK     20       /* pick-list rows shown before paging (strongest-first). The old cap of 6
                                * predated the LVGL->PSRAM heap move (#106); LVGL objects live in PSRAM now
                                * and sibling live-lists already pool 32 (AP_ROWS/LIVE_ROWS), so 20 rows +
                                * the (hidden) meter coexist comfortably. HUNT_ORDER_MAX (48) still bounds
                                * the sort; a >20-device field paginates as before. */
#define HUNT_BINS     12       /* bearing dial: one 30° heading bin per clock hour (max-hold RSSI) */

/* ---- v2 compass (redesign) geometry — head-up: you always face UP (the caret at 12 o'clock) ----
 * A ticked bezel (static frame) + an 8-point accent ROSE that counter-rotates with your heading (so it
 * stays world-fixed = "relative north"), 12 calibration dots that fill grey as you sweep each 30° sector
 * (the one over the emitter takes the accent), and a single NEEDLE that points at the strongest bearing
 * and BRIGHTENS as the signal climbs. No magnetometer, so it is a relative rose — never true north. */
#define HUNT_DIAL_SZ  236      /* compass box, px (the hero — sized to fit the screen without scrolling) */
#define HUNT_DIAL_C   118      /* centre (HUNT_DIAL_SZ/2)                                         */
#define HUNT_DOT_R    90       /* calibration-dot ring radius, px                                */
#define HUNT_NEEDLE_R 82       /* needle tip radius from centre                                  */
#define HUNT_NDL_SZ   176      /* needle canvas box, px (centred on the dial; radius 88 > tip 82) */
#define HUNT_HINT_W   (2 * (HUNT_DOT_R - 12))   /* centre-hint wrap width (156 px): inside the dot ring */
#define HUNT_CALIB_BINS 8      /* bins swept before the sweep is "trustworthy" (spin hint clears)*/

/* state: rows — the HUNT_PICK pick-list rows (were a PSRAM pool from ui_live_pools_init) */
/* state: pick, status, more, more_lbl — pick view */
/* state: note — bottom line — live relative-heading readout (F2) */
/* state: dial, you, bearing — compass box · you-caret · spin-hint text */
/* state: dot — per-heading-bin calibration dots */
/* state: needle, spin — filled-needle canvas (redesign) · spin-hint overlay */
/* state: needle_buf — the needle canvas's ARGB8888 PSRAM buffer (freed on delete) */
/* state: meter_vis — meter shown? (scroll content to top on pick→meter) */
/* state: bin — per-bin level, dBm = median of that bin's own samples */
/* state: ref_x10 — lagging reference (smoothed*10) for the warmer/colder trend */

/* ---- motion-aware bearing map (walk-while-hunting) ------------------------------------------ *
 * The bins used to be MAX-HOLD and never decayed — right for one spot + one stationary emitter, wrong the
 * moment either moves: the needle latched on the strongest reading from wherever you (or the target) WERE,
 * and the only cure was "reset sweep". Now every bin is a leaky, two-way estimate:
 *   - a fresh sample while FACING a bin rises instantly and follows DOWN quickly (so re-facing a sector
 *     that got weaker corrects it in a couple of adverts, not never);
 *   - a bin you are not facing DECAYS toward the floor at HUNT_DECAY_*_DBS and drops out of the map after
 *     HUNT_BIN_TTL_*_MS, so stale directions fade on their own;
 *   - both rates step up while you are WALKING, so the old spot's map washes out in seconds and no manual
 *     reset is needed. Walking is detected from the |accel| ripple of a step cadence (rotation in place keeps
 *     |a| ~ 1 g — that is what separates "sweeping" from "walking" without a step counter), confirmed by
 *     GNSS speed whenever a fix happens to be live (never turned on for this).
 *   - while walking, the reading from 2-5 s ago was taken BEHIND you (head-up: you face the caret), so it is
 *     logged into the opposite bin: rising signal keeps the needle ahead, falling swings it behind you —
 *     walking becomes bearing data instead of a reason to reset.
 * The bins are logged on the ~90 ms tick on every fresh reading (was: the 500 ms tick), so a sweep at
 * normal speed lands several samples per sector. "reset sweep" stays as the manual fallback. */
#define HUNT_DECAY_STILL_DBS   0.8f    /* "fade" rate while standing + sweeping. Since the per-bin buffers it
                                        * sets each bin's recency WEIGHT (tau = 6 dB / rate, ~7.5 s), never its
                                        * level — a decaying level biased the needle toward the last-swept arc */
#define HUNT_DECAY_WALK_DBS    2.5f    /* dB/s while walking: the previous spot's map fades over ~10-15 s (a
                                        * sweep taken just before a short walk still guides the next one)  */
#define HUNT_LORA_STILL_DBS    0.3f    /* LoRa, standing: recency tau 20 s (slow turns; see hunt_windows_update) */
#define HUNT_BIN_TTL_STILL_MS  45000   /* a bin not re-faced for this long leaves the map (dot goes hollow) */
#define HUNT_BIN_TTL_WALK_MS   20000
#define HUNT_WALK_STD_ON       0.10f   /* |accel| ripple (g, std) that a step cadence must ALSO show        */
#define HUNT_WALK_STEPS        4       /* counted steps within HUNT_WALK_STEPS_MS to call it walking        */
#define HUNT_WALK_STEPS_MS     4000
#define HUNT_WALK_OFF_MS       2000    /* no step for this long = stopped                                   */
#define HUNT_WALK_GNSS_KMH     1.5f    /* a live fix moving faster than this confirms walking               */
#define HUNT_HIST_N            12      /* 500 ms RSSI history (6 s): the closing/receding trend + behind-bin */
#define HUNT_TREND_DB          2       /* 3 s change that counts as closing / receding                      */
/* shared types for the layers below (declared early so the dial code can use them) */
typedef struct { bool heard; int smoothed; int peak; int raw; uint32_t age_ms; unsigned frames; } huntview_t;   /* radio-agnostic view (raw = latest un-smoothed sample — BLE channel-median) */
typedef enum { HUNT_SHADOW_STRONG, HUNT_SHADOW_WEAK, HUNT_SHADOW_NONE } hunt_shadow_t;
/* What typically transmits on a sub-GHz frequency (hunt_profile): it decides the method the coaching offers.
 *   ISM      short-range bursty gear (sensors, remotes, LoRa / Meshtastic nodes)
 *   HANDHELD push-to-talk radios + other portable / mobile gear (bursts of seconds; watts)
 *   LOCAL    a NARROW signal measured inside a broadcast / cell band - a mic, telemetry, local equipment
 *   BEACON   406 MHz distress beacons (a ~0.5 s burst every ~50 s)
 *   PHONE    cellular uplink: many handsets share the channel, power-controlled - close range only
 *   TOWER    a fixed broadcast / cell / paging site, km away - drive, never spin
 *   AERO     aviation bands - mostly aircraft, not huntable */
typedef enum { HUNT_KIND_ISM, HUNT_KIND_HANDHELD, HUNT_KIND_PHONE, HUNT_KIND_TOWER,
               HUNT_KIND_LOCAL, HUNT_KIND_BEACON, HUNT_KIND_AERO } hunt_kind_t;
typedef struct { hunt_shadow_t shadow; hunt_kind_t kind; float spacing_m; float bin_weight; bool bursty;
                 const char *band; int scale_off; bool chest; } hunt_profile_t;   /* band: short label (LoRa) ·
                 scale_off: dB added to the LoRa % scale top/knee · chest: coach "watch against your chest" */
static hunt_profile_t hunt_profile(void);                       /* fwd: the frequency profile (layer below) */
static bool hunt_burst_bearing(float *brg, float *dist_m);      /* fwd: LoRa breadcrumb bearing (layer below) */
/* adaptive windows (set each fast tick by hunt_windows_update: walking / moving target / LoRa bursts) */
/* state: pos_min_m — gradient sample spacing (grows with wavelength) */
/* memory of the last resolved bearing + the two "no signal now" states the dial draws in grey */
/* NEAR (the last metres): the map is unreliable at arm's length — RSSI flattens and your own body and the
 * near field dominate — while the big percentage still tracks. A percentage-driven needle was tried and
 * jumped about (the raw reading is noisy right there), so the needle stays the map everywhere and NEAR is
 * only a NOTICE: above HUNT_NEAR_ON the meta line says the percentage is the better guide; 2 s below
 * HUNT_NEAR_OFF clears it. */
#define HUNT_NEAR_ON      75
#define HUNT_NEAR_OFF     65
/* state: lost — BLE / WiFi: heard once, then silent through the whole hold-and-fade */
/* state: quiet — LoRa: between bursts (longer than the learned gap) */
/* state: tgt_moving, tgt_moving_ms — judged moving; last evidence */
/* state: step_move_ms — last tick the step counter advanced */
/* state: acc_mean, acc_var — |accel| tracking for the cadence detector */
/* state: step_ts — lv_tick of the last few counted steps (ring) */
/* state: steps_last, steps_have — nocsif_imu_steps() diffing */
/* state: gnss_walk — a live fix says we are moving (checked on the 500 ms tick) */
/* state: hist — smoothed RSSI ring, one entry per 500 ms tick while heard */
/* state: last_frames — fresh-reading detector for BLE / WiFi (frame count moved) */
/* state: trend_dir — -1 receding · 0 steady · +1 closing (3 s window) */

/* ---- spin-sweep map: per-bin sample buffers ------------------------------------------------------ *
 * Each 30° bin keeps its OWN last HUNT_BIN_K samples (value + time) and its level is their MEDIAN — never
 * a time-average that also carries readings heard while facing other headings, and never a rise-fast /
 * fall-slow hold that reads higher wherever you happened to linger. Old samples EXPIRE (TTL) instead of the
 * level decaying (a decaying level made the first-swept sectors look weaker by the end of a spin); recency
 * shrinks each bin's WEIGHT in the bearing fit instead (w = sum e^(-age/tau), capped), which costs variance
 * but cannot pull the bearing. Shared by every radio. PSRAM, allocated with the screen. */
#define HUNT_BIN_K       5
#define HUNT_BIN_K_LORA  12      /* LoRa keeps more per bin: its looks are dense (~11/s for a steady carrier)
                                  * and its turns are slow, so K=5 kept only a bin's trailing edge (sim: 74% ->
                                  * 81% within 30 deg on a 20 s turn). BLE / WiFi stay at HUNT_BIN_K. */
#define HUNT_BIN_KMAX    12      /* buffer capacity (the larger of the two) */
typedef struct { int16_t r[HUNT_BIN_KMAX]; uint32_t t[HUNT_BIN_KMAX]; uint8_t n; float w; } hunt_binbuf_t;
/* state: binbuf — PSRAM, HUNT_BINS entries (NULL until the screen is built) */
/* state: hd_raw — latest UN-smoothed yaw — what samples are binned at (the
 * display heading lags ~0.2 s: a spin-direction bias)     */

/* ---- BLE pointing (per-section): every advert, at the heading it was heard ---------------------- *
 * An advert lands on ch 37/38/39 (5-15 dB apart from multipath; the report never says which) and a device
 * advertises in sparse bursts. So BLE drains EVERY advert since the last tick from ble.c's ring (no drops)
 * and bins each RAW reading at the raw yaw; the per-bin median rejects a faded channel without smearing
 * headings. The advert interval is learned from the adverts' own timestamps, which stretches the windows
 * for a slow advertiser. The EMA stays the proximity % / audio source, decoupled from the bearing. */
#define HUNT_BLE_DRAIN_MAX 16
static uint32_t s_bh_ble_cursor;                /* nocsif_ble_hunt_drain position (never reset)          */
/* state: ble_gap_ms — learned inter-advert interval, ms (0 = unknown yet)   */
/* state: ble_fresh_ms — esp_timer ms of the last advert (gap learner + dedup) */

/* ---- WiFi pointing (per-section): the newest RAW packet per tick, at the raw yaw ---------------- *
 * The monitor is channel-LOCKED to s_h->wh_ch, so there is no 37/38/39 hop to de-noise and packets heard within
 * one ~90 ms tick share the same multipath fade (the wrist moves ~1 cm). So WiFi bins ONE raw reading per
 * fresh tick — the newest packet — instead of BLE's every-advert drain: a client's frame burst is a single
 * look, and binning every copy would fill a bin's HUNT_BIN_K buffer with one moment (Monte-Carlo, as-built
 * estimator: per-packet was no better for an AP and worse for a streaming client — bias +-4 deg vs +-2,
 * 93% vs 98% within 30 deg). Raw, not the EMA: the EMA's lag was a +-7..19 deg spin-direction bias.
 * A station / probe is sporadic, so its packet gap is learned (burst-aware windows + "heard" hold); an AP
 * beacons every ~102 ms. The walking gradient gets a LOCAL MEAN of the readings since the last logged
 * position (one fading-dominated packet is +-5 dB at lambda ~12.5 cm). Declared here — before
 * hunt_bins_reset, which clears them — though the rest of the s_wh_* state lives further below. */
/* state: wh_gap_ms — learned inter-packet interval for the pinned target, ms   */
/* state: wh_fresh_ms — lv_tick of the last fresh packet (for the gap learner)    */
/* state: wh_acc, wh_acc_n — WiFi gradient local-mean: readings since the last logged position */

/* ---- per-open state (UI apps framework, Batch 1) ------------------------------------------------------ *
 * Everything the screen owns lives in ONE PSRAM block, allocated by nocsif_app_open when Signal Hunt opens and
 * freed when its root is deleted (s_h is NULL while it is closed). It used to be ~1.2 KB of file statics in
 * internal DRAM - which is the contiguous int-DMA pool (docs/RAM-BUDGET.md). Each field's description stays
 * where its static was declared, as a "state: <field>" note. Four values stay static because they outlive
 * the screen: the BLE drain cursor (never reset) and the BLE target address a device-detail panel may pin
 * while the hunt is closed. */
/* >= BLE_DEV_MAX (48) / NOCSIF_LORA_SURVEY_SIGS (8) / the UNIFIED WiFi list (MON_AP 32 + MON_STA 48 +
 * MON_PROBE 48 = 128 APs+clients+probes). */
#define HUNT_ORDER_MAX       128
#define HUNT_BURST_END_TICKS 3
#define HUNT_BURST_CONT_MS   1000
#define HUNT_FREQ_REC_N      8
typedef struct { bool valid; float x, y, hd; int rssi; uint32_t t; } hunt_burst_t;
typedef struct { float mhz; hunt_burst_t best; uint32_t last_ms; } hunt_freq_rec_t;
typedef struct {
    bool valid; uint16_t company; bool company_ok; uint16_t uuid16; uint8_t n_uuid; uint16_t appearance;
    uint8_t adv_len, rsp_len, tracker; char name[32]; int rssi; int8_t tx_pwr; bool tx_pwr_ok;
} hunt_fp_t;

typedef struct {
    /* screen + widgets */
    lv_obj_t   *scr;                       /* the open hunt (top-of-stack guard for the ticks) */
    live_row_t  rows[HUNT_PICK];           /* pick-list rows (were the PSRAM UI_POOL s_bh) */
    lv_obj_t   *pick, *status, *more, *more_lbl;
    lv_obj_t   *meter, *target, *pct, *dbm, *trend, *seen, *note;
    lv_obj_t   *dial, *you, *bearing, *needle, *spin;
    lv_obj_t   *dot[HUNT_BINS];
    uint8_t    *needle_buf;                /* the needle canvas buffer (PSRAM, freed on delete) */
    lv_obj_t   *audio_lbl, *mode_lbl, *range_row, *range_lbl, *freeze_lbl;
    lv_obj_t   *lte_rows[2], *where_lbl;   /* LTE pick view: "Where you are", "Find Towers"; a normal boot: only "LTE Mode" */
    lv_timer_t *fast;                      /* the ~90 ms dial-repaint timer */
    bool        meter_vis, frozen;
    int         page, ref_x10;
    char        tgt_str[24];               /* hunt_target_str's LoRa text */
    int32_t     name_min_w;                /* min width given to the name column (hunt_fit_name; 0 = none) */
    /* radio + target */
    bool        wifi, lora, lora_targeted, wifi_hold;   /* the radio: at most one of wifi, lora, lte; none = BLE */
    bool        lte;
    hunt_lte_t  le;
    float       lora_mhz, lora_bw;
    int         rssi_min, lora_floor;
    bool        sig_ok;
    uint8_t     order[HUNT_ORDER_MAX], wkind[HUNT_ORDER_MAX];
    int         order_n;
    bool        wh_active, wh_have;
    uint8_t     wh_bssid[6], wh_ch, wh_kind;
    char        wh_name[33];
    float       wh_ema;
    int         wh_peak;
    unsigned    wh_ema_seq;
    uint32_t    wh_gap_ms, wh_fresh_ms;
    float       wh_acc;
    int         wh_acc_n;
    uint32_t    ble_gap_ms, ble_fresh_ms;
    struct hunt_lora_st *lh;               /* LoRa looks (PSRAM, allocated with the screen) */
    /* bearing map */
    float       bin[HUNT_BINS];
    bool        bin_seen[HUNT_BINS];
    hunt_binbuf_t *binbuf;                 /* PSRAM, HUNT_BINS entries */
    float       decay_dbs, pos_min_m, fit_amp;
    uint32_t    ttl_ms;
    bool        calibrated;
    float       last_pk;
    bool        last_pk_have;
    int16_t     hist[HUNT_HIST_N];
    uint8_t     hist_n, hist_w;
    unsigned    last_frames;
    int         trend_dir;
    bool        near, lost, quiet, tgt_moving;
    uint32_t    near_low_ms, tgt_moving_ms;
    /* heading + motion */
    float       hd_raw, hd_smooth, hd_walk;
    bool        hd_have, walking, gnss_walk, steps_have;
    uint32_t    step_move_ms, steps_last;
    float       acc_mean, acc_var;
    uint32_t    step_ts[HUNT_WALK_STEPS];
    int         step_ti;
    /* position + gradient */
    struct hunt_pos *pos;                  /* PSRAM ring (HUNT_POS_N) */
    int         pos_n, pos_w;
    float       px, py;
    bool        src_gnss, gn_have0, north_have, track, gnss_good, grad_have, grad_1d;
    double      gn_lat0, gn_lon0;
    float       gn_bx, gn_by, north_off, course_yaw, gnss_kmh;
    float       grad_brg, grad_conf, grad_rms;
    uint32_t    grad_win_ms;
    /* dense environment / moving target / LoRa bursts */
    struct hunt_lobe *lobe;                /* PSRAM (HUNT_LOBE_N) */
    hunt_fp_t   fp;
    uint32_t    repin_ms;
    hunt_burst_t burst_best, burst_last;
    hunt_freq_rec_t freq_rec[HUNT_FREQ_REC_N];
    bool        in_burst;
    int         burst_peak, burst_low, burst_tn, burst_count;
    float       burst_hd, burst_x, burst_y;
    uint32_t    burst_t0, burst_commit_ms, burst_gap_ms;
    uint32_t    burst_times[6];
    /* audio cue */
    bool        audio_on;
    float       beep_phase, cue_lvl;
} hunt_t;
static hunt_t *s_h;   /* NULL while Signal Hunt is closed */

static bool hunt_is_ble(void) { return !s_h->wifi && !s_h->lora && !s_h->lte; }
static bool hunt_lte_tgt(bool phone) { return s_h->lte && s_h->le.on && s_h->le.phone == phone; }
static const char *hunt_radio_name(void) { return s_h->lte ? TR("LTE") : s_h->lora ? TR("LoRa") : s_h->wifi ? TR("WiFi") : TR("BLE"); }

static int hunt_binbuf_median(const hunt_binbuf_t *b)   /* b->n >= 1 */
{
    int16_t t[HUNT_BIN_KMAX];
    for (int i = 0; i < b->n; i++) t[i] = b->r[i];
    for (int i = 1; i < b->n; i++) {             /* insertion sort a tiny copy */
        int16_t k = t[i]; int j = i - 1;
        while (j >= 0 && t[j] > k) { t[j + 1] = t[j]; j--; }
        t[j + 1] = k;
    }
    return (b->n & 1) ? t[b->n / 2] : (t[b->n / 2 - 1] + t[b->n / 2]) / 2;
}

/* F2: relative heading -> a clock face (1..12), for the eyes-free "~N o'clock" readout. 0deg = 12. */
static int hunt_clock_of(float deg)
{
    int c = (int)lroundf(deg / 30.0f) % 12;
    return c == 0 ? 12 : c;
}

static void hunt_pos_reset(void);   /* fwd: the position/gradient engine below */

/* Clear the bearing histogram (fresh sweep / new spot) + the trend history + the gradient samples. */
static void hunt_bins_reset(void)
{
    for (int i = 0; i < HUNT_BINS; i++) { s_h->bin[i] = HUNT_RSSI_MIN; s_h->bin_seen[i] = false; }
    if (s_h->binbuf) memset(s_h->binbuf, 0, HUNT_BINS * sizeof *s_h->binbuf);   /* per-bin sample buffers */
    s_h->hist_n = s_h->hist_w = 0;
    s_h->trend_dir = 0;
    s_h->last_pk_have = false;
    s_h->ble_gap_ms = 0; s_h->ble_fresh_ms = 0;   /* BLE advert-gap learner (the drain cursor never resets) */
    s_h->wh_gap_ms = 0; s_h->wh_fresh_ms = 0;           /* WiFi packet-gap learner */
    s_h->wh_acc = 0.0f; s_h->wh_acc_n = 0;              /* WiFi gradient local-mean */
    hunt_pos_reset();
}

/* Heading -> bin, ROUNDED so bin i is centred on i*30° — where the dial draws its dot and where the bearing fit
 * places it. (It used to truncate: bin i held 30i..30i+30 but was read as 30i — a fixed -15° bearing error.) */
static int hunt_bin_of(float hd)
{
    int bin = (int)lroundf(hd / 30.0f) % HUNT_BINS;
    return bin < 0 ? bin + HUNT_BINS : bin;
}

/* Recompute bin i from its buffer: expire samples past the TTL, level = median, weight = recency. tau is the
 * time the old level-decay took to fade 6 dB at hunt_windows_update's rate, so every per-radio / walking /
 * moving-target / burst-gap tuning of "how fast the map forgets" carries over — as influence, not level. */
static void hunt_bin_refresh(int i, uint32_t now)
{
    hunt_binbuf_t *b = &s_h->binbuf[i];
    int k = 0;
    while (k < b->n && now - b->t[k] > s_h->ttl_ms) k++;          /* oldest first: expire from the front */
    if (k) {
        for (int j = k; j < b->n; j++) { b->r[j - k] = b->r[j]; b->t[j - k] = b->t[j]; }
        b->n = (uint8_t)(b->n - k);
    }
    if (b->n == 0) { s_h->bin_seen[i] = false; s_h->bin[i] = (float)HUNT_RSSI_MIN; b->w = 0.0f; return; }
    s_h->bin[i] = (float)hunt_binbuf_median(b);
    float rate   = s_h->decay_dbs > 0.05f ? s_h->decay_dbs : 0.05f;
    float tau_ms = 6000.0f / rate;
    float w = 0.0f;
    for (int j = 0; j < b->n; j++) w += expf(-(float)(now - b->t[j]) / tau_ms);
    b->w = w > 4.0f ? 4.0f : w;
}

/* A fresh reading `val` (dBm) taken while facing `bin`: append it to that bin's own buffer (oldest drops). */
static void hunt_bin_sample(int bin, float val, uint32_t now)
{
    if (!s_h->binbuf) return;
    hunt_binbuf_t *b = &s_h->binbuf[bin];
    const int k = s_h->lora ? HUNT_BIN_K_LORA : HUNT_BIN_K;
    while (b->n >= k) {                                   /* full: the oldest drops */
        for (int j = 1; j < b->n; j++) { b->r[j - 1] = b->r[j]; b->t[j - 1] = b->t[j]; }
        b->n--;
    }
    b->r[b->n] = (int16_t)lroundf(val); b->t[b->n] = now; b->n++;
    s_h->bin_seen[bin] = true;
    hunt_bin_refresh(bin, now);
}

/* Age the map each fast tick: expire old samples and refresh levels + recency weights (no level decay). */
static void hunt_bin_age(uint32_t now)
{
    if (!s_h->binbuf) return;
    for (int i = 0; i < HUNT_BINS; i++) if (s_h->bin_seen[i]) hunt_bin_refresh(i, now);
}

/* Walking detector, on the ~90 ms tick. The IMU worker's step counter (50 Hz band-passed |accel| with a
 * cadence gate) is the primary source: walking = HUNT_WALK_STEPS counted steps inside HUNT_WALK_STEPS_MS,
 * AND the |accel| ripple at this tick rate agreeing (a wrist arc while turning in place fails both).
 * Stopped = no step for HUNT_WALK_OFF_MS. A live GNSS fix moving above HUNT_WALK_GNSS_KMH forces it on.
 * Returns the steps counted since the last tick (the dead-reckoning integrates them only while walking). */
static uint32_t hunt_motion_tick(uint32_t now)
{
    float ax, ay, az;
    bool have = nocsif_imu_accel_g(&ax, &ay, &az);
    float std = 0.0f;
    if (have) {
        float m = sqrtf(ax * ax + ay * ay + az * az);
        if (s_h->acc_mean == 0.0f) s_h->acc_mean = m;
        s_h->acc_mean += (m - s_h->acc_mean) * 0.10f;
        float dev = m - s_h->acc_mean;
        s_h->acc_var += (dev * dev - s_h->acc_var) * 0.15f;
        std = sqrtf(s_h->acc_var);
    }
    uint32_t st = nocsif_imu_steps();
    if (!s_h->steps_have) { s_h->steps_last = st; s_h->steps_have = true; }
    uint32_t nsteps = st - s_h->steps_last;
    s_h->steps_last = st;
    if (nsteps > 10) nsteps = 0;                               /* counter glitch, not ten steps */
    if (nsteps) {
        s_h->step_move_ms = now;
        for (uint32_t k = 0; k < nsteps; k++) s_h->step_ts[s_h->step_ti++ % HUNT_WALK_STEPS] = now;
    }
    bool cadence = s_h->step_ti >= HUNT_WALK_STEPS &&
                   now - s_h->step_ts[s_h->step_ti % HUNT_WALK_STEPS] <= HUNT_WALK_STEPS_MS;   /* oldest of the last N */
    if (!s_h->walking) {
        if (s_h->gnss_walk || (cadence && std >= HUNT_WALK_STD_ON)) {
            s_h->walking = true;
            ESP_LOGI(TAG, "hunt: walking - map refreshing fast (std %.3f g%s)", (double)std, s_h->gnss_walk ? ", gnss" : "");
        }
    } else if (!s_h->gnss_walk && now - s_h->step_move_ms >= HUNT_WALK_OFF_MS) {
        s_h->walking = false;
        ESP_LOGI(TAG, "hunt: stopped - sweep mode");
    }
    return nsteps;
}

/* The strongest reading from 2-5 s ago (the stretch BEHIND you while walking), or false if too little history. */
static bool hunt_hist_behind(int *out)
{
    if (s_h->hist_n < 6) return false;
    int best = HUNT_RSSI_MIN - 1;
    for (int back = 4; back <= 10; back++) {
        if (back >= s_h->hist_n) break;
        int idx = ((int)s_h->hist_w - back + HUNT_HIST_N) % HUNT_HIST_N;
        if (s_h->hist[idx] > best) best = s_h->hist[idx];
    }
    if (best <= HUNT_RSSI_MIN - 1) return false;
    *out = best;
    return true;
}

/* ---- position-tagged samples + 2D gradient (dead reckoning / GNSS) --------------------------- *
 * One antenna gives no direction standing still; direction comes from moving the antenna through space.
 * Spinning uses your body as a shadow — the bins above. This is the other way: every fresh reading is
 * tagged with WHERE it was heard, and a weighted least-squares plane through the recent samples gives the
 * direction of steepest RSSI increase = the bearing to the emitter. No spin needed: walk a little, turn
 * once, and the fit resolves. All positions live in the YAW frame (the same frame as the heading and the
 * bins: bearing b is drawn head-up at b - heading), in metres:
 *   - dead reckoning: every counted step (nocsif_imu_steps) advances the position HUNT_STRIDE_M along the
 *     smoothed heading. Drifts, but the fit only looks back HUNT_GRAD_WIN_MS, where the drift is far below
 *     a 30° bin. Works indoors — this is the default source;
 *   - GNSS: once a fix is good AND the yaw→north offset is known, GNSS east/north is rotated into the yaw
 *     frame and takes over (re-based so the position is continuous). The offset comes from course-over-
 *     ground vs yaw whenever we move above HUNT_TRACK_ON_KMH; at that speed the dial also switches to
 *     TRAVEL-UP (caret = your course), so wrist orientation on a board or a steering wheel stops mattering.
 *     The hunt HOLDS the receiver on for its whole duration and never waits on it: indoors it just searches.
 * The fit's covariance says how much of the plane the path covered: a straight line resolves only ahead/
 * behind (1D, low confidence, coach "turn once"); a turn resolves 2D. The needle blends this bearing with
 * the sweep bins' peak, each by its confidence, and shortens when the answer is one-dimensional. */
#define HUNT_POS_N           64      /* sample ring (x, y, rssi, t) — PSRAM, allocated with the screen     */
#define HUNT_STRIDE_M        0.70f   /* metres per counted step (wrist counter, see imu.h)                 */
#define HUNT_POS_MIN_M       0.5f    /* don't log a new sample closer than this to the last …            */
#define HUNT_POS_MIN_MS      2000    /* … unless this long has passed (standing still = 1 sample / 2 s)    */
#define HUNT_GRAD_WIN_MS     45000   /* fit window (shrinks while the target is judged to be moving)       */
#define HUNT_GRAD_MIN_N      6
#define HUNT_GRAD_MIN_STD    1.5f    /* metres of path spread (std) before a fit is attempted              */
#define HUNT_GRAD_1D_STD     0.8f    /* lateral spread below this = a straight line = 1D answer            */
#define HUNT_GRAD_2D_STD     2.5f    /* lateral spread for full confidence                                 */
#define HUNT_GRAD_MIN_DB     3.0f    /* RSSI must have changed at least this over the path (else: flat)    */
#define HUNT_GNSS_AGE_MS     3000
#define HUNT_GNSS_HDOP_MAX   4.0f
#define HUNT_TRACK_ON_KMH    4.0f    /* course trusted (travel-up dial + yaw offset) above this            */
#define HUNT_TRACK_OFF_KMH   2.0f
typedef struct hunt_pos { float x, y; int16_t rssi; uint32_t t; } hunt_pos_t;
static float ang_norm360(float a);              /* fwd: the angle helpers sit with the dial code below */
/* state: pos — PSRAM ring (HUNT_POS_N) */
/* state: px, py — current position, yaw frame, metres */
/* state: src_gnss — GNSS owns the position (else dead reckoning) */
/* state: gn_lat0, gn_lon0, gn_have0 — local east/north origin */
/* state: gn_bx, gn_by — re-base offset so the position is continuous at a switch */
/* state: north_off, north_have — yaw + off = true heading */
/* state: track, course_yaw — at speed: course in the yaw frame */
/* state: grad_brg, grad_conf, grad_rms — bearing (yaw frame), 0..1, dB */

static void hunt_pos_reset(void)
{
    s_h->pos_n = s_h->pos_w = 0;
    s_h->grad_have = s_h->grad_1d = false;
    s_h->grad_conf = 0.0f;
}

/* Log a reading heard at (x, y) (rate-limited by distance — a wavelength or more — then by time).
 * Returns true if it was logged (the WiFi local-mean accumulator resets on a logged sample). */
static bool hunt_pos_push(float x, float y, int rssi, uint32_t now)
{
    if (!s_h->pos) return false;
    if (s_h->pos_n > 0) {
        const hunt_pos_t *last = &s_h->pos[(s_h->pos_w + HUNT_POS_N - 1) % HUNT_POS_N];
        float dx = x - last->x, dy = y - last->y;
        if (dx * dx + dy * dy < s_h->pos_min_m * s_h->pos_min_m && now - last->t < HUNT_POS_MIN_MS) return false;
    }
    hunt_pos_t *p = &s_h->pos[s_h->pos_w];
    p->x = x; p->y = y; p->rssi = (int16_t)rssi; p->t = now;
    s_h->pos_w = (s_h->pos_w + 1) % HUNT_POS_N;
    if (s_h->pos_n < HUNT_POS_N) s_h->pos_n++;
    return true;
}

/* Weighted least-squares plane rssi = a + gx·x + gy·y over the window (recency-weighted). Fills the
 * s_h->grad_* result: bearing of steepest increase, confidence from the path's lateral spread, 1D flag,
 * residual RMS (used by the moving-target judgement). Runs on the 500 ms tick — ≤ 64 samples, 3 passes. */
static void hunt_grad_fit(uint32_t now)
{
    s_h->grad_have = false; s_h->grad_1d = false; s_h->grad_conf = 0.0f;
    if (!s_h->pos || s_h->pos_n < HUNT_GRAD_MIN_N) return;
    const float tau = (float)s_h->grad_win_ms * 0.5f;
    float W = 0.0f, mx = 0.0f, my = 0.0f, mr = 0.0f;
    for (int i = 0; i < s_h->pos_n; i++) {
        const hunt_pos_t *p = &s_h->pos[i];
        uint32_t age = now - p->t;
        if (age > s_h->grad_win_ms) continue;
        float w = expf(-(float)age / tau);
        W += w; mx += w * p->x; my += w * p->y; mr += w * (float)p->rssi;
    }
    if (W < 1e-3f) return;
    mx /= W; my /= W; mr /= W;
    float Sxx = 0, Sxy = 0, Syy = 0, Sxr = 0, Syr = 0; int used = 0;
    for (int i = 0; i < s_h->pos_n; i++) {
        const hunt_pos_t *p = &s_h->pos[i];
        uint32_t age = now - p->t;
        if (age > s_h->grad_win_ms) continue;
        float w = expf(-(float)age / tau);
        float dx = p->x - mx, dy = p->y - my, dr = (float)p->rssi - mr;
        Sxx += w * dx * dx; Sxy += w * dx * dy; Syy += w * dy * dy;
        Sxr += w * dx * dr; Syr += w * dy * dr; used++;
    }
    if (used < HUNT_GRAD_MIN_N) return;
    Sxx /= W; Sxy /= W; Syy /= W; Sxr /= W; Syr /= W;
    /* covariance eigen-spread: l1 along the path, l2 across it (metres², std = sqrt) */
    float tr = Sxx + Syy, det = Sxx * Syy - Sxy * Sxy;
    float disc = tr * tr - 4.0f * det; if (disc < 0.0f) disc = 0.0f;
    float l1 = (tr + sqrtf(disc)) * 0.5f, l2 = (tr - sqrtf(disc)) * 0.5f;
    float along = sqrtf(l1 > 0.0f ? l1 : 0.0f), across = sqrtf(l2 > 0.0f ? l2 : 0.0f);
    if (along < HUNT_GRAD_MIN_STD) return;                     /* barely moved: nothing to fit */
    float gx, gy, conf;
    if (across < HUNT_GRAD_1D_STD || det < 1e-4f) {
        /* straight line: only the along-track slope is observable */
        float vx, vy;
        if (fabsf(Sxy) > 1e-6f) { vx = l1 - Syy; vy = Sxy; }
        else if (Sxx >= Syy)    { vx = 1.0f; vy = 0.0f; }
        else                    { vx = 0.0f; vy = 1.0f; }
        float vn = sqrtf(vx * vx + vy * vy); if (vn < 1e-6f) return; vx /= vn; vy /= vn;
        float g = (Sxr * vx + Syr * vy) / (l1 > 1e-6f ? l1 : 1e-6f);   /* dB per metre along v */
        if (fabsf(g) * along * 2.0f < HUNT_GRAD_MIN_DB) return;          /* flat over the path */
        gx = g * vx; gy = g * vy; conf = 0.35f; s_h->grad_1d = true;
    } else {
        gx = (Syy * Sxr - Sxy * Syr) / det;
        gy = (Sxx * Syr - Sxy * Sxr) / det;
        float gm = sqrtf(gx * gx + gy * gy);
        if (gm * along * 2.0f < HUNT_GRAD_MIN_DB) return;
        conf = across / HUNT_GRAD_2D_STD; if (conf > 1.0f) conf = 1.0f; if (conf < 0.4f) conf = 0.4f;
    }
    float Srr = 0.0f;
    for (int i = 0; i < s_h->pos_n; i++) {
        const hunt_pos_t *p = &s_h->pos[i];
        uint32_t age = now - p->t;
        if (age > s_h->grad_win_ms) continue;
        float w = expf(-(float)age / tau);
        float res = ((float)p->rssi - mr) - gx * (p->x - mx) - gy * (p->y - my);
        Srr += w * res * res;
    }
    s_h->grad_rms = sqrtf(Srr / W);
    if (s_h->grad_rms > 8.0f) conf *= 0.6f;                    /* noisy field (multipath / moving target) */
    s_h->grad_brg  = ang_norm360(atan2f(gx, gy) * 180.0f / (float)M_PI);   /* x = right-ish, y = ahead at yaw 0 */
    s_h->grad_conf = conf;
    s_h->grad_have = true;
}

static int hunt_pct(int sm);   /* fwd: defined below, used by the dial paint */

/* Smoothed heading for the dial. The raw GAMERV yaw is fine, but sampling it only every 500 ms made the
 * dial step; a ~90 ms repaint over a light circular EMA of it glides instead. */
/* state: hd_walk — a much slower heading (~1 s) for dead reckoning: arm swing while walking
 * puts ±30° of yaw wobble on the wrist that must not steer the position */
/* state: fast — the ~90 ms dial-repaint timer */

/* NEAR notice, on the fast tick: enter / leave with hysteresis (see HUNT_NEAR_ON / OFF). */
static void hunt_near_tick(int pct, bool heard, uint32_t now)
{
    if (!heard) return;
    if (!s_h->near) {
        if (pct >= HUNT_NEAR_ON) { s_h->near = true; s_h->near_low_ms = 0; ESP_LOGI(TAG, "hunt: close - the percentage is the better guide now"); }
    } else if (pct < HUNT_NEAR_OFF) {
        if (!s_h->near_low_ms) s_h->near_low_ms = now;
        else if (now - s_h->near_low_ms > 2000) { s_h->near = false; s_h->near_low_ms = 0; }
    } else {
        s_h->near_low_ms = 0;
    }
}

/* F2 slice 3: eyes-free audio cue — proximity-driven beeps (rate + pitch rise as you close in). The raw
 * tone channel is not gated by the system mute, so the on-screen toggle is its own control. */
/* state: audio_lbl — "Audio cue" toggle accessory label */
/* state: audio_on — cue enabled (persisted "hunt_audio") */
/* state: beep_phase — beep-rate phase accumulator */
/* state: cue_lvl — §4.13 fix #4: low-passed proximity level (0..100) driving BOTH the
 * beep rate and pitch, so they glide with the trend instead of jumping
 * with the raw noisy pct sampled at each fire */

/* F2: radio mode + WiFi (AP) hunt target. WiFi RSSI comes from the monitor's live AP table (parser),
 * smoothed UI-side here (BLE does its own smoothing in ble.c). ONE radio at a time — the mode toggle
 * hands the 2.4 GHz radio between the BLE observer and the WiFi monitor. */
/* state: wifi — false = BLE devices, true = WiFi APs (see also s_h->lora) */
/* state: mode_lbl — mode toggle accessory ("BLE" / "WiFi" / "LoRa") */
/* state: range_row — LoRa pick view: "Range" row → survey-window picker (hidden otherwise) */
/* state: range_lbl — its accessory — the current survey window */

/* Device-detail hand-off + radio-ownership guard. s_h->scr is the hunt screen root: the ticks only DRIVE
 * the radio while it is the top-of-stack screen, so a pushed child (device detail / GATT) owns the radio
 * without the hunt tick fighting it. s_bh_ble_addr/type = the pinned BLE target's address, so tapping the
 * target name in the meter opens that device's detail panel. */
static uint8_t   s_bh_ble_addr[6];
static uint8_t   s_bh_ble_type;
static bool      s_bh_ble_have;    /* a BLE target address has been captured (pin in BLE mode) */

/* M9: LoRa energy-hunt mode. A third radio for Signal Hunt — direction-find a frequency (a
 * Band-Survey-detected signal) by its RSSI. When s_h->lora is set it OVERRIDES s_h->wifi. The target
 * is a frequency (no device list); entering from Band Survey presets it via nocsif_hunt_open_lora. */
/* state: lora — true = LoRa hunt mode (overrides s_h->wifi) */
/* state: lte, le — true = towers and phones, by LTE Mode's receiver: hunt_lte.h has the lists, its jobs and the level */
/* state: lora_targeted — a frequency has been chosen (meter) vs. still picking (survey list) */
/* state: lora_mhz — the chosen frequency, MHz */
/* state: wh_active — a WiFi transmitter is pinned */
/* state: wh_bssid — the target's MAC/BSSID (any kind) */
/* state: wh_ema — UI-smoothed target RSSI, dBm */
/* state: wh_have — at least one fresh reading captured */
/* state: wh_ema_seq — seq of the last packet folded into s_h->wh_ema (per PACKET, not per tick) */
/* WiFi Signal Hunt tracks any transmitter — AP, client (station), or probe-requester — not just APs.
 * s_h->wh_kind says which passive table drives the pinned target's live RSSI; the pick list is a unified,
 * strongest-first view across all three tables. */
/* wh_kind_t (WH_AP / WH_STA / WH_PROBE) is in apps/apps.h: ui.c's WiFi detail panel shares it. */
/* state: wh_kind — wh_kind_t of the pinned target (s_h->wh_gap_ms / s_h->wh_fresh_ms / s_h->wh_acc live
 * in the WiFi pointing block above hunt_bins_reset, which clears them) */

/* §4.14 — pick-list ORDER (strongest first) + the radio-aware RSSI scale + the "signal present" gate.
 * s_h->order maps a list slot (page*HUNT_PICK + row) to a module table index; rebuilt on every 500 ms pick
 * tick together with the rows, and read by the row tap, so a tap always lands on the device it shows.
 * The proximity scale (hunt_pct) runs from s_h->rssi_min to HUNT_RSSI_MAX: -100 dBm for BLE / WiFi; in LoRa
 * mode from the tracked noise floor (the LoRa looks block below), and a read only counts as transmitter
 * energy (a look; s_h->sig_ok) when it sits HUNT_LORA_SIG_DB above it. */
#define HUNT_LORA_FLOOR_DFLT (-100)
#define HUNT_LORA_SIG_DB     6     /* a read must clear the floor by this to count as transmitter energy */
/* state: wkind — WiFi mode: per-slot wh_kind_t, parallel to s_h->order */
/* state: rssi_min — bottom of the proximity scale for the active radio */
/* state: sig_ok — a real signal is present (LoRa: a look has been heard; BLE/WiFi: heard) */
/* state: lora_bw — the park RX bandwidth for the target = the survey's detection BW */

/* ---- LoRa looks: every 10 ms read, judged per 90 ms window ---------------------------------------- *
 * The hunt engine logs EVERY read into a ring (nocsif_lora_hunt_drain). Each fast tick drains the window and
 * calls it a LOOK when >= 2 reads (or one strong one) sit HUNT_LORA_SIG_DB over the floor: the look's value is
 * the mean of those reads, binned at the raw yaw like a WiFi packet. One path serves every emitter: a steady
 * carrier gives ~11 looks/s, a burst one look per window it covers, a TDMA radio one per frame (the old path
 * binned a burst's PEAK only at its end, only if a separate 500 ms check agreed, and a steady carrier once per
 * second - sim: 47% -> 80% within 30 deg on an 8 s spin at 915, short bursts no longer lost).
 * Level / hold: the % follows the looks (EMA) and HOLDS between them (hold-and-fade, as BLE / WiFi).
 * Floor: seeded from the survey corrected to the park BW (or the on-device reference ~-100 dBm @125 kHz,
 * ~-93 @500), follows quiet windows down in 0.5 dB steps, and may rise to the 10 s minimum of window medians
 * if it was seeded too low - never above the reference + 5 dB, so a steady signal is not swallowed.
 * State lives in PSRAM with the screen (static DRAM is the int-DMA pool). */
#define HUNT_LORA_DRAIN_MAX  64
#define HUNT_LORA_RISE_CAP   5.0f    /* dB over the BW reference the floor may rise to */
typedef struct hunt_lora_st {
    uint32_t cursor;              /* nocsif_lora_hunt_drain position */
    bool     have;                /* a look was heard for this target */
    float    level;               /* EMA of the looks, dBm (held between them) */
    int      peak, last;          /* strongest level / latest look, dBm */
    uint32_t on_ms;               /* lv_tick of the latest look */
    unsigned looks;
    float    floor;               /* noise floor, dBm (s_h->lora_floor = its rounding) */
    float    ref;                 /* receiver-floor reference at the park BW */
    int16_t  qmin_cur, qmin_prev; /* x2: window-median minimum, current / previous 5 s bucket */
    uint32_t qmin_t;
    float    span_khz;            /* the survey-measured signal width (0 = unknown: coarse bins / hand-off) */
    float    bsum; int bn;        /* the current burst's looks (its mean = the warmer/colder value) */
    int      bprev; bool bprev_ok;/* the previous burst's mean */
    int      bdelta; bool bdelta_ok;
    float    gsum; int gn;        /* gradient: looks since the last logged position (local mean) */
    float    prev_hd, turn_dps;   /* turn-rate tracker: spinning must not read as "target moving" */
    bool     prev_ok;
    uint32_t tick_ms, turn_ms;
} hunt_lora_st_t;
/* state: lh — PSRAM, allocated with the screen */

static void hunt_scale_reset(void)
{
    s_h->rssi_min = s_h->lora ? s_h->lora_floor : HUNT_RSSI_MIN;
    s_h->sig_ok   = false;
}
static float hunt_lora_floor_ref(float bw_khz)   /* measured on-device: ~-100 dBm @125 kHz, ~-93 @500 */
{
    return -100.0f + 10.0f * log10f((bw_khz > 1.0f ? bw_khz : 125.0f) / 125.0f);
}
/* The park bandwidth for a survey-detected signal: the survey's own RX BW (so the hunt hears exactly what the
 * survey saw), never narrower than 125 kHz (a narrow-window survey bin is then covered with margin). */
static float hunt_lora_park_bw(void)
{
    float bw = nocsif_lora_survey_rx_bw_khz();
    return bw < 125.0f ? 125.0f : bw > 500.0f ? 500.0f : bw;
}
/* Seed the LoRa floor from a band-survey snapshot (NULL / unsane -> the BW reference), then re-scale. The
 * survey floor was measured at the SURVEY's BW: correct it to the park BW. A busy survey window's median is
 * not the floor, so the seed is capped at the reference + 6 dB. Call after s_h->lora_bw is set. */
static void hunt_lora_floor_init(const nocsif_lora_survey_t *sv)
{
    float ref = hunt_lora_floor_ref(s_h->lora_bw), f = ref;
    if (sv && sv->sweeps > 0 && sv->floor < -60 && sv->floor > -140) {
        float sbw = nocsif_lora_survey_rx_bw_khz();
        f = (float)sv->floor + (sbw > 1.0f ? 10.0f * log10f(s_h->lora_bw / sbw) : 0.0f);
        if (f > ref + 6.0f)  f = ref + 6.0f;
        if (f < ref - 10.0f) f = ref - 10.0f;   /* a too-low seed reads noise as looks until the rise fixes it */
    }
    s_h->lora_floor = (int)lroundf(f);
    if (s_h->lh) { s_h->lh->floor = f; s_h->lh->ref = ref; s_h->lh->qmin_cur = s_h->lh->qmin_prev = INT16_MAX; s_h->lh->qmin_t = 0; }
    hunt_scale_reset();
}
/* A survey signal's measured width, kHz: span x the bin spacing - only when the bins are contiguous (spacing
 * <= the 500 kHz RX window); a coarse wide-range sweep samples one window per bin, so its span means nothing. */
static float hunt_lora_span_khz(const nocsif_lora_signal_t *sg)
{
    float bk = nocsif_lora_survey_bin_khz();
    return (sg && sg->span_bins > 0 && bk > 0.0f && bk <= 500.0f) ? (float)sg->span_bins * bk : 0.0f;
}
static void hunt_burst_reset(void);   /* fwd: the burst / breadcrumb layer below */
/* A new LoRa target (or none): forget the looks, the held level, the bursts; skip reads already queued. */
static void hunt_lora_target_reset(void)
{
    hunt_burst_reset();
    if (!s_h->lh) return;
    uint32_t cur = s_h->lh->cursor;
    memset(s_h->lh, 0, sizeof *s_h->lh);
    s_h->lh->cursor = cur;
    int16_t junk[HUNT_LORA_DRAIN_MAX];
    while (nocsif_lora_hunt_drain(&s_h->lh->cursor, junk, HUNT_LORA_DRAIN_MAX) == HUNT_LORA_DRAIN_MAX) { }
    s_h->lh->peak = s_h->lh->last = HUNT_RSSI_MIN;
    s_h->lh->floor = (float)s_h->lora_floor; s_h->lh->ref = hunt_lora_floor_ref(s_h->lora_bw);
    s_h->lh->qmin_cur = s_h->lh->qmin_prev = INT16_MAX;
}

/* ==== dense-environment · moving-target · LoRa-burst layer ======================================= *
 * (huntview_t / hunt_profile_t are declared with the motion-aware state above, so the dial code can use them.) */

/* ---- frequency profile: what the physics allows at this frequency ------------------------------ *
 * BLE / WiFi are 2.4 GHz. The SX1262 hunts anything 150-960 MHz, and three things change with frequency:
 * body SHADOWING (the spin's only source of direction: 20-30 dB at 2.4 GHz, ~10 dB at 915, nearly none below
 * ~400 MHz — so the needle leans on the position gradient instead), the FADING scale (samples closer than a
 * wavelength are multipath noise, so the gradient's sample spacing grows with λ), and WHAT typically transmits
 * there: short-range bursty ISM gear, hand-held / vehicle radios, phones, or a tower — which is not huntable
 * on foot, and the coaching says so instead of asking you to spin. The band map is the US plan. */
/* Sub-GHz profile of a frequency f (MHz) whose survey-measured width is span_khz (0 = unknown). */
static hunt_profile_t hunt_profile_lora(float f, float span)
{
    hunt_profile_t p = { HUNT_SHADOW_WEAK, HUNT_KIND_HANDHELD, 0.5f, 1.0f, true, TRN("sub-GHz"), 0, false };
    float lambda = 300.0f / (f > 1.0f ? f : 1.0f);              /* metres */
    p.spacing_m = lambda > 0.5f ? lambda : 0.5f;
    p.bursty = true;              /* sub-GHz is look-measured (see the LoRa looks block) */
    /* US band plan (+ the EU 868 LoRa / SRD sub-bands). First match wins. */
    static const struct { float lo, hi; uint8_t kind; const char *band; } k_bands[] = {
        { 162.40f, 162.56f, HUNT_KIND_TOWER,    TRN("weather radio") },
        { 150.0f,  174.0f,  HUNT_KIND_HANDHELD, TRN("VHF land-mobile") },
        { 174.0f,  216.0f,  HUNT_KIND_TOWER,    TRN("VHF TV") },
        { 216.0f,  225.0f,  HUNT_KIND_HANDHELD, TRN("VHF 220") },
        { 300.0f,  320.0f,  HUNT_KIND_ISM,      TRN("remotes / TPMS") },
        { 389.5f,  390.5f,  HUNT_KIND_ISM,      TRN("remotes 390") },
        { 225.0f,  380.0f,  HUNT_KIND_AERO,     TRN("aviation") },
        { 380.0f,  400.0f,  HUNT_KIND_HANDHELD, TRN("UHF trunked") },
        { 406.0f,  406.1f,  HUNT_KIND_BEACON,   TRN("406 beacon") },
        { 400.0f,  406.0f,  HUNT_KIND_HANDHELD, TRN("radiosonde") },
        { 433.05f, 434.79f, HUNT_KIND_ISM,      TRN("433 ISM") },
        { 406.1f,  450.0f,  HUNT_KIND_HANDHELD, TRN("UHF / 70 cm") },
        { 450.0f,  470.0f,  HUNT_KIND_HANDHELD, TRN("UHF land-mobile") },
        { 470.0f,  608.0f,  HUNT_KIND_TOWER,    TRN("UHF TV") },
        { 608.0f,  617.0f,  HUNT_KIND_LOCAL,    TRN("telemetry / mics") },
        { 617.0f,  652.0f,  HUNT_KIND_TOWER,    TRN("600 cell down") },
        { 652.0f,  663.0f,  HUNT_KIND_LOCAL,    TRN("wireless mics") },
        { 663.0f,  716.0f,  HUNT_KIND_PHONE,    TRN("cell uplink") },
        { 716.0f,  777.0f,  HUNT_KIND_TOWER,    TRN("700 cell down") },
        { 777.0f,  798.0f,  HUNT_KIND_PHONE,    TRN("cell uplink") },
        { 798.0f,  824.0f,  HUNT_KIND_HANDHELD, TRN("800 trunked") },
        { 824.0f,  849.0f,  HUNT_KIND_PHONE,    TRN("850 cell uplink") },
        { 849.0f,  851.0f,  HUNT_KIND_AERO,     TRN("air-ground") },
        { 867.0f,  868.6f,  HUNT_KIND_ISM,      TRN("868 ISM") },
        { 869.4f,  869.65f, HUNT_KIND_ISM,      TRN("868 ISM") },
        { 851.0f,  869.0f,  HUNT_KIND_TOWER,    TRN("800 trunked base") },
        { 869.0f,  894.0f,  HUNT_KIND_TOWER,    TRN("850 cell down") },
        { 894.0f,  896.0f,  HUNT_KIND_AERO,     TRN("air-ground") },
        { 896.0f,  901.0f,  HUNT_KIND_PHONE,    TRN("900 broadband up") },
        { 901.0f,  902.0f,  HUNT_KIND_HANDHELD, TRN("narrowband PCS") },
        { 902.0f,  928.0f,  HUNT_KIND_ISM,      TRN("915 ISM") },
        { 928.0f,  935.0f,  HUNT_KIND_TOWER,    TRN("paging") },
        { 935.0f,  960.1f,  HUNT_KIND_TOWER,    TRN("900 down / links") },
    };
    for (unsigned i = 0; i < sizeof k_bands / sizeof k_bands[0]; i++)
        if (f >= k_bands[i].lo && f < k_bands[i].hi) { p.kind = (hunt_kind_t)k_bands[i].kind; p.band = k_bands[i].band; break; }
    /* The survey's measured width overrides the band default when its bins were fine enough to measure it: a
     * signal <= 1 MHz wide inside a broadcast / cell band is not the tower (TV / LTE are 5-20 MHz) - it is local
     * equipment (a mic, telemetry); a >= 3 MHz one in a land-mobile band is broadband, i.e. a fixed site. */
    if (span > 0.0f && span <= 1000.0f && (p.kind == HUNT_KIND_TOWER || p.kind == HUNT_KIND_PHONE))
        { p.kind = HUNT_KIND_LOCAL; p.band = TR("narrow, local"); }
    else if (span >= 3000.0f && (p.kind == HUNT_KIND_HANDHELD || p.kind == HUNT_KIND_LOCAL))
        { p.kind = HUNT_KIND_TOWER; p.band = TR("wideband site"); }
    /* Spin weight (needle blend vs the walking gradient) from the sims: body shadow ~10 dB at 915 (a spin beats a
     * walk), ~6 dB at 433 (on par - better with the watch held to the chest), ~3 dB at VHF (chest hold or walk). A
     * tower's spin is local multipath, not its bearing: 0. A shared handset channel: weak. */
    if (f >= 800.0f)      { p.shadow = HUNT_SHADOW_STRONG; p.bin_weight = 1.0f; }
    else if (f >= 380.0f) { p.shadow = HUNT_SHADOW_WEAK; p.bin_weight = 0.6f; }
    else                  { p.shadow = HUNT_SHADOW_NONE; p.bin_weight = 0.4f; }
    if (p.kind == HUNT_KIND_TOWER || p.kind == HUNT_KIND_AERO) p.bin_weight = 0.0f;
    else if (p.kind == HUNT_KIND_PHONE)                         p.bin_weight = 0.3f;
    p.chest = f < 500.0f;         /* a smaller circle + tighter body coupling: the shadow is the signal (sim) */
    /* % scale: off-band the antenna + its 915 match lose ~5-10 dB net (partly repaid by lower path loss), and a
     * watt-level radio / beacon / handset reads far hotter than a mW ISM device. First pass - tune on-device. */
    p.scale_off = f >= 850.0f ? 0 : f >= 600.0f ? -4 : f >= 380.0f ? -6 : -8;
    if (p.kind == HUNT_KIND_HANDHELD)                                  p.scale_off += 15;
    else if (p.kind == HUNT_KIND_BEACON || p.kind == HUNT_KIND_PHONE)  p.scale_off += 10;
    return p;
}

static hunt_profile_t hunt_profile(void)
{
    if (s_h->lora) return hunt_profile_lora(s_h->lora_mhz, s_h->lh ? s_h->lh->span_khz : 0.0f);
    hunt_profile_t p = { HUNT_SHADOW_STRONG, HUNT_KIND_ISM, 0.5f, 1.0f, false, NULL, 0, false };
    /* 2.4 GHz: BLE / WiFi. BLE adverts are always bursty; a WiFi AP beacons steadily (not bursty) but a client /
     * probe transmits only when active, so it is as sporadic as a BLE advertiser and gets the same treatment. */
    p.bursty = s_h->wifi ? (s_h->wh_kind != WH_AP) : !hunt_lte_tgt(false);   /* a tower is there all the time, a phone now and then */
    return p;
}

/* ---- adaptive windows: how fast the map forgets ------------------------------------------------ *
 * Standing + sweeping: slow. Walking: fast. Target judged MOVING: faster still, shorter fit window. LoRa:
 * measured in BURSTS — a bin must outlive several inter-burst gaps, or a packet-a-minute beacon maps nothing. */
/* state: burst_gap_ms — learned LoRa inter-burst interval (0 = unknown yet) */
static void hunt_windows_update(void)
{
    float    rate = s_h->walking ? HUNT_DECAY_WALK_DBS  : HUNT_DECAY_STILL_DBS;
    uint32_t ttl  = s_h->walking ? HUNT_BIN_TTL_WALK_MS : HUNT_BIN_TTL_STILL_MS;
    uint32_t win  = HUNT_GRAD_WIN_MS;
    if (s_h->tgt_moving) { rate *= 3.0f; ttl /= 3; win = 15000; }
    /* LoRa standing still: the coaching asks for slow turns (20-40 s), and a 7.5 s recency tau weighed the first
     * half of such a turn out of the fit (sim, busy LoRa 40 s turn: 62% -> 77% within 30 deg at tau 20 s). */
    if (s_h->lora && !s_h->walking && !s_h->tgt_moving && rate > HUNT_LORA_STILL_DBS) rate = HUNT_LORA_STILL_DBS;
    if (s_h->lora && s_h->burst_gap_ms > 0) {
        float r = 6.0f / ((float)s_h->burst_gap_ms / 1000.0f);   /* ~6 dB per gap → gone after ~4 gaps */
        if (r < 0.05f) r = 0.05f; if (r > rate) r = rate;
        rate = r;
        uint32_t t = s_h->burst_gap_ms * 4; if (t < 15000) t = 15000; if (t > 600000) t = 600000;
        if (t > ttl) ttl = t;
        uint32_t w = s_h->burst_gap_ms * 8; if (w < win) w = win;  if (w > 600000) w = 600000;
        win = w;
    }
    hunt_profile_t prof = hunt_profile();
    if (prof.bursty && !s_h->lora) {
        /* bursty 2.4 GHz source (P1) — BLE adverts, or a WiFi station / probe: keep a sector's samples alive
         * and weighted across several packet gaps so a sparse / randomized emitter's map doesn't thin out
         * between packets. Only ever SLOWER than the motion-chosen rate (a fast emitter keeps the walking/still
         * rate); extend the sample TTL + fit window to the learned interval. A WiFi AP is not bursty (steady
         * beacons) and skips this. */
        uint32_t gap = s_h->lte ? s_h->le.gap_ms : s_h->wifi ? s_h->wh_gap_ms : s_h->ble_gap_ms;
        if (gap > 0) {
            float r = 6.0f / ((float)gap / 1000.0f);             /* recency-weight tau (6 dB / rate) >= one gap */
            if (r < 0.05f) r = 0.05f; if (r > rate) r = rate;
            rate = r;
            uint32_t t = gap * 6;  if (t < ttl) t = ttl; if (t > 120000) t = 120000; ttl = t;
            uint32_t w = gap * 10; if (w < win) w = win; if (w > 120000) w = 120000; win = w;
        }
    }
    s_h->decay_dbs = rate; s_h->ttl_ms = ttl; s_h->grad_win_ms = win;
    s_h->pos_min_m = prof.spacing_m;
}

/* ---- moving-target judgement ------------------------------------------------------------------- *
 * Standing still, a swing of 6 dB+ over 5 s can only be the target moving. While we move, the tell is
 * inconsistency: the gradient fit's residual climbs when the field it is fitting keeps changing. */
static void hunt_target_judge(uint32_t now, int smoothed, bool heard)
{
    if (hunt_lte_tgt(false)) { s_h->tgt_moving = false; return; }      /* a tower stays where it is */
    const int swing = s_h->lte ? 10 : 6;     /* dB; a phone changes its power by itself, too */
    bool evidence = false;
    bool i_still  = !s_h->walking && !s_h->track && (now - s_h->step_move_ms > 3000);
    /* LoRa: a 6 dB swing while TURNING is the body shadow the slow-turn coaching asks for, not the target
     * moving (judged moving, the map's memory drops 3x mid-turn). BLE / WiFi unchanged. */
    if (s_h->lora && s_h->lh && s_h->lh->turn_ms && now - s_h->lh->turn_ms < 5000) i_still = false;
    if (heard && i_still && s_h->hist_n > 10) {
        int old = s_h->hist[((int)s_h->hist_w - 11 + HUNT_HIST_N) % HUNT_HIST_N];   /* 5 s ago */
        if (abs(smoothed - old) >= swing) evidence = true;
    }
    if (s_h->grad_have && s_h->grad_rms > 9.0f) evidence = true;
    if (evidence) {
        if (!s_h->tgt_moving) ESP_LOGI(TAG, "hunt: target judged moving - short memory");
        s_h->tgt_moving = true; s_h->tgt_moving_ms = now;
    } else if (s_h->tgt_moving && now - s_h->tgt_moving_ms > 10000) {
        s_h->tgt_moving = false;
        ESP_LOGI(TAG, "hunt: target steady again");
    }
}

/* ---- LoRa bursts + breadcrumbs ----------------------------------------------------------------- *
 * For LoRa the unit of information is a BURST, not a tick: between packets the feed is noise floor. A rising
 * edge above the floor gate opens a burst; its PEAK (with the heading + position at the peak) is committed
 * when it ends — or every second for a continuous carrier. Commits feed the bins, the gradient and the
 * inter-burst interval that sizes the windows. The strongest recent burst and the latest one are kept as
 * breadcrumbs: while the emitter is quiet, the needle leads you back to where it was strongest. A record per
 * frequency survives target switches so the survey list can say where each signal was last heard. */

static void hunt_burst_reset(void)
{
    s_h->in_burst = false; s_h->burst_best.valid = s_h->burst_last.valid = false;
    s_h->burst_tn = 0; s_h->burst_gap_ms = 0; s_h->burst_count = 0; s_h->quiet = false;
}

static hunt_freq_rec_t *hunt_freq_rec_find(float mhz, bool create, uint32_t now)
{
    hunt_freq_rec_t *free_ = NULL, *oldest = NULL;
    for (int i = 0; i < HUNT_FREQ_REC_N; i++) {
        hunt_freq_rec_t *r = &s_h->freq_rec[i];
        if (r->mhz > 0.0f && fabsf(r->mhz - mhz) < 0.3f) return r;
        if (r->mhz <= 0.0f) { if (!free_) free_ = r; }
        else if (!oldest || r->last_ms < oldest->last_ms) oldest = r;
    }
    if (!create) return NULL;
    hunt_freq_rec_t *r = free_ ? free_ : oldest;
    memset(r, 0, sizeof *r); r->mhz = mhz; r->last_ms = now;
    return r;
}

static void hunt_burst_commit(uint32_t now)
{
    hunt_burst_t b = { true, s_h->burst_x, s_h->burst_y, s_h->burst_hd, s_h->burst_peak, now };
    s_h->burst_last = b;
    if (!s_h->burst_best.valid || b.rssi >= s_h->burst_best.rssi || now - s_h->burst_best.t > s_h->ttl_ms)
        s_h->burst_best = b;
    s_h->burst_times[s_h->burst_tn % 6] = now; s_h->burst_tn++; s_h->burst_count++;
    int n = s_h->burst_tn < 6 ? s_h->burst_tn : 6;
    if (n >= 3) {                                   /* median gap of the recent commits */
        uint32_t gaps[5]; int g = 0;
        for (int i = 1; i < n; i++) {
            uint32_t a = s_h->burst_times[(s_h->burst_tn - n + i - 1) % 6];
            uint32_t c = s_h->burst_times[(s_h->burst_tn - n + i) % 6];
            gaps[g++] = c - a;
        }
        for (int i = 1; i < g; i++) { uint32_t v = gaps[i]; int j = i - 1; while (j >= 0 && gaps[j] > v) { gaps[j + 1] = gaps[j]; j--; } gaps[j + 1] = v; }
        uint32_t gap = gaps[g / 2]; if (gap < 1000) gap = 1000;
        s_h->burst_gap_ms = gap;
    }
    hunt_freq_rec_t *r = hunt_freq_rec_find(s_h->lora_mhz, true, now);
    if (r) { if (!r->best.valid || b.rssi >= r->best.rssi) r->best = b; r->last_ms = now; }
    ESP_LOGI(TAG, "hunt: burst #%d %d dBm at (%d,%d) m hd %d, gap %u ms", s_h->burst_count, b.rssi,
             (int)b.x, (int)b.y, (int)b.hd, (unsigned)s_h->burst_gap_ms);
}

/* Fast tick, LoRa mode: feed this window's LOOK (or its absence) to the burst tracker. A burst is a run of
 * looks; it ends after HUNT_BURST_END_TICKS windows without one and commits its peak (with the heading +
 * position at the peak) for the breadcrumbs + the gap learner. A continuous emitter commits its best look of
 * each second instead. The bins are fed per look by hunt_lora_look_tick, not from here. Each completed
 * burst's MEAN is compared with the previous one: the warmer / colder line between bursts. */
static void hunt_burst_tick(bool look, int val, uint32_t now)
{
    if (!s_h->in_burst) {
        if (!look) return;
        s_h->in_burst = true; s_h->burst_peak = val; s_h->burst_hd = s_h->hd_raw;   /* raw yaw: no smoothing lag */
        s_h->burst_x = s_h->px; s_h->burst_y = s_h->py; s_h->burst_t0 = now; s_h->burst_commit_ms = 0; s_h->burst_low = 0;
        if (s_h->lh) { s_h->lh->bsum = (float)val; s_h->lh->bn = 1; }
        return;
    }
    if (look) {
        s_h->burst_low = 0;
        if (s_h->lh) { s_h->lh->bsum += (float)val; s_h->lh->bn++; }
        if (val > s_h->burst_peak) { s_h->burst_peak = val; s_h->burst_hd = s_h->hd_raw; s_h->burst_x = s_h->px; s_h->burst_y = s_h->py; }
        if (now - s_h->burst_t0 > 3000 && now - (s_h->burst_commit_ms ? s_h->burst_commit_ms : s_h->burst_t0) >= HUNT_BURST_CONT_MS) {
            /* continuous emitter: commit the best look of the last second, then start the next second */
            hunt_burst_commit(now); s_h->burst_commit_ms = now;
            s_h->burst_peak = val; s_h->burst_hd = s_h->hd_raw; s_h->burst_x = s_h->px; s_h->burst_y = s_h->py;
            if (s_h->lh) { s_h->lh->bsum = 0.0f; s_h->lh->bn = 0; }   /* a carrier is not a burst: no warmer / colder */
        }
        return;
    }
    if (++s_h->burst_low < HUNT_BURST_END_TICKS) return;
    s_h->in_burst = false;
    bool carrier = s_h->burst_commit_ms != 0;
    if (!(carrier && now - s_h->burst_commit_ms < HUNT_BURST_CONT_MS)) hunt_burst_commit(now);   /* else: just committed */
    if (s_h->lh && !carrier && s_h->lh->bn > 0) {
        int m = (int)lroundf(s_h->lh->bsum / (float)s_h->lh->bn);
        if (s_h->lh->bprev_ok) { s_h->lh->bdelta = m - s_h->lh->bprev; s_h->lh->bdelta_ok = true; }
        s_h->lh->bprev = m; s_h->lh->bprev_ok = true;
    }
}

/* Quiet = the emitter has been silent for well over its gap AND you have walked >= 3 m from where its
 * strongest burst was heard: then the needle leads back there (the breadcrumb). Standing put, a quiet
 * emitter is hold-and-fade instead (the fitted bearing held, fading) - the heading faced at one burst's
 * peak is a worse bearing than the fit over all of them. */
static bool hunt_burst_bearing(float *brg, float *dist_m);
static bool hunt_burst_quiet_now(uint32_t now)
{
    if (!s_h->lora || !s_h->burst_last.valid || s_h->in_burst) return false;
    uint32_t q = s_h->burst_gap_ms ? s_h->burst_gap_ms * 2 : 5000;
    if (q < 5000) q = 5000;
    if (now - s_h->burst_last.t <= q) return false;
    float bb, bd;
    return hunt_burst_bearing(&bb, &bd) && bd >= 3.0f;
}

/* Bearing (yaw frame) + distance from here to where the strongest recent burst was heard; the heading we
 * faced at the burst if we have not moved since. */
static bool hunt_burst_bearing(float *brg, float *dist_m)
{
    if (!s_h->burst_best.valid) return false;
    float dx = s_h->burst_best.x - s_h->px, dy = s_h->burst_best.y - s_h->py;
    float d = sqrtf(dx * dx + dy * dy);
    *dist_m = d;
    *brg = (d >= 3.0f) ? ang_norm360(atan2f(dx, dy) * 180.0f / (float)M_PI) : s_h->burst_best.hd;
    return true;
}

/* Fast tick, LoRa: drain the 10 ms reads since the last tick and turn them into (at most) one LOOK - see the
 * LoRa looks block by hunt_scale_reset. Feeds the bins (raw yaw), the gradient (local mean), the burst layer,
 * the held level / %, and the floor tracker. Also tracks the turn rate for hunt_target_judge. */
#define HUNT_LORA_LOOK_N 16      /* reads judged per look (~160 ms); older ones were heard at an unknown heading */
static float ang_shortest(float target, float cur);   /* fwd: the angle helpers sit with the dial code below */
static void hunt_lora_look_tick(uint32_t now)
{
    if (!s_h->lh) return;
    if (s_h->hd_have) {                                     /* turn rate, deg/s (EMA): spinning is not "target moving" */
        if (s_h->lh->prev_ok && now > s_h->lh->tick_ms) {
            float dps = fabsf(ang_shortest(s_h->hd_raw, s_h->lh->prev_hd)) * 1000.0f / (float)(now - s_h->lh->tick_ms);
            s_h->lh->turn_dps += (dps - s_h->lh->turn_dps) * 0.25f;
            if (s_h->lh->turn_dps > 4.0f) s_h->lh->turn_ms = now;
        }
        s_h->lh->prev_hd = s_h->hd_raw; s_h->lh->prev_ok = true; s_h->lh->tick_ms = now;
    }
    int16_t r[HUNT_LORA_DRAIN_MAX];
    int n = nocsif_lora_hunt_drain(&s_h->lh->cursor, r, HUNT_LORA_DRAIN_MAX);
    if (n <= 0 || !nocsif_lora_hunting()) return;           /* no reads (retune / engine down): judge nothing */

    /* the look: the newest reads over the gate */
    const int gate = (int)lroundf((s_h->lh->floor + (float)HUNT_LORA_SIG_DB) * 2.0f);   /* x2 (0.5 dB units) */
    int first = n > HUNT_LORA_LOOK_N ? n - HUNT_LORA_LOOK_N : 0;
    int cnt = 0, mx = -32768; long sum = 0;
    for (int i = first; i < n; i++)
        if (r[i] >= gate) { cnt++; sum += r[i]; if (r[i] > mx) mx = r[i]; }
    const bool look = cnt >= 2 || (cnt == 1 && mx >= gate + 8);          /* two reads over, or one 4 dB over */
    const int  val  = look ? (int)lroundf((float)sum / (float)cnt / 2.0f) : 0;

    /* the floor: every window's median; quiet windows pull it down, the 10 s minimum may lift it (capped) */
    int16_t s[HUNT_LORA_DRAIN_MAX];
    memcpy(s, r, (size_t)n * sizeof s[0]);
    for (int i = 1; i < n; i++) { int16_t v = s[i]; int j = i - 1; while (j >= 0 && s[j] > v) { s[j + 1] = s[j]; j--; } s[j + 1] = v; }
    const int16_t med = s[n / 2];
    if (!look && (float)med * 0.5f < s_h->lh->floor) {
        s_h->lh->floor -= 0.5f;
        if (s_h->lh->floor < (float)med * 0.5f) s_h->lh->floor = (float)med * 0.5f;
        if (s_h->lh->floor < s_h->lh->ref - 20.0f) s_h->lh->floor = s_h->lh->ref - 20.0f;
    }
    if (med < s_h->lh->qmin_cur) s_h->lh->qmin_cur = med;
    if (!s_h->lh->qmin_t) s_h->lh->qmin_t = now;
    if (now - s_h->lh->qmin_t >= (s_h->lh->qmin_prev == INT16_MAX ? 2000u : 5000u)) {   /* first check early */
        int16_t m = s_h->lh->qmin_cur < s_h->lh->qmin_prev ? s_h->lh->qmin_cur : s_h->lh->qmin_prev;
        float cap = s_h->lh->ref + HUNT_LORA_RISE_CAP;
        if (m != INT16_MAX && (float)m * 0.5f > s_h->lh->floor + 1.0f && s_h->lh->floor < cap) {
            s_h->lh->floor = (float)m * 0.5f < cap ? (float)m * 0.5f : cap;
            ESP_LOGI(TAG, "hunt: LoRa floor up to %.1f dBm (seeded low)", (double)s_h->lh->floor);
        }
        s_h->lh->qmin_prev = s_h->lh->qmin_cur; s_h->lh->qmin_cur = INT16_MAX; s_h->lh->qmin_t = now;
    }
    s_h->lora_floor = (int)lroundf(s_h->lh->floor);
    s_h->rssi_min   = s_h->lora_floor;

    if (look) {
        s_h->lh->level = s_h->lh->have ? s_h->lh->level + ((float)val - s_h->lh->level) * 0.35f : (float)val;
        if (!s_h->lh->have || val > s_h->lh->peak) s_h->lh->peak = val;
        s_h->lh->last = val; s_h->lh->on_ms = now; s_h->lh->looks++; s_h->lh->have = true;
        if (s_h->hd_have) {
            hunt_bin_sample(hunt_bin_of(s_h->hd_raw), (float)val, now);      /* every look, at the raw yaw */
            /* gradient: local-mean power over the path since the last logged position (one look is fading-
             * dominated; the map's per-bin median handles that for the bins) */
            if (s_h->lh->gn >= 64) { s_h->lh->gsum *= 0.5f; s_h->lh->gn /= 2; }
            s_h->lh->gsum += (float)val; s_h->lh->gn++;
            if (hunt_pos_push(s_h->px, s_h->py, (int)lroundf(s_h->lh->gsum / (float)s_h->lh->gn), now)) { s_h->lh->gsum = 0.0f; s_h->lh->gn = 0; }
        }
    }
    hunt_burst_tick(look, val, now);
}

/* ---- "what's in front of me": one lobe per visible BLE device --------------------------------- *
 * During any partial turn on the pick list, every visible device's fresh RSSI goes into ITS OWN heading
 * histogram (PSRAM, keyed by address). A device whose lobe peaks where you face now is tagged "ahead" and
 * floats to the top — the restaurant answer to "which of these 40 is the one". */
#define HUNT_LOBE_N 48
typedef struct hunt_lobe { uint8_t addr[6]; bool used; int8_t bin[HUNT_BINS]; uint16_t seen; uint16_t frames; uint32_t ms; } hunt_lobe_t;
/* state: lobe — PSRAM (HUNT_LOBE_N), allocated with the screen */

static hunt_lobe_t *hunt_lobe_find(const uint8_t addr[6], bool create, uint32_t now)
{
    if (!s_h->lobe) return NULL;
    hunt_lobe_t *free_ = NULL, *oldest = NULL;
    for (int i = 0; i < HUNT_LOBE_N; i++) {
        hunt_lobe_t *l = &s_h->lobe[i];
        if (l->used && memcmp(l->addr, addr, 6) == 0) return l;
        if (!l->used) { if (!free_) free_ = l; }
        else if (!oldest || l->ms < oldest->ms) oldest = l;
    }
    if (!create) return NULL;
    hunt_lobe_t *l = free_ ? free_ : oldest;
    memset(l, 0, sizeof *l); memcpy(l->addr, addr, 6); l->used = true; l->ms = now;
    return l;
}

static void hunt_lobes_tick(uint32_t now)
{
    if (!s_h->lobe || !s_h->hd_have || !hunt_is_ble()) return;
    int hb = hunt_bin_of(s_h->hd_smooth);
    int n = nocsif_ble_dev_count();
    for (int i = 0; i < n && i < HUNT_LOBE_N; i++) {
        nocsif_ble_dev_t d;
        if (!nocsif_ble_dev_get(i, &d) || d.age_ms > 3000) continue;
        hunt_lobe_t *l = hunt_lobe_find(d.addr, true, now);
        if (!l) continue;
        if (l->seen && l->frames == d.frames) continue;          /* nothing new from it */
        l->frames = d.frames; l->ms = now;
        if (!(l->seen & (1u << hb)) || d.rssi >= l->bin[hb]) l->bin[hb] = d.rssi;
        else l->bin[hb] = (int8_t)(l->bin[hb] + (d.rssi - l->bin[hb]) / 2);
        l->seen |= (uint16_t)(1u << hb);
    }
}

/* "ahead": its lobe peaks within one sector of where we face, over 3+ mapped sectors with 4 dB+ of contrast. */
static bool hunt_lobe_ahead(const uint8_t addr[6])
{
    hunt_lobe_t *l = hunt_lobe_find(addr, false, 0);
    if (!l || !s_h->hd_have) return false;
    int cnt = 0, mx = -128, mn = 127;
    for (int b = 0; b < HUNT_BINS; b++) if (l->seen & (1u << b)) { cnt++; if (l->bin[b] > mx) mx = l->bin[b]; if (l->bin[b] < mn) mn = l->bin[b]; }
    if (cnt < 3 || mx - mn < 4) return false;
    int hb = hunt_bin_of(s_h->hd_smooth);
    for (int k = -1; k <= 1; k++) {
        int b = (hb + k + HUNT_BINS) % HUNT_BINS;
        if ((l->seen & (1u << b)) && l->bin[b] >= mx - 2) return true;
    }
    return false;
}

/* ---- address-rotation re-pin (BLE) ------------------------------------------------------------ *
 * iPhones and tags rotate their random address every ~15 min, and the pinned target simply vanishes. While the
 * target is heard, its advertising FINGERPRINT (everything except the address) is refreshed; when it goes quiet,
 * exactly ONE freshly-appeared device with the same fingerprint at a similar level is re-pinned in its place,
 * and the map is kept. Two candidates = no re-pin (a room full of iPhones must not swap the target). */

static bool hunt_fp_match(const hunt_fp_t *f, const nocsif_ble_dev_t *d)
{
    return f->company_ok == d->company_ok && (!f->company_ok || f->company == d->company) &&
           f->uuid16 == d->uuid16 && f->n_uuid == d->n_uuid && f->appearance == d->appearance &&
           f->adv_len == d->adv_len && f->rsp_len == d->rsp_len && f->tracker == d->tracker &&
           strcmp(f->name, d->name) == 0;
}

static void hunt_repin_tick(const huntview_t *v, uint32_t now)
{
    if (!hunt_is_ble() || !s_bh_ble_have) return;
    int n = nocsif_ble_dev_count();
    if (v->heard && v->age_ms < 2000) {                       /* heard: refresh the fingerprint */
        for (int i = 0; i < n; i++) {
            nocsif_ble_dev_t d;
            if (!nocsif_ble_dev_get(i, &d) || memcmp(d.addr, s_bh_ble_addr, 6) != 0) continue;
            s_h->fp.company = d.company; s_h->fp.company_ok = d.company_ok; s_h->fp.uuid16 = d.uuid16;
            s_h->fp.n_uuid = d.n_uuid; s_h->fp.appearance = d.appearance; s_h->fp.adv_len = d.adv_len;
            s_h->fp.rsp_len = d.rsp_len; s_h->fp.tracker = d.tracker; s_h->fp.rssi = v->smoothed;
            s_h->fp.tx_pwr = d.tx_pwr; s_h->fp.tx_pwr_ok = d.tx_pwr_ok;
            snprintf(s_h->fp.name, sizeof s_h->fp.name, "%s", d.name);
            s_h->fp.valid = true;
            return;
        }
        return;
    }
    if (!s_h->fp.valid || v->age_ms == 0xFFFFFFFFu || v->age_ms < 4000) return;
    int ncand = 0; nocsif_ble_dev_t cd;
    for (int i = 0; i < n; i++) {
        nocsif_ble_dev_t d;
        if (!nocsif_ble_dev_get(i, &d)) continue;
        if (memcmp(d.addr, s_bh_ble_addr, 6) == 0 || d.age_ms > 2000 || d.frames > 40) continue;
        if (!hunt_fp_match(&s_h->fp, &d) || abs((int)d.rssi - s_h->fp.rssi) > 10) continue;
        cd = d; ncand++;
    }
    if (ncand != 1) return;
    char label[32];                                   /* copy first: set_target's own buffer is the source */
    snprintf(label, sizeof label, "%s", nocsif_ble_hunt_target_str());
    nocsif_ble_hunt_set_target(cd.addr, cd.addr_type, label);
    memcpy(s_bh_ble_addr, cd.addr, 6); s_bh_ble_type = cd.addr_type;
    s_h->repin_ms = now;
    ESP_LOGI(TAG, "hunt: target address rotated -> re-pinned %02x:%02x:%02x (%d dBm), map kept",
             cd.addr[5], cd.addr[4], cd.addr[3], cd.rssi);
}

static float ang_norm360(float a) { while (a < 0.0f) a += 360.0f; while (a >= 360.0f) a -= 360.0f; return a; }
static float ang_shortest(float target, float cur)   /* signed smallest (target-cur), -180..180 */
{
    float d = target - cur;
    while (d > 180.0f)  d -= 360.0f;
    while (d < -180.0f) d += 360.0f;
    return d;
}

/* Continuous peak bearing: circular mean of the seen bins weighted by strength² (emphasise the lobe) —
 * so the needle points at a smoothly-moving angle instead of snapping to the nearest 30° bin. Returns
 * false until at least one bin is mapped. */
/* Spin bearing: weighted first-harmonic fit  r(t) = A + Bc*cos t + Bs*sin t  over the swept bins. It uses BOTH
 * the strong side and the body-shadow null (the deepest, most informative feature), and — unlike the old
 * positive-weight vector sum — is not pulled toward whichever arc happened to be swept. Weighted least squares
 * stays unbiased for any weights, so recency only costs variance. Until the sweep spans 150°+ (an arc can't
 * constrain a full-circle fit), or if the fit is flat (< 0.5 dB), it answers with the strongest bin. */
static float hunt_det3(const float m[3][3])
{
    return m[0][0] * (m[1][1] * m[2][2] - m[1][2] * m[2][1])
         - m[0][1] * (m[1][0] * m[2][2] - m[1][2] * m[2][0])
         + m[0][2] * (m[1][0] * m[2][1] - m[1][1] * m[2][0]);
}

/* state: fit_amp — last spin fit's first-harmonic amplitude, dB (-1 = no full-circle fit) */

static bool hunt_peak_bearing(float *out)
{
    s_h->fit_amp = -1.0f;
    if (!s_h->binbuf) return false;
    float S[3][3] = { { 0 } }, v[3] = { 0 };
    bool  on[HUNT_BINS];
    int   nb = 0, best = -1;
    for (int i = 0; i < HUNT_BINS; i++) {
        on[i] = s_h->bin_seen[i] && s_h->binbuf[i].w > 0.0f;
        if (!on[i]) continue;
        nb++;
        if (best < 0 || s_h->bin[i] > s_h->bin[best]) best = i;
        float a = (float)(i * 30) * (float)M_PI / 180.0f;
        float f[3] = { 1.0f, cosf(a), sinf(a) }, w = s_h->binbuf[i].w;
        for (int r = 0; r < 3; r++) {
            v[r] += w * f[r] * s_h->bin[i];
            for (int c = 0; c < 3; c++) S[r][c] += w * f[r] * f[c];
        }
    }
    if (nb == 0) return false;
    const float fallback = (float)(best * 30);
    int gap = 0, maxgap = 0;                 /* sweep coverage = 360° minus the widest unswept run (wraps) */
    for (int k = 0; k < 2 * HUNT_BINS; k++) {
        if (on[k % HUNT_BINS]) { if (gap > maxgap) maxgap = gap; gap = 0; } else gap++;
    }
    if (nb < 3 || 360 - maxgap * 30 < 150) { *out = fallback; return true; }
    float det = hunt_det3(S);
    if (fabsf(det) < 1e-6f) { *out = fallback; return true; }
    float m1[3][3], m2[3][3];                /* Cramer: Bc / Bs = column 1 / 2 replaced by v */
    for (int r = 0; r < 3; r++) for (int c = 0; c < 3; c++) { m1[r][c] = S[r][c]; m2[r][c] = S[r][c]; }
    for (int r = 0; r < 3; r++) { m1[r][1] = v[r]; m2[r][2] = v[r]; }
    float bc = hunt_det3(m1) / det, bs = hunt_det3(m2) / det;
    s_h->fit_amp = sqrtf(bc * bc + bs * bs);
    if (s_h->fit_amp < 0.5f) { *out = fallback; return true; }
    *out = ang_norm360(atan2f(bs, bc) * 180.0f / (float)M_PI);
    return true;
}

/* Accent brightened by proximity t (0..1): dim accent → bright accent. "Strength lives in the one element
 * you're already reading for direction" — the needle's colour + glow ramp as the signal climbs. */
static lv_color_t hunt_accent_bright(float t)
{
    uint32_t a = nocsif_accent_rgb();
    int r = (a >> 16) & 0xFF, g = (a >> 8) & 0xFF, b = a & 0xFF;
    if (t < 0.0f) t = 0.0f; if (t > 1.0f) t = 1.0f;
    r += (int)((238 - r) * t * 0.92f);
    g += (int)((238 - g) * t * 0.92f);
    b += (int)((238 - b) * t * 0.92f);
    return lv_color_hex(((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b);
}

/* ---- filled compass needle (redesign) ----------------------------------------------- *
 * The v1 needle was a stroke-only lv_line kite — thin, hollow, and it photographed with RGB fringing. We
 * draw a FILLED, tapered needle straight into an ARGB8888 PSRAM canvas instead (the orrery's proven
 * direct-buffer technique: no lv_draw_sw_* per frame, and — unlike v1's earlier attempt — no bitmap-rotate
 * resample that would starve the audio task). A fine point at the hub (so no centre square), a bulge in the
 * first third, tapering to a fine tip. Redrawn head-up each fast tick; colour + opacity ramp with proximity. */
#define HUNT_NDL_HALF 6.4f      /* max half-width of the needle body, px */

/* One needle pixel into the ARGB8888 buffer (B,G,R,A in memory), keeping the strongest coverage so the
 * oversampled spans anti-alias the edges without dark seams where they overlap. */
NOCSIF_HOT static inline void hunt_ndl_px(uint8_t *buf, int dim, size_t stride, int x, int y,
                               uint8_t r, uint8_t g, uint8_t b, uint8_t a)
{
    if ((unsigned)x >= (unsigned)dim || (unsigned)y >= (unsigned)dim) return;
    uint8_t *p = buf + (size_t)y * stride + (size_t)x * 4;
    if (a > p[3]) { p[0] = b; p[1] = g; p[2] = r; p[3] = a; }
}

/* Rasterise the needle at `ang_deg` (0 = up) from the canvas centre outward to `len` px. Walk the spine,
 * laying an anti-aliased perpendicular span whose half-width tapers per the profile — cheap and gap-free. */
NOCSIF_HOT static void hunt_needle_draw(uint8_t *buf, int dim, size_t stride, float ang_deg, float len,
                             lv_color_t col, uint8_t max_a)
{
    memset(buf, 0, stride * (size_t)dim);                 /* clear to transparent */
    float th = ang_deg * (float)M_PI / 180.0f;
    float dx = sinf(th), dy = -cosf(th);                  /* unit along the needle (0 deg = up) */
    float px = -dy, py = dx;                              /* unit perpendicular */
    float c  = (float)dim * 0.5f;
    uint8_t r = col.red, g = col.green, b = col.blue;
    for (float s = 0.0f; s <= len; s += 0.5f) {
        float t = s / len;                                /* 0 at hub .. 1 at tip */
        float hw = (t < 0.28f) ? 1.1f + (HUNT_NDL_HALF - 1.1f) * (t / 0.28f)
                               : HUNT_NDL_HALF * powf((1.0f - t) / 0.72f, 0.85f);
        float ox = c + dx * s, oy = c + dy * s;
        for (float u = -hw; u <= hw; u += 0.5f) {
            float cov = hw - fabsf(u);                    /* ~1px anti-aliased edge */
            if (cov > 1.0f) cov = 1.0f; else if (cov < 0.0f) cov = 0.0f;
            hunt_ndl_px(buf, dim, stride, (int)lroundf(ox + px * u), (int)lroundf(oy + py * u),
                        r, g, b, (uint8_t)(cov * (float)max_a));
        }
    }
}

/* Repaint the v2 compass (head-up: you face UP). Fill each calibration dot grey as its 30° sector is swept
 * (accent over the emitter); point the FILLED needle at the strongest bearing and BRIGHTEN it with
 * proximity. Called on the ~90 ms tick with the live proximity (0..100) + whether the target is currently
 * heard. Cheap (repositions the dots + redraws the small needle canvas). */
/* ---- hold-and-fade (BLE / WiFi / LoRa) ------------------------------------------------------------ *
 * When the target goes quiet the dial does not snap to "waiting": the % holds its last value (dimmed), the
 * audio rests, and the needle stays on the last bearing while it fades grey over HUNT_FADE_MS — a faint needle
 * then stays as "last bearing kept". Turning is fine: bearings live in the yaw frame and are drawn relative to
 * where you face (as the dots are); only the slow no-compass yaw drift ages them, which the fade covers.
 * "Quiet" is gap-aware, so a slow advertiser / sporadic client is not faded between every packet. */
#define HUNT_STALE_MIN_MS   2000
#define HUNT_FADE_MS       20000

static uint32_t hunt_stale_ms(void)
{
    /* LoRa: the learned burst gap (a carrier commits every 1 s -> 3 s); before three bursts give a gap, 5 s, so
     * a slow emitter's second burst does not land on a faded dial */
    uint32_t gap = s_h->lte ? s_h->le.gap_ms : s_h->lora ? s_h->burst_gap_ms : s_h->wifi ? s_h->wh_gap_ms : s_h->ble_gap_ms;
    uint32_t s   = gap * 3;
    if (s_h->lora && !gap)     s = 5000;
    if (s < HUNT_STALE_MIN_MS) s = HUNT_STALE_MIN_MS;
    if (s > 30000)             s = 30000;
    return s;
}

/* 0 = live (or not applicable: never heard), (0..1] = how far through the fade a quiet target is. */
static float hunt_fade_of(bool heard, uint32_t age_ms)
{
    if (!heard || age_ms == 0xFFFFFFFFu) return 0.0f;
    uint32_t st = hunt_stale_ms();
    if (age_ms <= st) return 0.0f;
    float f = (float)(age_ms - st) / (float)HUNT_FADE_MS;
    if (f < 0.001f) f = 0.001f;                   /* any silence past the threshold counts as "held" */
    return f > 1.0f ? 1.0f : f;
}

/* state: calibrated — last dial paint judged the bearing trustworthy (the 500 ms meta line reads it) */

/* LoRa coaching per signal class (hunt_profile_lora): the method the physics allows for THIS emitter, or NULL
 * for the shared lines (walking / driving / "spin once"). From the sims: 915 spins well arm-out; below 500 MHz
 * the body shadow is small, so the watch goes against the chest (the shadow IS the signal: 433 49% -> 64%,
 * 155 38% -> 68% within 30 deg); a bursty emitter needs a slow turn so every sector catches a burst; a tower's
 * spin is local multipath (drive); a shared handset channel and the aviation bands are not a single source.
 * ASCII + NOCSIF_DOT only (the fonts have no ellipsis / em dash). */
static const char *hunt_lora_coach(const hunt_profile_t *p, int seen_cnt, bool calibrated)
{
    switch (p->kind) {
    case HUNT_KIND_AERO:  return TR("aviation band " NOCSIF_DOT " mostly aircraft");
    case HUNT_KIND_TOWER: return s_h->grad_have ? NULL : TR("fixed site, km away " NOCSIF_DOT " drive, watch %");
    case HUNT_KIND_PHONE: return (s_h->walking || s_h->track) ? NULL : TR("shared phone channel " NOCSIF_DOT " walk, watch %");
    default: break;
    }
    if (s_h->track || s_h->walking || (s_h->grad_have && s_h->grad_1d)) return NULL;
    if (seen_cnt < HUNT_CALIB_BINS) {
        if (p->kind == HUNT_KIND_BEACON) return TR("a burst a minute " NOCSIF_DOT " turn very slowly");
        bool slow = s_h->burst_gap_ms >= 2000;
        if (p->chest) return slow ? TR("watch to chest " NOCSIF_DOT " turn slowly, ~40 s")
                                  : TR("watch to your chest " NOCSIF_DOT " turn slowly");
        return slow ? TR("bursty " NOCSIF_DOT " turn slowly, ~30 s a turn") : NULL;
    }
    /* mapped, but no real lobe (first harmonic < 3 dB: fading alone fits ~2) - walk and let the % lead */
    if (calibrated && s_h->fit_amp >= 0.0f && s_h->fit_amp < 3.0f) return TR("no clear direction " NOCSIF_DOT " walk, watch %");
    return NULL;
}

static void hunt_dial_paint(int prox, bool heard, uint32_t age_ms)
{
    if (s_h->dial == NULL) return;
    const float fade = hunt_fade_of(heard, age_ms);
    bool  have_hd = s_h->hd_have;
    /* Head-up normally (caret = where the watch faces); TRAVEL-UP at speed (caret = your course), so the
     * dial is calm on a board or in a car and wrist orientation stops mattering. */
    float hd      = s_h->track ? s_h->course_yaw : s_h->hd_smooth;
    lv_color_t accent = nocsif_accent();

    int seen_cnt = 0;
    for (int i = 0; i < HUNT_BINS; i++) if (s_h->bin_seen[i]) seen_cnt++;
    /* The needle bearing: the sweep bins' peak (weight = how much of the circle is mapped) blended with
     * the position-gradient fit (weight = its confidence). conf drives the needle length + the coaching. */
    float pk = 0.0f, conf = 0.0f; bool have_pk = false;
    {
        float pb; bool have_pb = hunt_peak_bearing(&pb);
        float wb = have_pb ? (float)seen_cnt / (float)HUNT_CALIB_BINS : 0.0f; if (wb > 1.0f) wb = 1.0f;
        wb *= hunt_profile().bin_weight;                 /* weak body shadow at low frequencies: lean on the gradient */
        float wg = s_h->grad_have ? s_h->grad_conf : 0.0f;
        if (!s_h->walking && !s_h->track) wg *= 0.5f;    /* standing + sweeping: the fresh sweep outranks the old path */
        if (wb > 0.0f || wg > 0.0f) {
            float sx = 0.0f, sy = 0.0f;
            if (wb > 0.0f) { float a = pb * (float)M_PI / 180.0f;            sx += wb * sinf(a); sy += wb * cosf(a); }
            if (wg > 0.0f) { float a = s_h->grad_brg * (float)M_PI / 180.0f; sx += wg * sinf(a); sy += wg * cosf(a); }
            if (sx != 0.0f || sy != 0.0f) {
                pk = ang_norm360(atan2f(sx, sy) * 180.0f / (float)M_PI);
                conf = wb > wg ? wb : wg;
                have_pk = true;
            }
        }
    }
    /* Trustworthy once enough sectors are mapped, or the gradient fit is 2D, or (walking) the ahead/behind
     * pair exists — the fast walking TTL keeps the swept count low on purpose; that is not a reason to nag. */
    /* Memory: the last resolved bearing is kept and drawn GREY when the signal is lost — or, for a bursty
     * LoRa emitter that has gone quiet, the needle leads back to where it was heard strongest. */
    bool lost_mode = false;
    if (have_pk) { s_h->last_pk = pk; s_h->last_pk_have = true; }
    if (s_h->quiet) {
        float bb, bd;
        if (hunt_burst_bearing(&bb, &bd)) { pk = bb; conf = 0.5f; have_pk = true; }
        lost_mode = true;
    } else if (s_h->lost) {
        lost_mode = true;
    }
    if (!have_pk && s_h->last_pk_have) { pk = s_h->last_pk; conf = 0.3f; have_pk = true; lost_mode = true; }
    bool calibrated = have_hd && have_pk && !s_h->quiet &&
                      (seen_cnt >= HUNT_CALIB_BINS || conf >= 0.6f || (s_h->walking && seen_cnt >= 2));
    s_h->calibrated = calibrated;

    /* the emitter's dot = the bin nearest the resolved peak bearing */
    int dev_bin = -1;
    if (have_pk) { dev_bin = ((int)lroundf(pk / 30.0f)) % HUNT_BINS; if (dev_bin < 0) dev_bin += HUNT_BINS; }

    /* 12 calibration dots — head-up; hollow until swept, grey once swept, accent over the emitter */
    for (int i = 0; i < HUNT_BINS; i++) {
        float a = (float)(i * 30);
        if (have_hd) a -= hd;
        float ar = a * (float)M_PI / 180.0f;
        int dx = (int)lroundf((float)HUNT_DOT_R * sinf(ar));
        int dy = (int)lroundf(-(float)HUNT_DOT_R * cosf(ar));
        lv_obj_align(s_h->dot[i], LV_ALIGN_CENTER, dx, dy);
        bool is_dev = (i == dev_bin) && s_h->bin_seen[i] && have_pk;
        if (is_dev) {
            lv_obj_set_size(s_h->dot[i], 10, 10);
            lv_obj_set_style_radius(s_h->dot[i], 5, 0);
            lv_obj_set_style_border_width(s_h->dot[i], 0, 0);
            lv_obj_set_style_bg_opa(s_h->dot[i], LV_OPA_COVER, 0);
            lv_obj_set_style_bg_color(s_h->dot[i], accent, 0);
        } else if (s_h->bin_seen[i]) {
            lv_obj_set_size(s_h->dot[i], 7, 7);
            lv_obj_set_style_radius(s_h->dot[i], 4, 0);
            lv_obj_set_style_border_width(s_h->dot[i], 0, 0);
            lv_obj_set_style_bg_opa(s_h->dot[i], LV_OPA_COVER, 0);
            lv_obj_set_style_bg_color(s_h->dot[i], NOCSIF_STEEL, 0);
        } else {
            lv_obj_set_size(s_h->dot[i], 7, 7);
            lv_obj_set_style_radius(s_h->dot[i], 4, 0);
            lv_obj_set_style_bg_opa(s_h->dot[i], LV_OPA_TRANSP, 0);
            lv_obj_set_style_border_width(s_h->dot[i], 1, 0);
            lv_obj_set_style_border_color(s_h->dot[i], NOCSIF_EDGE2, 0);
            lv_obj_set_style_border_opa(s_h->dot[i], LV_OPA_COVER, 0);
        }
    }

    /* needle — filled + tapered, head-up. VISIBLE (dim) from the start pointing up, swinging to the peak
     * bearing and brightening as the signal climbs. Drawn into the ARGB8888 canvas — no centre hub. */
    float na = have_pk ? (pk - hd) : 0.0f;              /* up until a peak resolves */
    float t  = (heard && have_pk) ? (float)prox / 100.0f : 0.0f;
    lv_color_t ncol = lost_mode ? NOCSIF_STEEL : hunt_accent_bright(t);
    uint8_t max_a = lost_mode ? 150 : (uint8_t)(96 + (int)(159.0f * t));  /* dim-but-visible → full as proximity climbs */
    if (fade > 0.0f && have_pk) {                       /* hold-and-fade: grey, 200 → a faint 60 over HUNT_FADE_MS */
        ncol  = NOCSIF_STEEL;
        max_a = (uint8_t)(200 - (int)(140.0f * fade));
    }
    float nlen = have_pk ? (float)HUNT_NEEDLE_R * (0.55f + 0.45f * conf) : (float)HUNT_NEEDLE_R;  /* short = 1D */
    if (s_h->needle && s_h->needle_buf) {
        size_t stride = lv_draw_buf_width_to_stride(HUNT_NDL_SZ, LV_COLOR_FORMAT_ARGB8888);
        hunt_needle_draw(s_h->needle_buf, HUNT_NDL_SZ, stride, na, nlen, ncol, max_a);
        lv_obj_invalidate(s_h->needle);
    }

    /* spin prompt (centre overlay) — the instruction, until the sweep is trustworthy. §4.14: in LoRa mode
     * it is honest — no engine / no energy on the channel says so instead of telling you to spin. */
    if (s_h->spin) {
        if (calibrated) lv_obj_add_flag(s_h->spin, LV_OBJ_FLAG_HIDDEN);
        else            lv_obj_clear_flag(s_h->spin, LV_OBJ_FLAG_HIDDEN);
    }
    if (s_h->bearing) {
        nocsif_imu_state_t ist = nocsif_imu_state();
        hunt_profile_t prof = hunt_profile();
        const char *lc = s_h->lora ? hunt_lora_coach(&prof, seen_cnt, calibrated) : NULL;
        const char *bt = (ist == NOCSIF_IMU_BOOTING) ? TR("motion sensor starting\xE2\x80\xA6")
                       : (ist != NOCSIF_IMU_ONLINE)   ? TR("motion sensor offline")
                       : s_h->quiet                   ? TR("go back to where it was strongest")
                       : (s_h->lora && !s_h->sig_ok)  ? (nocsif_lora_hunting()
                                                          ? TR("listening " NOCSIF_DOT " no transmission yet")
                                                          : TR("LoRa engine unavailable " NOCSIF_DOT " retrying"))
                       : (s_h->lte && !heard)         ? hunt_lte_waits(&s_h->le, true)
                       : !have_hd                     ? TR("heading settling\xE2\x80\xA6")
                       : (s_h->wifi && !heard && s_h->wh_kind != WH_AP) ? TR("waiting for the device to transmit")   /* clients send only when active (P4); no U+2026: not in the fonts */
                       : (!s_h->lora && !heard)       ? TR("waiting for the signal\xE2\x80\xA6")   /* BLE/WiFi: honest when no packet yet (P4) */
                       : (fade > 0.0f)                ? TR("signal quiet " NOCSIF_DOT " last bearing shown")   /* hold-and-fade: spinning adds nothing now */
                       /* coaching: the cheapest next thing that resolves the bearing, at THIS frequency */
                       : lc                           ? lc                   /* LoRa: per signal class (hunt_lora_coach) */
                       : s_h->track                   ? TR("zig-zag to resolve")
                       : (s_h->grad_have && s_h->grad_1d) ? TR("turn once to resolve")
                       : s_h->walking                 ? TR("walking " NOCSIF_DOT " map refreshing")
                       /* a quiet WiFi client / probe (>= 0.5 s between packets) lands too few readings in a brisk
                        * 8 s turn to fill 12 sectors; a slow turn fixes it (sim: 61% -> 82% within 30 deg) */
                       : (s_h->wifi && s_h->wh_kind != WH_AP && s_h->wh_gap_ms >= 500 && seen_cnt < HUNT_CALIB_BINS)
                                                      ? TR("quiet device " NOCSIF_DOT " turn slowly, ~20 s a turn")
                       : (hunt_lte_tgt(true) && s_h->le.gap_ms >= 500 && seen_cnt < HUNT_CALIB_BINS)
                                                      ? TR("it sends now and then " NOCSIF_DOT " turn slowly")
                       : seen_cnt == 0                ? (prof.shadow == HUNT_SHADOW_STRONG ? TR("spin once to set the bearing")
                                                         : prof.shadow == HUNT_SHADOW_WEAK ? TR("spin once, then walk")
                                                         : TR("walk or drive " NOCSIF_DOT " spinning won't help here"))
                       :                                 TR("walk a little, or keep turning");
        nocsif_app_label_set(s_h->bearing, bt);
    }
}

static int hunt_pct(int sm)
{
    if (s_h->lte) return (int)lroundf(s_h->le.pct);      /* its receiver knows how close that is: its levels are no dBm */
    /* Two-slope scale: the far field (floor..-55 dBm) fills 0..80 %; the last few metres (-55..-30 dBm), where
     * RSSI flattens and the old single slope pegged at 100 %, get their own 80..100 % so "closer" still reads
     * at arm's length in a crowded room. §4.14: the floor is radio-aware. */
    int top  = s_h->lora ? HUNT_RSSI_MAX_LORA  : s_h->wifi ? HUNT_RSSI_MAX_WIFI  : HUNT_RSSI_MAX_BLE;
    int knee = s_h->lora ? HUNT_RSSI_NEAR_LORA : s_h->wifi ? HUNT_RSSI_NEAR_WIFI : HUNT_RSSI_NEAR_BLE;
    if (s_h->lora) {                    /* per band / class: off-band antenna loss, watt-level radios read hotter */
        int off = hunt_profile().scale_off;
        top += off; knee += off;
        if (top > -5) top = -5;
        if (top <= knee) top = knee + 5;
    }
    if (knee <= s_h->rssi_min) knee = s_h->rssi_min + 1;   /* a LoRa floor above the knee: degenerate, keep sane */
    int p;
    if (sm <= knee) p = (sm - s_h->rssi_min) * 80 / (knee - s_h->rssi_min);
    else            p = 80 + (sm - knee) * 20 / (top - knee);
    if (p < 0)   p = 0;
    if (p > 100) p = 100;
    return p;
}

static void hunt_set_radio(void);   /* fwd: defined with the radio-agnostic helpers below (reads mode globals) */

/* Pin a WiFi transmitter (AP / client / probe) by kind + its table index as the hunt target. Sets the
 * label + channel-lock; shared by the pick-row tap and the device-detail "Hunt" button. */
static void wifi_hunt_pin(uint8_t kind, int idx)
{
    uint8_t ch = 0;
    if (kind == WH_STA) {
        nocsif_wifi_mon_sta_t st;
        if (idx >= nocsif_wifi_mon_sta_count() || !nocsif_wifi_mon_sta_get(idx, &st)) return;
        memcpy(s_h->wh_bssid, st.mac, 6);
        snprintf(s_h->wh_name, sizeof s_h->wh_name, "%s %02X:%02X:%02X", st.vendor[0] ? st.vendor : TR("Client"),
                 st.mac[3], st.mac[4], st.mac[5]);
        ch = st.channel;
        /* Lock to its AP's HOME channel (from the beacon's DS-parameter IE) when that AP is known. st.channel
         * is only the rx channel, which can be an overlapping neighbour heard while hopping — locking there
         * drops frames (and attenuates the rest) for the whole hunt. */
        for (int a = 0, an = nocsif_wifi_mon_ap_count(); a < an; a++) {
            nocsif_wifi_mon_ap_t ap;
            if (nocsif_wifi_mon_ap_get(a, &ap) && memcmp(ap.bssid, st.bssid, 6) == 0) {
                if (ap.channel >= 1 && ap.channel <= 14) ch = ap.channel;
                break;
            }
        }
    } else if (kind == WH_PROBE) {
        nocsif_wifi_mon_probe_t pr;
        if (idx >= nocsif_wifi_mon_probe_count() || !nocsif_wifi_mon_probe_get(idx, &pr)) return;
        memcpy(s_h->wh_bssid, pr.mac, 6);
        snprintf(s_h->wh_name, sizeof s_h->wh_name, "%s %02X:%02X:%02X", pr.vendor[0] ? pr.vendor : TR("Probe"),
                 pr.mac[3], pr.mac[4], pr.mac[5]);
        ch = pr.channel;
    } else {
        nocsif_wifi_mon_ap_t ap;
        if (idx >= nocsif_wifi_mon_ap_count() || !nocsif_wifi_mon_ap_get(idx, &ap)) return;
        memcpy(s_h->wh_bssid, ap.bssid, 6);
        snprintf(s_h->wh_name, sizeof s_h->wh_name, "%s", ap.ssid[0] ? ap.ssid : TR("(hidden)"));
        ch = ap.channel;
    }
    s_h->wh_kind   = kind;
    s_h->wh_ch     = ch;
    s_h->wh_have   = false; s_h->wh_ema = 0.0f; s_h->wh_peak = HUNT_RSSI_MIN;
    s_h->wh_active = true;
    s_h->ref_x10 = 0;
    hunt_bins_reset();
    if (ch >= 1 && ch <= 14) nocsif_wifi_request_monitor_channel(ch);   /* lock to hear it */
    else                     nocsif_wifi_request_monitor_hop(true);      /* unknown ch → keep hopping */
}

/* A new LTE target, or none again: the map starts anew. */
static void hunt_lte_fresh(void)
{
    s_h->ref_x10 = 0;
    hunt_bins_reset();
    hunt_scale_reset();
}

/* Tap a pick-list row: pin that device/AP/frequency as the hunt target. */
/* "Freeze list": the pick list re-sorts strongest-first every 500 ms, and in a busy room BLE levels swap rows
 * under your finger. Frozen = the ORDER is held (rows keep their place; contents and bars stay live, a device
 * that vanishes just hides its row) until you tap it again, pin a device, or change radio. */
static void hunt_freeze_set(bool on)
{
    s_h->frozen = on;
    if (s_h->freeze_lbl) {
        lv_label_set_text(s_h->freeze_lbl, on ? TR("on") : TR("off"));
        lv_obj_set_style_text_color(s_h->freeze_lbl, on ? nocsif_accent() : NOCSIF_STEEL, 0);
    }
}
static void ble_hunt_freeze_cb(lv_event_t *e) { (void)e; if (s_h) hunt_freeze_set(!s_h->frozen); }

static void ble_hunt_row_cb(lv_event_t *e)
{
    if (!s_h) return;
    int pool_i = (int)(intptr_t)lv_event_get_user_data(e);
    int slot = s_h->page * HUNT_PICK + pool_i;
    if (slot >= s_h->order_n) return;                  /* the row is not backed this tick */
    hunt_freeze_set(false);                            /* picked: the list can move again */
    int idx = s_h->order[slot];                        /* §4.14: rows are strongest-first (hunt_order_build) */

    if (s_h->lora) {
        /* §4.14: only survey-DETECTED signals are listed (the pre-seeded 915 "home" row is gone). */
        nocsif_lora_survey_t s;
        float mhz = 0.0f, span = 0.0f;
        if (nocsif_lora_survey_snapshot(&s) && idx < s.nsig) {
            mhz  = nocsif_lora_survey_freq_mhz(s.sig[idx].bin);
            span = hunt_lora_span_khz(&s.sig[idx]);
            s_h->lora_bw = hunt_lora_park_bw();        /* hear it at the survey's detection bandwidth */
            hunt_lora_floor_init(&s);                  /* the survey's noise floor (at the park BW) anchors the scale */
        }
        if (mhz > 0.0f) {
            s_h->lora_mhz = mhz;
            s_h->lora_targeted = true;
            s_h->ref_x10 = 0;
            hunt_bins_reset();
            hunt_lora_target_reset();
            if (s_h->lh) s_h->lh->span_khz = span;
            hunt_scale_reset();
            hunt_set_radio();   /* stops the survey, parks + hunts this frequency */
        }
        return;
    }

    if (s_h->lte) {
        if (hunt_lte_pick(&s_h->le, idx)) hunt_lte_fresh();
        return;
    }
    if (s_h->wifi) {
        wifi_hunt_pin(s_h->wkind[slot], idx);   /* unified list: kind + within-kind table index */
        return;
    }

    nocsif_ble_dev_t d;
    if (idx < nocsif_ble_dev_count() && nocsif_ble_dev_get(idx, &d)) {
        char addr[20];
        const char *label = TR(nocsif_ble_dev_display(&d));
        if (!label[0]) {
            snprintf(addr, sizeof addr, "%02x:%02x:%02x:%02x:%02x:%02x",
                     d.addr[5], d.addr[4], d.addr[3], d.addr[2], d.addr[1], d.addr[0]);
            label = addr;
        }
        s_h->ref_x10 = 0;
        hunt_bins_reset();
        nocsif_ble_hunt_set_target(d.addr, d.addr_type, label);
        memcpy(s_bh_ble_addr, d.addr, 6);          /* remember the address so the meter name opens detail */
        s_bh_ble_type = d.addr_type;
        s_bh_ble_have = true;
    }
}

/* Long-press a pick-list row → open that entity's detail panel (BLE device OR WiFi AP/client/probe). A
 * SHORT click still pins+hunts (the rows use SHORT_CLICKED), so the two gestures don't collide. LoRa is a
 * frequency, so it has no per-device detail. */
static void ble_hunt_row_longpress_cb(lv_event_t *e)
{
    if (!s_h) return;
    int pool_i = (int)(intptr_t)lv_event_get_user_data(e);
    int slot = s_h->page * HUNT_PICK + pool_i;
    if (slot >= s_h->order_n) return;
    int idx = s_h->order[slot];
    if (s_h->lora) {
        /* LoRa targets are frequencies → open the per-frequency detail panel (identify / hunt / omit). */
        nocsif_lora_survey_t s;
        if (nocsif_lora_survey_snapshot(&s) && idx < s.nsig) {
            float mhz = nocsif_lora_survey_freq_mhz(s.sig[idx].bin);
            if (mhz > 0.0f) nocsif_app_lora_devinfo_open(mhz, true);
        }
        return;
    }
    if (s_h->lte) {
        const cellscan_cell_t *c = hunt_lte_tower(&s_h->le, idx);
        if (c) lte_tower_open(c);                      /* of a phone there is nothing more to tell */
        return;
    }
    if (s_h->wifi) {
        uint8_t kind = s_h->wkind[slot];
        uint8_t mac[6]; char nm[40] = "";
        if (kind == WH_AP) {
            nocsif_wifi_mon_ap_t ap; if (!nocsif_wifi_mon_ap_get(idx, &ap)) return;
            memcpy(mac, ap.bssid, 6); snprintf(nm, sizeof nm, "%s", ap.ssid[0] ? ap.ssid : TR("(hidden)"));
        } else if (kind == WH_STA) {
            nocsif_wifi_mon_sta_t st; if (!nocsif_wifi_mon_sta_get(idx, &st)) return;
            memcpy(mac, st.mac, 6); snprintf(nm, sizeof nm, "%s", st.vendor[0] ? st.vendor : TR("Client"));
        } else {
            nocsif_wifi_mon_probe_t pr; if (!nocsif_wifi_mon_probe_get(idx, &pr)) return;
            memcpy(mac, pr.mac, 6); snprintf(nm, sizeof nm, "%s", pr.vendor[0] ? pr.vendor : TR("Probe"));
        }
        nocsif_app_wifi_devinfo_open(kind, mac, nm);
        return;
    }
    nocsif_ble_dev_t d;
    if (idx < nocsif_ble_dev_count() && nocsif_ble_dev_get(idx, &d)) {
        nocsif_app_ble_devinfo_open(d.addr, d.addr_type, d.name);
    }
}

/* Tap the target name in the hunt meter → open the pinned target's detail panel (BLE or WiFi). */
static void ble_hunt_name_cb(lv_event_t *e)
{
    if (!s_h) return;
    (void)e;
    if (s_h->lora) {
        if (s_h->lora_targeted && s_h->lora_mhz > 0.0f) nocsif_app_lora_devinfo_open(s_h->lora_mhz, true);
        return;
    }
    if (s_h->lte) {
        if (hunt_lte_tgt(false)) lte_tower_open(&s_h->le.cell);
        return;
    }
    if (s_h->wifi) {
        if (s_h->wh_active) nocsif_app_wifi_devinfo_open(s_h->wh_kind, s_h->wh_bssid, s_h->wh_name);
        return;
    }
    if (!s_bh_ble_have) return;
    nocsif_app_ble_devinfo_open(s_bh_ble_addr, s_bh_ble_type, nocsif_ble_hunt_target_str());
}

static void ble_hunt_unpin_cb(lv_event_t *e)
{
    if (!s_h) return;
    (void)e;
    if (s_h->lora) {
        s_h->lora_targeted = false;
        s_h->ref_x10 = 0;
        hunt_bins_reset();
        hunt_lora_target_reset();
        hunt_scale_reset();
        hunt_set_radio();   /* stop the hunt, resume the survey → back to the LoRa signal pick list */
        return;
    }
    if (s_h->lte) {      /* the next tick listens for phones again */
        hunt_lte_drop(&s_h->le);
        hunt_lte_fresh();
        return;
    }
    if (s_h->wifi) { s_h->wh_active = false; nocsif_wifi_request_monitor_hop(true); }   /* resume discovery */
    else           { nocsif_ble_hunt_clear(); }
    hunt_scale_reset();
}

static void ble_hunt_sweep_reset_cb(lv_event_t *e) { (void)e; if (s_h) hunt_bins_reset(); }

/* Cycle BLE → WiFi → LoRa → LTE hunt mode, in LTE Mode LTE ⇄ LoRa: drop the current target, hand the radio over,
 * reset the sweep. (BLE/WiFi share the one 2.4 GHz radio; LoRa is the separate SX1262 — direction-finds a
 * frequency. LTE's receiver is the 2.4 GHz radio, too, and runs in LTE Mode only: in a normal boot its list has the
 * towers of the last search.) */
static void hunt_mode_next(void)
{
    hunt_freeze_set(false);                            /* a new radio = a new list */
    if (s_h->lte)       hunt_lte_end(&s_h->le);
    else if (s_h->lora) { nocsif_lora_hunt_stop(); nocsif_lora_set_survey(false); }
    else if (s_h->wifi) s_h->wh_active = false;
    else                nocsif_ble_hunt_clear();

    const bool ble = hunt_is_ble(), wifi = s_h->wifi, lora = s_h->lora;
    s_h->wifi = ble;                                   /* BLE  → WiFi */
    s_h->lora = wifi || (s_h->lte && nocsif_ltemode_active());      /* WiFi → LoRa; in LTE Mode it is LTE's next one */
    s_h->lte  = lora;                                  /* LoRa → LTE, → BLE */
    s_h->lora_targeted = false;   /* enter LoRa on the signal pick list, not straight into a hunt */

    s_h->page = 0;
    s_h->ref_x10 = 0;
    s_h->order_n = 0;             /* §4.14: the order is rebuilt with the rows on the next pick tick */
    hunt_bins_reset();
    hunt_lora_target_reset();     /* + hunt_burst_reset: the burst breadcrumbs belong to the radio (the per-frequency records stay) */
    s_h->fp.valid = false;
    hunt_scale_reset();
    for (int i = 0; i < HUNT_PICK; i++) if (s_h->rows[i].row) { lv_obj_add_flag(s_h->rows[i].row, LV_OBJ_FLAG_HIDDEN); s_h->rows[i].bars = -1; }
    if (s_h->mode_lbl) lv_label_set_text(s_h->mode_lbl, hunt_radio_name());
    hunt_set_radio();
}
static void ble_hunt_mode_cb(lv_event_t *e) { (void)e; if (s_h) hunt_mode_next(); }

/* LTE's own rows in the pick view. */
static void hunt_where_cb(lv_event_t *e)
{
    (void)e;
    if (!s_h) return;
    lte_where_next();
    if (s_h->where_lbl) nocsif_app_label_set(s_h->where_lbl, lte_where_name());
    s_h->le.begun = false;                             /* it listens there from the next tick on */
}
static void hunt_find_cb(lv_event_t *e)
{
    (void)e;
    lv_obj_t *root = s_h ? nocsif_app_open(nocsif_ltemode_active() ? &nocsif_app_lte_find : &nocsif_app_ltescan, NULL) : NULL;
    if (root) nocsif_nav_push(root);
}

static void ble_hunt_audio_cb(lv_event_t *e)
{
    if (!s_h) return;
    (void)e;
    if (!nocsif_audio_tx_ready()) {
        return;   /* I2S TX never claimed its DMA (reserve failed / safe mode) — cue is n/a, tap is a no-op */
    }
    s_h->audio_on = !s_h->audio_on;
    nocsif_settings_set_i32("hunt_audio", s_h->audio_on ? 1 : 0);
    if (s_h->audio_lbl) {
        lv_label_set_text(s_h->audio_lbl, s_h->audio_on ? TR("audio on") : TR("audio off"));
        lv_obj_set_style_text_color(s_h->audio_lbl, s_h->audio_on ? nocsif_accent() : NOCSIF_STEEL, 0);
    }
    s_h->beep_phase = 0.0f;
    s_h->cue_lvl    = 0.0f;   /* §4.13 fix #4: start the cue ramp from silence on each toggle */
    if (s_h->audio_on) nocsif_audio_tone(880, 45, 70);   /* confirm blip */
}

static void ble_hunt_page_cb(lv_event_t *e)
{
    if (!s_h) return;
    (void)e;
    int n = s_h->order_n;                     /* §4.14: whichever radio's list is showing (was BLE-only) */
    int pages = (n + HUNT_PICK - 1) / HUNT_PICK;
    if (pages < 1) pages = 1;
    s_h->page = (s_h->page + 1) % pages;
}

/* ---- radio-agnostic hunt view (BLE device OR WiFi AP) --------------------------------- */
static bool hunt_target_active(void)
{
    if (s_h->lte)  return s_h->le.on;
    if (s_h->lora) return s_h->lora_targeted;
    return s_h->wifi ? s_h->wh_active : nocsif_ble_hunt_active();
}

/* §4.14 — a user back (swipe-right / header arrow) while HUNTING drops the pinned target and returns to
 * the pick list (the same thing the Unpin button does); a second back from the pick list pops the screen. */
static bool hunt_back_hook(void)
{
    if (!s_h) return false;
    if (!hunt_target_active()) return false;
    ble_hunt_unpin_cb(NULL);
    return true;
}

/* WiFi mode: build the UNIFIED strongest-first pick list across APs + clients + probe-requesters, deduped
 * by MAC (AP > client > probe when a MAC is in more than one table). Fills s_h->order (the within-kind
 * table index) + s_h->wkind (the kind) per slot and returns the total; the row fill + tap read the same
 * two arrays, so a tap always lands on the entity shown. Runs on the 500 ms pick tick (LVGL task). */
static int wifi_hunt_build_unified(void)
{
    struct { uint8_t mac[6]; uint8_t kind; uint8_t idx; int8_t rssi; } e[HUNT_ORDER_MAX];
    int m = 0;
    int na = nocsif_wifi_mon_ap_count();                 /* APs first — they beacon continuously */
    for (int i = 0; i < na && m < HUNT_ORDER_MAX; i++) {
        nocsif_wifi_mon_ap_t ap;
        if (!nocsif_wifi_mon_ap_get(i, &ap)) continue;
        memcpy(e[m].mac, ap.bssid, 6); e[m].kind = WH_AP; e[m].idx = (uint8_t)i; e[m].rssi = ap.rssi; m++;
    }
    int ns = nocsif_wifi_mon_sta_count();                /* clients */
    for (int i = 0; i < ns && m < HUNT_ORDER_MAX; i++) {
        nocsif_wifi_mon_sta_t st;
        if (!nocsif_wifi_mon_sta_get(i, &st)) continue;
        bool dup = false;
        for (int j = 0; j < m; j++) if (memcmp(e[j].mac, st.mac, 6) == 0) { dup = true; break; }
        if (dup) continue;
        memcpy(e[m].mac, st.mac, 6); e[m].kind = WH_STA; e[m].idx = (uint8_t)i; e[m].rssi = st.rssi; m++;
    }
    int np = nocsif_wifi_mon_probe_count();              /* probe-requesters */
    for (int i = 0; i < np && m < HUNT_ORDER_MAX; i++) {
        nocsif_wifi_mon_probe_t pr;
        if (!nocsif_wifi_mon_probe_get(i, &pr)) continue;
        bool dup = false;
        for (int j = 0; j < m; j++) if (memcmp(e[j].mac, pr.mac, 6) == 0) { dup = true; break; }
        if (dup) continue;
        memcpy(e[m].mac, pr.mac, 6); e[m].kind = WH_PROBE; e[m].idx = (uint8_t)i; e[m].rssi = pr.rssi; m++;
    }
    uint8_t ord[HUNT_ORDER_MAX];                          /* descending by RSSI, stable */
    for (int i = 0; i < m; i++) ord[i] = (uint8_t)i;
    for (int i = 1; i < m; i++) {
        uint8_t o = ord[i]; int8_t r = e[o].rssi; int j = i - 1;
        while (j >= 0 && e[ord[j]].rssi < r) { ord[j + 1] = ord[j]; j--; }
        ord[j + 1] = o;
    }
    for (int i = 0; i < m; i++) { s_h->order[i] = e[ord[i]].idx; s_h->wkind[i] = e[ord[i]].kind; }
    s_h->order_n = m;
    return m;
}

/* Fill one unified WiFi pick row (AP / client / probe), tagged by kind, from its table index. */
static void wifi_hunt_row_fill(live_row_t *r, uint8_t kind, int idx)
{
    if (!r->row) return;
    char nm[40], mt[88];
    int8_t rssi = HUNT_RSSI_MIN;
    if (kind == WH_AP) {
        nocsif_wifi_mon_ap_t ap;
        if (!nocsif_wifi_mon_ap_get(idx, &ap)) { lv_obj_add_flag(r->row, LV_OBJ_FLAG_HIDDEN); return; }
        snprintf(nm, sizeof nm, "%s", ap.ssid[0] ? ap.ssid : TR("(hidden)"));
        snprintf(mt, sizeof mt, TR("AP " NOCSIF_DOT " ch %d " NOCSIF_DOT " %s%s%s"), ap.channel,
                 TR(nocsif_wifi_sec_str(ap.security)), ap.vendor[0] ? " " NOCSIF_DOT " " : "", ap.vendor);
        rssi = ap.rssi;
    } else if (kind == WH_STA) {
        nocsif_wifi_mon_sta_t st;
        if (!nocsif_wifi_mon_sta_get(idx, &st)) { lv_obj_add_flag(r->row, LV_OBJ_FLAG_HIDDEN); return; }
        snprintf(nm, sizeof nm, "%s %02X:%02X", st.vendor[0] ? st.vendor : TR("Client"), st.mac[4], st.mac[5]);
        if (st.ssid[0]) snprintf(mt, sizeof mt, TR("Client " NOCSIF_DOT " on %s " NOCSIF_DOT " ch %d"), st.ssid, st.channel);
        else            snprintf(mt, sizeof mt, TR("Client " NOCSIF_DOT " ch %d"), st.channel);
        rssi = st.rssi;
    } else {
        nocsif_wifi_mon_probe_t pr;
        if (!nocsif_wifi_mon_probe_get(idx, &pr)) { lv_obj_add_flag(r->row, LV_OBJ_FLAG_HIDDEN); return; }
        snprintf(nm, sizeof nm, "%s %02X:%02X", pr.vendor[0] ? pr.vendor : TR("Probe"), pr.mac[4], pr.mac[5]);
        snprintf(mt, sizeof mt, TR("Probe " NOCSIF_DOT " wants %s"), pr.ssid[0] ? pr.ssid : TR("(broadcast)"));
        rssi = pr.rssi;
    }
    nocsif_app_label_set(r->name, nm);
    nocsif_app_label_set(r->meta, mt);
    nocsif_app_live_row_bars(r, rssi);
    lv_obj_clear_flag(r->row, LV_OBJ_FLAG_HIDDEN);
}

/* §4.14 — strongest-first order for the pick list: an index array over the active radio's table sorted
 * by RSSI (BLE last-seen / WiFi AP last-seen / LoRa survey peak), stable so ties keep discovery order. Runs
 * on the 500 ms pick tick right before the rows are filled; the row tap reads the same map. */
static void hunt_order_build(int n, const nocsif_lora_survey_t *sv)
{
    if (n > HUNT_ORDER_MAX) n = HUNT_ORDER_MAX;
    int8_t rs[HUNT_ORDER_MAX];
    for (int i = 0; i < n; i++) {
        int r = HUNT_RSSI_MIN - 1;                    /* unreadable entries sink to the bottom */
        if (s_h->lora)      { if (sv && i < sv->nsig) r = sv->sig[i].peak_rssi; }
        else if (s_h->wifi) { nocsif_wifi_mon_ap_t ap; if (nocsif_wifi_mon_ap_get(i, &ap)) r = ap.rssi; }
        else                { nocsif_ble_dev_t d;      if (nocsif_ble_dev_get(i, &d))    { r = d.rssi;
                                                        if (hunt_lobe_ahead(d.addr)) r += 30; } }   /* "ahead" floats up */
        if (r < -127) r = -127;
        if (r > 127)  r = 127;
        rs[i] = (int8_t)r;
        s_h->order[i] = (uint8_t)i;
    }
    for (int i = 1; i < n; i++) {                     /* insertion sort (n <= 48), descending, stable */
        uint8_t o = s_h->order[i];
        int8_t  r = rs[o];
        int j = i - 1;
        while (j >= 0 && rs[s_h->order[j]] < r) { s_h->order[j + 1] = s_h->order[j]; j--; }
        s_h->order[j + 1] = o;
    }
    s_h->order_n = n;
}

static const char *hunt_target_str(void)
{
    if (s_h->lora) {
        snprintf(s_h->tgt_str, sizeof s_h->tgt_str, TR("%.2f MHz"), (double)s_h->lora_mhz);
        return s_h->tgt_str;
    }
    if (s_h->lte)  return s_h->le.name;
    if (s_h->wifi) return s_h->wh_active ? s_h->wh_name : TR("no target");
    return nocsif_ble_hunt_target_str();
}

/* Keep a LoRa target (a frequency, "801.18 MHz") on ONE line in the meter's name column. '.' and ' ' are LVGL
 * break chars, and the right-hand column (the big % + the LoRa "dBm / peak / floor" line, ~220 px at the
 * default type scale) squeezed the name column below the number's width, so it wrapped as "801." / "18" /
 * "MHz". In LoRa mode the name column is given a min width of the frequency's measured width (flex grow
 * honours min_width), so the label always has room for it on one line. BLE / WiFi names are untouched: no min
 * width, and they still wrap inside whatever the column has. Returns the width left for the right column
 * (the LoRa dBm line is then built to fit it, hunt_join_fit), or 0 when it is unconstrained. */
static int32_t hunt_fit_name(void)
{
    lv_obj_t *who = s_h->target ? lv_obj_get_parent(s_h->target) : NULL;
    lv_obj_t *row = who ? lv_obj_get_parent(who) : NULL;
    if (!row) return 0;
    int32_t want = 0;
    if (s_h->lora) {
        const char *t = lv_label_get_text(s_h->target);
        want = lv_text_get_width(t, (uint32_t)strlen(t), lv_obj_get_style_text_font(s_h->target, LV_PART_MAIN),
                                 lv_obj_get_style_text_letter_space(s_h->target, LV_PART_MAIN)) + 2;   /* +2 px slack */
    }
    if (want != s_h->name_min_w) {   /* re-measured every tick (a type-scale change moves it); restyle only on change */
        s_h->name_min_w = want;
        lv_obj_set_style_min_width(who, want, 0);
    }
    if (!want) return 0;
    int32_t row_w = lv_obj_get_content_width(row);
    if (row_w <= 0) { lv_obj_update_layout(row); row_w = lv_obj_get_content_width(row); }   /* first tick, pre-layout */
    return row_w > want ? row_w - want : 0;
}

/* Join `n` segments with `sep`, but start a new line instead wherever the next segment would take the line
 * past max_w px in `lbl`'s font. A segment is never split (so "floor -110" can't break at its '-', which LVGL
 * also treats as a break char). max_w <= 0 = everything on one line. */
static void hunt_join_fit(char *out, size_t cap, lv_obj_t *lbl, int32_t max_w, const char *sep,
                          const char *const *seg, int n)
{
    const lv_font_t *f  = lv_obj_get_style_text_font(lbl, LV_PART_MAIN);
    int32_t          ls = lv_obj_get_style_text_letter_space(lbl, LV_PART_MAIN);
    size_t len = 0, line0 = 0;   /* bytes written; where the current line starts */
    out[0] = '\0';
    for (int i = 0; i < n && len + 1 < cap; i++) {
        bool brk = false;
        if (i > 0 && max_w > 0) {
            char cand[96];
            int k = snprintf(cand, sizeof cand, "%s%s%s", out + line0, sep, seg[i]);
            if (k > 0 && lv_text_get_width(cand, (uint32_t)strlen(cand), f, ls) > max_w) brk = true;
        }
        int w = snprintf(out + len, cap - len, "%s%s", i == 0 ? "" : (brk ? "\n" : sep), seg[i]);
        if (w < 0) break;
        if (brk) line0 = len + 1;
        len += (size_t)w;
        if (len >= cap) { len = cap - 1; break; }
    }
}

/* Fill a LoRa pick-list row: "NNN.NN MHz" + a parameter subtitle + strength bars. */
static void hunt_lora_row_fill(live_row_t *r, float mhz, const char *sub, int rssi)
{
    if (!r->row) return;
    char nm[24];
    snprintf(nm, sizeof nm, TR("%.2f MHz"), (double)mhz);
    lv_label_set_text(r->name, nm);
    lv_label_set_text(r->meta, sub);
    nocsif_app_live_row_bars(r, (int8_t)rssi);
    lv_obj_clear_flag(r->row, LV_OBJ_FLAG_HIDDEN);
}

/* Read the pinned WiFi target's live reading from its source table (AP / station / probe), keyed by MAC.
 * Fills *rssi/*age_ms/*frames; true if the target is currently in its table. Unifies the three passive
 * tables so any transmitter can be hunted, not just APs. */
static bool wifi_target_live(int8_t *rssi, uint32_t *age_ms, unsigned *frames)
{
    if (s_h->wh_kind == WH_STA) {
        int n = nocsif_wifi_mon_sta_count();
        for (int i = 0; i < n; i++) {
            nocsif_wifi_mon_sta_t st;
            if (nocsif_wifi_mon_sta_get(i, &st) && memcmp(st.mac, s_h->wh_bssid, 6) == 0) {
                /* the station's OWN transmissions only: wifi.c attributes RSSI to the transmitter, so
                 * AP->client downlink no longer masquerades as the client's signal (it pointed at the
                 * router). seq = wrapping uplink count, tx_age = since the client itself last sent. */
                *rssi = st.rssi; *age_ms = st.tx_age_ms; *frames = st.seq; return true;
            }
        }
    } else if (s_h->wh_kind == WH_PROBE) {
        /* The probe table is keyed per (device, SSID), so one device has an entry for EACH network it asks
         * for. Aggregate them: the freshest entry's RSSI/age, and the summed (wrapping) seq so a probe for
         * ANY SSID counts as a new reading — the first-match-only lookup missed every other SSID's probes. */
        int n = nocsif_wifi_mon_probe_count();
        bool any = false; unsigned sum = 0; uint32_t best_age = 0xFFFFFFFFu; int8_t best_rssi = 0;
        for (int i = 0; i < n; i++) {
            nocsif_wifi_mon_probe_t pr;
            if (nocsif_wifi_mon_probe_get(i, &pr) && memcmp(pr.mac, s_h->wh_bssid, 6) == 0) {
                any = true;
                sum += pr.seq;
                if (pr.age_ms < best_age) { best_age = pr.age_ms; best_rssi = pr.rssi; }
            }
        }
        if (any) { *rssi = best_rssi; *age_ms = best_age; *frames = sum; return true; }
    } else {   /* WH_AP */
        int n = nocsif_wifi_mon_ap_count();
        for (int i = 0; i < n; i++) {
            nocsif_wifi_mon_ap_t ap;
            if (nocsif_wifi_mon_ap_get(i, &ap) && memcmp(ap.bssid, s_h->wh_bssid, 6) == 0) {
                *rssi = ap.rssi; *age_ms = ap.age_ms; *frames = ap.seq; return true;   /* wrapping, never freezes */
            }
        }
    }
    return false;
}

/* Fold the pinned WiFi target's live RSSI into the UI EMA. Call once per fast tick in WiFi mode. */
static void wifi_hunt_ema_update(void)
{
    if (!s_h->wh_active) return;
    int8_t rssi; uint32_t age; unsigned frames;
    if (wifi_target_live(&rssi, &age, &frames) && age < 4000) {
        if (!s_h->wh_have) { s_h->wh_ema = rssi; s_h->wh_peak = rssi; s_h->wh_have = true; s_h->wh_ema_seq = frames; }
        else if (frames != s_h->wh_ema_seq) {
               /* fold each PACKET once: re-folding the same stale reading on every 90 ms tick made a sparse
                * station's "EMA" collapse onto its last packet (no smoothing where it is needed most) */
               s_h->wh_ema_seq = frames;
               /* adaptive: a big step (you or the target moved) is tracked fast, ripple is smoothed */
               float d = (float)rssi - s_h->wh_ema;
               s_h->wh_ema += d * (fabsf(d) > 8.0f ? 0.55f : 0.30f);
               if (rssi > s_h->wh_peak) s_h->wh_peak = rssi; }
    }
}

/* Unified snapshot for whichever radio is active (huntview_t is declared with the dense-environment layer). */
static void huntview_get(huntview_t *v)
{
    v->heard = false; v->smoothed = HUNT_RSSI_MIN; v->peak = HUNT_RSSI_MIN; v->raw = HUNT_RSSI_MIN;
    v->age_ms = 0xFFFFFFFFu; v->frames = 0;
    if (s_h->lte) {
        const hunt_lte_t *l = &s_h->le;
        if (!l->on || !l->readings) return;
        v->heard = true;
        v->smoothed = (int)lroundf(l->level); v->peak = l->peak; v->raw = l->last;
        v->age_ms = lv_tick_get() - l->heard_ms; v->frames = l->readings;
        return;
    }
    if (s_h->lora) {
        /* the looks (hunt_lora_look_tick): "heard" = a look this target; the level HOLDS between looks and
         * hunt_fade_of fades it, as BLE / WiFi (the engine's envelope decayed to the floor between bursts) */
        if (!s_h->lh || !s_h->lh->have) return;
        v->heard = true;
        v->smoothed = (int)lroundf(s_h->lh->level); v->peak = s_h->lh->peak; v->raw = s_h->lh->last;
        v->age_ms = lv_tick_get() - s_h->lh->on_ms; v->frames = s_h->lh->looks;
        return;
    }
    if (s_h->wifi) {
        if (!s_h->wh_active) return;
        int8_t rssi; uint32_t age; unsigned frames;
        if (wifi_target_live(&rssi, &age, &frames)) {
            v->age_ms = age; v->frames = frames; v->raw = rssi;   /* channel-locked raw, for the bins (P2) */
            if (s_h->wh_have) {
                /* "heard" = heard at least once and still in the monitor table — the same meaning as BLE. A
                 * silence is the hold-and-fade's job (hunt_fade_of: gap-aware, so a sporadic station / probe is
                 * not faded between packets). The old 4 s window flipped the screen to "acquiring" / "waiting"
                 * and zeroed the % on every short dropout, which is what made WiFi read as intermittent. */
                v->smoothed = (int)lroundf(s_h->wh_ema); v->peak = s_h->wh_peak;
                v->heard = true;
            }
        }
        return;
    } else {
        nocsif_ble_hunt_t h;
        if (!nocsif_ble_hunt_snapshot(&h)) return;
        v->smoothed = h.smoothed; v->peak = h.peak; v->age_ms = h.age_ms; v->frames = h.frames;
        v->raw = h.rssi;                             /* latest un-smoothed advert, for the channel-median (P2) */
        v->heard = (h.age_ms != 0xFFFFFFFFu);
    }
}

/* Bring the LoRa worker up + arm survey/hunt. Its 8 KB stack now lives in PSRAM (nocsif_lora_init,
 * RAM-BUDGET.md remake #8), so there is NO int-DMA gate any more: it spawns whether WiFi is up or a
 * phone transfer is in flight — no "turn Bluetooth off to hunt LoRa" wall, no self-heal-until-the-hole-
 * forms retry. LoRa is the SX1262 (separate radio), running alongside the resident BLE controller + WiFi. */
static void hunt_lora_bringup(void)
{
    if (nocsif_reliability_safe_mode()) return;
    if (nocsif_lora_init() != ESP_OK) return;  /* worker create failed (rare) — retry next tick */
    if (s_h->lora_targeted) {
        /* Park + hunt the chosen frequency. do_hunt() clears the survey flag ITSELF, so this must be
         * posted even WHILE the survey is still running — the old "!surveying && !hunting" guard here
         * deadlocked the survey→hunt transition: the survey never stopped (nothing posted CMD_HUNT_ON),
         * and CMD_HUNT_ON was never posted (the survey was still running). That is the "LoRa engine
         * unavailable / needle never spins" bug. Re-posting until s_hunting flips is harmless (do_hunt
         * re-parks idempotently across the async command window). */
        if (!nocsif_lora_hunting()) nocsif_lora_set_hunt_ex(s_h->lora_mhz, s_h->lora_bw);   /* at the survey's BW */
    } else {
        /* Untargeted (the pick list): keep the band survey running so detected signals fill in. */
        if (!nocsif_lora_surveying()) nocsif_lora_set_survey(true);
    }
}

/* Signal Hunt "clean switch": make the selected radio the one doing recon and stop the others' ACTIVITY.
 *
 * CRITICAL INVARIANTS — three things are NEVER re-initialised or power-cycled at runtime, all proven
 * on-device across three failed attempts:
 *   1. The BLE controller is never torn down. Its ~31.7 KB CONTIGUOUS block is reserved once at boot and
 *      cannot be reclaimed at runtime (teardown/rebuild crashed the NimBLE host task; a full WiFi deinit
 *      only recovers ~21 KB). BLE is only ever SCANNED on/off; the resident controller + phone link stay
 *      put — that is what guarantees Bluetooth never needs a reboot to come back.
 *   2. WiFi's driver is never DE-INITIALISED — once the controller is resident there is only ~13 KB free
 *      internal DMA, far too little to re-run esp_wifi_init (NO_MEM retry loop).
 *   3. WiFi's radio is never STOPPED/STARTED either — esp_wifi_stop/start churned the STA into a
 *      disconnect→reconnect loop (reason 4/205) under coexistence and drained internal DMA. Since the lean
 *      WiFi driver lives mostly in PSRAM, powering it down frees almost nothing anyway.
 *
 * So the ONLY thing that toggles is the promiscuous MONITOR (request_parse/monitor) — which flips
 * sniffer mode on the ALREADY-RUNNING, still-ASSOCIATED STA without any re-init or re-association. WiFi
 * stays connected the whole time; in BLE/LoRa modes it simply isn't sniffing. LoRa's worker keeps a
 * PSRAM stack, so it spawns reliably (no int-DMA gate) and stays WARM across switches — entering another
 * radio's mode only stops LoRa's survey/hunt ACTIVITY, it does not churn the worker. */
static void hunt_set_radio(void)
{
    ESP_LOGI(TAG, "hunt radio -> %s; int-dma free=%u largest=%u",
             hunt_radio_name(),
             (unsigned)nocsif_int_dma_free(),
             (unsigned)nocsif_int_dma_largest());
    s_h->wifi_hold = false;                     /* re-set below for WiFi; the alert tick releases the hold */
    if (nocsif_ltemode_active()) {              /* WiFi and BLE are off for good, and not to be asked for anything */
        if (s_h->lora) hunt_lora_bringup();     /* LTE: hunt_lte_drive() by the ticks */
        else { nocsif_lora_set_survey(false); nocsif_lora_hunt_stop(); }
    } else if (s_h->lte) {
        nocsif_ble_request_scan(false);         /* only the towers of the last search: nothing listens */
        nocsif_lora_set_survey(false);
        nocsif_lora_hunt_stop();
        nocsif_wifi_request_parse(false);
        nocsif_wifi_request_monitor(false);
    } else if (s_h->lora) {
        /* LoRa (SX1262): stop BLE scan (controller RESIDENT) + WiFi sniffer (STA stays associated). */
        nocsif_ble_request_scan(false);
        nocsif_wifi_request_parse(false);
        nocsif_wifi_request_monitor(false);
        hunt_lora_bringup();                       /* PSRAM stack → always spawns (no gate, no wall) */
    } else if (s_h->wifi) {
        /* WiFi monitor: stop BLE scan (controller RESIDENT), stop LoRa ACTIVITY but keep its worker WARM
         * (PSRAM stack — no churn per switch), turn the sniffer ON (no re-assoc). Hold the background
         * detectors' scan off too, or the alert tick restarts it within ~4 s and it shares the radio. */
        s_h->wifi_hold = true;
        nocsif_ble_bg_hold(true);                 /* now, not at the next alert tick */
        nocsif_ble_request_scan(false);
        nocsif_lora_set_survey(false);
        nocsif_lora_hunt_stop();
        nocsif_wifi_request_parse(true);          /* promiscuous monitor + AP parser (live RSSI table) */
        nocsif_wifi_request_monitor_hop(true);    /* discover across channels until a target is pinned */
    } else {
        /* BLE observer: stop LoRa ACTIVITY (worker stays warm) + WiFi sniffer (STA stays associated),
         * scan on the RESIDENT controller. */
        nocsif_lora_set_survey(false);
        nocsif_lora_hunt_stop();
        nocsif_wifi_request_parse(false);
        nocsif_wifi_request_monitor(false);
        nocsif_ble_request_scan(true);
    }
}

/* BLE: drain every advert since the last tick; learn the advert interval from their own timestamps; bin each
 * RAW reading at the raw yaw and log it at the current position for the walking gradient. A scan response
 * follows its advert by < 1 ms on the same channel — a duplicate, not a new look — so it is skipped. Adverts
 * older than 250 ms (the screen was covered, or a tick stalled) still feed the gap learner but are NOT binned:
 * the heading they were heard at is unknown. */
static void hunt_ble_drain_tick(uint32_t now, bool heard)
{
    nocsif_ble_hunt_sample_t smp[HUNT_BLE_DRAIN_MAX];
    int n = nocsif_ble_hunt_drain(&s_bh_ble_cursor, smp, HUNT_BLE_DRAIN_MAX);
    if (n <= 0) return;
    const uint32_t now_ms  = (uint32_t)(esp_timer_get_time() / 1000);
    const bool     can_bin = s_h->hd_have && s_h->sig_ok && heard;
    for (int k = 0; k < n; k++) {
        uint32_t g = s_h->ble_fresh_ms ? smp[k].ms - s_h->ble_fresh_ms : 0;
        if (s_h->ble_fresh_ms && g < 15) continue;                     /* scan response to the same advert */
        if (g >= 20 && g <= 10000) {                                    /* plausible advert gap */
            if (!s_h->ble_gap_ms) s_h->ble_gap_ms = g;
            else                  s_h->ble_gap_ms += ((int32_t)g - (int32_t)s_h->ble_gap_ms) / 4;   /* EMA */
        }
        s_h->ble_fresh_ms = smp[k].ms;
        if (can_bin && now_ms - smp[k].ms <= 250) {
            hunt_bin_sample(hunt_bin_of(s_h->hd_raw), (float)smp[k].rssi, now);
            hunt_pos_push(s_h->px, s_h->py, smp[k].rssi, now);
        }
    }
}

/* LTE: every round of the meter and every sweep that heard the target, at the heading it was heard at. */
static void hunt_lte_read_tick(uint32_t now)
{
    struct nomodem_reading r[8];
    for (int n; (n = hunt_lte_read(&s_h->le, r, 8)) > 0;) {
        for (int k = 0; k < n; k++) {
            const bool late = (uint32_t)(esp_timer_get_time() / 1000) - r[k].ms > 1000;      /* the screen was covered: heard elsewhere */
            if (late || !s_h->hd_have || !s_h->sig_ok) continue;
            hunt_bin_sample(hunt_bin_of(r[k].heading >= 0 ? r[k].heading : s_h->hd_raw), r[k].db, now);
            hunt_pos_push(s_h->px, s_h->py, (int)lroundf(r[k].db), now);
        }
    }
}

/* Fast (~90 ms) repaint: smooth the heading and redraw the dial so rotation glides instead of stepping.
 * The heavy work (labels, pick list, bin logging) stays on the 500 ms tick below. */
static void ble_hunt_fast_tick(lv_timer_t *t)
{
    if (!s_h) return;
    (void)t;
    if (s_h->meter == NULL) return;
    /* Stand down while a child screen (device detail / GATT) is on top: no dial repaint + no audio cue
     * so the child owns the screen + speaker. Resumes when Signal Hunt is the top screen again. */
    if (nocsif_nav_top() != s_h->scr) return;

    float raw;
    if (nocsif_imu_heading_deg(&raw)) {
        s_h->hd_raw = raw;      /* samples are binned at this; the smoothed copies below are for drawing / walking */
        if (!s_h->hd_have) { s_h->hd_smooth = raw; s_h->hd_walk = raw; s_h->hd_have = true; }
        else {
            s_h->hd_smooth = ang_norm360(s_h->hd_smooth + ang_shortest(raw, s_h->hd_smooth) * 0.35f);
            s_h->hd_walk   = ang_norm360(s_h->hd_walk   + ang_shortest(raw, s_h->hd_walk)   * 0.08f);
        }
    }

    if (s_h->note) {
        if (s_h->hd_have) {
            char nb[56];
            snprintf(nb, sizeof nb, TR("heading %d\xC2\xB0 " NOCSIF_DOT " relative, no compass"),
                     (int)lroundf(s_h->hd_smooth));
            nocsif_app_label_set(s_h->note, nb);
        } else if (nocsif_imu_online()) {
            nocsif_app_label_set(s_h->note, TR("heading " NOCSIF_DOT " settling\xE2\x80\xA6 (rotate to test)"));
        } else {
            nocsif_app_label_set(s_h->note, TR("heading " NOCSIF_DOT " motion sensor offline"));
        }
    }

    if (s_h->wifi) wifi_hunt_ema_update();

    /* Motion-aware map: detect walking, set the forgetting windows, expire + re-weight the bins (no level decay),
     * then log this tick's reading (see the per-bin buffer block above hunt_bins_reset). */
    const uint32_t now = lv_tick_get();
    uint32_t nsteps = hunt_motion_tick(now);
    hunt_windows_update();
    hunt_bin_age(now);

    /* Dead reckoning: each counted step advances the yaw-frame position along the heading — only while
     * WALKING (a stray count during a spin must not random-walk the position and feed the gradient junk)
     * and only while GNSS does not own the position. */
    if (nsteps && s_h->walking && !s_h->src_gnss && s_h->hd_have) {
        float a = s_h->hd_walk * (float)M_PI / 180.0f;        /* the slow heading: arm swing averaged out */
        s_h->px += HUNT_STRIDE_M * (float)nsteps * sinf(a);
        s_h->py += HUNT_STRIDE_M * (float)nsteps * cosf(a);
    }

    if (hunt_target_active()) {
        if (s_h->lte)  hunt_lte_read_tick(now);
        if (s_h->lora) hunt_lora_look_tick(now);   /* this window's 10 ms reads -> a look: bins, level, floor */
        huntview_t v; huntview_get(&v);
        int pct = v.heard ? hunt_pct(v.smoothed) : 0;
        const bool held = hunt_fade_of(v.heard, v.age_ms) > 0.0f;   /* quiet: hold-and-fade, no live % */

        /* Log into the bin we are FACING on every fresh reading (LoRa's envelope is continuous → every
         * tick; BLE / WiFi → when the frame count moves). §4.14: only a real signal is binned. */
        bool  fresh;
        int   sample = v.smoothed;
        float shd = s_h->hd_raw, sx = s_h->px, sy = s_h->py;      /* where the sample was heard (raw yaw: no lag) */
        if (s_h->lora) {
            /* LoRa: every look was binned + logged by hunt_lora_look_tick above (no single-sample log here) */
            fresh = false;
            s_h->quiet = hunt_burst_quiet_now(now);
            s_h->lost  = v.heard && v.age_ms != 0xFFFFFFFFu && v.age_ms >= hunt_stale_ms() + HUNT_FADE_MS;
        } else {
            fresh = v.heard && v.frames != s_h->last_frames;
            s_h->lost = v.heard && v.age_ms != 0xFFFFFFFFu && v.age_ms >= hunt_stale_ms() + HUNT_FADE_MS;
            /* BLE: every advert since the last tick is binned at its own heading by hunt_ble_drain_tick (no EMA
             * smear, no drops), so the shared single-sample block below must not log it again. WiFi bins ONE
             * raw packet per fresh tick (arm below). The EMA still drives the proximity % / audio below. */
            if (s_h->lte) fresh = false;           /* hunt_lte_read_tick above */
            else if (!s_h->wifi) {
                hunt_ble_drain_tick(now, v.heard);
                fresh = false;
            }
            /* WiFi: the newest RAW packet of this tick, binned at the raw yaw by the shared block below (why one
             * per tick, not every packet: see the WiFi pointing block above hunt_bins_reset). Learn the packet
             * gap so a sporadic station / probe gets burst-aware windows; an AP stays ~102 ms. */
            else if (fresh) {
                sample = v.raw;
                uint32_t pkt_ms = now - (v.age_ms < 60000u ? v.age_ms : 0u);   /* when the packet arrived */
                if (s_h->wh_fresh_ms) {
                    uint32_t g = pkt_ms - s_h->wh_fresh_ms;
                    if (g >= 20 && g <= 20000) {                 /* plausible packet gap (ignore glitches) */
                        if (!s_h->wh_gap_ms) s_h->wh_gap_ms = g;
                        else              s_h->wh_gap_ms += ((int32_t)g - (int32_t)s_h->wh_gap_ms) / 4;   /* EMA */
                    }
                }
                s_h->wh_fresh_ms = pkt_ms;
                /* As BLE's drain: a reading older than 250 ms (the tick stalled / the screen was covered, or a
                 * probe-table eviction moved the summed seq) was heard at an UNKNOWN heading — learn from it,
                 * never bin it. */
                if (v.age_ms > 250) fresh = false;
            }
        }
        s_h->last_frames = v.frames;
        if (s_h->hd_have && s_h->sig_ok && v.heard) {
            if (fresh) {
                hunt_bin_sample(hunt_bin_of(shd), (float)sample, now);
                /* WiFi: the gradient wants LOCAL-MEAN power, not one fading-dominated packet (±5 dB at
                 * λ≈12.5 cm). A beaconing AP gives ~10 readings/s, so log the mean of everything heard since
                 * the last logged position (several wavelengths of path while walking). The bins keep the
                 * raw (their per-bin median rejects a fade; no EMA rotation lag). BLE/LoRa unchanged. */
                bool wifi_gs = s_h->wifi && !s_h->lora;
                int  gs      = sample;
                if (wifi_gs) {
                    if (s_h->wh_acc_n >= 64) { s_h->wh_acc *= 0.5f; s_h->wh_acc_n /= 2; }   /* bound it (pos ring unallocated) */
                    s_h->wh_acc += (float)sample; s_h->wh_acc_n++;
                    gs = (int)lroundf(s_h->wh_acc / (float)s_h->wh_acc_n);
                }
                if (hunt_pos_push(sx, sy, gs, now) && wifi_gs) { s_h->wh_acc = 0.0f; s_h->wh_acc_n = 0; }
            }
            /* Walking: what we heard 2-5 s ago was heard from BEHIND — log it there. Rising signal keeps
             * the needle ahead; falling swings it behind you ("you passed it"). */
            int behind;
            if (s_h->walking && !held && hunt_hist_behind(&behind) && behind >= v.smoothed + 3)   /* only a real drop says "behind" (never off a held level) */
                hunt_bin_sample(hunt_bin_of(s_h->hd_smooth + 180.0f), (float)behind, now);
        }
        hunt_near_tick(pct, v.heard && !held, now);   /* last metres: the needle follows the percentage */
        hunt_dial_paint(pct, v.heard, v.age_ms);      /* needle brightness = proximity (fades grey when quiet) */

        /* eyes-free proximity cue: beep rate + pitch rise as the signal strengthens. A phase accumulator
         * over the ~90 ms tick fires nocsif_audio_tone (raw channel, so the on-screen toggle is its mute).
         * §4.13 fix #4: both outputs are driven from a low-passed cue level (s_h->cue_lvl) instead of the
         * raw pct, so a noisy RSSI no longer makes the timing AND pitch jitter together — the cue glides. */
        if (s_h->audio_on && nocsif_audio_tx_ready()) {
            if (v.heard && !held) {                   /* a held (stale) level is not beeped as if it were live */
                /* alpha 0.15: slower than the 0.30 dial EMA, so the cue follows the trend not the ripple
                 * (do NOT re-tune the dial EMA — that is a separate, deliberately-faster smoother). */
                s_h->cue_lvl += ((float)pct - s_h->cue_lvl) * (s_h->tgt_moving ? 0.30f : 0.15f);   /* faster on a moving target */
                float rate = 1.5f + s_h->cue_lvl / 100.0f * 3.5f;  /* 1.5..5 Hz */
                s_h->beep_phase += rate * 0.090f;
                if (s_h->beep_phase >= 1.0f) {
                    s_h->beep_phase -= 1.0f;
                    uint32_t freq = (uint32_t)(500.0f + s_h->cue_lvl * 6.5f);   /* ~500..1150 Hz */
                    nocsif_audio_tone(freq, 40, 70);
                }
            } else {
                s_h->cue_lvl += (0.0f - s_h->cue_lvl) * 0.15f;    /* decay toward silence when lost */
                s_h->beep_phase = 0.0f;                           /* silent while acquiring */
            }
        }
    }
}

static void ble_hunt_tick(lv_timer_t *t)
{
    if (!s_h) return;
    (void)t;
    if (s_h->meter == NULL) {
        return;
    }
    /* Only DRIVE the radio while Signal Hunt is the top screen; a pushed child (device detail / GATT) then
     * owns the radio without this tick re-arming scan/monitor under it. Label/row updates run regardless
     * (so the in-build seed tick — which runs before nav pushes us — still populates the screen). */
    bool on_top = (nocsif_nav_top() == s_h->scr);

    if (hunt_target_active()) {
        /* ---- HUNT view ---- */
        lv_obj_add_flag(s_h->pick, LV_OBJ_FLAG_HIDDEN);
        lv_obj_clear_flag(s_h->meter, LV_OBJ_FLAG_HIDDEN);
        if (!s_h->meter_vis) {   /* pick→meter: the meter is fixed-height and fits the viewport, so land at the
                                  * top and CLAMP scroll off — the tall pick list left 'content' scrollable, and a
                                  * scrolled 'content' rides the top % up under the transparent header (the clip). */
            lv_obj_t *cont = lv_obj_get_parent(s_h->meter);
            if (cont) {
                lv_obj_update_layout(cont);
                lv_obj_scroll_to_y(cont, 0, LV_ANIM_OFF);
                if (lv_obj_get_scroll_bottom(cont) <= 0)   /* meter fits → clamp scroll so the % can't ride the header;
                                                            * if it ever overflowed, keep scroll so controls stay reachable */
                    lv_obj_clear_flag(cont, LV_OBJ_FLAG_SCROLLABLE);
            }
            s_h->meter_vis = true;
        }

        /* Keep WiFi capture up + locked to the pinned target's channel. A parse request can land before the
         * radio is ready when we arrived straight from a Live-Networks tap, so re-assert it here. A probe
         * with an unknown channel (s_h->wh_ch 0) keeps hopping instead of locking to an invalid channel. */
        if (on_top && s_h->wifi && s_h->wh_active && !nocsif_reliability_safe_mode()) {
            if (!nocsif_wifi_parse_active())                        nocsif_wifi_request_parse(true);  /* (re)arm the sniffer */
            else if (s_h->wh_ch >= 1 && s_h->wh_ch <= 14 &&
                     nocsif_wifi_monitor_channel() != s_h->wh_ch)      nocsif_wifi_request_monitor_channel(s_h->wh_ch);
        }
        /* Same for a targeted LoRa hunt arrived-at from a Band-Survey tap: ensure the 8 KB worker exists
         * (freeing WiFi's RAM if tight) + parked on the frequency, self-healing across the async yield. */
        if (on_top && s_h->lora && s_h->lora_targeted && !nocsif_reliability_safe_mode()) {
            hunt_lora_bringup();
        }
        if (on_top && s_h->lte) hunt_lte_drive(&s_h->le);

        huntview_t v;
        huntview_get(&v);
        nocsif_app_label_set(s_h->target, hunt_target_str());
        const int32_t pcol_w = hunt_fit_name();   /* LoRa: the frequency keeps one line; what's left for the % column */

        /* GNSS (the hunt holds the receiver on; indoors it simply never fixes): walking confirmation, the
         * yaw→north offset + track mode at speed, and the position source hand-over. 500 ms tick. */
        {
            nocsif_gnss_fix_t fx;
            bool good = nocsif_gnss_fix_snapshot(&fx) && fx.valid && fx.fix_age_ms < HUNT_GNSS_AGE_MS &&
                        (fx.hdop <= 0.0f || fx.hdop <= HUNT_GNSS_HDOP_MAX) &&
                        (fx.lat_deg != 0.0 || fx.lon_deg != 0.0);
            s_h->gnss_good = good;
            s_h->gnss_kmh  = good ? fx.speed_kmh : 0.0f;
            s_h->gnss_walk = good && fx.speed_kmh >= HUNT_WALK_GNSS_KMH;
            if (good && fx.speed_kmh >= HUNT_TRACK_ON_KMH && s_h->hd_have) {
                float off = ang_norm360(fx.course_deg - s_h->hd_smooth);
                if (!s_h->north_have) {
                    s_h->north_off = off; s_h->north_have = true;
                    ESP_LOGI(TAG, "hunt: yaw->north offset %d deg (course %d, yaw %d)", (int)off,
                             (int)fx.course_deg, (int)s_h->hd_smooth);
                } else {
                    s_h->north_off = ang_norm360(s_h->north_off + ang_shortest(off, s_h->north_off) * 0.25f);
                }
                if (!s_h->track) { s_h->track = true; ESP_LOGI(TAG, "hunt: track mode (%d km/h) - dial follows your course", (int)fx.speed_kmh); }
            } else if (s_h->track && (!good || fx.speed_kmh < HUNT_TRACK_OFF_KMH)) {
                s_h->track = false;
                ESP_LOGI(TAG, "hunt: track mode off - dial follows your heading");
            }
            if (s_h->track) s_h->course_yaw = ang_norm360(fx.course_deg - s_h->north_off);
            bool use_gnss = good && s_h->north_have;
            if (use_gnss) {
                if (!s_h->gn_have0) { s_h->gn_lat0 = fx.lat_deg; s_h->gn_lon0 = fx.lon_deg; s_h->gn_have0 = true; }
                float e = (float)((fx.lon_deg - s_h->gn_lon0) * 111320.0 * cos(s_h->gn_lat0 * M_PI / 180.0));
                float n = (float)((fx.lat_deg - s_h->gn_lat0) * 110574.0);
                float o = s_h->north_off * (float)M_PI / 180.0f, co = cosf(o), so = sinf(o);
                float x = e * co - n * so, y = n * co + e * so;      /* true bearing b -> yaw-frame b - off */
                if (!s_h->src_gnss) {
                    s_h->gn_bx = s_h->px - x; s_h->gn_by = s_h->py - y;   /* continuous at the switch */
                    s_h->src_gnss = true;
                    ESP_LOGI(TAG, "hunt: position source -> gnss");
                }
                s_h->px = x + s_h->gn_bx; s_h->py = y + s_h->gn_by;
            } else if (s_h->src_gnss) {
                s_h->src_gnss = false;
                ESP_LOGI(TAG, "hunt: position source -> steps");
            }
        }
        hunt_grad_fit(lv_tick_get());
        hunt_repin_tick(&v, lv_tick_get());      /* BLE: follow a rotated random address, keep the map */

        /* §4.14 — "signal present": LoRa needs a look over the tracked floor (a parked frequency with no
         * transmitter reads the floor forever, and floor readings carry no bearing — see s_h->sig_ok); for
         * BLE / WiFi it is simply "heard". Gates the bin logging and the spin prompt on the dial. */
        if (s_h->lora) {
            /* a look was heard (the gate is per look, in hunt_lora_look_tick, which also tracks the floor) */
            s_h->sig_ok = nocsif_lora_hunting() && v.heard;
        } else {
            s_h->sig_ok = v.heard;
        }

        char buf[64];
        if (s_h->lora && !nocsif_lora_hunting()) {         /* §4.14: honest — the engine is not running */
            nocsif_app_label_set(s_h->pct, "");         /* the big font has digits only: a dash would be an empty box */
            const char *const unavail[] = { TR("LoRa engine"), TR("unavailable") };
            hunt_join_fit(buf, sizeof buf, s_h->dbm, pcol_w, " ", unavail, 2);
            nocsif_app_label_set(s_h->dbm, buf);
            nocsif_app_label_set(s_h->seen, TR("retrying the radio worker\xE2\x80\xA6"));
        } else if (!v.heard) {
            nocsif_app_label_set(s_h->pct, "");
            lv_obj_set_style_text_color(s_h->pct, NOCSIF_WHITE, 0);
            nocsif_app_label_set(s_h->dbm, TR("acquiring\xE2\x80\xA6"));
            nocsif_app_label_set(s_h->seen, s_h->lte ? hunt_lte_waits(&s_h->le, false)
                                    : s_h->lora ? TR("reading the channel " NOCSIF_DOT " keep still")
                                    : s_h->wifi  ? TR("no frames yet " NOCSIF_DOT " it may transmit in bursts")
                                                 : TR("no adverts yet " NOCSIF_DOT " keep still"));
        } else {
            int pct = hunt_pct(v.smoothed);
            snprintf(buf, sizeof buf, "%d", pct);
            nocsif_app_label_set(s_h->pct, buf);
            /* hold-and-fade: a quiet target's % is its LAST value — shown dimmed, not zeroed, not as live */
            const bool held = hunt_fade_of(v.heard, v.age_ms) > 0.0f;
            lv_obj_set_style_text_color(s_h->pct, held ? NOCSIF_STEEL : NOCSIF_WHITE, 0);
            if (s_h->lora) {   /* one line where it fits beside the frequency, else broken between the parts */
                char s0[16], s1[16], s2[20];
                snprintf(s0, sizeof s0, TR("%d dBm"), v.smoothed);
                snprintf(s1, sizeof s1, TR("peak %d"), v.peak);
                snprintf(s2, sizeof s2, TR("floor %d"), s_h->lora_floor);
                const char *const seg[] = { s0, s1, s2 };
                hunt_join_fit(buf, sizeof buf, s_h->dbm, pcol_w, " " NOCSIF_DOT " ", seg, 3);
            }
            else if (s_h->lte) hunt_lte_level(&s_h->le, buf, sizeof buf);
            else           snprintf(buf, sizeof buf, TR("%d dBm " NOCSIF_DOT " peak %d"), v.smoothed, v.peak);
            /* distance hint from the advertised TX power (log-distance, n = 2.5): rough, but it reads */
            if (hunt_is_ble() && s_h->fp.valid && s_h->fp.tx_pwr_ok) {
                float dm = powf(10.0f, ((float)s_h->fp.tx_pwr - (float)v.smoothed) / 25.0f);
                size_t l = strlen(buf);
                if (dm < 1.0f)       snprintf(buf + l, sizeof buf - l, " " NOCSIF_DOT " <1 m");
                else if (dm < 99.0f) snprintf(buf + l, sizeof buf - l, " " NOCSIF_DOT " ~%d m", (int)lroundf(dm));
            }
            nocsif_app_label_set(s_h->dbm, buf);

            /* (Bin logging moved to the ~90 ms tick — every fresh reading, not one per 500 ms.) */

            /* 500 ms RSSI history → the closing / receding trend (3 s window) + the walking behind-bin. A
             * moving target shows up here first: the dial can only say where it WAS, the trend says whether
             * you are gaining on it now. */
            if (s_h->sig_ok && !held) {               /* a held level is not a new reading: no fake flat trend */
                s_h->hist[s_h->hist_w] = (int16_t)v.smoothed;
                s_h->hist_w = (uint8_t)((s_h->hist_w + 1) % HUNT_HIST_N);
                if (s_h->hist_n < HUNT_HIST_N) s_h->hist_n++;
                if (s_h->hist_n > 6) {
                    int old = s_h->hist[((int)s_h->hist_w - 7 + HUNT_HIST_N) % HUNT_HIST_N];   /* 3 s ago */
                    int d   = v.smoothed - old;
                    s_h->trend_dir = d >= HUNT_TREND_DB ? 1 : d <= -HUNT_TREND_DB ? -1 : 0;
                }
            }

            hunt_target_judge(lv_tick_get(), v.smoothed, v.heard && !held);

            /* meta line (under the name): live/stale + the trend (or the frame count while steady) + walking,
             * plus the states that matter most: a quiet bursty emitter (where was it), a lost target (bearing
             * kept), a rotated address (still tracking), a moving target. */
            const char *tr = s_h->trend_dir > 0 ? TR("closing") : s_h->trend_dir < 0 ? TR("receding") : NULL;
            uint32_t nowms = lv_tick_get();
            if (s_h->quiet && s_h->burst_last.valid) {
                float bb, bd; hunt_burst_bearing(&bb, &bd);
                snprintf(buf, sizeof buf, TR("last burst %us ago " NOCSIF_DOT " %d dBm " NOCSIF_DOT " %d m back"),
                         (unsigned)((nowms - s_h->burst_last.t) / 1000), s_h->burst_last.rssi, (int)bd);
            }
            else if (s_h->lora && !s_h->sig_ok)
                                 snprintf(buf, sizeof buf, TR("no energy on the channel " NOCSIF_DOT " needs a transmitter"));
            else if (s_h->lost)  snprintf(buf, sizeof buf, TR("lost %us ago " NOCSIF_DOT " last bearing kept"), (unsigned)(v.age_ms / 1000));
            else if (held)       snprintf(buf, sizeof buf, TR("last heard %us ago " NOCSIF_DOT " bearing held"),
                                          (unsigned)(v.age_ms / 1000));
            /* LoRa between bursts (level held): burst-to-burst warmer / colder - the walking hint for an emitter
             * that is silent most of the time (each burst's mean vs the one before) */
            else if (s_h->lora && v.age_ms >= 1500) {
                unsigned ago = (unsigned)(v.age_ms / 1000);
                if (s_h->lh && s_h->lh->bdelta_ok && s_h->lh->bdelta >= 3)
                    snprintf(buf, sizeof buf, TR("burst %us ago " NOCSIF_DOT " warmer +%d dB"), ago, s_h->lh->bdelta);
                else if (s_h->lh && s_h->lh->bdelta_ok && s_h->lh->bdelta <= -3)
                    snprintf(buf, sizeof buf, TR("burst %us ago " NOCSIF_DOT " colder %d dB"), ago, s_h->lh->bdelta);
                else if (s_h->lh && s_h->lh->bdelta_ok)
                    snprintf(buf, sizeof buf, TR("burst %us ago " NOCSIF_DOT " about the same"), ago);
                else
                    snprintf(buf, sizeof buf, TR("burst %us ago " NOCSIF_DOT " waiting for the next"), ago);
            }
            else if (s_h->repin_ms && nowms - s_h->repin_ms < 5000)
                                 snprintf(buf, sizeof buf, TR("address changed " NOCSIF_DOT " still tracking"));
            else if (s_h->near)  snprintf(buf, sizeof buf, TR("close " NOCSIF_DOT " trust the %% over the arrow now"));
            else if (s_h->tgt_moving) snprintf(buf, sizeof buf, TR("target moving " NOCSIF_DOT " %s"), tr ? tr : TR("steady"));
            else if (s_h->walking) snprintf(buf, sizeof buf, TR("walking " NOCSIF_DOT " %s"), tr ? tr : TR("map refreshing"));
            /* A router (AP), once the spin has set a bearing. Through walls the strongest arrival is the way IN —
             * a doorway, a hall — not a straight line, so: follow it, and spin again at each doorway. A spin with
             * no real body-shadow lobe (first-harmonic < 3 dB: a line-of-sight lobe is ~8-10 dB, fading noise
             * alone fits ~1-2 dB) has no direction worth following here — walk and let the % lead. */
            else if (s_h->wifi && s_h->wh_kind == WH_AP && s_h->calibrated) {
                if (s_h->fit_amp >= 0.0f && s_h->fit_amp < 3.0f)
                                   snprintf(buf, sizeof buf, TR("no clear direction " NOCSIF_DOT " walk, watch the %%"));
                else               snprintf(buf, sizeof buf, TR("follow it " NOCSIF_DOT " re-spin at each doorway"));
            }
            else if (tr)           snprintf(buf, sizeof buf, TR("live " NOCSIF_DOT " %s"), tr);
            else                   snprintf(buf, sizeof buf, TR("live " NOCSIF_DOT " %u %s"), v.frames, s_h->lte ? TR("readings") : TR("frames"));
            nocsif_app_label_set(s_h->seen, buf);
        }
        return;
    }

    /* ---- PICK view ---- */
    lv_obj_clear_flag(s_h->pick, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s_h->meter, LV_OBJ_FLAG_HIDDEN);
    { lv_obj_t *cont = lv_obj_get_parent(s_h->pick);   /* the device list can overflow → restore scroll (the meter
                                                        * view clamped it off so the % could not ride the header) */
      if (cont) lv_obj_add_flag(cont, LV_OBJ_FLAG_SCROLLABLE); }
    s_h->meter_vis = false;
    hunt_lobes_tick(lv_tick_get());   /* per-device lobes → "ahead" tags on the list (BLE) */

    /* LoRa-only "Range" row: retune the survey window from here (hidden in BLE/WiFi mode). */
    if (s_h->range_row) {
        if (s_h->lora) {
            lv_obj_clear_flag(s_h->range_row, LV_OBJ_FLAG_HIDDEN);
            if (s_h->range_lbl) { char rb[40]; snprintf(rb, sizeof rb, TR("%.0f\xE2\x80\x93%.0f MHz"),
                                  (double)nocsif_lora_survey_lo_mhz(), (double)nocsif_lora_survey_hi_mhz());
                                  nocsif_app_label_set(s_h->range_lbl, rb); }
        } else {
            lv_obj_add_flag(s_h->range_row, LV_OBJ_FLAG_HIDDEN);
        }
    }

    for (int i = 0; i < 2; i++) if (s_h->lte_rows[i]) lv_obj_set_flag(s_h->lte_rows[i], LV_OBJ_FLAG_HIDDEN, !s_h->lte);

    /* Radio-mode self-heal (requests are async). Nothing is re-inited or power-cycled here — WiFi's
     * sniffer is toggled on the already-running STA, BLE scans on the resident controller, LoRa is
     * best-effort. A request that lands a tick early simply gets re-asserted next tick. Skipped while a
     * child screen owns the radio (on_top). */
    if (s_h->lte) {
        if (on_top) hunt_lte_drive(&s_h->le);
    } else if (on_top && s_h->lora) {
        /* Keep trying to spawn the 8 KB LoRa worker (only fits when the phone link is idle — best-effort),
         * then keep the band survey running so the signal list fills. */
        hunt_lora_bringup();
    } else if (on_top && s_h->wifi && !nocsif_reliability_safe_mode()) {
        if (!nocsif_wifi_parse_active())                        nocsif_wifi_request_parse(true);  /* (re)arm the sniffer */
        else if (!s_h->wh_active && !nocsif_wifi_monitor_hopping()) nocsif_wifi_request_monitor_hop(true);
    } else if (on_top && !s_h->wifi && !nocsif_reliability_safe_mode()) {
        /* BLE observer scan for the pick list. With CONFIG_BT_CTRL_BLE_MAX_ACT=3 the scan runs alongside
         * the resident controller's phone advert AND with WiFi up — it needs a controller activity slot,
         * not a big contiguous heap block (proven on-device: scan starts at largest~960). So keep it
         * scanning, exactly like the Scan Devices screen. The OLD gate (!ble_available + largest>=24 KB,
         * else yield WiFi) never fired once the controller became resident at boot (available=true) and
         * the heap never reached 24 KB — which is why Signal Hunt showed no BLE scan. */
        if (!nocsif_ble_scan_active() && !nocsif_ble_starting())
            nocsif_ble_request_scan(true);
    }

    char buf[72];
    const char *msg;
    bool active;
    int  n;
    if (s_h->lte) {
        if (!s_h->frozen) s_h->order_n = hunt_lte_list(&s_h->le, s_h->order, HUNT_ORDER_MAX);
        n   = s_h->order_n;
        msg = hunt_lte_status(&s_h->le, &active);
    } else if (s_h->lora) {
        nocsif_lora_survey_t sv;
        int nsig = nocsif_lora_survey_snapshot(&sv) ? sv.nsig : 0;
        active = nocsif_lora_surveying();
        n = nsig;                           /* §4.14: survey-detected signals ONLY (the 915 preset row is gone) */
        if (n > HUNT_PICK) n = HUNT_PICK;
        if (nsig <= 0) {
            snprintf(buf, sizeof buf, TR("scanning %.0f\xE2\x80\x93%.0f MHz " NOCSIF_DOT " waiting for signals"),
                     (double)nocsif_lora_survey_lo_mhz(), (double)nocsif_lora_survey_hi_mhz());
            msg = buf;
        } else {
            snprintf(buf, sizeof buf, TR("%d signal%s " NOCSIF_DOT " tap one to hunt it"), nsig, nsig == 1 ? "" : "s");
            msg = buf;
        }
    } else if (s_h->wifi) {
        active = nocsif_wifi_parse_active();
        n      = s_h->frozen ? s_h->order_n : wifi_hunt_build_unified();   /* unified AP + client + probe list;
                                                                             * also builds the order (held when frozen) */
        if (nocsif_reliability_safe_mode())    msg = TR("WiFi disabled (safe mode)");
        else if (!active)                      msg = TR("starting monitor\xE2\x80\xA6");
        else if (n <= 0)                       msg = TR("scanning " NOCSIF_DOT " tap a signal to hunt it");
        else { snprintf(buf, sizeof buf, TR("%d signal%s " NOCSIF_DOT " tap one to hunt"), n, n == 1 ? "" : "s");
               msg = buf; }
    } else {
        active = nocsif_ble_scan_active();
        n      = nocsif_ble_dev_count();
        if (nocsif_reliability_safe_mode())    msg = TR("BLE disabled (safe mode)");
        else if (!nocsif_ble_available() && !nocsif_ble_starting())
                                               msg = TR("switching to BLE\xE2\x80\xA6");
        else if (nocsif_ble_starting())        msg = TR("starting " NOCSIF_DOT " releasing WiFi\xE2\x80\xA6");
        else if (!active)                      msg = TR("stopped " NOCSIF_DOT " tap a device to pin & hunt");
        else if (n <= 0)                       msg = TR("scanning " NOCSIF_DOT " tap a device to hunt it");
        else { snprintf(buf, sizeof buf, TR("%d device%s " NOCSIF_DOT " tap one to hunt"), n, n == 1 ? "" : "s");
               msg = buf; }
    }
    if (s_h->frozen) { msg = TR("list frozen " NOCSIF_DOT " tap one to hunt"); n = s_h->order_n; }
    nocsif_app_label_set(s_h->status, msg);
    lv_obj_set_style_text_color(s_h->status, active ? NOCSIF_VIOLET : NOCSIF_STEEL, 0);

    int pages = (n + HUNT_PICK - 1) / HUNT_PICK;
    if (pages < 1)          pages = 1;
    if (s_h->page >= pages) s_h->page = 0;
    int base = s_h->page * HUNT_PICK;
    nocsif_lora_survey_t lsv;
    bool lsv_have = s_h->lora && nocsif_lora_survey_snapshot(&lsv);
    if (!s_h->wifi && !s_h->lte && !s_h->frozen) hunt_order_build(n, lsv_have ? &lsv : NULL);   /* WiFi + LTE order already built above;
                                                                                    * strongest first; held when frozen */
    for (int i = 0; i < HUNT_PICK; i++) {
        int slot = base + i;
        bool filled = false;
        if (slot < s_h->order_n) {
            int idx = s_h->order[slot];
            if (s_h->lte) {
                hunt_lte_row(&s_h->le, idx, &s_h->rows[i]);
                filled = true;
            } else if (s_h->lora) {
                if (lsv_have && idx < lsv.nsig) {
                    const nocsif_lora_signal_t *sg = &lsv.sig[idx];
                    char sub[64];
                    /* band + what it likely is, then the width - only when the survey's bins could measure one
                     * (a coarse wide-range sweep can't: hits instead). The old "span x 0.5 MHz" assumed 500 kHz
                     * bins whatever the range. */
                    float sk = hunt_lora_span_khz(sg);
                    hunt_profile_t sp = hunt_profile_lora(nocsif_lora_survey_freq_mhz(sg->bin), sk);
                    if (sk >= 1000.0f)  snprintf(sub, sizeof sub, TR("%d dBm " NOCSIF_DOT " %s " NOCSIF_DOT " %.1f MHz"),
                                                 sg->peak_rssi, TR(sp.band), (double)(sk / 1000.0f));
                    else if (sk > 0.0f) snprintf(sub, sizeof sub, TR("%d dBm " NOCSIF_DOT " %s " NOCSIF_DOT " %d kHz"),
                                                 sg->peak_rssi, TR(sp.band), (int)lroundf(sk));
                    else                snprintf(sub, sizeof sub, TR("%d dBm " NOCSIF_DOT " %s " NOCSIF_DOT " %lu hits"),
                                                 sg->peak_rssi, TR(sp.band), (unsigned long)sg->hits);
                    /* a breadcrumb from an earlier hunt of this frequency: where + when it was last heard */
                    hunt_freq_rec_t *rec = hunt_freq_rec_find(nocsif_lora_survey_freq_mhz(sg->bin), false, 0);
                    if (rec && rec->best.valid) {
                        float dx = rec->best.x - s_h->px, dy = rec->best.y - s_h->py;
                        snprintf(sub, sizeof sub, TR("%d dBm " NOCSIF_DOT " heard %us ago " NOCSIF_DOT " %d m away"),
                                 rec->best.rssi, (unsigned)((lv_tick_get() - rec->last_ms) / 1000),
                                 (int)sqrtf(dx * dx + dy * dy));
                    }
                    hunt_lora_row_fill(&s_h->rows[i], nocsif_lora_survey_freq_mhz(sg->bin), sub, sg->peak_rssi);
                    filled = true;
                }
            } else if (s_h->wifi) {
                wifi_hunt_row_fill(&s_h->rows[i], s_h->wkind[slot], idx);   /* AP/client/probe; shows/hides itself */
                filled = true;
            } else {
                nocsif_ble_dev_t d;
                if (nocsif_ble_dev_get(idx, &d)) {
                    nocsif_app_ble_row_fill(&s_h->rows[i], &d); filled = true;
                    if (hunt_lobe_ahead(d.addr)) {            /* its lobe peaks where you face: "ahead" */
                        char mt[96];
                        snprintf(mt, sizeof mt, TR("ahead " NOCSIF_DOT " %s"), lv_label_get_text(s_h->rows[i].meta));
                        nocsif_app_label_set(s_h->rows[i].meta, mt);
                        lv_obj_set_style_text_color(s_h->rows[i].name, nocsif_accent(), 0);
                    }
                }
            }
        }
        if (!filled && s_h->rows[i].row) {
            lv_obj_add_flag(s_h->rows[i].row, LV_OBJ_FLAG_HIDDEN);
            s_h->rows[i].bars = -1;
        }
    }
    if (s_h->more && s_h->more_lbl) {
        if (n > HUNT_PICK) {
            snprintf(buf, sizeof buf, TR("page %d/%d " NOCSIF_DOT " tap for next %d"),
                     s_h->page + 1, pages, HUNT_PICK);
            nocsif_app_label_set(s_h->more_lbl, buf);
            lv_obj_clear_flag(s_h->more, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(s_h->more, LV_OBJ_FLAG_HIDDEN);
        }
    }
}

static void ble_hunt_deleted_cb(lv_event_t *e)
{
    if (!s_h) return;
    lv_timer_t *timer = (lv_timer_t *)lv_event_get_user_data(e);
    if (timer) {
        lv_timer_delete(timer);
    }
    if (s_h->fast) { lv_timer_delete(s_h->fast); s_h->fast = NULL; }
    s_h->pick = s_h->status = s_h->more = s_h->more_lbl = NULL;
    s_h->meter = s_h->target = s_h->pct = s_h->dbm = s_h->trend = s_h->seen = NULL;
    s_h->note = NULL;
    s_h->dial = s_h->you = s_h->bearing = s_h->audio_lbl = s_h->mode_lbl = NULL;
    s_h->freeze_lbl = NULL; s_h->frozen = false;
    if (s_h->needle_buf) { heap_caps_free(s_h->needle_buf); s_h->needle_buf = NULL; }   /* canvas doesn't own its buffer */
    s_h->needle = s_h->spin = NULL;
    for (int i = 0; i < HUNT_PICK; i++) s_h->rows[i].row = s_h->rows[i].name = s_h->rows[i].meta = NULL;
    for (int i = 0; i < HUNT_BINS; i++) s_h->dot[i] = NULL;
    s_h->scr = NULL;
    s_bh_ble_have = false;
    if (s_h->pos)  { heap_caps_free(s_h->pos);  s_h->pos  = NULL; }   /* gradient sample ring */
    if (s_h->binbuf) { heap_caps_free(s_h->binbuf); s_h->binbuf = NULL; }   /* per-bin sample buffers */
    s_h->wifi_hold = false;       /* background BLE detectors may scan again (released at the next alert tick;
                                   * the state block itself is freed right after this handler) */
    if (s_h->lobe) { heap_caps_free(s_h->lobe); s_h->lobe = NULL; }   /* per-device lobes */
    if (s_h->lh)      { heap_caps_free(s_h->lh);      s_h->lh      = NULL; }   /* LoRa looks state */
    nocsif_gnss_set_hold(false);    /* release the receiver the hunt held */
    nocsif_imu_set_heading(false);  /* F2: drop the gyro-backed heading sensor (idle draw back to accel) */
    nocsif_ble_hunt_clear();
    s_h->wh_active = false;
    hunt_lte_end(&s_h->le);
    /* Stop whichever radio this screen was driving and restore the coexistence baseline. The BLE controller
     * is only QUIESCED (nocsif_ble_request_release → resident + phone advert re-armed, never torn down), so
     * Bluetooth is instantly back with no reboot. WiFi (which Signal Hunt yields off in BLE/LoRa modes) is
     * restored on its lean profile. */
    nocsif_lora_deinit();           /* LoRa: sleep radio + rail off + free the 8 KB worker (no-op if it wasn't up) */
    s_h->lora = false;
    s_h->lora_targeted = false;
    if (nocsif_ltemode_active()) return;    /* there WiFi and BLE never ran */
    nocsif_wifi_request_parse(false);   /* stop the sniffer; the STA link was never touched, so it stays up */
    nocsif_wifi_request_monitor(false);
    nocsif_ble_request_release();   /* QUIESCE — controller stays resident (no teardown, no reboot) */
}


/* Stars-only backdrop for Signal Hunt: a few faint star dots scattered around the periphery (kept clear of
 * the central compass), sitting behind the header + content on the flat dark ground. This gives the clean
 * "just stars" field the operator wants — the busy orrery rings + engraved stars are hidden by the screen's
 * opaque bg — WITHOUT touching the global wallpaper. Static (drawn once); cheap (a handful of tiny objects). */
static void hunt_build_starfield(lv_obj_t *scr)
{
    static const struct { int16_t x, y; uint8_t d, opa; } stars[] = {
        {  34, 120, 2, 120 }, {  72, 188, 2,  70 }, {  26, 300, 2,  84 }, {  54, 250, 1,  60 },
        {  22, 402, 2,  92 }, {  66, 452, 2,  62 }, { 118, 150, 1,  72 }, { 356, 120, 2, 112 },
        { 330, 200, 2,  72 }, { 384, 300, 2,  86 }, { 356, 250, 1,  60 }, { 386, 410, 2,  96 },
        { 340, 452, 2,  62 }, { 300, 150, 1,  70 }, { 150, 470, 2,  76 }, { 262, 470, 2,  60 },
        { 206, 432, 1,  55 },
    };
    for (unsigned i = 0; i < sizeof(stars) / sizeof(stars[0]); i++) {
        lv_obj_t *s = lv_obj_create(scr);
        lv_obj_remove_style_all(s);
        lv_obj_set_size(s, stars[i].d, stars[i].d);
        lv_obj_set_style_radius(s, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(s, NOCSIF_BONE, 0);
        lv_obj_set_style_bg_opa(s, stars[i].opa, 0);
        lv_obj_set_pos(s, stars[i].x, stars[i].y);
        lv_obj_add_flag(s, LV_OBJ_FLAG_IGNORE_LAYOUT);
        lv_obj_clear_flag(s, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_move_background(s);   /* behind the header + content */
    }
}

/* How Signal Hunt was opened: by id (arg NULL: the BLE pick list, in LTE Mode the LTE one), or pre-aimed by another screen. */
enum { HUNT_IN_WIFI_AP = 1, HUNT_IN_LORA = 2, HUNT_IN_LTE = 3 };
typedef struct { uint8_t kind; uint8_t bssid[6]; const char *name; uint8_t channel; float lora_mhz; const cellscan_cell_t *cell; } hunt_entry_t;

static lv_obj_t *hunt_enter(void *arg)
{
    const hunt_entry_t *in = (const hunt_entry_t *)arg;
    /* the per-open state starts zeroed: give the tunables the values they had as initialised statics */
    s_h->decay_dbs = HUNT_DECAY_STILL_DBS; s_h->ttl_ms = HUNT_BIN_TTL_STILL_MS; s_h->pos_min_m = 0.5f;
    s_h->grad_win_ms = HUNT_GRAD_WIN_MS; s_h->rssi_min = HUNT_RSSI_MIN; s_h->lora_floor = HUNT_LORA_FLOOR_DFLT;
    s_h->lora_bw = 125.0f; s_h->fit_amp = -1.0f;
    if (!nocsif_ltemode_active()) { nocsif_ble_init(); nocsif_ble_labels_load(); }
    /* LoRa worker is created ON DEMAND by hunt_lora_bringup() when the Radio toggle enters LoRa mode —
     * eager creation here failed ("failed to create lora worker task") whenever WiFi held the RAM. */
    s_h->page = 0;
    s_h->ref_x10 = 0;
    s_h->hd_have = false;
    s_h->meter_vis = false;
    s_h->order_n = 0;
    hunt_bins_reset();
    s_h->walking = false; s_h->gnss_walk = false;      /* motion-aware map: start in sweep mode */
    s_h->acc_mean = s_h->acc_var = 0.0f;
    s_h->step_ti = 0; memset(s_h->step_ts, 0, sizeof s_h->step_ts);
    s_h->last_frames = 0;
    /* position / gradient engine: fresh frame, steps as the source, GNSS held on for the hunt's duration */
    s_h->px = s_h->py = 0.0f; s_h->src_gnss = false; s_h->gn_have0 = false;
    s_h->north_have = false; s_h->track = false; s_h->gnss_good = false; s_h->gnss_kmh = 0.0f;
    s_h->grad_win_ms = HUNT_GRAD_WIN_MS;
    if (!s_h->pos) s_h->pos = heap_caps_malloc(HUNT_POS_N * sizeof(hunt_pos_t), MALLOC_CAP_SPIRAM);
    if (!s_h->binbuf) s_h->binbuf = heap_caps_calloc(HUNT_BINS, sizeof(hunt_binbuf_t), MALLOC_CAP_SPIRAM);
    for (int i = 0; i < HUNT_BINS; i++) { s_h->bin[i] = HUNT_RSSI_MIN; s_h->bin_seen[i] = false; }   /* match the fresh buffers */
    hunt_pos_reset();
    s_h->near = false; s_h->near_low_ms = 0;
    /* dense-environment / moving-target / burst layer */
    hunt_burst_reset(); memset(s_h->freq_rec, 0, sizeof s_h->freq_rec);
    s_h->fp.valid = false; s_h->repin_ms = 0; s_h->tgt_moving = false; s_h->lost = false;
    s_h->last_pk_have = false; s_h->step_move_ms = 0;
    if (!s_h->lobe) s_h->lobe = heap_caps_malloc(HUNT_LOBE_N * sizeof(hunt_lobe_t), MALLOC_CAP_SPIRAM);
    if (s_h->lobe) memset(s_h->lobe, 0, HUNT_LOBE_N * sizeof(hunt_lobe_t));
    if (!s_h->lh) s_h->lh = heap_caps_calloc(1, sizeof *s_h->lh, MALLOC_CAP_SPIRAM);   /* LoRa looks (PSRAM, ~120 B) */
    hunt_lora_target_reset();
    nocsif_gnss_init();
    nocsif_gnss_set_hold(true);
    /* Honest audio gate (RAM Phase 2 #12/C7): the cue can only play if the I2S TX actually claimed its
     * DMA at boot (nocsif_audio_tx_ready). If the reserve failed (or safe mode skipped it), force the
     * cue off so the toggle reads "audio n/a" instead of a dead "audio on". */
    s_h->audio_on = nocsif_audio_tx_ready() && nocsif_settings_get_i32("hunt_audio", 1) != 0;
    s_h->beep_phase = 0.0f;
    s_h->cue_lvl    = 0.0f;   /* §4.13 fix #4: reset the cue ramp on screen build */
    s_h->wh_active = false;

    /* Live Networks handed us a WiFi AP to hunt? Enter straight onto the WiFi meter, channel-locked to
     * it (mirrors the LoRa hand-off below). */
    if (in && in->kind == HUNT_IN_WIFI_AP) {
        s_h->wifi = true; s_h->lora = false; s_h->lora_targeted = false;
        memcpy(s_h->wh_bssid, in->bssid, 6);
        snprintf(s_h->wh_name, sizeof s_h->wh_name, "%s", in->name ? in->name : "");
        s_h->wh_ch = in->channel;
        s_h->wh_kind = WH_AP;                               /* Live Networks always hands over an AP */
        s_h->wh_have = false; s_h->wh_ema = 0.0f; s_h->wh_peak = HUNT_RSSI_MIN;
        s_h->wh_active = true;
        nocsif_lora_hunt_stop();
        nocsif_ble_request_release();
        nocsif_wifi_request_parse(true);                /* AP parser → live RSSI table */
        nocsif_wifi_request_monitor_channel(s_h->wh_ch);   /* lock to hear its beacons */
    }
    /* Enter in LoRa mode if a Band-Survey signal handed us a frequency; otherwise default to BLE. */
    else if (in && in->kind == HUNT_IN_LORA && in->lora_mhz > 0.0f) {
        s_h->lora = true;
        s_h->lora_targeted = true;   /* the survey already chose the frequency → straight to the meter */
        s_h->wifi = false;
        s_h->lora_mhz = in->lora_mhz;
        nocsif_lora_survey_t sv;     /* §4.14: the survey's noise floor anchors the LoRa proximity scale */
        bool sv_ok = nocsif_lora_survey_snapshot(&sv);
        s_h->lora_bw = hunt_lora_park_bw();
        hunt_lora_floor_init(sv_ok ? &sv : NULL);
        hunt_lora_target_reset();
        if (s_h->lh && sv_ok) {         /* the handed-over signal's width, if the survey listed it */
            float bk = nocsif_lora_survey_bin_khz();
            for (int i = 0; i < sv.nsig; i++)
                if (fabsf(nocsif_lora_survey_freq_mhz(sv.sig[i].bin) - s_h->lora_mhz) * 1000.0f <= bk * 0.5f + 1.0f)
                    { s_h->lh->span_khz = hunt_lora_span_khz(&sv.sig[i]); break; }
        }
        hunt_set_radio();   /* RAM-managed LoRa bring-up (frees WiFi if tight) + park on the frequency;
                             * the hunt-view tick self-heals until the worker actually spawns */
    } else if (nocsif_ltemode_active()) {
        s_h->lte = true;
        const cellscan_cell_t *cell = hunt_lte_planned();       /* the first time only, used or not */
        if (in && in->kind == HUNT_IN_LTE) cell = in->cell;
        if (cell) hunt_lte_aim(&s_h->le, cell);
        hunt_set_radio();
    } else {
        s_h->lora = false;
        s_h->lora_targeted = false;
        s_h->wifi = false;      /* always enter in BLE mode */
        hunt_set_radio();       /* clean switch: WiFi off, scan on the RESIDENT controller */
    }
    hunt_scale_reset();

    lv_obj_t *content;
    lv_obj_t *scr = nocsif_screen_scaffold(TR("Signal Hunt"), NULL, &content);
    s_h->scr = scr;                                  /* top-of-stack guard reference for the ticks */
    nocsif_nav_set_back_hook(scr, hunt_back_hook);   /* §4.14: back while hunting -> the pick list first */
    lv_obj_set_style_pad_hor(content, 26, 0);   /* corner-safe inset */
    lv_obj_set_style_pad_bottom(content, 4, 0); /* reclaim the scaffold's 22px tail so the fixed-height hunt meter
                                                 * (name/% row + 236 hero compass + controls) fits the viewport with
                                                 * NO scroll range — otherwise 'content' scrolls and the top % rides
                                                 * up under the transparent header (root cause of the clip). */
    lv_obj_clear_flag(content, LV_OBJ_FLAG_SCROLL_ELASTIC | LV_OBJ_FLAG_SCROLL_MOMENTUM);
    /* Stars-only backdrop on just this screen: an opaque dark ground (which hides the busy orrery rings +
     * engraved stars) scattered with a few faint star dots, so the compass reads cleanly without the
     * wallpaper competing. Self-contained — the global wallpaper is untouched. */
    lv_obj_set_style_bg_color(scr, lv_color_hex(0x050506), 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    hunt_build_starfield(scr);

    /* ===== PICK view (device list) ===== */
    s_h->pick = lv_obj_create(content);
    lv_obj_remove_style_all(s_h->pick);
    lv_obj_set_width(s_h->pick, lv_pct(100));
    lv_obj_set_height(s_h->pick, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(s_h->pick, LV_FLEX_FLOW_COLUMN);
    lv_obj_clear_flag(s_h->pick, LV_OBJ_FLAG_SCROLLABLE);

    /* radio mode toggle (hunt_mode_next) at the top of the pick list */
    lv_obj_t *moderow = nocsif_app_action_row(s_h->pick, TR("Radio"), NOCSIF_VIOLET,
                                      hunt_radio_name(),
                                      &s_h->mode_lbl, ble_hunt_mode_cb, NULL);
    lv_obj_set_width(moderow, lv_pct(100));

    /* hold the list still while you pick (see hunt_freeze_set) */
    s_h->frozen = false;
    lv_obj_t *frow = nocsif_app_action_row(s_h->pick, TR("Freeze list"), NOCSIF_VIOLET, TR("off"), &s_h->freeze_lbl,
                                   ble_hunt_freeze_cb, NULL);
    lv_obj_set_width(frow, lv_pct(100));
    if (s_h->freeze_lbl) lv_obj_set_style_text_color(s_h->freeze_lbl, NOCSIF_STEEL, 0);

    /* LoRa-only: retune the survey window without leaving Signal Hunt (shown/hidden in the pick tick). */
    s_h->range_row = nocsif_app_action_row(s_h->pick, TR("Range"), NOCSIF_VIOLET, "", &s_h->range_lbl, nocsif_app_lora_range_open_cb, NULL);
    lv_obj_set_width(s_h->range_row, lv_pct(100));
    lv_obj_add_flag(s_h->range_row, LV_OBJ_FLAG_HIDDEN);
    /* LTE-only, likewise */
    if (nocsif_ltemode_active())
        s_h->lte_rows[0] = nocsif_app_action_row(s_h->pick, TR("Where you are"), NOCSIF_VIOLET, lte_where_name(), &s_h->where_lbl, hunt_where_cb, NULL);
    s_h->lte_rows[1] = nocsif_app_action_row(s_h->pick, nocsif_ltemode_active() ? TR("Find Towers") : TR("LTE Mode"), NOCSIF_VIOLET, NULL, NULL, hunt_find_cb, NULL);
    for (int i = 0; i < 2; i++) if (s_h->lte_rows[i]) {
        lv_obj_set_width(s_h->lte_rows[i], lv_pct(100));
        lv_obj_add_flag(s_h->lte_rows[i], LV_OBJ_FLAG_HIDDEN);
    }

    s_h->status = lv_label_create(s_h->pick);
    lv_label_set_long_mode(s_h->status, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(s_h->status, lv_pct(100));
    nocsif_label_font_scaled(s_h->status, &nocsif_mono_12);
    lv_obj_set_style_text_color(s_h->status, NOCSIF_STEEL, 0);
    lv_label_set_text(s_h->status, TR("pick a device to hunt"));
    lv_obj_set_style_pad_bottom(s_h->status, 8, 0);

    lv_obj_t *list = lv_obj_create(s_h->pick);
    lv_obj_remove_style_all(list);
    lv_obj_set_width(list, lv_pct(100));
    lv_obj_set_height(list, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(list, LV_FLEX_FLOW_COLUMN);
    lv_obj_clear_flag(list, LV_OBJ_FLAG_SCROLLABLE);
    for (int i = 0; i < HUNT_PICK; i++) {
        nocsif_app_live_row(list, &s_h->rows[i]);
        lv_obj_add_flag(s_h->rows[i].row, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_style(s_h->rows[i].row, &nocsif_style_row_press, LV_STATE_PRESSED);
        /* SHORT_CLICKED (not CLICKED) pins+hunts, so a LONG_PRESS can open the device-detail panel without
         * the release also firing a pin (SHORT_CLICKED is suppressed after a long press). */
        lv_obj_add_event_cb(s_h->rows[i].row, ble_hunt_row_cb, LV_EVENT_SHORT_CLICKED, (void *)(intptr_t)i);
        lv_obj_add_event_cb(s_h->rows[i].row, ble_hunt_row_longpress_cb, LV_EVENT_LONG_PRESSED, (void *)(intptr_t)i);
    }

    s_h->more = lv_obj_create(s_h->pick);
    lv_obj_remove_style_all(s_h->more);
    lv_obj_set_width(s_h->more, lv_pct(100));
    lv_obj_set_height(s_h->more, LV_SIZE_CONTENT);
    lv_obj_set_style_pad_ver(s_h->more, 12, 0);
    lv_obj_clear_flag(s_h->more, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_h->more, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(s_h->more, LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_add_style(s_h->more, &nocsif_style_row_press, LV_STATE_PRESSED);
    lv_obj_add_event_cb(s_h->more, ble_hunt_page_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_add_flag(s_h->more, LV_OBJ_FLAG_HIDDEN);
    s_h->more_lbl = lv_label_create(s_h->more);
    nocsif_label_font_scaled(s_h->more_lbl, &nocsif_mono_12);
    lv_obj_set_style_text_color(s_h->more_lbl, NOCSIF_VIOLET, 0);
    lv_obj_set_width(s_h->more_lbl, lv_pct(100));
    lv_obj_set_style_text_align(s_h->more_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(s_h->more_lbl, "");

    /* ===== HUNT view (v2 compass) — device name + % on top, big relative-bearing compass, controls ===== */
    s_h->meter = lv_obj_create(content);
    lv_obj_remove_style_all(s_h->meter);
    lv_obj_set_width(s_h->meter, lv_pct(100));
    lv_obj_set_height(s_h->meter, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(s_h->meter, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(s_h->meter, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(s_h->meter, 6, 0);
    lv_obj_set_style_pad_top(s_h->meter, 6, 0);    /* small breathing room; the % no longer rides the header because
                                                    * the meter now fits with no scroll range (see the scroll clamp
                                                    * + reclaimed content pad_bottom above). */
    lv_obj_set_style_pad_hor(s_h->meter, 22, 0);   /* inset the name/% row + controls into the corner-safe band
                                                    * (x∈[48,362]). The compass is centred, so its size is unaffected. */
    lv_obj_clear_flag(s_h->meter, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_h->meter, LV_OBJ_FLAG_HIDDEN);

    /* --- target row: device name (left) · proximity % + dBm (top-right) --- */
    lv_obj_t *tgtrow = lv_obj_create(s_h->meter);
    lv_obj_remove_style_all(tgtrow);
    lv_obj_set_width(tgtrow, lv_pct(100));
    lv_obj_set_height(tgtrow, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(tgtrow, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(tgtrow, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_clear_flag(tgtrow, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *who = lv_obj_create(tgtrow);              /* left: name + meta */
    lv_obj_remove_style_all(who);
    lv_obj_set_flex_grow(who, 1);
    lv_obj_set_height(who, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(who, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(who, 2, 0);
    lv_obj_set_style_pad_top(who, 6, 0);
    lv_obj_clear_flag(who, LV_OBJ_FLAG_SCROLLABLE);
    s_h->target = lv_label_create(who);
    lv_label_set_long_mode(s_h->target, LV_LABEL_LONG_DOT);
    lv_obj_set_width(s_h->target, lv_pct(100));
    lv_obj_add_style(s_h->target, &nocsif_style_title, 0);
    lv_obj_set_style_text_color(s_h->target, NOCSIF_WHITE, 0);
    lv_label_set_text(s_h->target, TR("target"));
    /* Tap the target name (BLE mode) → open its device-detail panel. */
    lv_obj_add_flag(s_h->target, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_h->target, ble_hunt_name_cb, LV_EVENT_CLICKED, NULL);
    s_h->seen = lv_label_create(who);                  /* meta/status line under the name */
    lv_label_set_long_mode(s_h->seen, LV_LABEL_LONG_DOT);
    lv_obj_set_width(s_h->seen, lv_pct(100));
    nocsif_label_font_scaled(s_h->seen, &nocsif_mono_11);
    lv_obj_set_style_text_color(s_h->seen, NOCSIF_STEEL, 0);
    lv_label_set_text(s_h->seen, "");

    lv_obj_t *pcol = lv_obj_create(tgtrow);            /* right: big % + dBm */
    lv_obj_remove_style_all(pcol);
    lv_obj_set_size(pcol, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(pcol, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(pcol, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_END);
    lv_obj_set_style_pad_top(pcol, 14, 0);             /* drop the % a touch below the device-name line (operator
                                                        * preference — easier to read): 8px top-aligns the ink with
                                                        * the name, +6 more sits it just under. */
    lv_obj_clear_flag(pcol, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_t *pctrow = lv_obj_create(pcol);
    lv_obj_remove_style_all(pctrow);
    lv_obj_set_size(pctrow, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(pctrow, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(pctrow, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_END);
    lv_obj_set_style_pad_column(pctrow, 3, 0);
    lv_obj_clear_flag(pctrow, LV_OBJ_FLAG_SCROLLABLE);
    s_h->pct = lv_label_create(pctrow);
    lv_obj_set_style_text_font(s_h->pct, &nocsif_num_48, 0);
    lv_obj_set_style_text_color(s_h->pct, NOCSIF_WHITE, 0);
    lv_label_set_text(s_h->pct, "");             /* nothing until heard */
    lv_obj_t *unit = lv_label_create(pctrow);
    nocsif_label_font_scaled(unit, &nocsif_mono_15);
    lv_obj_set_style_text_color(unit, NOCSIF_STEEL, 0);
    lv_obj_set_style_pad_bottom(unit, 8, 0);
    lv_label_set_text(unit, "%");
    s_h->dbm = lv_label_create(pcol);
    nocsif_label_font_scaled(s_h->dbm, &nocsif_mono_11);
    lv_obj_set_style_text_color(s_h->dbm, NOCSIF_ASH, 0);
    lv_obj_set_style_text_align(s_h->dbm, LV_TEXT_ALIGN_RIGHT, 0);   /* LoRa may break it in two (hunt_join_fit) */
    lv_label_set_text(s_h->dbm, TR("acquiring\xE2\x80\xA6"));
    s_h->trend = NULL;                                  /* retired — brightness replaces warmer/colder */

    /* --- the compass (the hero) — transparent; it floats on the screen's flat dark bg --- */
    s_h->dial = lv_obj_create(s_h->meter);
    lv_obj_remove_style_all(s_h->dial);
    lv_obj_set_size(s_h->dial, HUNT_DIAL_SZ, HUNT_DIAL_SZ);
    lv_obj_clear_flag(s_h->dial, LV_OBJ_FLAG_SCROLLABLE);

    /* ticked bezel (static frame) */
    lv_obj_t *scale = lv_scale_create(s_h->dial);
    lv_obj_set_size(scale, HUNT_DIAL_SZ, HUNT_DIAL_SZ);
    lv_obj_center(scale);
    lv_scale_set_mode(scale, LV_SCALE_MODE_ROUND_INNER);
    lv_scale_set_total_tick_count(scale, 61);
    lv_scale_set_major_tick_every(scale, 5);
    lv_scale_set_range(scale, 0, 60);
    lv_scale_set_angle_range(scale, 360);
    lv_scale_set_rotation(scale, 270);
    lv_scale_set_label_show(scale, false);              /* no cardinals — relative rose */
    lv_obj_set_style_bg_opa(scale, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_arc_opa(scale, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_line_color(scale, NOCSIF_EDGE2, LV_PART_ITEMS);
    lv_obj_set_style_line_width(scale, 1, LV_PART_ITEMS);
    lv_obj_set_style_length(scale, 6, LV_PART_ITEMS);
    lv_obj_set_style_line_color(scale, NOCSIF_ASH, LV_PART_INDICATOR);
    lv_obj_set_style_line_width(scale, 2, LV_PART_INDICATOR);
    lv_obj_set_style_length(scale, 11, LV_PART_INDICATOR);
    lv_obj_clear_flag(scale, LV_OBJ_FLAG_CLICKABLE);

    /* 12 calibration dots (hollow until swept) */
    for (int i = 0; i < HUNT_BINS; i++) {
        s_h->dot[i] = lv_obj_create(s_h->dial);
        lv_obj_remove_style_all(s_h->dot[i]);
        lv_obj_set_size(s_h->dot[i], 7, 7);
        lv_obj_set_style_radius(s_h->dot[i], 4, 0);
        lv_obj_set_style_bg_opa(s_h->dot[i], LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(s_h->dot[i], 1, 0);
        lv_obj_set_style_border_color(s_h->dot[i], NOCSIF_EDGE2, 0);
        lv_obj_set_style_border_opa(s_h->dot[i], LV_OPA_COVER, 0);
        lv_obj_clear_flag(s_h->dot[i], LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_align(s_h->dot[i], LV_ALIGN_CENTER, 0, -HUNT_DOT_R);
    }

    /* needle — a FILLED, tapered accent needle drawn into an ARGB8888 PSRAM canvas (redesign). It sits
     * above the ticks + sweep dots and is transparent elsewhere so they show through; it comes to a fine
     * point at the pivot, so there is no centre hub/square. Redrawn head-up each fast tick. */
    s_h->needle = NULL;
    s_h->needle_buf = NULL;
    {
        size_t stride = lv_draw_buf_width_to_stride(HUNT_NDL_SZ, LV_COLOR_FORMAT_ARGB8888);
        s_h->needle_buf = heap_caps_aligned_alloc(64, stride * (size_t)HUNT_NDL_SZ, MALLOC_CAP_SPIRAM);
        if (s_h->needle_buf) {
            s_h->needle = lv_canvas_create(s_h->dial);
            lv_obj_remove_style_all(s_h->needle);
            lv_canvas_set_buffer(s_h->needle, s_h->needle_buf, HUNT_NDL_SZ, HUNT_NDL_SZ, LV_COLOR_FORMAT_ARGB8888);
            lv_obj_center(s_h->needle);
            lv_obj_clear_flag(s_h->needle, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
            lv_canvas_fill_bg(s_h->needle, NOCSIF_VOID, LV_OPA_TRANSP);
        }
    }

    /* fixed you-caret at 12 o'clock (you always face up) — above the needle */
    s_h->you = lv_obj_create(s_h->dial);
    lv_obj_remove_style_all(s_h->you);
    lv_obj_set_size(s_h->you, 4, 13);
    lv_obj_set_style_radius(s_h->you, 2, 0);
    lv_obj_set_style_bg_opa(s_h->you, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(s_h->you, NOCSIF_BONE, 0);
    lv_obj_align(s_h->you, LV_ALIGN_TOP_MID, 0, 3);

    /* spin prompt — the instruction, dead-centre, until the sweep is trustworthy */
    s_h->spin = lv_obj_create(s_h->dial);
    lv_obj_remove_style_all(s_h->spin);
    lv_obj_set_size(s_h->spin, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(s_h->spin, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(s_h->spin, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(s_h->spin, 6, 0);
    lv_obj_clear_flag(s_h->spin, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_center(s_h->spin);
    /* (No spin icon: the custom mono font subset has no LV_SYMBOL glyphs, so it rendered as a missing-glyph
     * box — "the weird square in the middle". The text alone is the prompt.) */
    s_h->bearing = lv_label_create(s_h->spin);
    nocsif_label_font_scaled(s_h->bearing, &nocsif_mono_13);
    lv_obj_set_style_text_color(s_h->bearing, NOCSIF_BONE, 0);
    /* Fixed width + wrap, centred. The hints run to ~40 chars and, at the larger type scales, one line
     * is wider than the 236 px dial, which clipped both ends ("lk a little, or keep turni"). Wrapping
     * inside the dot ring keeps every hint whole at every type scale: the longest single word is ~12
     * chars (130 px at xxl), under HUNT_HINT_W, and 5 lines still fit the dial's height. */
    lv_obj_set_width(s_h->bearing, HUNT_HINT_W);
    lv_label_set_long_mode(s_h->bearing, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(s_h->bearing, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(s_h->bearing, TR("spin to set the bearing"));

    /* --- bottom controls: audio · reset sweep · pick target --- */
    lv_obj_t *ctrls = lv_obj_create(s_h->meter);
    lv_obj_remove_style_all(ctrls);
    lv_obj_set_width(ctrls, lv_pct(100));
    lv_obj_set_height(ctrls, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(ctrls, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(ctrls, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(ctrls, 9, 0);
    lv_obj_set_style_margin_top(ctrls, 2, 0);
    lv_obj_clear_flag(ctrls, LV_OBJ_FLAG_SCROLLABLE);
    /* Honest audio toggle: "audio n/a" (STEEL, non-actionable) when the I2S TX never claimed its DMA. */
    bool audio_ok = nocsif_audio_tx_ready();
    nocsif_app_ctrl_btn(ctrls, audio_ok ? (s_h->audio_on ? TR("audio on") : TR("audio off")) : TR("audio n/a"),
                  ble_hunt_audio_cb, &s_h->audio_lbl);
    if (audio_ok && s_h->audio_on && s_h->audio_lbl) lv_obj_set_style_text_color(s_h->audio_lbl, nocsif_accent(), 0);
    nocsif_app_ctrl_btn(ctrls, TR("reset sweep"), ble_hunt_sweep_reset_cb, NULL);
    nocsif_app_ctrl_btn(ctrls, TR("pick target"), ble_hunt_unpin_cb, NULL);
    s_h->note = NULL;                                   /* heading readout retired — the compass shows it */

    nocsif_imu_set_heading(true);   /* F2: bring the relative-heading (GAMERV) sensor up while hunting */
    /* BLE scan is started by the tick's heap-gated self-heal (below) — on a fresh/healthy heap that is
     * immediate; after heavy WiFi use it waits for the internal-DMA heap to recover so the controller
     * never inits into a failing malloc. */
    lv_timer_t *timer = lv_timer_create(ble_hunt_tick, 500, NULL);
    s_h->fast = lv_timer_create(ble_hunt_fast_tick, 90, NULL);   /* smooth dial repaint */
    lv_obj_add_event_cb(scr, ble_hunt_deleted_cb, LV_EVENT_DELETE, timer);
    ble_hunt_tick(timer);   /* seed immediately */
    return scr;
}

/* ==== ui.c-facing API (apps/apps.h) ====================================================================== */

const nocsif_app_desc_t nocsif_app_hunt = {
    .id = "hunt", .title = "Signal Hunt", .icon = NOCSIF_ICON_HUNT,
    .enter = hunt_enter, .exit = NULL,     /* ble_hunt_deleted_cb (the root's own DELETE handler) releases the radios */
    .state_size = sizeof(hunt_t), .state = (void **)&s_h,
};

lv_obj_t *nocsif_hunt_open_wifi_ap(const uint8_t bssid[6], const char *name, uint8_t channel)
{
    hunt_entry_t in = { .kind = HUNT_IN_WIFI_AP, .name = name, .channel = channel };
    memcpy(in.bssid, bssid, 6);
    return nocsif_app_open(&nocsif_app_hunt, &in);
}

lv_obj_t *nocsif_hunt_open_lora(float mhz)
{
    hunt_entry_t in = { .kind = HUNT_IN_LORA, .lora_mhz = mhz };
    return nocsif_app_open(&nocsif_app_hunt, &in);
}

bool nocsif_hunt_is_open(void) { return s_h && s_h->scr; }

bool nocsif_hunt_wifi_hold(void) { return s_h && s_h->wifi_hold; }

bool nocsif_hunt_lora_fg(void)
{
    return s_h && s_h->scr && nocsif_nav_top() == s_h->scr && s_h->lora;
}

void nocsif_hunt_pin_ble(const uint8_t addr[6], uint8_t addr_type)
{
    if (s_h) { s_h->ref_x10 = 0; hunt_bins_reset(); }   /* closed: the next open resets them anyway */
    memcpy(s_bh_ble_addr, addr, 6);
    s_bh_ble_type = addr_type;
    s_bh_ble_have = true;
}

void nocsif_hunt_pin_wifi(uint8_t kind, int idx)
{
    if (s_h) wifi_hunt_pin(kind, idx);
}

void nocsif_hunt_repin_lora(float mhz)
{
    if (!s_h) return;
    s_h->lora_mhz      = mhz;
    s_h->lora_targeted = true;
    s_h->ref_x10       = 0;
    hunt_bins_reset();
    hunt_scale_reset();
    hunt_set_radio();                       /* stops the survey, parks + hunts this frequency */
}

void nocsif_hunt_tower(const cellscan_cell_t *cell)
{
    if (!nocsif_hunt_is_open()) {
        lv_obj_t *root = nocsif_app_open(&nocsif_app_hunt, &(hunt_entry_t){ .kind = HUNT_IN_LTE, .cell = cell });
        if (root) nocsif_nav_push(root);
        return;
    }
    if (!s_h->lte) hunt_mode_next();        /* in LTE Mode it is LoRa's next one */
    hunt_lte_aim(&s_h->le, cell);
    hunt_lte_fresh();
    nocsif_nav_pop_to(s_h->scr);            /* the tower's page, and Find Towers when it was opened there */
}
