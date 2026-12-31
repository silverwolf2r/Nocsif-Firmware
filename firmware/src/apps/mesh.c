/*
 * NocSif — Meshtastic (lora.mesh): receive the local Meshtastic network in the background, and write to it.
 *
 * meshtastic.h is the protocol and the message list, lora.cpp does the radio; this file decides when it runs, tells
 * about new texts, and has the screens. The shell's header tick calls nocsif_mesh_tick() every ~0.5 s, screen on or
 * off. It listens only: nothing goes out until the user writes something. Everything in nocsif_lora_hold_t pauses
 * it; Signal Alerts and Meshtastic exclude each other (one radio), and the Cell-Band watch waits while it is on.
 *
 * Settings: mt_en, mt_preset, mt_hops, mt_dbm, mt_pname, mt_pkey, mt_alert (0 every text, 1 the private channel's).
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "i18n.h"
#include "apps/apps.h"
#include "display.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "lora.h"
#include "lvgl.h"
#include "meshtastic.h"
#include "settings.h"
#include "ui.h"
#include "ui_nav.h"
#include "ui_theme.h"

#define SEC        1000000LL
#define ROWS       8
#define DBM_MAX    22
enum { ST_OFF, ST_LISTEN, ST_STARTING, ST_HOLD, ST_DMA, ST_N };
static const char *const k_st_key[ST_N] = { "off", "listen", "starting", "hold", "dma" };

typedef struct {
    bool     loaded, on, only_private;
    bool     setup;                  /* the protocol layer has our setup */
    bool     running, changed;       /* the worker was asked to receive; the setup changed since */
    uint8_t  state, hold;
    int64_t  next_us, start_us;
    uint32_t told;                   /* texts up to this number were told about */
    uint32_t stalls, backoffs;
    nocsif_mt_cfg_t cfg;
    /* a request of the bridge, taken by the next tick */
    volatile bool req;
    int      req_on, req_preset, req_hops, req_dbm, req_alert;     /* INT32_MIN = leave it */
    bool     req_priv;
    char     req_name[NOCSIF_MT_NAME_MAX + 1], req_key[48];
} mesh_t;
static mesh_t *M;                    /* PSRAM, from the first tick on */

static bool model(void)
{
    if (!M) M = heap_caps_calloc(1, sizeof *M, MALLOC_CAP_SPIRAM);
    return M != NULL;
}

static void load(void)
{
    M->loaded = true;
    M->on = nocsif_settings_get_i32("mt_en", 0) != 0;
    M->only_private = nocsif_settings_get_i32("mt_alert", 0) == 1;
    nocsif_mt_cfg_t *c = &M->cfg;
    c->preset = (int)nocsif_settings_get_i32("mt_preset", 0);
    c->hops   = (int)nocsif_settings_get_i32("mt_hops", 3);
    c->dbm    = (int)nocsif_settings_get_i32("mt_dbm", DBM_MAX);
    if (c->preset < 0 || c->preset >= NOCSIF_MT_PRESETS) c->preset = 0;
    if (c->hops < 0 || c->hops > 7) c->hops = 3;
    if (c->dbm < -9 || c->dbm > DBM_MAX) c->dbm = DBM_MAX;
    nocsif_settings_get_str("mt_pname", c->priv_name, sizeof c->priv_name, "");
    nocsif_settings_get_str("mt_pkey", c->priv_key, sizeof c->priv_key, "");
}

static bool setup(void)               /* hand it to the protocol layer */
{
    if (M->setup) return true;
    M->setup = nocsif_mt_configure(&M->cfg, nocsif_lora_node_id()) || nocsif_mt_freq() > 0;   /* a bad private key leaves the public channel */
    return M->setup;
}

static void cfg_save(void)
{
    const nocsif_mt_cfg_t *c = &M->cfg;
    nocsif_settings_set_i32("mt_preset", c->preset);
    nocsif_settings_set_i32("mt_hops", c->hops);
    nocsif_settings_set_i32("mt_dbm", c->dbm);
    nocsif_settings_set_str("mt_pname", c->priv_name);
    nocsif_settings_set_str("mt_pkey", c->priv_key);
    M->setup   = false;
    M->changed = true;
    (void)setup();
}

bool nocsif_mesh_on(void) { return M && M->on; }
void nocsif_mesh_set(bool on)
{
    if (!model()) return;
    if (!M->loaded) load();
    if (M->on == on) return;
    M->on = on;
    nocsif_settings_set_i32("mt_en", on);
    M->next_us = 0;
    if (on && nocsif_sigalert_on()) {
        nocsif_sigalert_set(false);
        nocsif_app_toast(TR("Signal Alerts is off now: both need the radio"));
    }
}

/* ---- in the background ---- */
static void take_request(void)
{
    bool cfg = false;
    nocsif_mt_cfg_t *c = &M->cfg;
    if (M->req_on != INT32_MIN) nocsif_mesh_set(M->req_on != 0);
    if (M->req_alert != INT32_MIN) nocsif_settings_set_i32("mt_alert", M->only_private = M->req_alert == 1);
    if (M->req_preset >= 0 && M->req_preset < NOCSIF_MT_PRESETS) c->preset = M->req_preset, cfg = true;
    if (M->req_hops >= 0 && M->req_hops <= 7)                    c->hops = M->req_hops, cfg = true;
    if (M->req_dbm >= -9 && M->req_dbm <= DBM_MAX)               c->dbm = M->req_dbm, cfg = true;
    if (M->req_priv) {
        snprintf(c->priv_name, sizeof c->priv_name, "%s", M->req_name);
        snprintf(c->priv_key, sizeof c->priv_key, "%s", M->req_key);
        cfg = true;
    }
    if (cfg) cfg_save();
    M->req = false;
}

static void rest(void)
{
    if (M->running || nocsif_lora_meshing()) nocsif_lora_mesh_stop();
    M->running = false;
}

static int step(nocsif_lora_hold_t hold, int64_t now)
{
    M->hold = (uint8_t)hold;
    if (!M->on) { rest(); return ST_OFF; }
    if (hold != NOCSIF_HOLD_NONE) { rest(); M->next_us = now + 2 * SEC; return ST_HOLD; }
    if (M->running && !M->changed) {
        if (nocsif_lora_meshing()) return ST_LISTEN;
        if (now - M->start_us < 3 * SEC) return ST_STARTING;
        M->stalls++;                              /* the worker was torn down, or another mode was quicker */
        M->running = false;
        M->next_us = now + 2 * SEC;
        return ST_STARTING;
    }
    if (!M->running && now < M->next_us) return M->state == ST_DMA ? ST_DMA : ST_STARTING;
    if (!nocsif_app_lora_bg_ready() || !setup() || !nocsif_lora_mesh_start()) {
        M->backoffs++;
        M->next_us = now + 5 * SEC;
        return ST_DMA;
    }
    M->running  = true;
    M->changed  = false;
    M->start_us = now;
    return ST_STARTING;
}

bool nocsif_mesh_tick(nocsif_lora_hold_t hold, char *title, size_t nt, char *body, size_t nb)
{
    if (!model() || hold == NOCSIF_HOLD_BOOT) return false;
    if (!M->loaded) load();
    if (M->req) take_request();
    M->state = (uint8_t)step(hold, esp_timer_get_time());

    const uint32_t last = nocsif_mt_msg_last_seq();
    if (last - M->told > NOCSIF_MT_MSGS) M->told = last > NOCSIF_MT_MSGS ? last - NOCSIF_MT_MSGS : 0;
    while (M->told != last) {
        nocsif_mt_msg_t m;
        M->told++;
        if (!nocsif_mt_msg_by_seq(M->told, &m) || m.state != NOCSIF_MT_RECEIVED) continue;
        if ((M->only_private && m.chan == 0) || nocsif_mesh_fg()) continue;    /* on its own screen the list shows it */
        snprintf(title, nt, "%s%s", m.who, m.chan ? TR(" (private)") : "");
        snprintf(body, nb, "%s", m.text);
        return true;
    }
    return false;
}

/* ---- bridge `mesh` (any task) ---- */
void nocsif_ui_mesh_json(char *out, size_t n)
{
    if (!M) { snprintf(out, n, "\"note\":\"not started yet\""); return; }
    nocsif_mt_stats_t s;
    nocsif_lora_mesh_radio_t r;
    nocsif_mt_stats(&s);
    nocsif_lora_mesh_radio(&r);
    const int64_t now = esp_timer_get_time();
    snprintf(out, n, "\"on\":%d,\"state\":\"%s\",\"hold\":%d,\"node\":\"%08lx\",\"preset\":\"%s\",\"mhz\":%.4f,\"hops\":%d,\"dbm\":%d,"
             "\"private\":\"%s\",\"has_private\":%d,\"noise\":%d,\"rx\":%u,\"crc_bad\":%u,\"bad\":%u,\"dup\":%u,\"sealed\":%u,\"text\":%u,"
             "\"names\":%u,\"other\":%u,\"nodes\":%d,\"last\":{\"from\":\"%08lx\",\"dbm\":%d,\"snr\":%.1f,\"ago_s\":%d},"
             "\"tx\":%u,\"tx_fail\":%u,\"relayed\":%u,\"tx_ms\":%u,\"free\":%u,\"busy\":%u,\"noisy\":%u,\"stalls\":%u,\"backoffs\":%u,\"msgs\":%d,\"last_seq\":%u",
             M->on, k_st_key[M->state < ST_N ? M->state : 0], M->hold, (unsigned long)nocsif_lora_node_id(), nocsif_mt_preset(M->cfg.preset)->name,
             (double)nocsif_mt_freq(), M->cfg.hops, M->cfg.dbm, M->cfg.priv_name, nocsif_mt_has_private(), r.noise_dbm, (unsigned)s.rx,
             (unsigned)s.crc_bad, (unsigned)s.bad, (unsigned)s.dup, (unsigned)s.sealed, (unsigned)s.text, (unsigned)s.names, (unsigned)s.other,
             s.nodes, (unsigned long)s.last_from, s.last_rssi, s.last_snr_x4 / 4.0, s.last_us ? (int)((now - s.last_us) / SEC) : -1,
             (unsigned)s.tx, (unsigned)s.tx_fail, (unsigned)s.relayed, (unsigned)r.tx_ms, (unsigned)r.cad_free, (unsigned)r.cad_busy, (unsigned)r.cad_noise,
             (unsigned)M->stalls, (unsigned)M->backoffs, nocsif_mt_msg_count(), (unsigned)nocsif_mt_msg_last_seq());
}

bool nocsif_ui_mesh_cmd(int on, int preset, int hops, int dbm, int alert, const char *pname, const char *pkey)
{
    if (!M || M->req) return false;
    M->req_on = on, M->req_preset = preset, M->req_hops = hops, M->req_dbm = dbm, M->req_alert = alert;
    M->req_priv = pname != NULL;
    snprintf(M->req_name, sizeof M->req_name, "%s", pname ? pname : "");
    snprintf(M->req_key, sizeof M->req_key, "%s", pkey ? pkey : "");
    M->req = true;
    return true;
}

/* ---- widgets ---- */
static void timer_gone_cb(lv_event_t *e) { lv_timer_delete((lv_timer_t *)lv_event_get_user_data(e)); }
static lv_obj_t *text_line(lv_obj_t *content, const char *text, const lv_font_t *font, lv_color_t color, int pad_top)
{
    lv_obj_t *l = nocsif_app_content_line(content, text, font, color, pad_top);
    lv_obj_set_style_pad_hor(l, 0, 0);            /* the page has the inset already */
    return l;
}
static lv_obj_t *page(const char *title, const char *caption, lv_obj_t **content)
{
    lv_obj_t *scr = nocsif_screen_scaffold(title, caption, content);
    if (!scr) return NULL;
    lv_obj_set_style_pad_hor(*content, NOCSIF_CONTENT_INSET, 0);
    lv_obj_clear_flag(*content, LV_OBJ_FLAG_SCROLL_ELASTIC | LV_OBJ_FLAG_SCROLL_MOMENTUM);
    return scr;
}
static void show(lv_obj_t *o, bool on)
{
    if (on == !lv_obj_has_flag(o, LV_OBJ_FLAG_HIDDEN)) return;
    if (on) lv_obj_clear_flag(o, LV_OBJ_FLAG_HIDDEN); else lv_obj_add_flag(o, LV_OBJ_FLAG_HIDDEN);
}
static void ago_text(int64_t us, char *out, size_t n)
{
    const long s = (long)((esp_timer_get_time() - us) / SEC);
    if      (s < 60)    snprintf(out, n, TR("now"));
    else if (s < 3600)  snprintf(out, n, "%ldm", s / 60);
    else if (s < 86400) snprintf(out, n, "%ldh", s / 3600);
    else                snprintf(out, n, "%ldd", s / 86400);
}

/* ---- preset ---- */
typedef struct { lv_obj_t *mhz[NOCSIF_MT_PRESETS]; } preset_t;
static preset_t *P;
static void preset_refresh(void)
{
    for (int i = 0; i < NOCSIF_MT_PRESETS; i++)
        lv_obj_set_style_text_color(P->mhz[i], M->cfg.preset == i ? NOCSIF_VIOLET : NOCSIF_STEEL, 0);
}
static void preset_cb(lv_event_t *e)
{
    if (!P) return;
    M->cfg.preset = (int)(intptr_t)lv_event_get_user_data(e);
    cfg_save();
    preset_refresh();
}
static lv_obj_t *preset_enter(void *arg)
{
    (void)arg;
    lv_obj_t *content, *scr = page(TR("Preset"), TR("which network to hear"), &content);
    if (!scr) return NULL;
    text_line(content, TR("Everybody in one network uses the same preset. LongFast is the usual one; some cities have moved to a faster one."),
              &nocsif_mono_11, NOCSIF_ASH, 0);
    for (int i = 0; i < NOCSIF_MT_PRESETS; i++) {
        char t[16];
        snprintf(t, sizeof t, "%.3f", (double)nocsif_mt_freq_us(i, nocsif_mt_preset(i)->name));
        nocsif_app_action_row(content, nocsif_mt_preset(i)->name, NOCSIF_BONE, t, &P->mhz[i], preset_cb, (void *)(intptr_t)i);
    }
    preset_refresh();
    return scr;
}
static const nocsif_app_desc_t k_app_preset = {
    .id = "lora.mesh.preset", .title = "Preset", .icon = NOCSIF_ICON_RADIO, .enter = preset_enter, .state_size = sizeof(preset_t), .state = (void **)&P,
};

/* ---- settings ---- */
typedef struct {
    lv_obj_t *preset, *hops, *dbm, *name, *key, *alert, *clear;
    uint32_t  clear_ms;
} set_t;
static set_t *C;

static void set_refresh(void)
{
    if (!C) return;
    const nocsif_mt_cfg_t *c = &M->cfg;
    char t[64];
    nocsif_app_label_set(C->preset, nocsif_mt_preset(c->preset)->name);
    if (c->hops) snprintf(t, sizeof t, TR("%d times"), c->hops); else snprintf(t, sizeof t, TR("never"));
    nocsif_app_label_set(C->hops, t);
    snprintf(t, sizeof t, TR("%d dBm"), c->dbm);
    nocsif_app_label_set(C->dbm, t);
    nocsif_app_label_set(C->name, c->priv_name[0] ? c->priv_name : TR("none"));
    nocsif_app_label_set(C->key, !c->priv_key[0] ? TR("none") : nocsif_mt_has_private() || !c->priv_name[0] ? c->priv_key : TR("not a valid key"));
    nocsif_app_label_set(C->alert, M->only_private ? TR("private only") : TR("every text"));
    if (C->clear_ms && lv_tick_elaps(C->clear_ms) > 4000) C->clear_ms = 0;
    nocsif_app_label_set(C->clear, C->clear_ms ? TR("tap again") : "");
}
static void set_tick(lv_timer_t *t) { (void)t; set_refresh(); }

static int after(const int *v, int n, int now)         /* the next choice in a short list */
{
    for (int i = 0; i < n; i++) if (v[i] > now) return v[i];
    return v[0];
}
static void st_hops_cb(lv_event_t *e)
{
    static const int k[] = { 0, 1, 2, 3, 5, 7 };
    (void)e;
    M->cfg.hops = after(k, sizeof k / sizeof k[0], M->cfg.hops);
    cfg_save(), set_refresh();
}
static void st_dbm_cb(lv_event_t *e)
{
    static const int k[] = { -9, 2, 10, 17, DBM_MAX };
    (void)e;
    M->cfg.dbm = after(k, sizeof k / sizeof k[0], M->cfg.dbm);
    cfg_save(), set_refresh();
}
static void st_preset_cb(lv_event_t *e)
{
    (void)e;
    lv_obj_t *r = nocsif_app_open(&k_app_preset, NULL);
    if (r) nocsif_nav_push(r);
}
static void apply_name(const char *v)
{
    snprintf(M->cfg.priv_name, sizeof M->cfg.priv_name, "%s", v);
    if (v[0] && !M->cfg.priv_key[0]) nocsif_mt_key_make(M->cfg.priv_key);
    cfg_save();
}
static void apply_key(const char *v)                   /* a real key ends in "=": anything else is words */
{
    const size_t n = strlen(v);
    if (n && v[n - 1] != '=') nocsif_mt_key_from_words(v, M->cfg.priv_key);
    else snprintf(M->cfg.priv_key, sizeof M->cfg.priv_key, "%s", v);
    cfg_save();
}
static void st_name_cb(lv_event_t *e)
{
    (void)e;
    nocsif_app_edit_text(TR("Channel name"), TR("up to 11 letters. Name and key must be the same on every device of the channel. Empty = no private channel"),
                         M->cfg.priv_name, NOCSIF_MT_NAME_MAX, NOCSIF_APP_KB_NAME, TR("Save"), apply_name);
}
static void st_key_cb(lv_event_t *e)
{
    (void)e;
    nocsif_app_edit_text(TR("Channel key"), TR("words of your own: the same words give the same key on your other watch. Or a key from the Meshtastic app"),
                         "", 47, NOCSIF_APP_KB_TEXT, TR("Save"), apply_key);
}
static void st_alert_cb(lv_event_t *e)
{
    (void)e;
    nocsif_settings_set_i32("mt_alert", M->only_private = !M->only_private);
    set_refresh();
}
static void st_clear_cb(lv_event_t *e)
{
    (void)e;
    if (!C) return;
    if (C->clear_ms) nocsif_mt_msg_clear(), C->clear_ms = 0;
    else C->clear_ms = lv_tick_get() | 1;
    set_refresh();
}
static lv_obj_t *set_enter(void *arg)
{
    (void)arg;
    lv_obj_t *content, *scr = page(TR("Mesh Settings"), TR("meshtastic"), &content);
    if (!scr) return NULL;
    nocsif_app_action_row(content, TR("Preset"), NOCSIF_BONE, "", &C->preset, st_preset_cb, NULL);
    nocsif_app_action_row(content, TR("Others pass it on"), NOCSIF_BONE, "", &C->hops, st_hops_cb, NULL);
    nocsif_app_action_row(content, TR("Transmit power"), NOCSIF_BONE, "", &C->dbm, st_dbm_cb, NULL);
    nocsif_app_field_box(content, TR("Private channel " NOCSIF_DOT " tap to type"), &C->name, st_name_cb);
    nocsif_app_field_box(content, TR("Its key " NOCSIF_DOT " tap to type"), &C->key, st_key_cb);
    lv_obj_set_width(C->key, lv_pct(100));
    lv_label_set_long_mode(C->key, LV_LABEL_LONG_WRAP);
    nocsif_app_action_row(content, TR("Alert me for"), NOCSIF_GOLD, "", &C->alert, st_alert_cb, NULL);
    nocsif_app_action_row(content, TR("Alert settings"), NOCSIF_VIOLET, "", NULL, nocsif_app_open_mesh_alert_cfg, NULL);
    nocsif_app_action_row(content, TR("Clear the messages"), NOCSIF_GOLD, "", &C->clear, st_clear_cb, NULL);
    text_line(content,
        TR("Private: only devices with the same name and key can read it, on the same preset. Easy words are easy to guess. The public "
        "channel is open to everybody, and may be passed on across the city. More power costs battery only while sending."),
        &nocsif_mono_11, NOCSIF_ASH, 10);
    set_refresh();
    lv_obj_add_event_cb(scr, timer_gone_cb, LV_EVENT_DELETE, lv_timer_create(set_tick, 500, NULL));
    return scr;
}
static const nocsif_app_desc_t k_app_set = {
    .id = "lora.mesh.set", .title = "Mesh Settings", .icon = NOCSIF_ICON_SYS, .enter = set_enter, .state_size = sizeof(set_t), .state = (void **)&C,
};

/* ---- the messages ---- */
typedef struct {
    lv_obj_t  *scr, *status, *on, *pub, *priv, *priv_lbl, *none;
    live_row_t row[ROWS];
    uint32_t   seq[ROWS], open;      /* the message in each row; the one shown in full */
} list_t;
static list_t *L;
static int s_to;                     /* the channel being written to */

bool nocsif_mesh_fg(void) { return L && nocsif_nav_top() == L->scr && lv_screen_active() == L->scr && !nocsif_display_is_asleep(); }

static void list_status(char *t, size_t n)
{
    nocsif_mt_stats_t s;
    nocsif_lora_mesh_radio_t r;
    switch (M->state) {
    case ST_OFF:  snprintf(t, n, TR("off " NOCSIF_DOT " turn on Background receive to use it")); return;
    case ST_HOLD: snprintf(t, n, TR("paused " NOCSIF_DOT " %s"), TR(nocsif_lora_hold_text((nocsif_lora_hold_t)M->hold))); return;
    case ST_DMA:  snprintf(t, n, TR("paused " NOCSIF_DOT " low memory, tries again")); return;
    case ST_STARTING: snprintf(t, n, TR("starting the radio")); return;
    default: break;
    }
    nocsif_mt_stats(&s);
    nocsif_lora_mesh_radio(&r);
    char ago[24] = "";
    if (s.last_us) ago_text(s.last_us, ago, sizeof ago);
    if (!s.rx) snprintf(t, n, TR("listening " NOCSIF_DOT " nothing heard yet"));
    else snprintf(t, n, TR("listening " NOCSIF_DOT " %u packet%s, %d name%s " NOCSIF_DOT " last %s%s, %d dBm"), (unsigned)s.rx,
                  s.rx == 1 ? "" : "s", s.nodes, s.nodes == 1 ? "" : "s", ago, !strcmp(ago, TR("now")) ? "" : TR(" ago"), s.last_rssi);
}

static void list_refresh(void)
{
    if (!L) return;
    char t[128], ago[8];
    list_status(t, sizeof t);
    nocsif_app_label_set(L->status, t);
    nocsif_app_label_set(L->on, M->on ? TR("on") : TR("off"));
    const bool priv = nocsif_mt_has_private();
    show(L->priv, priv);
    if (priv) { snprintf(t, sizeof t, TR("Write to %s"), M->cfg.priv_name); nocsif_app_label_set(L->priv_lbl, t); }
    const int n = nocsif_mt_msg_count();
    show(L->none, n == 0);
    for (int i = 0; i < ROWS; i++) {
        live_row_t *o = &L->row[i];
        nocsif_mt_msg_t m;
        const bool have = i < n && nocsif_mt_msg_get(i, &m);
        show(o->row, have);
        L->seq[i] = have ? m.seq : 0;
        if (!have) continue;
        nocsif_app_label_set(o->name, m.text);
        const lv_label_long_mode_t mode = m.seq == L->open ? LV_LABEL_LONG_WRAP : LV_LABEL_LONG_DOT;
        if (lv_label_get_long_mode(o->name) != mode) {
            lv_label_set_long_mode(o->name, mode);
            lv_obj_set_height(o->name, mode == LV_LABEL_LONG_WRAP ? LV_SIZE_CONTENT : lv_font_get_line_height(lv_obj_get_style_text_font(o->name, 0)));
        }
        lv_obj_set_style_text_color(o->name, m.chan ? NOCSIF_VIOLET : NOCSIF_BONE, 0);
        ago_text(m.us, ago, sizeof ago);
        if (m.state == NOCSIF_MT_RECEIVED) {
            char h[24];
            snprintf(h, sizeof h, m.hops ? TR("%u hop%s") : TR("direct"), m.hops, m.hops == 1 ? "" : "s");
            snprintf(t, sizeof t, TR("%s " NOCSIF_DOT " %s " NOCSIF_DOT " %d dBm " NOCSIF_DOT " %s"), m.who, ago, m.rssi, h);
        } else snprintf(t, sizeof t, TR("me " NOCSIF_DOT " %s " NOCSIF_DOT " %s"), ago, TR(nocsif_mt_state_str(m.state)));
        nocsif_app_label_set(o->meta, t);
        nocsif_app_live_row_bars(o, (int8_t)(m.state == NOCSIF_MT_RECEIVED ? m.rssi : -128));
    }
}
static void list_tick(lv_timer_t *t) { (void)t; list_refresh(); }

static void apply_text(const char *v)
{
    if (!v[0]) return;
    if (!nocsif_mt_send(v, s_to, esp_timer_get_time())) nocsif_app_toast(TR("Not sent: too many are waiting"));
}
static void write_to(int chan)
{
    if (!M->on) { nocsif_app_toast(TR("Turn on Background receive first")); return; }
    if (!setup()) { nocsif_app_toast(TR("The radio is not ready yet")); return; }
    s_to = chan;
    nocsif_app_edit_text(TR("Write"), chan ? TR("to everybody on your private channel") : TR("public: anybody can read it, and it may travel across the city"),
                         "", NOCSIF_MT_TEXT_MAX, NOCSIF_APP_KB_TEXT, TR("Send"), apply_text);
}
static void ls_on_cb(lv_event_t *e)   { (void)e; nocsif_mesh_set(!M->on); list_refresh(); }
static void ls_pub_cb(lv_event_t *e)  { (void)e; write_to(0); }
static void ls_priv_cb(lv_event_t *e) { (void)e; write_to(1); }
static void ls_set_cb(lv_event_t *e)
{
    (void)e;
    lv_obj_t *r = nocsif_app_open(&k_app_set, NULL);
    if (r) nocsif_nav_push(r);
}
static void ls_row_cb(lv_event_t *e)
{
    if (!L) return;
    const uint32_t q = L->seq[(int)(intptr_t)lv_event_get_user_data(e)];
    L->open = L->open == q ? 0 : q;
    list_refresh();
}

static lv_obj_t *list_enter(void *arg)
{
    (void)arg;
    if (!model()) return NULL;
    if (!M->loaded) load();
    (void)setup();
    lv_obj_t *content, *scr = page(TR("Meshtastic"), TR("sx1262 " NOCSIF_DOT " text messages"), &content);
    if (!scr) return NULL;
    L->scr = scr;
    L->status = text_line(content, " ", &nocsif_mono_13, NOCSIF_STEEL, 0);
    lv_obj_set_style_pad_bottom(L->status, 6, 0);
    nocsif_app_action_row(content, TR("Background receive"), NOCSIF_GOLD, "", &L->on, ls_on_cb, NULL);
    L->pub = lv_obj_get_parent(nocsif_app_lora_pill(content, TR("Write to everybody"), ls_pub_cb));
    L->priv_lbl = nocsif_app_lora_pill(content, TR("Write to private"), ls_priv_cb);
    L->priv = lv_obj_get_parent(L->priv_lbl);
    L->none = text_line(content, TR("No messages yet."), &nocsif_mono_13, NOCSIF_BONE, 12);
    for (int i = 0; i < ROWS; i++) {
        nocsif_app_live_row(content, &L->row[i]);
        lv_obj_add_flag(L->row[i].row, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_style(L->row[i].row, &nocsif_style_row_press, LV_STATE_PRESSED);
        lv_obj_add_event_cb(L->row[i].row, ls_row_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);
    }
    nocsif_app_action_row(content, TR("Settings"), NOCSIF_VIOLET, "", NULL, ls_set_cb, NULL);
    text_line(content,
        TR("Works with real Meshtastic devices. It only listens until you write something, and never passes on what others send. The first "
        "text also tells your watch's name. Messages are gone after a restart. Other LoRa screens pause it; Signal Alerts turns it off."),
        &nocsif_mono_11, NOCSIF_ASH, 10);
    list_refresh();
    lv_obj_add_event_cb(scr, timer_gone_cb, LV_EVENT_DELETE, lv_timer_create(list_tick, 500, NULL));
    return scr;
}
const nocsif_app_desc_t nocsif_app_lora_mesh = {
    .id = "lora.mesh", .title = "Meshtastic", .icon = NOCSIF_ICON_MSG, .enter = list_enter, .state_size = sizeof(list_t), .state = (void **)&L,
};
