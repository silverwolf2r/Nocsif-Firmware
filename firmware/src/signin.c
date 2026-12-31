/*
 * NocSif — Wi-Fi sign-in pages (captive portals), client side. See signin.h.
 *
 * Moved out of gateway.c (the Travel Router's uplink portal engine) so normal mode gets it too, and grown:
 * every join is checked, redirects are followed by hand (cookies kept across hops), stub pages that only
 * forward to the real portal are followed, the best form on the page is picked (portal_form.c), multi-step
 * terms pages are walked, and an expired session is noticed by a periodic re-check.
 *
 * Flow (one transient PSRAM-stacked task per run, never two at once):
 *   link up -> settle 1.5 s -> detect: probe generate_204 (or the bench override)
 *        204 -> ONLINE
 *        3xx -> portal = Location        200 -> the probe body IS the portal page
 *        no answer -> captive.apple.com/hotspot-detect (not with the override) -> http://<router>/
 *   portal -> fetch the page (<= 5 hops) -> pick a form
 *        terms form and policy allows (or the owner tapped Sign in) -> submit -> re-probe -> SIGNED,
 *        or walk the next page (<= 4 steps)
 *        typed-info form -> NEEDS_INPUT (never auto-submitted); the owner fills it in on the watch
 *        (nocsif_signin_fill) -> one submit with their values, wiped after the run
 *        script-only / robot check / social account / none -> FAILED
 *   re-check every 15 min while a portal is (or was) in the way of this link: sessions expire.
 *
 * Every published result is tagged with the link generation it was computed for; a link drop or re-join
 * in the middle of a run makes the run stop without publishing.
 */
#include "signin.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "freertos/idf_additions.h"   /* xTaskCreateWithCaps / vTaskDeleteWithCaps — PSRAM stack */
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_http_client.h"
#include "i18n.h"
#if defined(CONFIG_MBEDTLS_CERTIFICATE_BUNDLE)
#  include "esp_crt_bundle.h"         /* HTTPS sign-in pages                                       */
#endif

#include "portal_form.h"
#include "wifi.h"                     /* connected / SSID / router / time re-sync                 */
#include "weather.h"                  /* fetch the forecast once the internet opens up            */
#include "settings.h"                 /* flash-safe NVS (any stack)                               */
#include "trmode.h"                   /* Travel Router mode always checks                         */
#include "ltemode.h"        /* nocsif_radios_off(): safe mode, or LTE Mode has the radio */
#include "reliability.h"              /* safe mode: stay out of the way                           */

static const char *TAG = "signin";

/* ---- tunables ------------------------------------------------------------------------------ */
#define SI_PROBE_URL      "http://connectivitycheck.gstatic.com/generate_204"
#define SI_PROBE2_URL     "http://captive.apple.com/hotspot-detect.html"
#define SI_UA             "Mozilla/5.0 (Linux; Android 14; NocSif) AppleWebKit/537.36 (KHTML, like Gecko) Mobile Safari/537.36"
#define SI_PAGE_CAP       (32 * 1024)       /* sign-in page we buffer (PSRAM)                       */
#define SI_SMALL_CAP      1024              /* confirm-probe body (PSRAM)                           */
#define SI_BODY_MAX       1536              /* form body we build                                   */
#define SI_JAR_MAX        768               /* cookies for this sign-in                             */
#define SI_DETAIL_MAX     64
#define SI_NEEDS_MAX      96
#define SI_HOST_MAX       96
#define SI_PROBE_MAX      160
#define SI_SSID_MAX       33
#define SI_STACK          12288             /* PSRAM: TLS handshake + the parser's locals           */
#define SI_PRIO           4
#define SI_TIMEOUT_MS     6000
#define SI_PROBE_TMO_MS   5000
#define SI_MAX_HOPS       5
#define SI_MAX_STEPS      4
#define SI_MAX_STUBS      3
#define SI_SETTLE_US      (1500 * 1000LL)          /* after got-IP: DHCP/DNS settle            */
#define SI_SOON_US        (2000 * 1000LL)
#define SI_RECHECK_US     (15LL * 60 * 1000000LL)  /* portal sessions expire                   */

#define K_CHECK   "si_check"
#define K_AUTO    "si_auto"

/* run flags */
#define SI_F_ACCEPT   0x01u   /* the owner asked to accept now                                   */
#define SI_F_MANUAL   0x02u   /* owner-started: show CHECKING, no alert                          */
#define SI_F_QUIET    0x04u   /* re-check: keep the last state on screen until there's a result   */
#define SI_F_FILL     0x08u   /* submit the owner's typed values (nocsif_signin_fill)             */
#define SI_F_QUEUED   0x80u

/* ---- published state (RAM; tiny statics, strings in PSRAM) --------------------------------- *
 * The getters hand out plain pointers (the UI and the bridge copy them into labels / JSON), so the text is
 * never rewritten in place: a writer fills the NEXT slot of a small ring and then flips it live. A reader
 * that grabbed the previous slot keeps a stable copy for SI_TXT_SLOTS - 1 more publishes (each one sits
 * behind network I/O), so a label copy can't see half of an old string and half of a new one. */
#define SI_TXT_SLOTS 4
typedef struct {
    char ssid[SI_SSID_MAX];
    char url[PF_URL_MAX];
    char host[SI_HOST_MAX];
    char detail[SI_DETAIL_MAX];
    char needs[SI_NEEDS_MAX];
} si_text_t;

typedef struct {
    si_text_t t[SI_TXT_SLOTS];
    char probe[SI_PROBE_MAX];
} si_pub_t;

/* Task-only scratch (one run at a time). */
typedef struct {
    char  jar[SI_JAR_MAX];
    char  body[SI_BODY_MAX];
    char  cur[PF_URL_MAX];      /* page we are on                                              */
    char  hop[PF_URL_MAX];      /* follow(): request URL                                       */
    char  tmp[PF_URL_MAX];
    char  loc[PF_URL_MAX];      /* Location of the last response                               */
    char  ctype[64];
    int   status;
    char *page; int page_len;   /* [SI_PAGE_CAP]                                               */
    char *small;                /* [SI_SMALL_CAP]                                              */
    pf_page_t *pg;
    nocsif_signin_fill_t fill;  /* the owner's values for this run (wiped when it ends)        */
} si_work_t;

static si_pub_t  *s_p;          /* PSRAM, init                                                 */
static si_work_t *s_w;          /* PSRAM, first run                                            */
static nocsif_signin_form_t *s_form;   /* PSRAM, init: the published fill-in form (n = 0: none)  */
static nocsif_signin_fill_t *s_fill;   /* PSRAM, init: values handed over, waiting for the run    */
static volatile bool         s_fill_ready;
static volatile bool         s_fill_running;   /* a run is sending the owner's values now          */
static bool                  s_redact;     /* typed details went out this run: log no URL query */
static uint32_t              s_form_seq, s_form_sig;
static const char s_empty[] = "";

static volatile nocsif_signin_state_t s_state;
static volatile uint32_t s_gen, s_link_gen, s_evt_gen;
static volatile uint8_t  s_evt_kind;
static volatile bool     s_check = true, s_auto = true;
static volatile uint8_t  s_ti;            /* live text slot                                             */
static SemaphoreHandle_t s_tlock;         /* writers: the wifi worker (link hooks) + the sign-in task   */
static volatile bool     s_can_accept;    /* the last page had a terms form the watch can submit        */
static volatile int8_t   s_net_here = -1; /* this link's per-network switch, RAM copy (-1 = not read yet):
                                           * status readers (bridge, polled) must never touch NVS        */
static bool              s_portal_seen;   /* this link had a sign-in page (re-check + online-edge work) */
static bool              s_evt_sent;      /* one "needs sign-in" alert per link                         */
static bool              s_inited;
static uint32_t          s_recheck_s;     /* bench: RAM-only re-check period (0 = SI_RECHECK_US)        */

static portMUX_TYPE  s_mux = portMUX_INITIALIZER_UNLOCKED;
static bool          s_busy;
static uint8_t       s_pending;
static esp_timer_handle_t s_t_settle, s_t_soon, s_t_recheck;

/* ---- helpers --------------------------------------------------------------------------------- */
static void scpy(char *d, size_t n, const char *s) { snprintf(d, n, "%s", s ? s : ""); }

static bool live(uint32_t gen) { return gen == s_link_gen && nocsif_wifi_connected(); }

static const si_text_t *txt(void) { return &s_p->t[s_ti]; }

/* Writers: lock, get the next slot pre-filled with the live text, edit it, then txt_flip(). */
static si_text_t *txt_begin(void)
{
    xSemaphoreTake(s_tlock, portMAX_DELAY);
    si_text_t *e = &s_p->t[(s_ti + 1) % SI_TXT_SLOTS];
    memcpy(e, &s_p->t[s_ti], sizeof *e);
    return e;
}

/* Make the edited slot live, then the state (st < 0 = keep), then bump the gen pollers watch. */
static void txt_flip(int st)
{
    __sync_synchronize();
    s_ti = (uint8_t)((s_ti + 1) % SI_TXT_SLOTS);
    if (st >= 0) s_state = (nocsif_signin_state_t)st;
    s_gen++;
    xSemaphoreGive(s_tlock);
}

/* Publish a state for link `gen` (dropped if the link changed since the run began). */
static void pub(uint32_t gen, nocsif_signin_state_t st, const char *detail)
{
    if (!s_p) return;
    si_text_t *e = txt_begin();
    if (gen != s_link_gen) { xSemaphoreGive(s_tlock); return; }
    if (detail) scpy(e->detail, sizeof e->detail, detail);
    if (st == NOCSIF_SI_ONLINE || st == NOCSIF_SI_SIGNED || st == NOCSIF_SI_FAILED || st == NOCSIF_SI_OFFLINE ||
        st == NOCSIF_SI_NONE)
        s_form->n = 0;   /* the page no longer asks for details: retire the form (fills for it are refused) */
    txt_flip((int)st);
}

static void raise_evt(uint32_t gen, nocsif_signin_evt_t k)
{
    if (gen != s_link_gen) return;
    s_evt_kind = (uint8_t)k;
    s_evt_gen++;
}

static uint32_t fnv1a(const char *s)
{
    uint32_t h = 2166136261u;
    for (; s && *s; s++) { h ^= (uint8_t)*s; h *= 16777619u; }
    return h;
}

static void net_key(const char *ssid, char out[16]) { snprintf(out, 16, "si_%08lx", (unsigned long)fnv1a(ssid)); }

static int64_t recheck_us(void) { return s_recheck_s ? (int64_t)s_recheck_s * 1000000LL : SI_RECHECK_US; }

static void timer_once(esp_timer_handle_t t, int64_t us)
{
    if (!t) return;
    esp_timer_stop(t);
    esp_timer_start_once(t, (uint64_t)us);
}

/* ---- HTTP (manual redirects, cookie jar) ------------------------------------------------------ */
typedef struct { si_work_t *w; bool collect; } si_ctx_t;

static esp_err_t si_evt(esp_http_client_event_t *e)
{
    si_ctx_t *c = (si_ctx_t *)e->user_data;
    if (!c || e->event_id != HTTP_EVENT_ON_HEADER || !e->header_key || !e->header_value) return ESP_OK;
    if (!strcasecmp(e->header_key, "Location"))          scpy(c->w->loc, sizeof c->w->loc, e->header_value);
    else if (!strcasecmp(e->header_key, "Content-Type")) scpy(c->w->ctype, sizeof c->w->ctype, e->header_value);
    else if (c->collect && !strcasecmp(e->header_key, "Set-Cookie")) pf_jar_add(c->w->jar, sizeof c->w->jar, e->header_value);
    return ESP_OK;
}

/* One request, no redirect following. Body (if buf) is read into buf. Returns the HTTP status, or -1. */
static int si_http(const char *url, bool post, const char *body, const char *referer, bool cookies,
                   char *buf, int cap, int *len, int timeout_ms)
{
    si_work_t *w = s_w;
    si_ctx_t ctx = { .w = w, .collect = cookies };
    w->loc[0] = w->ctype[0] = '\0';
    if (len) *len = 0;
    if (buf && cap) buf[0] = '\0';
    esp_http_client_config_t cfg = {
        .url = url,
        .method = post ? HTTP_METHOD_POST : HTTP_METHOD_GET,
        .timeout_ms = timeout_ms,
        .disable_auto_redirect = true,
        .event_handler = si_evt,
        .user_data = &ctx,
        .buffer_size = 2048,
        .buffer_size_tx = 1024,
        .user_agent = SI_UA,
        .keep_alive_enable = false,
#if defined(CONFIG_MBEDTLS_CERTIFICATE_BUNDLE)
        .crt_bundle_attach = esp_crt_bundle_attach,
#endif
    };
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c) return -1;
    esp_http_client_set_header(c, "Accept", "text/html,application/xhtml+xml,*/*;q=0.8");
    if (cookies && w->jar[0]) esp_http_client_set_header(c, "Cookie", w->jar);
    if (referer && referer[0]) esp_http_client_set_header(c, "Referer", referer);
    int blen = (post && body) ? (int)strlen(body) : 0;
    if (post) esp_http_client_set_header(c, "Content-Type", "application/x-www-form-urlencoded");
    int status = -1;
    if (esp_http_client_open(c, blen) == ESP_OK &&
        (blen == 0 || esp_http_client_write(c, body, blen) == blen)) {
        esp_http_client_fetch_headers(c);
        status = esp_http_client_get_status_code(c);
        if (status <= 0) status = -1;
        if (status > 0 && buf && cap > 1) {
            int got = 0, n;
            while (got < cap - 1 && (n = esp_http_client_read(c, buf + got, cap - 1 - got)) > 0) got += n;
            buf[got] = '\0';
            if (len) *len = got;
        }
    }
    esp_http_client_close(c);
    esp_http_client_cleanup(c);
    return status;
}

static bool is_redirect(int st) { return st == 301 || st == 302 || st == 303 || st == 307 || st == 308; }

/* Request url and follow redirects by hand (cookies kept). The page lands in w->page; w->cur is the URL
 * that finally answered. Returns the final status, or -1. */
static int si_follow(uint32_t gen, const char *url, bool post, const char *body, const char *referer)
{
    si_work_t *w = s_w;
    scpy(w->hop, sizeof w->hop, url);
    int st = -1;
    for (int hop = 0; hop <= SI_MAX_HOPS; hop++) {
        if (!live(gen)) return -1;
        st = si_http(w->hop, post, body, referer, true, w->page, SI_PAGE_CAP, &w->page_len, SI_TIMEOUT_MS);
        /* A GET form puts the owner's typed details in the query: never log it. */
        const char *q = s_redact ? strchr(w->hop, '?') : NULL;
        ESP_LOGI(TAG, "%s %.*s%s -> %d (%d B)", post ? "POST" : "GET", q ? (int)(q - w->hop) : (int)strlen(w->hop),
                 w->hop, q ? "?(typed details)" : "", st, w->page_len);
        if (!is_redirect(st) || !w->loc[0]) break;
        pf_url_join(w->hop, w->loc, w->tmp, sizeof w->tmp);
        scpy(w->hop, sizeof w->hop, w->tmp);
        if (st != 307 && st != 308) { post = false; body = NULL; }
        referer = NULL;
    }
    scpy(w->cur, sizeof w->cur, w->hop);
    return st;
}

/* ---- detection --------------------------------------------------------------------------------- */
typedef enum { DET_ABORT, DET_ONLINE, DET_PORTAL, DET_OFFLINE } det_t;

static const char *probe_url(void) { return (s_p && s_p->probe[0]) ? s_p->probe : SI_PROBE_URL; }

/* Is the internet open? 1 yes, 0 no (something answered instead), -1 no answer. Small buffer: keeps the
 * sign-in page in w->page intact. */
static int si_confirm_once(void)
{
    si_work_t *w = s_w;
    int len = 0;
    int st = si_http(probe_url(), false, NULL, NULL, false, w->small, SI_SMALL_CAP, &len, SI_PROBE_TMO_MS);
    if (st == 204) return 1;
    if (st < 0 && !s_p->probe[0]) {
        st = si_http(SI_PROBE2_URL, false, NULL, NULL, false, w->small, SI_SMALL_CAP, &len, SI_PROBE_TMO_MS);
        if (st == 200 && strstr(w->small, "Success")) return 1;
    }
    return st < 0 ? -1 : 0;
}

static bool si_confirm(uint32_t gen, size_t tries)
{
    static const int waits_ms[] = { 800, 2500 };
    if (tries > sizeof waits_ms / sizeof waits_ms[0]) tries = sizeof waits_ms / sizeof waits_ms[0];
    for (size_t i = 0; i < tries; i++) {
        vTaskDelay(pdMS_TO_TICKS(waits_ms[i]));
        if (!live(gen)) return false;
        if (si_confirm_once() == 1) return true;
    }
    return false;
}

/* Does this page look like a sign-in page? Used only for the router-root fallback, where the page is most
 * often a home router's own admin login (internet simply down): it needs a real form the watch could act
 * on (terms or typed-info) and no password field anywhere. Accept-ish link text alone does not count — a
 * router status page has "Connect" buttons too. */
static bool looks_like_portal(const pf_page_t *pg)
{
    for (int i = 0; i < pg->nforms; i++)
        for (int j = 0; j < pg->forms[i].nfields; j++)
            if (pg->forms[i].f[j].type == PF_T_PASSWORD) return false;
    int fi, si;
    pf_verdict_t v = pf_pick(pg, &fi, &si);
    return v == PF_V_ACCEPT || v == PF_V_INPUT;
}

/* Find out whether the internet is open. On DET_PORTAL, w->cur = the portal URL and *have_page says the
 * page itself is already in w->page. */
static det_t si_detect(uint32_t gen, bool *have_page)
{
    si_work_t *w = s_w;
    *have_page = false;
    const char *pu = probe_url();
    int st = si_http(pu, false, NULL, NULL, false, w->page, SI_PAGE_CAP, &w->page_len, SI_PROBE_TMO_MS);
    ESP_LOGI(TAG, "probe %s -> %d (%d B)%s%s", pu, st, w->page_len, w->loc[0] ? " loc=" : "", w->loc);
    if (!live(gen)) return DET_ABORT;
    if (st == 204) return DET_ONLINE;
    if (is_redirect(st) && w->loc[0]) { pf_url_join(pu, w->loc, w->cur, sizeof w->cur); return DET_PORTAL; }
    if (st > 0) { scpy(w->cur, sizeof w->cur, pu); *have_page = w->page_len > 0; return DET_PORTAL; }

    if (!s_p->probe[0]) {
        st = si_http(SI_PROBE2_URL, false, NULL, NULL, false, w->page, SI_PAGE_CAP, &w->page_len, SI_PROBE_TMO_MS);
        ESP_LOGI(TAG, "probe %s -> %d", SI_PROBE2_URL, st);
        if (!live(gen)) return DET_ABORT;
        if (st == 200 && strstr(w->page, "Success")) return DET_ONLINE;
        if (is_redirect(st) && w->loc[0]) { pf_url_join(SI_PROBE2_URL, w->loc, w->cur, sizeof w->cur); return DET_PORTAL; }
        if (st > 0) { scpy(w->cur, sizeof w->cur, SI_PROBE2_URL); *have_page = w->page_len > 0; return DET_PORTAL; }
    }

    /* Nothing answered the probes: a portal that drops everything until signed in may still serve its page
     * from the router itself. */
    const char *gw = nocsif_wifi_gateway_str();
    if (!gw || !gw[0] || !strcmp(gw, "0.0.0.0") || !strcmp(gw, "-")) return DET_OFFLINE;
    char root[40];
    snprintf(root, sizeof root, "http://%s/", gw);
    st = si_follow(gen, root, false, NULL, NULL);
    if (!live(gen)) return DET_ABORT;
    /* A router's root is often just a stub (meta refresh / script) to its admin login: walk the stubs and
     * judge the page they end on, never the stub itself. */
    for (int stubs = 0; st == 200 && w->page_len > 0; stubs++) {
        pf_parse(w->page, (size_t)w->page_len, w->pg);
        if (looks_like_portal(w->pg)) { *have_page = true; return DET_PORTAL; }
        if (stubs >= SI_MAX_STUBS || !pf_find_redirect(w->page, (size_t)w->page_len, w->loc, sizeof w->loc)) break;
        pf_url_join(w->cur, w->loc, w->tmp, sizeof w->tmp);
        ESP_LOGI(TAG, "router stub -> %s", w->tmp);
        st = si_follow(gen, w->tmp, false, NULL, NULL);   /* copies the URL first */
        if (!live(gen)) return DET_ABORT;
    }
    return DET_OFFLINE;
}

/* ---- sign-in ----------------------------------------------------------------------------------- */
typedef enum {
    SR_ABORT, SR_SIGNED, SR_INPUT, SR_NOSUBMIT, SR_SCRIPT, SR_NOFORM, SR_FETCH, SR_STILL,
    SR_REFUSED,     /* the owner's details went in and the page asked again                         */
    SR_CHANGED,     /* the form the owner filled in isn't on the page any more                      */
    SR_CAPTCHA,     /* a robot check: not on a watch                                                */
    SR_SOCIAL,      /* sign in with a social account: not on a watch                                */
} sr_t;

/* NEEDS_INPUT summary: the labels of the fields the owner has to type. */
static void make_needs(const pf_form_t *f, char *out, size_t outsz)
{
    out[0] = '\0';
    for (int i = 0; i < f->nfields; i++) {
        const pf_field_t *x = &f->f[i];
        bool typed = x->type == PF_T_TEXT || x->type == PF_T_PASSWORD || x->type == PF_T_EMAIL ||
                     x->type == PF_T_TEL || x->type == PF_T_NUMBER || x->type == PF_T_TEXTAREA;
        if (!typed || (x->value[0] && !x->sensitive)) continue;
        size_t n = strlen(out);
        snprintf(out + n, outsz - n, "%s%s", n ? ", " : "", x->label[0] ? x->label : "a field");
    }
}

/* ---- fill in on the watch ------------------------------------------------------------------------ */
static int fill_kind(uint8_t t)
{
    switch (t) {
    case PF_T_TEXT: case PF_T_TEXTAREA: return NOCSIF_SI_F_TEXT;
    case PF_T_EMAIL:                    return NOCSIF_SI_F_EMAIL;
    case PF_T_TEL: case PF_T_NUMBER:    return NOCSIF_SI_F_NUMBER;
    case PF_T_PASSWORD:                 return NOCSIF_SI_F_SECRET;
    case PF_T_CHECKBOX:                 return NOCSIF_SI_F_CHECK;
    case PF_T_RADIO: case PF_T_SELECT:  return NOCSIF_SI_F_CHOICE;
    default:                            return -1;   /* hidden / buttons: the engine sends those itself */
    }
}

/* A field name as a person would read it: "guest_last" -> "Guest last". */
static void pretty_name(const char *name, char *out, size_t n)
{
    size_t o = 0;
    bool sp = false;
    for (const char *p = name; *p && o + 2 < n; p++) {
        char c = *p;
        if (c == '_' || c == '-' || c == '.' || c == '[' || c == ']' || c == ' ') { sp = o > 0; continue; }
        if (sp) out[o++] = ' ';
        sp = false;
        if (o == 0 && c >= 'a' && c <= 'z') c = (char)(c - 32);
        out[o++] = c;
    }
    out[o] = '\0';
}

static void add_opt(nocsif_signin_field_t *o, const char *val, const char *txt_)
{
    if (o->nopts >= NOCSIF_SI_OPTS_MAX) return;
    scpy(o->opt_val[o->nopts], sizeof o->opt_val[0], val);
    scpy(o->opt_txt[o->nopts], sizeof o->opt_txt[0], txt_ && txt_[0] ? txt_ : val);
    o->nopts++;
}

/* Publish the fields of form `fi` a person fills in (the sign-in task only; readers copy under the lock). */
static void form_publish(uint32_t gen, const pf_page_t *pg, int fi)
{
    const pf_form_t *f = &pg->forms[fi];
    xSemaphoreTake(s_tlock, portMAX_DELAY);
    if (gen != s_link_gen) { xSemaphoreGive(s_tlock); return; }
    nocsif_signin_form_t *o = s_form;
    const uint32_t old_id = o->n > 0 ? o->id : 0;
    memset(o, 0, sizeof *o);
    scpy(o->host, sizeof o->host, txt()->host);
    for (int j = 0; j < f->nfields && o->n < NOCSIF_SI_FORM_MAX; j++) {
        const pf_field_t *x = &f->f[j];
        int k = fill_kind(x->type);
        if (k < 0 || !x->name[0]) continue;
        if (x->type == PF_T_RADIO) {                       /* one row per group, its buttons as choices */
            bool seen = false;
            for (int i = 0; i < j && !seen; i++) seen = f->f[i].type == PF_T_RADIO && !strcmp(f->f[i].name, x->name);
            if (seen) continue;
        }
        nocsif_signin_field_t *d = &o->f[o->n++];
        d->kind = (uint8_t)k;
        d->required = x->required;
        scpy(d->name, sizeof d->name, x->name);
        if (x->type == PF_T_RADIO || !x->label[0] || !strcmp(x->label, x->name))
            pretty_name(x->name, d->label, sizeof d->label);   /* a radio's own label names one choice */
        else
            scpy(d->label, sizeof d->label, x->label);
        if (k == NOCSIF_SI_F_CHECK) {
            d->checked = pf_auto_checked(x);               /* terms ticked, marketing not            */
            scpy(d->value, sizeof d->value, x->value);    /* tells same-name boxes apart            */
        } else if (x->type == PF_T_RADIO) {
            int def = -1;
            for (int i = j; i < f->nfields; i++) {
                const pf_field_t *r = &f->f[i];
                if (r->type != PF_T_RADIO || strcmp(r->name, x->name)) continue;
                add_opt(d, r->value[0] ? r->value : "on", r->label);
                if (r->checked && def < 0) def = d->nopts - 1;
            }
            if (d->nopts) scpy(d->value, sizeof d->value, d->opt_val[def < 0 ? 0 : def]);
        } else if (x->type == PF_T_SELECT) {
            for (int i = 0; i < pg->nopts; i++)
                if (pg->opts[i].form == fi && pg->opts[i].field == j) add_opt(d, pg->opts[i].value, pg->opts[i].text);
            scpy(d->value, sizeof d->value, x->value);
        } else if (!x->sensitive || x->type != PF_T_PASSWORD) {
            scpy(d->value, sizeof d->value, x->value);    /* a page's own default text              */
        }
    }
    /* Same fields as the form already up (a re-check fetched the page again): keep its id, so values the
     * owner is typing right now still go through. */
    uint32_t sig = 2166136261u;
    for (int k = 0; k < o->n; k++) { sig = sig * 31u + fnv1a(o->f[k].name) + o->f[k].kind; if (o->f[k].kind == NOCSIF_SI_F_CHECK) sig += fnv1a(o->f[k].value); }
    o->id = (old_id && sig == s_form_sig) ? old_id : ++s_form_seq;
    s_form_sig = sig;
    xSemaphoreGive(s_tlock);
}

/* Put the owner's values (w->fill, typed for the published form) onto form `fi` of the page just fetched.
 * False if a field the owner filled in is missing (the page changed). */
static bool fill_map(const pf_page_t *pg, int fi, pf_fill_t *out)
{
    const si_work_t *w = s_w;
    const pf_form_t *f = &pg->forms[fi];
    const nocsif_signin_form_t *o = s_form;   /* written only by this task */
    pf_fill_init(out);
    for (int k = 0; k < o->n; k++) {
        const nocsif_signin_field_t *d = &o->f[k];
        bool found = false;
        for (int j = 0; j < f->nfields; j++) {
            const pf_field_t *x = &f->f[j];
            if (strcmp(x->name, d->name) || fill_kind(x->type) != d->kind) continue;
            if (x->type == PF_T_RADIO) {
                out->checked[j] = strcmp(x->value[0] ? x->value : "on", w->fill.val[k]) ? 0 : 1;
                found = true;
            } else if (x->type == PF_T_CHECKBOX) {
                if (strcmp(x->value, d->value)) continue;
                out->checked[j] = w->fill.on[k] ? 1 : 0;
                found = true;
                break;
            } else {
                out->value[j] = w->fill.val[k];
                found = true;
                break;
            }
        }
        if (!found) return false;
    }
    return true;
}

/* Submit form `fi` (body already in w->body). typed = it carries the owner's details: never logged. */
static int si_submit(uint32_t gen, int fi, int sx, bool typed)
{
    si_work_t *w = s_w;
    const pf_form_t *f = &w->pg->forms[fi];
    char *action = w->tmp;
    pf_url_join(w->cur, f->action, action, PF_URL_MAX);
    if (!f->post) {   /* GET form: the body replaces the action's query */
        char *q = strchr(action, '?'); if (q) *q = '\0';
        char *h = strchr(action, '#'); if (h) *h = '\0';
        size_t n = strlen(action);
        snprintf(action + n, PF_URL_MAX - n, "%s%s", w->body[0] ? "?" : "", w->body);
    }
    char ref[PF_URL_MAX];                         /* referer = the page the form was on */
    scpy(ref, sizeof ref, w->cur);
    if (typed)
        ESP_LOGI(TAG, "submit form %d/%d %s with typed details (%u B, not logged)", fi, sx,
                 f->post ? "POST" : "GET", (unsigned)strlen(w->body));
    else
        ESP_LOGI(TAG, "submit form %d/%d %s %s body=%.160s", fi, sx, f->post ? "POST" : "GET", action,
                 f->post ? w->body : "-");
    if (typed) s_redact = true;   /* for the rest of the run: a GET form leaves the details in w->cur */
    return si_follow(gen, action, f->post, f->post ? w->body : NULL, ref);   /* copies action first */
}

static sr_t si_signin(uint32_t gen, bool submit, bool have_page, bool fill)
{
    si_work_t *w = s_w;
    int stubs = 0, submits = 0;
    bool filled = false, captcha = false;
    for (int step = 0; step < SI_MAX_STEPS + SI_MAX_STUBS; step++) {
        if (!live(gen)) return SR_ABORT;
        if (!have_page) {
            scpy(w->tmp, sizeof w->tmp, w->cur);
            int st = si_follow(gen, w->tmp, false, NULL, NULL);
            if (!live(gen)) return SR_ABORT;
            if (st < 0) return submits ? SR_STILL : SR_FETCH;
        }
        have_page = false;
        pf_parse(w->page, (size_t)w->page_len, w->pg);
        captcha = captcha || w->pg->captcha;
        int fi = -1, sx = -1;
        pf_verdict_t v = pf_pick(w->pg, &fi, &sx);
        if (v == PF_V_NONE) {
            if (stubs < SI_MAX_STUBS && pf_find_redirect(w->page, (size_t)w->page_len, w->loc, sizeof w->loc)) {
                stubs++;
                pf_url_join(w->cur, w->loc, w->tmp, sizeof w->tmp);
                scpy(w->cur, sizeof w->cur, w->tmp);
                if (!s_redact) ESP_LOGI(TAG, "stub page -> %s", w->cur);
                continue;
            }
            if (submits && !filled) return captcha ? SR_CAPTCHA : SR_STILL;
            if (filled) return SR_STILL;
            if (w->pg->social && !w->pg->nforms) return SR_SOCIAL;
            if (w->pg->captcha) return SR_CAPTCHA;
            return (w->pg->js_api || w->pg->js_form_submit || w->pg->has_accept_text) ? SR_SCRIPT : SR_NOFORM;
        }
        bool typed = false;
        if (v == PF_V_INPUT) {
            if (w->pg->captcha) return SR_CAPTCHA;   /* the owner would type it all for nothing */
            if (!fill || filled) {
                char nb[SI_NEEDS_MAX];
                make_needs(&w->pg->forms[fi], nb, sizeof nb);
                form_publish(gen, w->pg, fi);
                si_text_t *e = txt_begin();
                if (gen == s_link_gen) scpy(e->needs, sizeof e->needs, nb);
                txt_flip(-1);
                return filled ? SR_REFUSED : SR_INPUT;
            }
            /* The owner's details, for the form they were typed into. */
            pf_fill_t pfv;
            if (!fill_map(w->pg, fi, &pfv)) {
                form_publish(gen, w->pg, fi);
                return SR_CHANGED;
            }
            pf_build_body(w->pg, fi, sx, &pfv, true, w->body, sizeof w->body);
            filled = typed = true;
            pub(gen, NOCSIF_SI_SIGNING, TRN("sending your details"));
        } else {
            s_can_accept = true;
            if (!submit) return SR_NOSUBMIT;
            if (submits >= SI_MAX_STEPS) return SR_STILL;
            pf_build_body(w->pg, fi, sx, NULL, true, w->body, sizeof w->body);
            pub(gen, NOCSIF_SI_SIGNING, TRN("accepting the terms"));
        }

        int st = si_submit(gen, fi, sx, typed);
        submits++;
        if (!live(gen)) return SR_ABORT;
        have_page = (st == 200 && w->page_len > 0);   /* walk the next page of a multi-step sign-in */
        /* The answer carries another terms form: a multi-step sign-in. One quick check (some portals open
         * up AND show a "continue" form), then straight on to the next step instead of the full wait. */
        bool next_step = false;
        if (have_page && submits < SI_MAX_STEPS) {
            int nfi, nsx;
            pf_parse(w->page, (size_t)w->page_len, w->pg);
            next_step = pf_pick(w->pg, &nfi, &nsx) != PF_V_NONE;   /* another form: terms or details */
        }
        if (si_confirm(gen, next_step ? 1 : 2)) return SR_SIGNED;
        if (!live(gen)) return SR_ABORT;
    }
    return submits ? SR_STILL : SR_NOFORM;
}

/* ---- the run ----------------------------------------------------------------------------------- */
static bool si_alloc(void)
{
    if (s_w) return true;
    si_work_t *w = heap_caps_calloc(1, sizeof *w, MALLOC_CAP_SPIRAM);
    if (!w) return false;
    w->page  = heap_caps_malloc(SI_PAGE_CAP, MALLOC_CAP_SPIRAM);
    w->small = heap_caps_malloc(SI_SMALL_CAP, MALLOC_CAP_SPIRAM);
    w->pg    = heap_caps_calloc(1, sizeof *w->pg, MALLOC_CAP_SPIRAM);
    if (!w->page || !w->small || !w->pg) {
        heap_caps_free(w->page); heap_caps_free(w->small); heap_caps_free(w->pg); heap_caps_free(w);
        return false;
    }
    s_w = w;
    return true;
}

/* The internet just opened after a sign-in page: things that failed while it was closed try again. */
static void online_edge(void)
{
    nocsif_wifi_request_time_resync();
    nocsif_weather_request_refresh(false);
}

static void si_run_once(uint32_t flags, bool fill)
{
    const uint32_t gen = s_link_gen;
    const bool manual = (flags & (SI_F_MANUAL | SI_F_ACCEPT)) != 0;
    if (!nocsif_wifi_connected()) { pub(gen, NOCSIF_SI_NONE, TRN("not connected")); return; }
    if (!si_alloc()) { pub(gen, NOCSIF_SI_FAILED, TRN("out of memory")); return; }
    const nocsif_signin_state_t before = s_state;
    const bool quiet = (flags & SI_F_QUIET) && before != NOCSIF_SI_NONE && before != NOCSIF_SI_CHECKING;
    if (!quiet) pub(gen, NOCSIF_SI_CHECKING, TRN("checking the internet"));
    s_w->jar[0] = '\0';

    bool have_page = false;
    det_t d = si_detect(gen, &have_page);
    if (d == DET_ABORT) return;
    if (d == DET_ONLINE) {
        const bool was_blocked = s_portal_seen && before != NOCSIF_SI_ONLINE && before != NOCSIF_SI_SIGNED;
        pub(gen, before == NOCSIF_SI_SIGNED ? NOCSIF_SI_SIGNED : NOCSIF_SI_ONLINE,
            before == NOCSIF_SI_SIGNED ? "terms accepted - online" : "online");
        if (was_blocked) online_edge();
        if (s_portal_seen) timer_once(s_t_recheck, recheck_us());
        return;
    }
    if (d == DET_OFFLINE) {
        pub(gen, NOCSIF_SI_OFFLINE, TRN("connected, but no internet"));
        timer_once(s_t_recheck, recheck_us());
        return;
    }

    /* A sign-in page is in the way: page URL + host + state go live in one publish. */
    {
        si_text_t *e = txt_begin();
        if (gen != s_link_gen) { xSemaphoreGive(s_tlock); return; }
        s_portal_seen = true;
        s_can_accept = false;
        s_net_here = -1;
        scpy(e->url, sizeof e->url, s_w->cur);
        pf_host_of(s_w->cur, e->host, sizeof e->host);
        e->needs[0] = '\0';
        scpy(e->detail, sizeof e->detail, TRN("sign-in page found"));
        txt_flip(NOCSIF_SI_SIGNIN);
    }
    const bool net_ok = nocsif_signin_net_auto(txt()->ssid);   /* one NVS read per sign-in page, this task */
    s_net_here = net_ok ? 1 : 0;
    const bool policy = s_auto && net_ok;
    const bool submit = (flags & SI_F_ACCEPT) || policy;
    ESP_LOGI(TAG, "sign-in page at %s (auto=%d net=%d submit=%d)", s_w->cur, s_auto, net_ok, submit);

    sr_t r = si_signin(gen, submit, have_page, fill);
    bool needs_owner = true;
    switch (r) {
    case SR_ABORT:
        return;
    case SR_SIGNED:
        pub(gen, NOCSIF_SI_SIGNED, fill ? "signed in - online"
                                 : (flags & SI_F_ACCEPT) ? "terms accepted - online" : "accepted the terms automatically");
        if (!manual) raise_evt(gen, NOCSIF_SI_EVT_ACCEPTED);
        online_edge();
        needs_owner = false;
        break;
    case SR_INPUT: {
        char d2[SI_DETAIL_MAX];
        snprintf(d2, sizeof d2, "asks for %s", txt()->needs[0] ? txt()->needs : "your details");
        pub(gen, NOCSIF_SI_NEEDS_INPUT, d2);
        break;
    }
    case SR_NOSUBMIT:
        pub(gen, NOCSIF_SI_SIGNIN, !s_auto ? "terms page - tap Accept terms" : "auto-accept is off for this network");
        break;
    case SR_SCRIPT:
        pub(gen, NOCSIF_SI_FAILED, TRN("page needs a full browser (script)"));
        break;
    case SR_NOFORM:
        pub(gen, NOCSIF_SI_FAILED, TRN("no sign-in form found on the page"));
        break;
    case SR_FETCH:
        pub(gen, NOCSIF_SI_FAILED, strncasecmp(s_w->cur, "https:", 6) ? "couldn't open the sign-in page"
                                                                       : "couldn't open the secure sign-in page");
        break;
    case SR_STILL:
        pub(gen, NOCSIF_SI_FAILED, fill ? "sent, but still no internet" : "accepted, but still no internet");
        break;
    case SR_REFUSED:
        pub(gen, NOCSIF_SI_NEEDS_INPUT, TRN("the page didn't accept those details"));
        break;
    case SR_CHANGED:
        pub(gen, NOCSIF_SI_NEEDS_INPUT, TRN("the page changed - check the fields again"));
        break;
    case SR_CAPTCHA:
        pub(gen, NOCSIF_SI_FAILED, TRN("page has a robot check - finish it on a phone"));
        break;
    case SR_SOCIAL:
        pub(gen, NOCSIF_SI_FAILED, TRN("page wants a social account - use a phone"));
        break;
    }
    if (needs_owner && !manual && !s_evt_sent && gen == s_link_gen) {
        s_evt_sent = true;
        raise_evt(gen, NOCSIF_SI_EVT_NEEDED);
    }
    timer_once(s_t_recheck, recheck_us());
}

/* One run. A fill run takes the owner's values for itself; whatever happens, they (and every buffer the
 * request touched: body, URLs, the reply page) are wiped when it ends. */
static void si_run(uint32_t flags)
{
    bool fill = false;
    if (si_alloc()) {
        xSemaphoreTake(s_tlock, portMAX_DELAY);
        if ((flags & SI_F_FILL) && s_fill_ready && s_fill->form_id == s_form->id && s_form->n > 0) {
            memcpy(&s_w->fill, s_fill, sizeof s_w->fill);
            fill = true;
            s_fill_running = true;
        }
        memset(s_fill, 0, sizeof *s_fill);
        s_fill_ready = false;
        xSemaphoreGive(s_tlock);
    }
    si_run_once(flags, fill);
    s_redact = false;
    s_fill_running = false;
    if (fill && s_w) {
        si_work_t *w = s_w;
        memset(&w->fill, 0, sizeof w->fill);
        memset(w->body, 0, sizeof w->body);
        memset(w->cur, 0, sizeof w->cur);
        memset(w->hop, 0, sizeof w->hop);
        memset(w->tmp, 0, sizeof w->tmp);
        memset(w->loc, 0, sizeof w->loc);
        memset(w->page, 0, SI_PAGE_CAP);
        w->page_len = 0;
    }
}

static void si_task(void *arg)
{
    uint32_t flags = (uint32_t)(uintptr_t)arg;
    for (;;) {
        si_run(flags);
        portENTER_CRITICAL(&s_mux);
        uint8_t more = s_pending;
        s_pending = 0;
        if (!more) s_busy = false;
        portEXIT_CRITICAL(&s_mux);
        if (!more) break;
        flags = more & (uint8_t)~SI_F_QUEUED;
    }
    vTaskDeleteWithCaps(NULL);
}

static void si_kick(uint8_t flags)
{
    if (!s_inited || nocsif_radios_off()) return;
    bool spawn = false;
    portENTER_CRITICAL(&s_mux);
    if (s_busy) s_pending |= (uint8_t)(flags | SI_F_QUEUED);
    else { s_busy = true; spawn = true; }
    portEXIT_CRITICAL(&s_mux);
    if (!spawn) return;
    if (xTaskCreateWithCaps(si_task, "signin", SI_STACK, (void *)(uintptr_t)flags, SI_PRIO, NULL,
                            MALLOC_CAP_SPIRAM) != pdPASS) {
        portENTER_CRITICAL(&s_mux);
        s_busy = false;
        portEXIT_CRITICAL(&s_mux);
        ESP_LOGW(TAG, "no memory for the sign-in task");
    }
}

static void t_settle_cb(void *a)  { (void)a; si_kick(0); }
static void t_soon_cb(void *a)    { (void)a; si_kick(SI_F_QUIET); }
static void t_recheck_cb(void *a) { (void)a; if (nocsif_wifi_connected()) si_kick(SI_F_QUIET); }

/* ---- public ------------------------------------------------------------------------------------ */
void nocsif_signin_init(void)
{
    if (s_inited) return;
    s_tlock = xSemaphoreCreateMutex();
    s_p = heap_caps_calloc(1, sizeof *s_p, MALLOC_CAP_SPIRAM);
    s_form = heap_caps_calloc(1, sizeof *s_form, MALLOC_CAP_SPIRAM);
    s_fill = heap_caps_calloc(1, sizeof *s_fill, MALLOC_CAP_SPIRAM);
    if (!s_p || !s_tlock || !s_form || !s_fill) {
        ESP_LOGW(TAG, "alloc failed - sign-in checks off");
        heap_caps_free(s_p); heap_caps_free(s_form); heap_caps_free(s_fill);
        s_p = NULL; s_form = NULL; s_fill = NULL;
        return;
    }
    scpy(s_p->t[0].detail, sizeof s_p->t[0].detail, TRN("not connected"));
    s_check = nocsif_settings_get_i32(K_CHECK, 1) != 0;
    s_auto  = nocsif_settings_get_i32(K_AUTO, 1) != 0;
    const esp_timer_create_args_t a1 = { .callback = t_settle_cb,  .name = "si_settle" };
    const esp_timer_create_args_t a2 = { .callback = t_soon_cb,    .name = "si_soon" };
    const esp_timer_create_args_t a3 = { .callback = t_recheck_cb, .name = "si_recheck" };
    esp_timer_create(&a1, &s_t_settle);
    esp_timer_create(&a2, &s_t_soon);
    esp_timer_create(&a3, &s_t_recheck);
    s_inited = true;
}

void nocsif_signin_link_up(void)
{
    if (!s_inited) return;
    if (esp_timer_is_active(s_t_recheck)) esp_timer_stop(s_t_recheck);
    const bool check = s_check || nocsif_trmode_active();
    si_text_t *e = txt_begin();
    s_link_gen++;
    s_portal_seen = false;
    s_evt_sent = false;
    s_can_accept = false;
    s_net_here = -1;
    s_form->n = 0;
    memset(s_fill, 0, sizeof *s_fill);
    s_fill_ready = false;
    scpy(e->ssid, sizeof e->ssid, nocsif_wifi_saved_ssid());
    e->url[0] = e->host[0] = e->needs[0] = '\0';
    scpy(e->detail, sizeof e->detail, check ? "checking soon" : "not checked (off)");
    txt_flip(NOCSIF_SI_NONE);
    if (check && !nocsif_radios_off()) timer_once(s_t_settle, SI_SETTLE_US);
}

void nocsif_signin_link_down(void)
{
    if (!s_inited) return;
    s_link_gen++;
    if (esp_timer_is_active(s_t_settle))  esp_timer_stop(s_t_settle);
    if (esp_timer_is_active(s_t_soon))    esp_timer_stop(s_t_soon);
    if (esp_timer_is_active(s_t_recheck)) esp_timer_stop(s_t_recheck);
    si_text_t *e = txt_begin();
    s_link_gen++;
    s_portal_seen = false;
    s_can_accept = false;
    s_net_here = -1;
    s_form->n = 0;
    memset(s_fill, 0, sizeof *s_fill);
    s_fill_ready = false;
    e->url[0] = e->host[0] = e->needs[0] = '\0';
    scpy(e->detail, sizeof e->detail, TRN("not connected"));
    txt_flip(NOCSIF_SI_NONE);
}

void nocsif_signin_check(bool accept) { si_kick(SI_F_MANUAL | (accept ? SI_F_ACCEPT : 0)); }

uint32_t nocsif_signin_link_id(void) { return s_link_gen; }

void nocsif_signin_recheck_soon(void)
{
    if (!s_inited || !nocsif_wifi_connected() || esp_timer_is_active(s_t_soon)) return;
    esp_timer_start_once(s_t_soon, (uint64_t)SI_SOON_US);
}

nocsif_signin_state_t nocsif_signin_state(void) { return s_state; }

bool nocsif_signin_blocked(void)
{
    nocsif_signin_state_t st = s_state;
    return nocsif_wifi_connected() &&
           (st == NOCSIF_SI_SIGNIN || st == NOCSIF_SI_SIGNING || st == NOCSIF_SI_NEEDS_INPUT || st == NOCSIF_SI_FAILED);
}

bool nocsif_signin_online(void)
{
    nocsif_signin_state_t st = s_state;
    return st == NOCSIF_SI_ONLINE || st == NOCSIF_SI_SIGNED;
}

uint32_t nocsif_signin_gen(void) { return s_gen; }

const char *nocsif_signin_status_str(void)
{
    switch (s_state) {
    case NOCSIF_SI_CHECKING:    return "checking";
    case NOCSIF_SI_ONLINE:      return "online";
    case NOCSIF_SI_SIGNIN:      return "sign-in needed";
    case NOCSIF_SI_SIGNING:     return "signing in";
    case NOCSIF_SI_SIGNED:      return "signed in";
    case NOCSIF_SI_NEEDS_INPUT: return "needs your info";
    case NOCSIF_SI_FAILED:      return "sign-in failed";
    case NOCSIF_SI_OFFLINE:     return "no internet";
    default:                    return "not checked";
    }
}

const char *nocsif_signin_detail_str(void) { return s_p ? txt()->detail : s_empty; }
const char *nocsif_signin_url_str(void)    { return s_p ? txt()->url    : s_empty; }
const char *nocsif_signin_host_str(void)   { return s_p ? txt()->host   : s_empty; }
const char *nocsif_signin_ssid_str(void)   { return s_p ? txt()->ssid   : s_empty; }
const char *nocsif_signin_needs_str(void)  { return s_p ? txt()->needs  : s_empty; }

bool nocsif_signin_can_accept(void) { return s_can_accept && nocsif_signin_blocked(); }

bool nocsif_signin_can_fill(void)
{
    return s_form && s_form->n > 0 && s_state == NOCSIF_SI_NEEDS_INPUT && nocsif_wifi_connected();
}

uint32_t nocsif_signin_form_id(void) { return (s_form && s_form->n > 0) ? s_form->id : 0; }

bool nocsif_signin_fill_busy(void) { return s_fill_ready || s_fill_running; }

bool nocsif_signin_form(nocsif_signin_form_t *out)
{
    if (!s_inited || !out || s_state != NOCSIF_SI_NEEDS_INPUT) return false;
    if (xSemaphoreTake(s_tlock, pdMS_TO_TICKS(100)) != pdTRUE) return false;
    bool ok = s_form->n > 0;
    if (ok) memcpy(out, s_form, sizeof *out);
    xSemaphoreGive(s_tlock);
    return ok;
}

bool nocsif_signin_fill(const nocsif_signin_fill_t *vals)
{
    if (!s_inited || !vals || !nocsif_wifi_connected() || nocsif_radios_off()) return false;
    if (xSemaphoreTake(s_tlock, pdMS_TO_TICKS(100)) != pdTRUE) return false;
    /* The form is current while it's published (n > 0): a background re-check of the same page keeps it. */
    bool ok = s_form->n > 0 && vals->form_id == s_form->id && !s_fill_ready && !s_fill_running;
    if (ok) {
        memcpy(s_fill, vals, sizeof *s_fill);
        for (int k = 0; k < NOCSIF_SI_FORM_MAX; k++) s_fill->val[k][NOCSIF_SI_VAL_MAX - 1] = '\0';
        s_fill_ready = true;
    }
    xSemaphoreGive(s_tlock);
    if (ok) si_kick(SI_F_FILL | SI_F_ACCEPT | SI_F_MANUAL);
    return ok;
}

uint32_t            nocsif_signin_event_gen(void)  { return s_evt_gen; }
nocsif_signin_evt_t nocsif_signin_event_kind(void) { return (nocsif_signin_evt_t)s_evt_kind; }

void nocsif_signin_set_check(bool on) { s_check = on; nocsif_settings_set_i32(K_CHECK, on ? 1 : 0); }
bool nocsif_signin_check_on(void)     { return s_check; }
void nocsif_signin_set_auto(bool on)  { s_auto = on; nocsif_settings_set_i32(K_AUTO, on ? 1 : 0); }
bool nocsif_signin_auto_on(void)      { return s_auto; }

void nocsif_signin_set_net_auto(const char *ssid, bool on)
{
    if (!ssid || !ssid[0]) return;
    char k[16];
    net_key(ssid, k);
    nocsif_settings_set_i32(k, on ? 1 : 0);
    if (s_p && !strcmp(ssid, txt()->ssid)) s_net_here = on ? 1 : 0;
}

bool nocsif_signin_net_auto_here(void) { return s_net_here != 0; }

bool nocsif_signin_net_auto(const char *ssid)
{
    if (!ssid || !ssid[0]) return true;
    char k[16];
    net_key(ssid, k);
    return nocsif_settings_get_i32(k, 1) != 0;
}

void nocsif_signin_set_probe_override(const char *url)
{
    if (!s_p) return;
    scpy(s_p->probe, sizeof s_p->probe, url);
}

const char *nocsif_signin_probe_url(void) { return probe_url(); }

void     nocsif_signin_set_recheck_s(uint32_t s) { s_recheck_s = (s && s < 20) ? 20 : s; }
uint32_t nocsif_signin_recheck_s(void)           { return s_recheck_s ? s_recheck_s : (uint32_t)(SI_RECHECK_US / 1000000LL); }
