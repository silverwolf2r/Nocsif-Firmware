/*
 * NocSif bench: the real sign-in engine (firmware/src/signin.c + portal_form.c) run on the PC against the
 * test portal, every scenario, including the on-watch "Fill in" path (P2). Run it with run_host.py, which
 * starts the portal on 127.0.0.1, builds this with `python -m ziglang cc` and runs it.
 *
 * For each scenario: link up -> the settle timer fires -> the engine probes, finds the page, accepts or asks;
 * a fill-in scenario then gets the owner's values through nocsif_signin_fill() exactly as the watch's Fill in
 * screen hands them over (a wrong value first where the portal checks it). Checks the state the engine ends
 * in, and that nothing the owner typed ever shows up in the engine's log.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "host_shim.h"
#include "esp_http_client.h"
#include "signin.h"

static int s_fail, s_pass;
static char s_ctl[64];      /* "127.0.0.1:8091"                                                       */
static char s_portal[64];   /* "127.0.0.1:8081"                                                       */

#define CHECK(cond, ...) do { if (cond) { s_pass++; } else { s_fail++; printf("  FAIL %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static const char *const k_state[] = { "NONE", "CHECKING", "ONLINE", "SIGNIN", "SIGNING", "SIGNED",
                                       "NEEDS_INPUT", "FAILED", "OFFLINE" };

static void ctl(const char *path)
{
    char url[256];
    snprintf(url, sizeof url, "http://%s%s", s_ctl, path);
    esp_http_client_config_t cfg = { .url = url, .method = HTTP_METHOD_GET, .timeout_ms = 3000 };
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (esp_http_client_open(c, 0) == ESP_OK) {
        esp_http_client_fetch_headers(c);
        char b[2048];
        while (esp_http_client_read(c, b, sizeof b) > 0) {}
    } else {
        printf("  control port %s not answering\n", s_ctl);
    }
    esp_http_client_cleanup(c);
}

static void show(const char *when)
{
    printf("  %-10s %-11s \"%s\"%s%s\n", when, k_state[nocsif_signin_state()], nocsif_signin_detail_str(),
           nocsif_signin_needs_str()[0] ? "  needs: " : "", nocsif_signin_needs_str());
}

/* Owner values by field name (NULL-terminated pairs). A box takes "1"/"0". */
static bool fill(const char *const *kv)
{
    nocsif_signin_form_t *fm = calloc(1, sizeof *fm);
    nocsif_signin_fill_t *fv = calloc(1, sizeof *fv);
    bool ok = nocsif_signin_form(fm);
    CHECK(ok, "a form is published");
    if (ok) {
        static const char *const kinds[] = { "text", "email", "number", "secret", "check", "choice" };
        fv->form_id = fm->id;
        for (int k = 0; k < fm->n; k++) {
            const nocsif_signin_field_t *d = &fm->f[k];
            printf("    field %d %-6s %-14s \"%s\"%s default=\"%s\"%s", k, kinds[d->kind], d->name, d->label,
                   d->required ? " (needed)" : "", d->kind == NOCSIF_SI_F_CHECK ? (d->checked ? "on" : "off") : d->value,
                   d->nopts ? " opts:" : "");
            for (int i = 0; i < d->nopts; i++) printf(" %s=%s", d->opt_val[i], d->opt_txt[i]);
            printf("\n");
            snprintf(fv->val[k], sizeof fv->val[k], "%s", d->kind == NOCSIF_SI_F_SECRET ? "" : d->value);
            fv->on[k] = d->checked ? 1 : 0;
            for (int i = 0; kv[i]; i += 2) {
                if (strcmp(kv[i], d->name)) continue;
                if (d->kind == NOCSIF_SI_F_CHECK) fv->on[k] = kv[i + 1][0] == '1';
                else snprintf(fv->val[k], sizeof fv->val[k], "%s", kv[i + 1]);
            }
        }
        ok = nocsif_signin_fill(fv);   /* runs the sign-in inline (host tasks run to completion) */
        CHECK(ok, "fill accepted");
    }
    memset(fv, 0, sizeof *fv);
    free(fv); free(fm);
    return ok;
}

typedef struct {
    const char *name;
    int         auto_on;                 /* 1 = default policy                                          */
    nocsif_signin_state_t first;         /* after the on-join run                                       */
    const char *first_detail;            /* substring, or NULL                                          */
    const char *const *wrong;            /* a fill the portal refuses (NULL = none)                     */
    const char *const *right;            /* the fill that signs in (NULL = not a fill-in scenario)      */
    nocsif_signin_state_t final;
    const char *final_detail;
    const char *const *secrets;          /* typed values that must never be logged                      */
} scen_t;

#define KV(...) (const char *const[]){ __VA_ARGS__, NULL }

static const scen_t k_scen[] = {
    { "click_through",  1, NOCSIF_SI_SIGNED, "automatically", NULL, NULL, NOCSIF_SI_SIGNED, NULL, NULL },
    { "checkbox_terms", 1, NOCSIF_SI_SIGNED, NULL, NULL, NULL, NOCSIF_SI_SIGNED, NULL, NULL },
    { "meta_refresh",   1, NOCSIF_SI_SIGNED, NULL, NULL, NULL, NOCSIF_SI_SIGNED, NULL, NULL },
    { "js_redirect",    1, NOCSIF_SI_SIGNED, NULL, NULL, NULL, NOCSIF_SI_SIGNED, NULL, NULL },
    { "multi_form",     1, NOCSIF_SI_SIGNED, NULL, NULL, NULL, NOCSIF_SI_SIGNED, NULL, NULL },
    { "two_step",       1, NOCSIF_SI_SIGNED, NULL, NULL, NULL, NOCSIF_SI_SIGNED, NULL, NULL },
    { "cookie_session", 1, NOCSIF_SI_SIGNED, NULL, NULL, NULL, NOCSIF_SI_SIGNED, NULL, NULL },
    { "radio_select",   1, NOCSIF_SI_SIGNED, NULL, NULL, NULL, NOCSIF_SI_SIGNED, NULL, NULL },
    { "router_root",    1, NOCSIF_SI_SIGNED, NULL, NULL, NULL, NOCSIF_SI_SIGNED, NULL, NULL },
    { "click_through",  0, NOCSIF_SI_SIGNIN, "tap Accept terms", NULL, NULL, NOCSIF_SI_SIGNIN, NULL, NULL },
    { "js_only",        1, NOCSIF_SI_FAILED, "full browser", NULL, NULL, NOCSIF_SI_FAILED, NULL, NULL },
    { "captcha",        1, NOCSIF_SI_FAILED, "robot check", NULL, NULL, NOCSIF_SI_FAILED, NULL, NULL },
    { "social_login",   1, NOCSIF_SI_FAILED, "social account", NULL, NULL, NOCSIF_SI_FAILED, NULL, NULL },
    { "room_lastname",  1, NOCSIF_SI_NEEDS_INPUT, "Room number",
      KV("room_no", "999", "guest_last", "Nobody"),
      KV("room_no", "101", "guest_last", "Tester"),
      NOCSIF_SI_SIGNED, "signed in", KV("Nobody", "Tester") },
    { "email_gate",     1, NOCSIF_SI_NEEDS_INPUT, "email", NULL,
      KV("email", "bench.owner@example.com"),
      NOCSIF_SI_SIGNED, NULL, KV("bench.owner", "example.com") },
    { "voucher",        1, NOCSIF_SI_NEEDS_INPUT, "Access code",
      KV("code", "WRONG42"), KV("code", "BENCH123"),
      NOCSIF_SI_SIGNED, NULL, KV("WRONG42", "BENCH123") },
    { "plan_email",     1, NOCSIF_SI_NEEDS_INPUT, "Email address", NULL,
      KV("email", "air.bench@example.org", "plan", "day", "stay", "3"),
      NOCSIF_SI_SIGNED, NULL, KV("air.bench") },
    { "terms_then_code", 1, NOCSIF_SI_NEEDS_INPUT, "Receipt code",
      KV("rcode", "NOPE77"), KV("rcode", "BENCH123"),
      NOCSIF_SI_SIGNED, NULL, KV("NOPE77", "BENCH123") },
    { "voucher_get",    1, NOCSIF_SI_NEEDS_INPUT, "Wi-Fi code",
      KV("code", "BADGET9"), KV("code", "BENCH123"),
      NOCSIF_SI_SIGNED, NULL, KV("BADGET9", "BENCH123") },
    { "member_login",   1, NOCSIF_SI_NEEDS_INPUT, "PIN",
      KV("member", "4242", "pin", "1111"), KV("member", "4242", "pin", "2468"),
      NOCSIF_SI_SIGNED, NULL, KV("1111", "2468", "4242") },
};

static void run_one(const scen_t *sc)
{
    printf("\n== %s%s\n", sc->name, sc->auto_on ? "" : " (auto-accept off)");
    char path[96];
    snprintf(path, sizeof path, "/scenario?name=%s", sc->name);
    ctl(path);
    nocsif_signin_set_auto(sc->auto_on != 0);
    host_log_clear();
    nocsif_signin_link_up();
    CHECK(host_timer_fire("si_settle"), "link up arms the settle timer");
    show("on join");
    CHECK(nocsif_signin_state() == sc->first, "%s: on join %s, want %s", sc->name, k_state[nocsif_signin_state()], k_state[sc->first]);
    if (sc->first_detail)
        CHECK(strstr(nocsif_signin_detail_str(), sc->first_detail) || strstr(nocsif_signin_needs_str(), sc->first_detail),
              "%s: detail \"%s\" / needs \"%s\" lacks \"%s\"", sc->name, nocsif_signin_detail_str(), nocsif_signin_needs_str(), sc->first_detail);
    CHECK(nocsif_signin_can_fill() == (sc->first == NOCSIF_SI_NEEDS_INPUT), "%s: can_fill", sc->name);

    if (sc->wrong) {
        fill(sc->wrong);
        show("wrong fill");
        CHECK(nocsif_signin_state() == NOCSIF_SI_NEEDS_INPUT, "%s: a refused fill asks again (%s)", sc->name, k_state[nocsif_signin_state()]);
        CHECK(strstr(nocsif_signin_detail_str(), "didn't accept") != NULL, "%s: says the details weren't accepted", sc->name);
    }
    if (sc->right) {
        fill(sc->right);
        show("filled in");
    }
    if (!sc->auto_on) {   /* the owner taps Accept terms */
        CHECK(nocsif_signin_can_accept(), "Accept terms offered");
        nocsif_signin_check(true);
        show("tapped");
        CHECK(nocsif_signin_state() == NOCSIF_SI_SIGNED, "manual accept signs in");
    } else {
        CHECK(nocsif_signin_state() == sc->final, "%s: final %s, want %s", sc->name, k_state[nocsif_signin_state()], k_state[sc->final]);
    }
    if (sc->final_detail)
        CHECK(strstr(nocsif_signin_detail_str(), sc->final_detail) != NULL, "%s: final detail \"%s\"", sc->name, nocsif_signin_detail_str());
    for (int i = 0; sc->secrets && sc->secrets[i]; i++)
        CHECK(!strstr(host_log_text(), sc->secrets[i]), "%s: typed value \"%s\" appears in the log", sc->name, sc->secrets[i]);
    CHECK(!nocsif_signin_can_fill() || nocsif_signin_state() == NOCSIF_SI_NEEDS_INPUT, "no form offered once done");
    CHECK(nocsif_signin_state() == NOCSIF_SI_NEEDS_INPUT || nocsif_signin_form_id() == 0, "the form retires with the page");
    CHECK(!nocsif_signin_fill_busy(), "no fill left waiting");
    nocsif_signin_link_down();
}

/* Session expiry: signed in, the portal forgets us, a re-check signs in again. */
static void run_expiry(void)
{
    printf("\n== expiry\n");
    ctl("/scenario?name=expiry");
    nocsif_signin_set_auto(true);
    nocsif_signin_link_up();
    host_timer_fire("si_settle");
    show("on join");
    CHECK(nocsif_signin_state() == NOCSIF_SI_SIGNED, "expiry: signed in first");
    ctl("/revoke");
    CHECK(host_timer_fire("si_recheck"), "a re-check is armed after a sign-in");
    show("re-check");
    CHECK(nocsif_signin_state() == NOCSIF_SI_SIGNED, "expiry: re-check signs in again (%s)", k_state[nocsif_signin_state()]);
    nocsif_signin_link_down();
}

/* A fill handed over for a form that's gone (link dropped / page changed) must be refused, not sent. */
static void run_stale(void)
{
    printf("\n== stale fill\n");
    ctl("/scenario?name=voucher");
    nocsif_signin_link_up();
    host_timer_fire("si_settle");
    nocsif_signin_form_t *fm = calloc(1, sizeof *fm);
    nocsif_signin_fill_t *fv = calloc(1, sizeof *fv);
    CHECK(nocsif_signin_form(fm), "voucher form up");
    /* A background re-check of the same page must keep the form's id: the owner may be typing. */
    CHECK(host_timer_fire("si_recheck"), "re-check armed while asking");
    CHECK(nocsif_signin_form_id() == fm->id, "re-check keeps the form id (%u -> %u)", (unsigned)fm->id,
          (unsigned)nocsif_signin_form_id());
    fv->form_id = fm->id;
    snprintf(fv->val[0], sizeof fv->val[0], "BENCH123");
    nocsif_signin_link_down();
    nocsif_signin_link_up();
    CHECK(!nocsif_signin_fill(fv), "a fill after a re-join is refused");
    host_timer_fire("si_settle");
    fv->form_id = fm->id + 1000;
    CHECK(!nocsif_signin_fill(fv), "a fill for another form id is refused");
    CHECK(nocsif_signin_state() == NOCSIF_SI_NEEDS_INPUT, "still asking");
    free(fm); free(fv);
    nocsif_signin_link_down();
}

int main(int argc, char **argv)
{
    snprintf(s_portal, sizeof s_portal, "%s", argc > 1 ? argv[1] : "127.0.0.1:8081");
    snprintf(s_ctl, sizeof s_ctl, "%s", argc > 2 ? argv[2] : "127.0.0.1:8091");
    const char *only = argc > 3 ? argv[3] : NULL;
    setvbuf(stdout, NULL, _IONBF, 0);
    nocsif_signin_init();
    char probe[128];
    snprintf(probe, sizeof probe, "http://%s/generate_204", s_portal);
    nocsif_signin_set_probe_override(probe);
    host_set_gateway(s_portal);   /* the router-root fallback lands on the portal too */
    for (size_t i = 0; i < sizeof k_scen / sizeof k_scen[0]; i++)
        if (!only || !strcmp(only, k_scen[i].name)) run_one(&k_scen[i]);
    if (!only || !strcmp(only, "expiry")) run_expiry();
    if (!only || !strcmp(only, "stale"))  run_stale();
    printf("\n%d passed, %d failed\n", s_pass, s_fail);
    return s_fail ? 1 : 0;
}
