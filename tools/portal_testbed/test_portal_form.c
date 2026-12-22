/*
 * Host unit tests for firmware/src/portal_form.c against the testbed's scenario pages.
 *
 * Build + run (from the repo root; zig is the host C compiler on this machine):
 *   python -m ziglang cc -std=c11 -Wall -Wextra -O1 -I firmware/src firmware/src/portal_form.c \
 *       tools/portal_testbed/test_portal_form.c -o pftest.exe
 *   pftest.exe tools/portal_testbed/scenarios
 *
 * Every scenario the PC test portal serves is checked here first, so a parser change is caught in
 * seconds without flashing the watch.
 */
#include "portal_form.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int s_fail, s_pass;
static const char *s_dir = "tools/portal_testbed/scenarios";

#define CHECK(cond, ...) do { if (cond) { s_pass++; } else { s_fail++; printf("  FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)
#define CHECK_STR(got, want) CHECK(strcmp((got), (want)) == 0, "got \"%s\" want \"%s\"", (got), (want))

static char *load(const char *name, size_t *len)
{
    char path[512];
    snprintf(path, sizeof path, "%s/%s", s_dir, name);
    FILE *f = fopen(path, "rb");
    if (!f) { printf("  cannot open %s\n", path); s_fail++; *len = 0; return NULL; }
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *b = malloc((size_t)n + 1);
    *len = fread(b, 1, (size_t)n, f);
    b[*len] = '\0';
    fclose(f);
    return b;
}

static pf_page_t *s_pg;
static char s_body[2048];

/* Parse a scenario, pick, and build its auto-mode body. Returns the verdict. */
static pf_verdict_t run(const char *name, int *fi, int *si)
{
    size_t len;
    char *html = load(name, &len);
    if (!html) return PF_V_NONE;
    pf_parse(html, len, s_pg);
    pf_verdict_t v = pf_pick(s_pg, fi, si);
    s_body[0] = '\0';
    if (*fi >= 0) pf_build_body(s_pg, *fi, *si, NULL, true, s_body, sizeof s_body);
    free(html);
    return v;
}

static int field_idx(int fi, const char *name)
{
    const pf_form_t *f = &s_pg->forms[fi];
    for (int i = 0; i < f->nfields; i++) if (!strcmp(f->f[i].name, name)) return i;
    return -1;
}

static void t_click_through(void)
{
    printf("click_through\n");
    int fi, si;
    CHECK(run("click_through.html", &fi, &si) == PF_V_ACCEPT, "verdict");
    CHECK(fi == 0, "form %d", fi);
    CHECK(s_pg->forms[0].post, "post");
    CHECK_STR(s_pg->forms[0].action, "/accept");
    CHECK_STR(s_body, "tok=7f3a9c&redirect=http%3A%2F%2Fexample.com%2F&connect=Connect");
    char url[256];
    pf_url_join("http://192.168.137.1/portal?x=1", s_pg->forms[0].action, url, sizeof url);
    CHECK_STR(url, "http://192.168.137.1/accept");
}

static void t_checkbox_terms(void)
{
    printf("checkbox_terms\n");
    int fi, si;
    CHECK(run("checkbox_terms.html", &fi, &si) == PF_V_ACCEPT, "verdict");
    CHECK_STR(s_body, "tok=7f3a9c&tos=on");
    int t = field_idx(0, "tos");
    CHECK(t >= 0 && strstr(s_pg->forms[0].f[t].label, "agree") != NULL, "tos label \"%s\"", t >= 0 ? s_pg->forms[0].f[t].label : "?");
}

static void t_redirect_stubs(void)
{
    printf("redirect stubs\n");
    size_t len;
    char out[256];
    char *h = load("meta_refresh_stub.html", &len);
    CHECK(h && pf_parse(h, len, s_pg) == 0, "meta stub has no forms");
    CHECK(h && pf_find_redirect(h, len, out, sizeof out), "meta found");
    CHECK_STR(out, "/portal?mac=aa&ap=bench");
    free(h);
    h = load("js_redirect_stub.html", &len);
    CHECK(h && pf_find_redirect(h, len, out, sizeof out), "js found");
    CHECK_STR(out, "/portal?from=js");
    free(h);
    h = load("granted.html", &len);
    CHECK(h && !pf_find_redirect(h, len, out, sizeof out), "granted page is not a stub");
    free(h);
}

static void t_multi_form(void)
{
    printf("multi_form\n");
    int fi, si;
    CHECK(run("multi_form.html", &fi, &si) == PF_V_ACCEPT, "verdict");
    CHECK(fi == 1, "picked form %d (want the accept form, not the language form)", fi);
    CHECK_STR(s_body, "tok=7f3a9c&dst=&action=accept");
    CHECK_STR(s_pg->forms[1].action, "/login");
}

static void t_two_step(void)
{
    printf("two_step\n");
    int fi, si;
    CHECK(run("two_step_1.html", &fi, &si) == PF_V_ACCEPT, "step 1 verdict");
    CHECK_STR(s_body, "s=1&agree=1");
    CHECK_STR(s_pg->forms[0].action, "/step2");
    CHECK(run("two_step_2.html", &fi, &si) == PF_V_ACCEPT, "step 2 verdict");
    CHECK_STR(s_body, "s=2&go=Connect+now");
}

static void t_radio_select(void)
{
    printf("radio_select\n");
    int fi, si;
    CHECK(run("radio_select.html", &fi, &si) == PF_V_ACCEPT, "verdict");
    CHECK_STR(s_body, "plan=day&region=es&aup=on");
    int p1 = field_idx(0, "plan");
    CHECK(p1 >= 0 && !strcmp(s_pg->forms[0].f[p1].label, "1 hour"), "radio label via <label for>");
}

static void t_room_lastname(void)
{
    printf("room_lastname\n");
    int fi, si;
    CHECK(run("room_lastname.html", &fi, &si) == PF_V_INPUT, "verdict must be INPUT (never auto-submitted)");
    CHECK(fi == 0, "form");
    int room = field_idx(0, "room_no"), last = field_idx(0, "guest_last"), terms = field_idx(0, "accept_terms");
    CHECK(room >= 0 && !strcmp(s_pg->forms[0].f[room].label, "Room number"), "room label");
    CHECK(last >= 0 && !strcmp(s_pg->forms[0].f[last].label, "Last name"), "last-name label");
    pf_fill_t fill;
    pf_fill_init(&fill);
    if (room >= 0) fill.value[room] = "412";
    if (last >= 0) fill.value[last] = "Smith";
    if (terms >= 0) fill.checked[terms] = 1;
    pf_build_body(s_pg, fi, si, &fill, false, s_body, sizeof s_body);
    CHECK_STR(s_body, "property=BENCH01&room_no=412&guest_last=Smith&accept_terms=1");
    CHECK_STR(s_pg->forms[0].action, "/guest/login");
}

static void t_email_voucher(void)
{
    printf("email_gate + voucher\n");
    int fi, si;
    CHECK(run("email_gate.html", &fi, &si) == PF_V_INPUT, "email verdict");
    int e = field_idx(0, "email");
    CHECK(e >= 0 && s_pg->forms[0].f[e].sensitive, "email is sensitive");
    CHECK(e >= 0 && !strcmp(s_pg->forms[0].f[e].label, "Your email address"), "email label from placeholder");
    CHECK(run("voucher.html", &fi, &si) == PF_V_INPUT, "voucher verdict");
    int c = field_idx(0, "code");
    CHECK(c >= 0 && !strcmp(s_pg->forms[0].f[c].label, "Access code"), "voucher label");
}

static void t_js_only(void)
{
    printf("js_only\n");
    size_t len;
    char out[256];
    char *h = load("js_only.html", &len);
    int fi = 9, si = 9;
    CHECK(h && pf_parse(h, len, s_pg) == 0, "no forms");
    CHECK(pf_pick(s_pg, &fi, &si) == PF_V_NONE && fi == -1, "nothing to submit");
    CHECK(s_pg->js_api, "script sign-in detected");
    CHECK(s_pg->has_accept_text, "accept link detected");
    CHECK(h && !pf_find_redirect(h, len, out, sizeof out), "location.reload() is not a redirect");
    free(h);
}

/* P2 fill-in pages: verdicts, what auto mode would tick, and the page-level "can't do it here" flags. */
static void t_fill_pages(void)
{
    printf("fill-in pages\n");
    int fi, si;
    CHECK(run("plan_email.html", &fi, &si) == PF_V_INPUT, "plan_email verdict");
    const pf_form_t *f = &s_pg->forms[fi < 0 ? 0 : fi];
    int plan = field_idx(0, "plan"), em = field_idx(0, "email"), terms = field_idx(0, "terms"), news = field_idx(0, "news");
    CHECK(plan >= 0 && f->f[plan].type == PF_T_SELECT && !strcmp(f->f[plan].value, "free1h"), "select default");
    int nplan = 0;
    for (int i = 0; i < s_pg->nopts; i++) if (s_pg->opts[i].field == plan) nplan++;
    CHECK(nplan == 2, "two plan options (got %d)", nplan);
    CHECK(em >= 0 && !strcmp(f->f[em].label, "Email address"), "email label");
    CHECK(terms >= 0 && pf_auto_checked(&f->f[terms]), "terms box pre-ticked for the owner");
    CHECK(news >= 0 && !pf_auto_checked(&f->f[news]), "offers box NOT pre-ticked");
    pf_fill_t fill;
    pf_fill_init(&fill);
    if (em >= 0) fill.value[em] = "bench@example.com";
    if (plan >= 0) fill.value[plan] = "day";
    int s3 = -1;
    for (int i = 0; i < f->nfields; i++) if (f->f[i].type == PF_T_RADIO && !strcmp(f->f[i].value, "3")) s3 = i;
    if (s3 >= 0) fill.checked[s3] = 1;
    if (terms >= 0) fill.checked[terms] = 1;
    if (news >= 0) fill.checked[news] = 0;
    pf_build_body(s_pg, fi, si, &fill, true, s_body, sizeof s_body);
    CHECK_STR(s_body, "tok=7f3a9c&plan=day&email=bench%40example.com&stay=3&terms=on");
    CHECK(!s_pg->captcha && !s_pg->social, "plan_email: no robot check / social");

    CHECK(run("terms_then_code_1.html", &fi, &si) == PF_V_ACCEPT, "terms_then_code step 1 is a click-through");
    CHECK(run("terms_then_code_2.html", &fi, &si) == PF_V_INPUT, "terms_then_code step 2 asks for the code");

    CHECK(run("member_login.html", &fi, &si) == PF_V_INPUT, "member_login verdict");
    int pin = field_idx(0, "pin");
    CHECK(pin >= 0 && s_pg->forms[0].f[pin].type == PF_T_PASSWORD, "PIN is a masked field");
    CHECK(pin >= 0 && !strcmp(s_pg->forms[0].f[pin].label, "PIN"), "PIN label");

    run("captcha.html", &fi, &si);
    CHECK(s_pg->captcha, "robot check detected");
    run("social_login.html", &fi, &si);
    CHECK(s_pg->social && s_pg->nforms == 0, "social sign-in detected, no form");

    static const char *const plain[] = { "click_through.html", "checkbox_terms.html", "multi_form.html",
        "two_step_1.html", "radio_select.html", "room_lastname.html", "email_gate.html", "voucher.html", NULL };
    for (int i = 0; plain[i]; i++) {
        run(plain[i], &fi, &si);
        CHECK(!s_pg->captcha && !s_pg->social, "%s: no robot check / social flag", plain[i]);
    }
}

/* Travel Router phone relay: HTTPS pages served to a phone over plain HTTP. */
static char s_seen[512];
static void seen_cb(const char *host, int port, bool tls, void *ctx)
{
    (void)ctx;
    char one[128];
    snprintf(one, sizeof one, "%s%s:%d,", tls ? "s:" : "", host, port);
    strcat(s_seen, one);
}

static void t_relay_rewrite(void)
{
    printf("relay rewrite\n");
    char b[1400];
    snprintf(b, sizeof b,
             "<meta http-equiv=\"Content-Security-Policy\" content=\"upgrade-insecure-requests; default-src https:\">"
             "<a href=\"https://portal.bench.test/terms?x=1\">t</a> <form action='HTTPS://Portal.Bench.Test/accept'>"
             "<script src=\"https://cdn.bench.test/app.js\" integrity=\"sha384-abc\"></script>"
             "var api = \"https:\\/\\/api.bench.test:8443\\/v1\"; go('https://ise.bench.test:8443/portal?a=b');"
             "<a href=\"http://legacy.bench.test:8080/x\">l</a> // not http://plain.example/ nor http://p80.example:80/");
    s_seen[0] = '\0';
    size_t n0 = strlen(b);
    size_t n = pf_https_downgrade(b, n0, seen_cb, NULL);
    /* 5 https -> http (-5), ports :8443 x2 (-10), :8080 (-5), :80 (-3) */
    CHECK(n == n0 - 23, "shortened by 23 (%u -> %u)", (unsigned)n0, (unsigned)n);
    CHECK(strlen(b) == n, "terminated");
    CHECK(!strstr(b, "https:/") && !strstr(b, "HTTPS:/"), "no https link left: %s", b);
    CHECK(strstr(b, "<a href=\"http://portal.bench.test/terms?x=1\">") != NULL, "link downgraded");
    CHECK(strstr(b, "action='http://Portal.Bench.Test/accept'") != NULL, "upper-case scheme downgraded");
    CHECK(strstr(b, "\"http:\\/\\/api.bench.test\\/v1\"") != NULL, "escaped JSON URL downgraded, port dropped");
    CHECK(strstr(b, "go('http://ise.bench.test/portal?a=b')") != NULL, "https port dropped");
    CHECK(strstr(b, "\"http://legacy.bench.test/x\"") != NULL, "http port dropped");
    CHECK(strstr(b, " data-sri0=\"sha384-abc\"") != NULL && !strstr(b, "integrity="), "integrity renamed");
    CHECK(strstr(b, "Content-Security-Ignore") && !strstr(b, "Security-Policy"), "CSP meta neutralised");
    CHECK(strstr(b, "relay-allows-http-request") && !strstr(b, "upgrade-insecure"), "upgrade-insecure-requests neutralised");
    CHECK(strstr(b, "http://plain.example/") != NULL && strstr(b, "http://p80.example/") != NULL, "plain http kept");
    CHECK_STR(s_seen, "s:portal.bench.test:0,s:Portal.Bench.Test:0,s:cdn.bench.test:0,s:api.bench.test:8443,"
                      "s:ise.bench.test:8443,legacy.bench.test:8080,");
    char e[16] = "https:/";
    s_seen[0] = '\0';
    CHECK(pf_https_downgrade(e, strlen(e), seen_cb, NULL) == 7 && !s_seen[0], "a cut-off scheme is left alone");
    char e2[32] = "x https://h.test:443/";
    s_seen[0] = '\0';
    n = pf_https_downgrade(e2, strlen(e2), seen_cb, NULL);
    CHECK_STR(e2, "x http://h.test/");
    CHECK_STR(s_seen, "s:h.test:0,");
    char e3[32] = "https://h.test:99999/";
    s_seen[0] = '\0';
    pf_https_downgrade(e3, strlen(e3), seen_cb, NULL);
    CHECK_STR(e3, "http://h.test:99999/");

    char o[256];
    CHECK(pf_cookie_downgrade("sess=a1b2; Path=/; Secure; HttpOnly; SameSite=None", o, sizeof o), "cookie kept");
    CHECK_STR(o, "sess=a1b2; Path=/; HttpOnly");
    CHECK(pf_cookie_downgrade("id=7;secure;samesite=none;partitioned;Max-Age=60", o, sizeof o), "packed attrs");
    CHECK_STR(o, "id=7; Max-Age=60");
    CHECK(pf_cookie_downgrade("lang=en; SameSite=Lax", o, sizeof o), "plain cookie");
    CHECK_STR(o, "lang=en; SameSite=Lax");
    CHECK(pf_cookie_downgrade("secure=1; Path=/", o, sizeof o), "a cookie NAMED secure stays");
    CHECK_STR(o, "secure=1; Path=/");
    CHECK(!pf_cookie_downgrade("__Host-csrf=zz; Path=/; Secure", o, sizeof o), "__Host- stays on the watch");
    CHECK(!pf_cookie_downgrade("__Secure-x=1; Secure", o, sizeof o), "__Secure- stays on the watch");
    char small[12];
    CHECK(!pf_cookie_downgrade("token=0123456789abcdef; Path=/", small, sizeof small), "a cookie that doesn't fit is not cut");
}

static void t_classifiers(void)
{
    printf("classifiers\n");
    CHECK(pf_is_accept_text("OK"), "OK");
    CHECK(pf_is_accept_text("Get online"), "Get online");
    CHECK(pf_is_accept_text("Accept & Connect"), "Accept & Connect");
    CHECK(!pf_is_accept_text("Facebook"), "Facebook");
    CHECK(!pf_is_accept_text("Book now"), "Book now");
    CHECK(!pf_is_accept_text("I disagree"), "I disagree");
    CHECK(!pf_is_accept_text("Log in with Google"), "Google login");
    CHECK(!pf_is_accept_text("Buy premium access"), "premium");
    CHECK(pf_is_sensitive("password", "x"), "password type");
    CHECK(pf_is_sensitive("text", "room_no"), "room");
    CHECK(!pf_is_sensitive("hidden", "tok"), "hidden token");
}

static void t_urls(void)
{
    printf("urls\n");
    char o[256];
    const char *b = "http://a.b/x/y?q=1";
    pf_url_join(b, "z", o, sizeof o);              CHECK_STR(o, "http://a.b/x/z");
    pf_url_join(b, "./z", o, sizeof o);            CHECK_STR(o, "http://a.b/x/z");
    pf_url_join(b, "/r", o, sizeof o);             CHECK_STR(o, "http://a.b/r");
    pf_url_join(b, "?k=2", o, sizeof o);           CHECK_STR(o, "http://a.b/x/y?k=2");
    pf_url_join(b, "//c.d/p", o, sizeof o);        CHECK_STR(o, "http://c.d/p");
    pf_url_join(b, "https://e.f/", o, sizeof o);   CHECK_STR(o, "https://e.f/");
    pf_url_join(b, "", o, sizeof o);               CHECK_STR(o, b);
    pf_url_join("http://h:8080", "p", o, sizeof o); CHECK_STR(o, "http://h:8080/p");
    pf_host_of("https://portal.example.com:8443/x", o, sizeof o); CHECK_STR(o, "portal.example.com");
}

static void t_jar(void)
{
    printf("cookie jar\n");
    char jar[128] = "";
    pf_jar_add(jar, sizeof jar, "a=1; Path=/");          CHECK_STR(jar, "a=1");
    pf_jar_add(jar, sizeof jar, "b=2");                  CHECK_STR(jar, "a=1; b=2");
    pf_jar_add(jar, sizeof jar, "a=3; HttpOnly");        CHECK_STR(jar, "b=2; a=3");
    pf_jar_add(jar, sizeof jar, "b=; Max-Age=0");        CHECK_STR(jar, "a=3");
    pf_jar_add(jar, sizeof jar, "sess=xyz; Expires=Thu, 01 Jan 1970 00:00:00 GMT"); CHECK_STR(jar, "a=3");
    pf_jar_add(jar, sizeof jar, "c = 4 ; path=/");       CHECK_STR(jar, "a=3; c=4");
}

int main(int argc, char **argv)
{
    if (argc > 1) s_dir = argv[1];
    s_pg = calloc(1, sizeof *s_pg);
    printf("pf_page_t = %u bytes\n", (unsigned)sizeof *s_pg);
    t_click_through();
    t_checkbox_terms();
    t_redirect_stubs();
    t_multi_form();
    t_two_step();
    t_radio_select();
    t_room_lastname();
    t_email_voucher();
    t_js_only();
    t_fill_pages();
    t_relay_rewrite();
    t_classifiers();
    t_urls();
    t_jar();
    printf("\n%d passed, %d failed\n", s_pass, s_fail);
    free(s_pg);
    return s_fail ? 1 : 0;
}
