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
    t_classifiers();
    t_urls();
    t_jar();
    printf("\n%d passed, %d failed\n", s_pass, s_fail);
    free(s_pg);
    return s_fail ? 1 : 0;
}
