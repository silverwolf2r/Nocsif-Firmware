/*
 * NocSif — Wi-Fi sign-in pages (captive portals), client side, for BOTH normal mode and Travel Router.
 *
 * When the station joins a network that puts a terms / sign-in page in front of the internet (cafe, hotel,
 * airport), it links and gets an address but nothing gets out. This module finds out (connectivity probe on
 * every join), auto-accepts a simple terms page when the policy allows (global "Auto-accept terms", default
 * ON, with a per-network "don't auto-accept here" override), and otherwise reports what the page needs so the
 * UI can ask the owner. It NEVER auto-submits a form that asks for a password / email / phone / room /
 * name / code / payment: those are NEEDS_INPUT and only the owner submits them.
 *
 * Work runs on a transient PSRAM-stacked task (sockets + software-AES TLS, no DMA, no direct flash ops:
 * NVS goes through settings.c's flash-safe path). Page, body and cookie buffers live in PSRAM.
 * Getters are RAM-cached and safe from any task (LVGL, bridge, gateway).
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    NOCSIF_SI_NONE = 0,     /* not connected / not checked                                   */
    NOCSIF_SI_CHECKING,     /* probing the internet                                          */
    NOCSIF_SI_ONLINE,       /* internet reachable, no sign-in page                           */
    NOCSIF_SI_SIGNIN,       /* a sign-in page is in the way (auto-accept off, or not tried)  */
    NOCSIF_SI_SIGNING,      /* accepting the terms now                                       */
    NOCSIF_SI_SIGNED,       /* accepted: online                                              */
    NOCSIF_SI_NEEDS_INPUT,  /* the page asks for typed info (room, name, email, code)        */
    NOCSIF_SI_FAILED,       /* couldn't complete it on the watch                             */
    NOCSIF_SI_OFFLINE,      /* linked, no internet, and no sign-in page found                */
} nocsif_signin_state_t;

typedef enum {
    NOCSIF_SI_EVT_NONE = 0,
    NOCSIF_SI_EVT_ACCEPTED,  /* auto-accept agreed to a network's terms                     */
    NOCSIF_SI_EVT_NEEDED,    /* a sign-in page needs the owner (input / off / failed)       */
} nocsif_signin_evt_t;

void nocsif_signin_init(void);              /* main task, after nocsif_wifi_init                 */

/* Wi-Fi worker hooks (cheap: they only reset state and arm a timer). */
void nocsif_signin_link_up(void);           /* station got an address                            */
void nocsif_signin_link_down(void);         /* station link lost                                 */

/* Probe now; accept = also try to accept the terms whatever the auto policy says (the "Sign in" button).
 * Any task. Coalesces with a run already in progress. */
void nocsif_signin_check(bool accept);
/* Ask for a quiet re-probe in ~2 s (coalesced): a consumer saw the internet fail, or the TR phone relay
 * may just have completed the sign-in. */
void nocsif_signin_recheck_soon(void);

/* Changes whenever the station link comes up or goes down (RAM, safe to poll): "still the same network". */
uint32_t nocsif_signin_link_id(void);

nocsif_signin_state_t nocsif_signin_state(void);
bool        nocsif_signin_blocked(void);        /* a sign-in page is in the way of this link     */
bool        nocsif_signin_online(void);         /* checked: internet reachable                   */
uint32_t    nocsif_signin_gen(void);            /* bumps on any change (UI refresh gate)         */
const char *nocsif_signin_status_str(void);     /* "online" / "sign-in needed" / ...             */
const char *nocsif_signin_detail_str(void);     /* one line: what happened / what it needs       */
const char *nocsif_signin_url_str(void);        /* the sign-in page URL ("" if none)             */
const char *nocsif_signin_host_str(void);       /* its host ("" if none)                         */
const char *nocsif_signin_ssid_str(void);       /* the network this state is about               */
const char *nocsif_signin_needs_str(void);      /* NEEDS_INPUT: the fields it asks for           */
bool        nocsif_signin_can_accept(void);     /* blocked by a terms form the watch can submit  */
/* The strings are published copy-on-write: a pointer stays stable for a few more updates — copy it into a
 * label / buffer right away, don't hold it. */

/* ---- Fill in on the watch (NEEDS_INPUT) ------------------------------------------------------------ *
 * When a sign-in page asks for typed details, the engine publishes the fields a person would fill in
 * (hidden fields and buttons are not shown: the engine adds them itself). The owner's values go back with
 * nocsif_signin_fill(): the engine re-opens the page, puts each value into the field of the same name,
 * submits once and checks the internet. Values live only in RAM for that one run and are wiped after it;
 * nothing is ever saved. */
#define NOCSIF_SI_FORM_MAX   8      /* fields shown                                       */
#define NOCSIF_SI_OPTS_MAX   8      /* choices kept per select / radio group              */
#define NOCSIF_SI_VAL_MAX    96
typedef enum {
    NOCSIF_SI_F_TEXT = 0,
    NOCSIF_SI_F_EMAIL,
    NOCSIF_SI_F_NUMBER,             /* number / tel: a keypad                              */
    NOCSIF_SI_F_SECRET,             /* password / PIN type: masked                         */
    NOCSIF_SI_F_CHECK,              /* checkbox                                           */
    NOCSIF_SI_F_CHOICE,             /* select or radio group                              */
} nocsif_signin_fkind_t;

typedef struct {
    uint8_t kind;                   /* nocsif_signin_fkind_t                               */
    bool    required;
    bool    checked;                /* CHECK: default (terms-like boxes come pre-ticked)   */
    uint8_t nopts;                  /* CHOICE: options kept                                */
    char    name[48];               /* the page's field name: values are matched by it     */
    char    label[40];              /* what the page calls it                              */
    char    value[NOCSIF_SI_VAL_MAX];   /* default text / the default choice's value        */
    char    opt_val[NOCSIF_SI_OPTS_MAX][40];
    char    opt_txt[NOCSIF_SI_OPTS_MAX][40];
} nocsif_signin_field_t;

typedef struct {
    uint32_t id;                    /* bumps each time a form is published                 */
    char     host[96];
    int      n;
    nocsif_signin_field_t f[NOCSIF_SI_FORM_MAX];
} nocsif_signin_form_t;            /* ~6 KB: keep it in PSRAM                              */

typedef struct {
    uint32_t form_id;               /* the form these values were typed for                */
    char     val[NOCSIF_SI_FORM_MAX][NOCSIF_SI_VAL_MAX];   /* text kinds; CHOICE: the option value */
    int8_t   on[NOCSIF_SI_FORM_MAX];                       /* CHECK: 1 / 0                  */
} nocsif_signin_fill_t;

/* Copy the published form (false when none: not NEEDS_INPUT). Any task; short lock. */
bool nocsif_signin_form(nocsif_signin_form_t *out);
bool     nocsif_signin_can_fill(void);   /* NEEDS_INPUT with a form published: offer "Fill in"  */
uint32_t nocsif_signin_form_id(void);    /* the published form's id (0 = none): RAM, safe to poll */
/* Submit the owner's values for the published form (copied; the caller should wipe its copy). Starts a
 * run; false when there is no form, it was replaced, the link is down, or a fill is already on its way. */
bool nocsif_signin_fill(const nocsif_signin_fill_t *vals);
bool nocsif_signin_fill_busy(void);       /* handed over and not finished yet: wait for the result */

/* Alerts: the last event and a counter that bumps when a new one is raised. */
uint32_t            nocsif_signin_event_gen(void);
nocsif_signin_evt_t nocsif_signin_event_kind(void);

/* Settings (persisted, RAM-cached; set from the LVGL task / bridge). */
void nocsif_signin_set_check(bool on);          /* "Check for sign-in pages" (default on; TR always checks) */
bool nocsif_signin_check_on(void);
void nocsif_signin_set_auto(bool on);           /* "Auto-accept terms" (default on)               */
bool nocsif_signin_auto_on(void);
void nocsif_signin_set_net_auto(const char *ssid, bool on);   /* per network: false = don't auto-accept here */
bool nocsif_signin_net_auto(const char *ssid);                /* reads NVS: not for polled paths      */
bool nocsif_signin_net_auto_here(void);                       /* this link, RAM copy (default on until
                                                                * the first check) - safe to poll       */

/* Test seam (bench only, RAM, cleared on reboot): probe this URL instead of the public check, and skip the
 * second public check (a PC test portal sharing a real uplink would otherwise read as online). ""/NULL clears. */
void        nocsif_signin_set_probe_override(const char *url);
const char *nocsif_signin_probe_url(void);
/* Bench: re-check period in seconds (RAM; 0 = the 15 min default; floor 20 s), and the one in force. */
void        nocsif_signin_set_recheck_s(uint32_t s);
uint32_t    nocsif_signin_recheck_s(void);

#ifdef __cplusplus
}
#endif
