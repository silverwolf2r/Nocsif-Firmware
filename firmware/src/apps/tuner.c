/*
 * NocSif app — Tuners (mic pitch): the instrument picker (tuner), the per-instrument tuner it opens, and
 * the chromatic Piano Tuner (pianotuner). Dial + ball, Guitar-Tuna style.
 *
 * A monophonic tuner over the mic YIN engine (nocsif_mic_pitch). One screen serves every instrument:
 *   - a semicircular DIAL (lv_arc, -50..+50 cents, symmetrical fill from the centre) whose KNOB is the
 *     "ball": flat -> left / low, sharp -> right / high; gold once within TUN_INTUNE_C of the target;
 *   - the TARGET note big inside the dial, the measured Hz under it, and a plain verdict below the dial:
 *     "tune up" / "tune down" / "in tune", with the signed cents and the target Hz;
 *   - Piano Tuner (no instrument): chromatic — the nearest note is the target and the dial's two ends are
 *     labelled with the NEIGHBOUR notes (at +-50 c you are halfway to them);
 *   - instrument tuners: a row of string PILLS labelled with each string's note (E2 A2 D3 G3 B3 E4).
 *     "auto" (the default) targets whichever string the pitch is nearest; TAPPING a pill LOCKS that
 *     string as the target and PLAYS its reference pitch on the speaker (tap again to replay). The mic
 *     hears the speaker, so the ball centres on the tap — a built-in self-check, and how the desktop
 *     bridge verifies this screen acoustically (`test tone <hz>` + `status` mic.pitch_hz).
 * Readings are smoothed (EMA) and HELD for TUN_HOLD_MS after a note dies away so the ball does not
 * flicker between plucks. Mic availability is honest: if the PDM RX channel is unavailable the screen
 * says "mic unavailable" instead of "listening" for ever (the channel is boot-reserved — mic.c).
 *
 * UI apps framework pilot (ui_app.h): the tuner context was a 116 B static in ui.c and the string-label
 * tables sat in .data (108 B); the context is now per-open PSRAM state shared by the two tuner screens
 * (only one is ever open) and the tables are const (flash).
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "i18n.h"
#include "ui_app.h"
#include "ui_nav.h"
#include "ui_theme.h"
#include "mic.h"
#include "audio.h"

#define TUN_ARC_D      250     /* dial (arc object) diameter                                   */
#define TUN_ARC_R      (TUN_ARC_D / 2)
#define TUN_ARC_W      8       /* arc stroke                                                    */
#define TUN_KNOB_PAD   7       /* ball diameter = TUN_ARC_W + 2 * pad = 22 px                   */
#define TUN_DIAL_TOP   28      /* arc top edge inside the dial wrap (room for the 0 tick above)  */
#define TUN_DIAL_CY    (TUN_DIAL_TOP + TUN_ARC_R)         /* arc centre y inside the wrap       */
#define TUN_WRAP_H     (TUN_DIAL_CY + 44)                 /* semicircle + the end labels         */
#define TUN_INTUNE_C   5       /* |cents| <= this -> "in tune"                                  */
#define TUN_HOLD_MS    1500    /* keep the last reading this long after the note dies           */
#define TUN_SMOOTH     0.45f   /* EMA weight of a new reading (higher = snappier ball)          */
#define TUN_HYST_C     15      /* target dead-band past the ±50 c boundary (see the tick): hold the
                                  current target note/string until the pitch is clearly into the
                                  neighbour, so a badly-out note near a boundary does not flip the
                                  target and slam the ball edge-to-edge on noise                   */
#define TUN_MAX_STR    8

typedef struct { const char *name; const float *f; const char *const *lab; int n; } instr_t;
static const float GUI_F[] = { 82.41f, 110.00f, 146.83f, 196.00f, 246.94f, 329.63f };
static const char *const GUI_L[] = { "E2", "A2", "D3", "G3", "B3", "E4" };
static const float VIO_F[] = { 196.00f, 293.66f, 440.00f, 659.25f };
static const char *const VIO_L[] = { "G3", "D4", "A4", "E5" };
static const float CEL_F[] = { 65.41f, 98.00f, 146.83f, 220.00f };
static const char *const CEL_L[] = { "C2", "G2", "D3", "A3" };
static const float UKE_F[] = { 392.00f, 261.63f, 329.63f, 440.00f };
static const char *const UKE_L[] = { "G4", "C4", "E4", "A4" };
static const float BAS_F[] = { 41.20f, 55.00f, 73.42f, 98.00f };
static const char *const BAS_L[] = { "E1", "A1", "D2", "G2" };
static const float BAN_F[] = { 392.00f, 146.83f, 196.00f, 246.94f, 293.66f };
static const char *const BAN_L[] = { "G4", "D3", "G3", "B3", "D4" };   /* 5-string open G (the short 5th = G4) */
static const instr_t k_instruments[] = {
    { TRN("Guitar"),  GUI_F, GUI_L, 6 },
    { TRN("Violin"),  VIO_F, VIO_L, 4 },
    { TRN("Cello"),   CEL_F, CEL_L, 4 },
    { TRN("Ukulele"), UKE_F, UKE_L, 4 },
    { TRN("Bass"),    BAS_F, BAS_L, 4 },
    { TRN("Banjo"),   BAN_F, BAN_L, 5 },
};
#define TUN_NINSTR ((int)(sizeof k_instruments / sizeof k_instruments[0]))

static const char *const k_note_names[12] = { "C","C#","D","D#","E","F","F#","G","G#","A","A#","B" };

/* MIDI note helpers: m = 69 + 12 log2(hz / 440). Names use ASCII "#" — the fonts carry no sharp glyph. */
static float tun_midi_hz(int m)
{
    return 440.0f * powf(2.0f, (float)(m - 69) / 12.0f);
}

static void tun_midi_name(int m, char *out, size_t n)
{
    int idx = ((m % 12) + 12) % 12;
    int oct = m / 12 - 1;
    snprintf(out, n, "%s%d", k_note_names[idx], oct);
}

typedef struct {
    int       instr;                  /* -1 = chromatic (piano); else index into k_instruments        */
    int       lock;                   /* instrument: locked string index, -1 = auto (nearest string)  */
    int       shown;                  /* instrument: the string pill currently lit (-1 none)          */
    int       target_m;               /* piano: MIDI number of the current target (0 = none)          */
    int       target_s;               /* instrument: string index of the current target (-1 none)     */
    lv_obj_t *arc;                    /* the dial (its knob is the ball)                              */
    lv_obj_t *note;                   /* big target note inside the dial                              */
    lv_obj_t *freq;                   /* measured Hz                                                   */
    lv_obj_t *verdict;                /* tune up / tune down / in tune                                 */
    lv_obj_t *detail;                 /* "+12 c · target 440.0 Hz"                                     */
    lv_obj_t *end_lo, *end_hi;        /* dial end labels: neighbour notes (piano) or flat / sharp      */
    lv_obj_t *pill[TUN_MAX_STR + 1];  /* [0] = auto, [1..n] = strings                                  */
    float     cents_f;                /* smoothed cents                                                */
    float     hz_hist[3];             /* the last three raw estimates — a median kills a lone outlier   */
    float     hz_prev;                /* the reading one tick ago (0 = none), see the tick              */
    float     target_hz;              /* the note / string on show                                      */
    int       hz_n;                   /* how many of hz_hist are valid (reset with the target)         */
    bool      have;                   /* a reading is being shown (smoothing primed, ball visible)     */
    bool      intune;                 /* last painted colour state (restyle only on change)            */
    uint32_t  last_ms;                /* lv_tick of the last valid reading (drives the hold)           */
    uint32_t  mute_until;             /* ignore the mic until this tick (our own octave-shifted tone)  */
    lv_timer_t *timer;                /* the 100 ms tick (NULL when the mic is unavailable)            */
} tuner_ctx_t;
static tuner_ctx_t *s_tun;   /* per-open state (PSRAM) — NULL while no tuner screen is open */

/* Restyle the string pills: the LOCKED string wears the accent ring; in auto mode the string the pitch
 * currently snaps to wears a gold ring and the "auto" pill the accent. Called only on a change. */
static void tuner_pills_refresh(void)
{
    if (s_tun->instr < 0) return;
    const instr_t *ins = &k_instruments[s_tun->instr];
    for (int i = 0; i <= ins->n && i <= TUN_MAX_STR; i++) {
        lv_obj_t *p = s_tun->pill[i];
        if (p == NULL) continue;
        bool lit;
        lv_color_t ring, txt;
        if (i == 0) {                                          /* the "auto" pill */
            lit  = (s_tun->lock < 0);
            ring = lit ? NOCSIF_VIOLET : NOCSIF_EDGE2;
            txt  = lit ? NOCSIF_WHITE : NOCSIF_ASH;
        } else {
            bool locked   = (s_tun->lock == i - 1);
            bool detected = (s_tun->lock < 0 && s_tun->shown == i - 1);
            lit  = locked || detected;
            ring = locked ? NOCSIF_VIOLET : (detected ? NOCSIF_GOLD : NOCSIF_EDGE2);
            txt  = lit ? NOCSIF_WHITE : NOCSIF_BONE;
        }
        lv_obj_set_style_border_color(p, ring, 0);
        lv_obj_set_style_border_width(p, lit ? 2 : 1, 0);
        lv_obj_set_style_bg_color(p, lit ? NOCSIF_PIT_ON : NOCSIF_PIT, 0);
        lv_obj_t *l = lv_obj_get_child(p, 0);
        if (l) lv_obj_set_style_text_color(l, txt, 0);
    }
}

/* The ball (the arc's knob) + the centre-fill are hidden until a note is heard. */
static void tuner_ball_show(bool show)
{
    lv_opa_t o = show ? LV_OPA_COVER : LV_OPA_TRANSP;
    lv_obj_set_style_opa(s_tun->arc, o, LV_PART_KNOB);
    lv_obj_set_style_opa(s_tun->arc, o, LV_PART_INDICATOR);
}

/* Neutral bone while off, gold once in tune — ball, fill, note and verdict together. (Not the accent:
 * with the gold / amber palettes the accent is indistinguishable from the in-tune gold.) */
static void tuner_paint_intune(bool intune)
{
    lv_color_t c = intune ? NOCSIF_GOLD : NOCSIF_BONE;
    lv_obj_set_style_bg_color(s_tun->arc, c, LV_PART_KNOB);
    lv_obj_set_style_arc_color(s_tun->arc, c, LV_PART_INDICATOR);
    lv_obj_set_style_text_color(s_tun->note,    intune ? NOCSIF_GOLD : NOCSIF_WHITE, 0);
    lv_obj_set_style_text_color(s_tun->verdict, intune ? NOCSIF_GOLD : NOCSIF_WHITE, 0);
    s_tun->intune = intune;
}

/* Nothing confident on the mic: park the ball and say why — honestly, if the mic never opened. Every
 * write below is update-on-change (nocsif_app_label_set / the have guard), so the idle tick repaints
 * nothing. */
static void tuner_show_idle(void)
{
    bool failed = (nocsif_mic_state() == NOCSIF_MIC_FAILED);
    if (s_tun->instr < 0) {
        nocsif_app_label_set(s_tun->note, "--");
        nocsif_app_label_set(s_tun->end_lo, "");
        nocsif_app_label_set(s_tun->end_hi, "");
        s_tun->target_m = 0;
    } else if (s_tun->lock < 0) {                    /* a locked string keeps its name up */
        nocsif_app_label_set(s_tun->note, "--");
        s_tun->target_s = -1;
        if (s_tun->shown != -1) { s_tun->shown = -1; tuner_pills_refresh(); }
    }
    nocsif_app_label_set(s_tun->freq, failed ? TR("mic unavailable") : TR("listening"));
    nocsif_app_label_set(s_tun->verdict, failed ? TR("not enough internal RAM") : TR("play a note"));
    nocsif_app_label_set(s_tun->detail, "");
    if (s_tun->have) {
        tuner_ball_show(false);
        lv_arc_set_value(s_tun->arc, 0);
        tuner_paint_intune(false);
        lv_obj_set_style_text_color(s_tun->verdict, NOCSIF_STEEL, 0);
    }
    s_tun->have = false;
}

static void tuner_tick(lv_timer_t *t)
{
    (void)t;
    if (s_tun == NULL || s_tun->arc == NULL) return;
    uint32_t now = lv_tick_get();
    float hz = 0.0f, clar = 0.0f;
    bool muted = (s_tun->mute_until != 0) && ((int32_t)(s_tun->mute_until - now) > 0);
    bool heard = !muted && nocsif_mic_pitch(&hz, &clar);
    /* A reading away from the note on show counts only when the tick before it read the same (two
     * independent windows). A quiet note drops in and out, which restarts the median below, so a lone
     * stray reading used to go straight to the dial and stay there for the whole hold time. */
    const float prev = s_tun->hz_prev;
    s_tun->hz_prev = heard ? hz : 0.0f;
    if (heard && !(prev > 0.0f && fabsf(1200.0f * log2f(hz / prev)) < 50.0f) &&
        !(s_tun->have && fabsf(1200.0f * log2f(hz / s_tun->target_hz)) < 50.0f + (float)TUN_HYST_C)) {
        heard = false;
    }
    if (!heard) {
        s_tun->hz_n = 0;                                  /* the median restarts with the next note */
        if (s_tun->have && lv_tick_elaps(s_tun->last_ms) < TUN_HOLD_MS) return;   /* hold the last reading */
        tuner_show_idle();
        return;
    }
    s_tun->last_ms = now;

    /* Median of the last three raw estimates: the engine publishes ~20/s and a single window straddling
     * an onset / a reflection can be 20-30 c off; one bad reading must not swing the ball. */
    s_tun->hz_hist[2] = s_tun->hz_hist[1];
    s_tun->hz_hist[1] = s_tun->hz_hist[0];
    s_tun->hz_hist[0] = hz;
    if (s_tun->hz_n < 3) s_tun->hz_n++;
    if (s_tun->hz_n == 3) {
        float a = s_tun->hz_hist[0], b = s_tun->hz_hist[1], c = s_tun->hz_hist[2];
        hz = (a > b) ? ((b > c) ? b : (a > c ? c : a)) : ((a > c) ? a : (b > c ? c : b));
    }

    /* The target: the nearest chromatic note (piano) / the locked string / the nearest string (auto). */
    float target;
    if (s_tun->instr < 0) {
        int m = (int)lroundf(69.0f + 12.0f * log2f(hz / 440.0f));
        /* Hysteresis: hold the current target note through a dead-band past the ±50 c boundary, so a
         * badly-out note near the midpoint between two notes does not flip the target on noise (which
         * would slam the ball from one end to the other). Re-target only once clearly into the neighbour.
         * Skipped until a reading is shown (`have`), so a fresh note always snaps to the nearest. */
        if (s_tun->have && s_tun->target_m != 0) {
            float ctgt = 1200.0f * log2f(hz / tun_midi_hz(s_tun->target_m));
            if (fabsf(ctgt) < 50.0f + (float)TUN_HYST_C) m = s_tun->target_m;
        }
        if (m != s_tun->target_m) {
            char nb[16];
            s_tun->target_m = m;
            s_tun->have = false;                          /* re-prime the smoothing on a new target */
            tun_midi_name(m, nb, sizeof nb);     nocsif_app_label_set(s_tun->note, nb);
            tun_midi_name(m - 1, nb, sizeof nb); nocsif_app_label_set(s_tun->end_lo, nb);
            tun_midi_name(m + 1, nb, sizeof nb); nocsif_app_label_set(s_tun->end_hi, nb);
        }
        target = tun_midi_hz(m);
    } else {
        const instr_t *ins = &k_instruments[s_tun->instr];
        int si = s_tun->lock;
        if (si < 0) {                                      /* auto: snap to the nearest string */
            float bestc = 1e9f;
            si = 0;
            for (int i = 0; i < ins->n; i++) {
                float c = fabsf(1200.0f * log2f(hz / ins->f[i]));
                if (c < bestc) { bestc = c; si = i; }
            }
            if (s_tun->have && s_tun->target_s >= 0 &&          /* same dead-band between two strings */
                fabsf(1200.0f * log2f(hz / ins->f[s_tun->target_s])) < bestc + 2.0f * (float)TUN_HYST_C) {
                si = s_tun->target_s;
            }
        }
        if (si != s_tun->target_s) {
            s_tun->target_s = si;
            s_tun->have = false;
            nocsif_app_label_set(s_tun->note, ins->lab[si]);
        }
        if (s_tun->shown != si) { s_tun->shown = si; tuner_pills_refresh(); }
        target = ins->f[si];
    }

    s_tun->target_hz = target;
    float cents = 1200.0f * log2f(hz / target);
    bool fresh = !s_tun->have;
    if (fresh) { s_tun->cents_f = cents; s_tun->have = true; tuner_ball_show(true); }
    else        s_tun->cents_f += TUN_SMOOTH * (cents - s_tun->cents_f);
    int ci   = (int)lroundf(s_tun->cents_f);
    int dial = ci < -50 ? -50 : (ci > 50 ? 50 : ci);
    lv_arc_set_value(s_tun->arc, dial);                   /* a no-op when unchanged */
    bool intune = (ci >= -TUN_INTUNE_C && ci <= TUN_INTUNE_C);
    if (fresh || intune != s_tun->intune) tuner_paint_intune(intune);

    char b[48];
    snprintf(b, sizeof b, TR("%.1f Hz"), (double)hz);
    nocsif_app_label_set(s_tun->freq, b);
    nocsif_app_label_set(s_tun->verdict, intune ? TR("in tune") : (ci < 0 ? TR("tune up") : TR("tune down")));
    snprintf(b, sizeof b, TR("%+d c " NOCSIF_DOT " target %.1f Hz"), ci, (double)target);
    nocsif_app_label_set(s_tun->detail, b);
}

/* A string pill was tapped: idx 0 = "auto" (nearest string); 1..n locks that string as the target and
 * sounds its reference pitch (tap again to replay). */
static void tuner_pill_cb(lv_event_t *e)
{
    int i = (int)(intptr_t)lv_event_get_user_data(e);
    if (s_tun == NULL || s_tun->arc == NULL || s_tun->instr < 0) return;
    const instr_t *ins = &k_instruments[s_tun->instr];
    if (i <= 0) {
        s_tun->lock = -1;
    } else if (i - 1 < ins->n) {
        int si = i - 1;
        s_tun->lock     = si;
        s_tun->shown    = si;
        s_tun->target_s = si;
        s_tun->have     = false;                          /* re-prime the ball against the new target */
        nocsif_app_label_set(s_tun->note, ins->lab[si]);
        /* Reference pitch on the speaker. The tiny driver cannot voice a bass E1 (41 Hz): anything
         * under 80 Hz plays an octave up, and the mic is ignored for the tone's length so the dial does
         * not read our own +1200 c as "tune down". Unshifted tones are heard on purpose — the ball
         * centring on the tap is the "this is the note" confirmation. Level: the alert cue's tier (85).
         * The speaker->mic rig (2026-09-24, docs/LESSONS.md) holds a sustained 700 ms sine continuously
         * at every level up to 100, so the loudness limit here is the driver, not the feed; 80 keeps a
         * little headroom under the alert on a tone that lasts five times longer than any cue. */
        float f = ins->f[si];
        bool shifted = (f < 80.0f);
        if (shifted) f *= 2.0f;
        nocsif_audio_tone((uint32_t)lroundf(f), 700, 80);
        if (shifted) s_tun->mute_until = lv_tick_get() + 1000;
    }
    tuner_pills_refresh();
}

/* A tappable string pill (idx 0 = "auto"; 1..n = a string, labelled with its note). */
static lv_obj_t *tuner_pill(lv_obj_t *row, const char *text, int idx)
{
    lv_obj_t *p = lv_obj_create(row);
    lv_obj_remove_style_all(p);
    lv_obj_set_size(p, idx == 0 ? 52 : 44, 42);       /* auto + 6 strings + gaps = 352 px: one row */
    lv_obj_set_style_radius(p, 10, 0);
    lv_obj_set_style_bg_color(p, NOCSIF_PIT, 0);
    lv_obj_set_style_bg_opa(p, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(p, 1, 0);
    lv_obj_set_style_border_color(p, NOCSIF_EDGE2, 0);
    lv_obj_set_style_bg_color(p, NOCSIF_PIT_ON, LV_STATE_PRESSED);
    lv_obj_add_flag(p, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_clear_flag(p, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(p, tuner_pill_cb, LV_EVENT_CLICKED, (void *)(intptr_t)idx);
    lv_obj_t *l = lv_label_create(p);
    lv_label_set_text(l, text);
    lv_obj_add_style(l, &nocsif_style_row_name, 0);
    lv_obj_set_style_text_color(l, idx == 0 ? NOCSIF_ASH : NOCSIF_BONE, 0);
    lv_obj_center(l);
    return p;
}

/* A centred label inside the dial wrap with its centre at (wrap centre + dx, cy) — wrap-relative. */
static lv_obj_t *tuner_dial_label(lv_obj_t *wrap, const char *txt, const lv_font_t *font, lv_color_t col,
                                  int w, int dx, int cy)
{
    lv_obj_t *l = lv_label_create(wrap);
    lv_label_set_text(l, txt);
    lv_obj_set_width(l, w);
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    nocsif_label_font_scaled(l, font);                 /* mono 11/12/13 follow the type scale */
    lv_obj_set_style_text_color(l, col, 0);
    int h = lv_font_get_line_height(font);
    lv_obj_align(l, LV_ALIGN_TOP_MID, dx, cy - h / 2);
    return l;
}

/* Build a tuner screen. arg = the instrument (const instr_t *), or NULL for the chromatic Piano Tuner. */
static lv_obj_t *tuner_enter(void *arg)
{
    const instr_t *ins_arg = (const instr_t *)arg;
    int instr = ins_arg ? (int)(ins_arg - k_instruments) : -1;
    const char *title = ins_arg ? TR(ins_arg->name) : TR("Piano Tuner");
    const char *cap   = ins_arg ? TR("tune by ear " NOCSIF_DOT " mic") : TR("any note " NOCSIF_DOT " mic");

    nocsif_mic_init();   /* lazy worker create (idempotent) */

    lv_obj_t *content;
    lv_obj_t *scr = nocsif_screen_scaffold(title, cap, &content);
    lv_obj_set_style_pad_hor(content, 26, 0);
    lv_obj_clear_flag(content, LV_OBJ_FLAG_SCROLL_ELASTIC | LV_OBJ_FLAG_SCROLL_MOMENTUM);

    /* state arrives zeroed (calloc) */
    s_tun->instr    = instr;
    s_tun->lock     = -1;
    s_tun->shown    = -1;
    s_tun->target_s = -1;

    if (!nocsif_mic_available()) {
        lv_obj_t *na = lv_label_create(content);
        lv_label_set_text(na, TR("Microphone unavailable (safe mode, or the worker did not start)."));
        lv_label_set_long_mode(na, LV_LABEL_LONG_WRAP);
        lv_obj_set_width(na, lv_pct(100));
        lv_obj_add_style(na, &nocsif_style_font_caption, 0);
        lv_obj_set_style_text_color(na, NOCSIF_STEEL, 0);
        return scr;                                    /* arc + timer stay NULL: no tick, no mic */
    }

    /* ---- the dial: a semicircle from 9 o'clock over the top to 3 o'clock = -50 .. +50 cents ---- */
    lv_obj_t *wrap = lv_obj_create(content);
    lv_obj_remove_style_all(wrap);
    lv_obj_set_width(wrap, lv_pct(100));
    lv_obj_set_height(wrap, TUN_WRAP_H);
    lv_obj_clear_flag(wrap, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_margin_top(wrap, 2, 0);

    lv_obj_t *arc = lv_arc_create(wrap);
    lv_obj_remove_style_all(arc);
    lv_obj_set_size(arc, TUN_ARC_D, TUN_ARC_D);
    lv_obj_align(arc, LV_ALIGN_TOP_MID, 0, TUN_DIAL_TOP);   /* the lower half is empty: nothing drawn */
    lv_arc_set_rotation(arc, 0);
    lv_arc_set_bg_angles(arc, 180, 360);
    lv_arc_set_range(arc, -50, 50);
    lv_arc_set_mode(arc, LV_ARC_MODE_SYMMETRICAL);          /* fill grows from the top (0 c) to the ball */
    lv_arc_set_value(arc, 0);
    lv_obj_clear_flag(arc, LV_OBJ_FLAG_CLICKABLE);          /* a read-out, not a slider */
    lv_obj_set_style_arc_width(arc, TUN_ARC_W, LV_PART_MAIN);
    lv_obj_set_style_arc_color(arc, NOCSIF_EDGE2, LV_PART_MAIN);
    lv_obj_set_style_arc_opa(arc, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_arc_rounded(arc, true, LV_PART_MAIN);
    lv_obj_set_style_arc_width(arc, TUN_ARC_W, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(arc, NOCSIF_BONE, LV_PART_INDICATOR);
    lv_obj_set_style_arc_opa(arc, LV_OPA_COVER, LV_PART_INDICATOR);
    lv_obj_set_style_arc_rounded(arc, true, LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(arc, LV_OPA_COVER, LV_PART_KNOB);        /* the knob is the ball */
    lv_obj_set_style_bg_color(arc, NOCSIF_BONE, LV_PART_KNOB);
    lv_obj_set_style_radius(arc, LV_RADIUS_CIRCLE, LV_PART_KNOB);
    lv_obj_set_style_pad_all(arc, TUN_KNOB_PAD, LV_PART_KNOB);
    lv_obj_set_style_border_width(arc, 2, LV_PART_KNOB);
    lv_obj_set_style_border_color(arc, NOCSIF_VOID, LV_PART_KNOB);   /* a dark rim lifts the ball off the arc */
    s_tun->arc = arc;
    tuner_ball_show(false);                                          /* hidden until a note is heard */

    /* tick marks just outside the arc at -50 / -25 / 0 / +25 / +50 (the 0 tick is a taller bar) */
    for (int i = 0; i < 5; i++) {
        float a = (180.0f + 45.0f * (float)i) * 3.14159265f / 180.0f;   /* LVGL: 0 = right, 90 = down */
        int r = TUN_ARC_R + 12;
        int x = (int)lroundf((float)r * cosf(a));
        int y = TUN_DIAL_CY + (int)lroundf((float)r * sinf(a));
        bool mid = (i == 2);
        int w = mid ? 3 : 4, h = mid ? 12 : 4;
        lv_obj_t *tk = lv_obj_create(wrap);
        lv_obj_remove_style_all(tk);
        lv_obj_set_size(tk, w, h);
        lv_obj_set_style_radius(tk, mid ? 1 : LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(tk, mid ? NOCSIF_STEEL : NOCSIF_ASH, 0);
        lv_obj_set_style_bg_opa(tk, LV_OPA_COVER, 0);
        lv_obj_align(tk, LV_ALIGN_TOP_MID, x, y - h / 2);
    }

    /* the target note, big, inside the dial; the measured Hz beneath it */
    s_tun->note = tuner_dial_label(wrap, "--", &nocsif_serif_30f, NOCSIF_WHITE, 200, 0, TUN_DIAL_CY - 62);
    s_tun->freq = tuner_dial_label(wrap, TR("listening"), &nocsif_mono_13, NOCSIF_STEEL, 200, 0, TUN_DIAL_CY - 22);
    /* dial end labels: the neighbour notes (piano — at +-50 c you are halfway to them) or flat / sharp */
    if (instr < 0) {
        s_tun->end_lo = tuner_dial_label(wrap, "", &nocsif_mono_16, NOCSIF_STEEL, 80, -TUN_ARC_R, TUN_DIAL_CY + 26);
        s_tun->end_hi = tuner_dial_label(wrap, "", &nocsif_mono_16, NOCSIF_STEEL, 80,  TUN_ARC_R, TUN_DIAL_CY + 26);
    } else {
        s_tun->end_lo = tuner_dial_label(wrap, TR("flat"),  &nocsif_mono_13, NOCSIF_ASH, 80, -TUN_ARC_R, TUN_DIAL_CY + 26);
        s_tun->end_hi = tuner_dial_label(wrap, TR("sharp"), &nocsif_mono_13, NOCSIF_ASH, 80,  TUN_ARC_R, TUN_DIAL_CY + 26);
    }

    /* the verdict + its detail line */
    s_tun->verdict = lv_label_create(content);
    lv_label_set_text(s_tun->verdict, TR("play a note"));
    lv_obj_set_width(s_tun->verdict, lv_pct(100));
    lv_obj_set_style_text_align(s_tun->verdict, LV_TEXT_ALIGN_CENTER, 0);
    nocsif_label_font_scaled(s_tun->verdict, &nocsif_mono_20);
    lv_obj_set_style_text_color(s_tun->verdict, NOCSIF_STEEL, 0);
    lv_obj_set_style_pad_top(s_tun->verdict, 2, 0);

    s_tun->detail = lv_label_create(content);
    lv_label_set_text(s_tun->detail, "");
    lv_obj_set_width(s_tun->detail, lv_pct(100));
    lv_obj_set_style_text_align(s_tun->detail, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_add_style(s_tun->detail, &nocsif_style_font_tag, 0);
    lv_obj_set_style_text_color(s_tun->detail, NOCSIF_BONE, 0);
    lv_obj_set_style_pad_top(s_tun->detail, 4, 0);

    /* instrument: the string pills; piano: nothing to pick */
    const char *hint_txt;
    if (instr >= 0) {
        const instr_t *ins = &k_instruments[instr];
        lv_obj_t *row = lv_obj_create(content);
        lv_obj_remove_style_all(row);
        lv_obj_set_width(row, lv_pct(100));
        lv_obj_set_height(row, LV_SIZE_CONTENT);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW_WRAP);
        lv_obj_set_flex_align(row, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_column(row, 6, 0);
        lv_obj_set_style_pad_row(row, 6, 0);
        lv_obj_set_style_pad_top(row, 14, 0);
        lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);
        s_tun->pill[0] = tuner_pill(row, TR("auto"), 0);
        for (int i = 0; i < ins->n && i < TUN_MAX_STR; i++) {
            s_tun->pill[i + 1] = tuner_pill(row, ins->lab[i], i + 1);
        }
        tuner_pills_refresh();
        hint_txt = TR("tap a string to hear it and tune to it");
    } else {
        hint_txt = TR("chromatic " NOCSIF_DOT " the nearest note is the target");
    }
    lv_obj_t *hint = lv_label_create(content);
    lv_label_set_text(hint, hint_txt);
    lv_label_set_long_mode(hint, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(hint, lv_pct(100));
    lv_obj_set_style_text_align(hint, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_add_style(hint, &nocsif_style_font_tag_small, 0);
    lv_obj_set_style_text_color(hint, NOCSIF_ASH, 0);
    lv_obj_set_style_pad_top(hint, 10, 0);

    nocsif_mic_set_pitch(true);        /* start listening while this screen is alive */
    s_tun->timer = lv_timer_create(tuner_tick, 100, NULL);
    tuner_tick(s_tun->timer);
    return scr;
}

/* Leaving a tuner screen: stop the tick and the mic (+ free the pitch window). Only if it was started —
 * the mic-unavailable screen never started either. */
static void tuner_exit(void *state)
{
    tuner_ctx_t *st = (tuner_ctx_t *)state;
    if (st && st->timer) {
        lv_timer_delete(st->timer);
        st->timer = NULL;
        nocsif_mic_set_pitch(false);
    }
}

/* The per-instrument tuner, pushed from the picker (no registry id of its own). */
static const nocsif_app_desc_t k_tuner_instr = {
    .id = "tuner.instr", .title = NULL, .icon = NOCSIF_ICON_MIC,
    .enter = tuner_enter, .exit = tuner_exit,
    .state_size = sizeof(tuner_ctx_t), .state = (void **)&s_tun,
};

static void tuner_pick_cb(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    if (idx < 0 || idx >= TUN_NINSTR) return;
    lv_obj_t *root = nocsif_app_open(&k_tuner_instr, (void *)&k_instruments[idx]);
    if (root) { lv_obj_update_layout(root); nocsif_nav_push(root); }
}

/* Life > Audio > Tuner: pick an instrument (stateless list). */
static lv_obj_t *tuner_pick_enter(void *arg)
{
    (void)arg;
    lv_obj_t *content;
    lv_obj_t *scr = nocsif_screen_scaffold(TR("Tuner"), TR("pick an instrument"), &content);
    lv_obj_t *list = nocsif_menu_list(content);
    for (int i = 0; i < TUN_NINSTR; i++) {
        lv_obj_t *row = nocsif_menu_add_row(list, NOCSIF_ICON_SPEAKER, TR(k_instruments[i].name), NULL,
                                            NULL, NOCSIF_TAG_NONE, false, NULL);
        lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(row, tuner_pick_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);
    }
    return scr;
}

const nocsif_app_desc_t nocsif_app_tuner = {
    .id = "tuner", .title = "Tuner", .icon = NOCSIF_ICON_MIC,
    .enter = tuner_pick_enter,
};

/* Life > Audio > Piano Tuner: the chromatic tuner, launched by id. */
const nocsif_app_desc_t nocsif_app_piano_tuner = {
    .id = "pianotuner", .title = "Piano Tuner", .icon = NOCSIF_ICON_MIC,
    .enter = tuner_enter, .exit = tuner_exit,
    .state_size = sizeof(tuner_ctx_t), .state = (void **)&s_tun,
};
