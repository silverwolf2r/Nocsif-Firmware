/*
 * NocSif — Wi-Fi sign-in page (captive portal) parser.
 *
 * Pure C: no ESP-IDF, no FreeRTOS, no allocation. It reads one HTML page that a venue's sign-in portal
 * served the watch and answers three questions for the sign-in engine (signin.c):
 *   1. Is this a redirect stub? (meta refresh / script `location = "..."`) -> where to go next.
 *   2. Which form signs the watch in, and can it be submitted as-is (a Terms / Continue click-through)
 *      or does it need details only the owner can type (room + last name, email, an access code)?
 *   3. The exact application/x-www-form-urlencoded body a browser would send for it.
 *
 * Because it has no platform dependencies it is unit-tested on the host against the same pages the PC
 * test portal serves (tools/portal_testbed: test_portal_form.c, built with `python -m ziglang cc`).
 *
 * SAFETY: auto mode never submits a form that asks for a credential or a personal detail. Those forms
 * get PF_V_INPUT, and only values the owner typed on the watch are ever filled in.
 *
 * Sizes: a pf_page_t is ~18 KB, so callers keep it in PSRAM (never on a task stack or in .bss).
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PF_MAX_FORMS    4
#define PF_MAX_FIELDS   16
#define PF_MAX_OPTS     24
#define PF_NAME_MAX     48
#define PF_VAL_MAX      96
#define PF_LABEL_MAX    40
#define PF_ID_MAX       32
#define PF_URL_MAX      384
#define PF_OPT_MAX      40

typedef enum {
    PF_T_TEXT = 0,
    PF_T_HIDDEN,
    PF_T_PASSWORD,
    PF_T_EMAIL,
    PF_T_TEL,
    PF_T_NUMBER,
    PF_T_CHECKBOX,
    PF_T_RADIO,
    PF_T_SELECT,
    PF_T_TEXTAREA,
    PF_T_SUBMIT,      /* <input type=submit> or a submitting <button>                     */
    PF_T_IMAGE,       /* <input type=image>: submits name.x / name.y                       */
    PF_T_BUTTON,      /* <button type=button> / <input type=button>: script-driven, never sent */
} pf_type_t;

typedef struct {
    uint8_t type;                   /* pf_type_t                                                  */
    bool    checked;                /* checkbox / radio default                                   */
    bool    required;
    bool    sensitive;              /* visible credential / personal-detail field                 */
    bool    accept;                 /* a submit control whose text reads as agree / continue      */
    bool    reject;                 /* a submit control that reads as cancel / decline / pay      */
    char    name[PF_NAME_MAX];
    char    value[PF_VAL_MAX];      /* default value (select: the selected-or-first option)       */
    char    label[PF_LABEL_MAX];    /* what a person sees: <label>, aria-label, placeholder, name */
    char    id[PF_ID_MAX];
} pf_field_t;

typedef struct {
    char       action[PF_URL_MAX];  /* raw action attribute ("" = the page's own URL)             */
    bool       post;
    int        nfields;
    pf_field_t f[PF_MAX_FIELDS];
} pf_form_t;

typedef struct {
    uint8_t form, field;            /* the <select> this option belongs to                        */
    bool    selected;
    char    value[PF_OPT_MAX];
    char    text[PF_OPT_MAX];
} pf_opt_t;

typedef struct {
    int       nforms;
    pf_form_t forms[PF_MAX_FORMS];
    int       nopts;
    pf_opt_t  opts[PF_MAX_OPTS];
    bool      js_form_submit;       /* script calls form.submit() (a link/div acts as the button)  */
    bool      js_api;               /* script signs in via fetch / XMLHttpRequest / $.post …       */
    bool      has_accept_text;      /* a link or button outside any form reads as accept/continue  */
    bool      captcha;              /* a robot check (reCAPTCHA / hCaptcha / Turnstile / "captcha") */
    bool      social;               /* "continue with Facebook / Google / Apple", OAuth links       */
} pf_page_t;

typedef enum {
    PF_V_NONE = 0,                  /* nothing the watch can submit                                 */
    PF_V_ACCEPT,                    /* a click-through: submit as-is                                */
    PF_V_INPUT,                     /* needs details typed by the owner                             */
} pf_verdict_t;

/* Parse every form on the page (up to PF_MAX_FORMS). Returns the form count. */
int pf_parse(const char *html, size_t len, pf_page_t *pg);

/* Choose the form that signs in. *form_idx / *submit_idx receive the form and its submit control
 * (submit_idx -1 = submit the form with no button value, e.g. a script-submitted form). */
pf_verdict_t pf_pick(const pf_page_t *pg, int *form_idx, int *submit_idx);

/* True if the form has a visible text-type field that is empty or asks for a credential / personal detail. */
bool pf_form_needs_input(const pf_form_t *f);

/* Owner-supplied values for a fill-in submit. value[i] NULL = keep the default; checked[i] -1 = default. */
typedef struct {
    const char *value[PF_MAX_FIELDS];
    int8_t      checked[PF_MAX_FIELDS];
} pf_fill_t;
void pf_fill_init(pf_fill_t *fill);

/* What auto mode sends for a checkbox: already ticked, required, or a Terms / Policy box (never marketing). */
bool pf_auto_checked(const pf_field_t *x);

/* Build the urlencoded body a browser would send for form `form_idx` submitted with control `submit_idx`.
 * auto_mode ticks Terms / Policy checkboxes (and required ones) the way a person accepting would; it
 * never ticks marketing / newsletter boxes. Returns the body length (truncated safely to outsz). */
size_t pf_build_body(const pf_page_t *pg, int form_idx, int submit_idx, const pf_fill_t *fill,
                     bool auto_mode, char *out, size_t outsz);

/* A redirect stub: <meta http-equiv=refresh content="0;url=…"> or script `location… = "…"` /
 * `location.replace("…")`. Returns true and the (entity-decoded, unresolved) target. */
bool pf_find_redirect(const char *html, size_t len, char *out, size_t outsz);

/* Resolve `ref` (absolute, //host, /root, ?query, relative) against the page URL `base`. */
void pf_url_join(const char *base, const char *ref, char *out, size_t outsz);

/* Host part of an http(s) URL (no port). */
void pf_host_of(const char *url, char *out, size_t outsz);

/* Classifiers (exported for the host tests). */
bool pf_is_accept_text(const char *s);
bool pf_is_reject_text(const char *s);
bool pf_is_sensitive(const char *type, const char *name);

/* Cookie jar kept as one "a=1; b=2" Cookie header value. Adds / replaces / deletes (Max-Age=0) from a
 * Set-Cookie header value. */
void pf_jar_add(char *jar, size_t jarsz, const char *set_cookie);

/* Append "name=value&" (form-urlencoded, space as '+'). */
void pf_urlenc_append(char *dst, size_t dstsz, const char *name, const char *val);

/* ---- Travel Router phone relay (relay.c): serving an HTTPS sign-in page to a phone over plain HTTP ---- *
 * The phone talks plain HTTP to the watch; the watch fetches the venue's page over HTTPS. So every link the
 * phone gets has to stay on http:// (or the phone tries HTTPS to the watch, which has no certificate for it). */

/* In place, on a page / script / style / redirect target the relay passes to the phone:
 *   "https://host[:port]" (any case, and the JSON-escaped "https:\/\/") -> "http://host";
 *   "http://host:port" -> "http://host" (the phone can only reach the watch on port 80);
 *   integrity="…" attributes are renamed (the rewritten files would fail their hash);
 *   a Content-Security-Policy <meta> and "upgrade-insecure-requests" are neutralised.
 * seen(host, port, tls) reports where each rewritten link really points (port 0 = the scheme's default), so the
 * relay can fetch it from there. Returns the new length (never longer); buf[ret] = 0 when ret < len. */
typedef void (*pf_seen_fn)(const char *host, int port, bool tls, void *ctx);
size_t pf_https_downgrade(char *buf, size_t len, pf_seen_fn seen, void *ctx);

/* A Set-Cookie value made acceptable to a phone on plain HTTP: drops the Secure, SameSite=None and
 * Partitioned attributes. Returns false for a cookie a browser refuses on HTTP whatever the attributes
 * (__Secure- / __Host- names) or one that doesn't fit: the relay keeps those on the watch only. */
bool pf_cookie_downgrade(const char *in, char *out, size_t outsz);

#ifdef __cplusplus
}
#endif
