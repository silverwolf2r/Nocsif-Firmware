/*
 * NocSif bench: the Travel Router "Portal to phone" relay (firmware/src/relay.c + portal_form.c) run on the PC
 * against the test portal's https_portal scenario. Run it with run_host.py (it builds this next to the sign-in
 * bench and starts the portal on 127.0.0.1).
 *
 * The bench plays the phone: it sends plain-HTTP requests to the relay exactly as a phone on the watch's hotspot
 * would (every name points at the watch), keeps the cookies the relay hands it, follows its redirects and
 * submits the page's form. The client stand-in sends every upstream host to the test portal and tells it which
 * scheme the relay used, so the portal can insist on https://secure.bench.test:8443 the way a real venue does.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "host_shim.h"
#include "esp_http_client.h"
#include "esp_http_server.h"
#include "portal_form.h"
#include "relay.h"

static int s_fail, s_pass;
static char s_ctl[64], s_portal[64];

#define CHECK(cond, ...) do { if (cond) { s_pass++; } else { s_fail++; printf("  FAIL %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

/* ---- what relay.c needs from the sign-in engine ------------------------------------------------- */
static uint32_t s_link = 1;
static int s_rechecks;
uint32_t nocsif_signin_link_id(void) { return s_link; }
void nocsif_signin_recheck_soon(void) { s_rechecks++; }

/* ---- the httpd stand-in ------------------------------------------------------------------------- */
static const char *hdr_find(const char *hdrs, const char *field, size_t *len)
{
    const size_t fl = strlen(field);
    for (const char *p = hdrs; p && *p; ) {
        const char *eol = strstr(p, "\r\n");
        if (!eol) break;
        if ((size_t)(eol - p) > fl && !strncasecmp(p, field, fl) && p[fl] == ':') {
            const char *v = p + fl + 1;
            while (*v == ' ') v++;
            *len = (size_t)(eol - v);
            return v;
        }
        p = eol + 2;
    }
    return NULL;
}

size_t httpd_req_get_hdr_value_len(httpd_req_t *r, const char *field)
{
    size_t l = 0;
    return hdr_find(r->in_hdrs, field, &l) ? l : 0;
}

esp_err_t httpd_req_get_hdr_value_str(httpd_req_t *r, const char *field, char *val, size_t val_size)
{
    size_t l = 0;
    const char *v = hdr_find(r->in_hdrs, field, &l);
    if (!v || !val_size) return ESP_FAIL;
    snprintf(val, val_size, "%.*s", (int)l, v);
    return l < val_size ? ESP_OK : ESP_FAIL;
}

int httpd_req_recv(httpd_req_t *r, char *buf, size_t n)
{
    size_t left = r->content_len - r->in_pos;
    if (n > left) n = left;
    memcpy(buf, r->in_body + r->in_pos, n);
    r->in_pos += n;
    return (int)n;
}

esp_err_t httpd_resp_set_status(httpd_req_t *r, const char *s) { snprintf(r->status, sizeof r->status, "%s", s); return ESP_OK; }
esp_err_t httpd_resp_set_type(httpd_req_t *r, const char *t)   { snprintf(r->ctype, sizeof r->ctype, "%s", t); return ESP_OK; }

esp_err_t httpd_resp_set_hdr(httpd_req_t *r, const char *k, const char *v)
{
    if (r->nh >= HTTPD_MAX_RESP_HDRS) { r->hdr_refused = true; return ESP_ERR_HTTPD_RESP_HDR; }
    snprintf(r->hk[r->nh], sizeof r->hk[0], "%s", k);
    snprintf(r->hv[r->nh], sizeof r->hv[0], "%s", v);
    r->nh++;
    return ESP_OK;
}

static void body_add(httpd_req_t *r, const char *b, size_t n)
{
    if (r->blen + n + 1 > r->bcap) {
        r->bcap = (r->blen + n + 1) * 2;
        r->body = realloc(r->body, r->bcap);
    }
    memcpy(r->body + r->blen, b, n);
    r->blen += n;
    r->body[r->blen] = '\0';
}

esp_err_t httpd_resp_send(httpd_req_t *r, const char *b, ssize_t n)
{
    if (r->done || r->chunks) return ESP_FAIL;
    if (n == HTTPD_RESP_USE_STRLEN) n = (ssize_t)strlen(b);
    body_add(r, b ? b : "", b ? (size_t)n : 0);
    r->sends++;
    r->done = true;
    return ESP_OK;
}

esp_err_t httpd_resp_send_chunk(httpd_req_t *r, const char *b, ssize_t n)
{
    if (r->done) return ESP_FAIL;
    if (!b || n == 0) { r->done = true; return ESP_OK; }
    if (n == HTTPD_RESP_USE_STRLEN) n = (ssize_t)strlen(b);
    body_add(r, b, (size_t)n);
    r->chunks++;
    return ESP_OK;
}

/* ---- the phone ---------------------------------------------------------------------------------- */
typedef struct { char host[64]; char jar[1024]; } pjar_t;
static pjar_t s_pj[8];

static char *jar_for(const char *host)
{
    for (int i = 0; i < 8; i++) if (!strcmp(s_pj[i].host, host)) return s_pj[i].jar;
    for (int i = 0; i < 8; i++) if (!s_pj[i].host[0]) { snprintf(s_pj[i].host, sizeof s_pj[i].host, "%s", host); return s_pj[i].jar; }
    return s_pj[7].jar;
}

static const char *resp_hdr(const httpd_req_t *r, const char *k, int nth)
{
    for (int i = 0; i < r->nh; i++) if (!strcasecmp(r->hk[i], k) && nth-- == 0) return r->hv[i];
    return NULL;
}

static int resp_count(const httpd_req_t *r, const char *k)
{
    int n = 0;
    for (int i = 0; i < r->nh; i++) if (!strcasecmp(r->hk[i], k)) n++;
    return n;
}

static void req_free(httpd_req_t *r)
{
    if (!r) return;
    free((void *)r->in_hdrs);
    free(r->body);
    free(r);
}

/* One phone request through the relay. url = "http://host/path?query". */
static httpd_req_t *phone(const char *method, const char *url, const char *body, const char *extra)
{
    httpd_req_t *r = calloc(1, sizeof *r);
    char host[64];
    pf_host_of(url, host, sizeof host);
    const char *path = strstr(url, "://");
    path = path ? strchr(path + 3, '/') : NULL;
    snprintf(r->uri, sizeof r->uri, "%s", path ? path : "/");
    r->method = !strcmp(method, "POST") ? HTTP_POST : HTTP_GET;
    r->in_body = body ? body : "";
    r->content_len = body ? strlen(body) : 0;
    char *h = calloc(1, 4096);
    const char *jar = jar_for(host);
    snprintf(h, 4096, "Host: %s\r\nUser-Agent: BenchPhone/1.0\r\nAccept: text/html,*/*\r\n%s%s%s%s%s",
             host, jar[0] ? "Cookie: " : "", jar, jar[0] ? "\r\n" : "",
             body ? "Content-Type: application/x-www-form-urlencoded\r\n" : "", extra ? extra : "");
    r->in_hdrs = h;
    nocsif_relay_handle(r);
    for (int i = 0; i < resp_count(r, "Set-Cookie"); i++)
        pf_jar_add(jar_for(host), sizeof s_pj[0].jar, resp_hdr(r, "Set-Cookie", i));
    return r;
}

static bool status_is(const httpd_req_t *r, int code)
{
    return atoi(r->status) == code;
}

/* ---- big bodies (the same rules as portal_testbed.py) ------------------------------------------- */
static char *big_js(size_t *len)
{
    size_t cap = 140000, n = 0;
    char *b = malloc(cap);
    for (int i = 0; n < 130000; i++) n += (size_t)snprintf(b + n, cap - n, "/*%06d*/ u('https://cdn.bench.test/a.png');\n", i);
    *len = n;
    return b;
}

static void ctl(const char *path)
{
    host_set_route(NULL);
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
    host_set_route(s_portal);
}

int main(int argc, char **argv)
{
    snprintf(s_portal, sizeof s_portal, "%s", argc > 1 ? argv[1] : "127.0.0.1:8081");
    snprintf(s_ctl, sizeof s_ctl, "%s", argc > 2 ? argv[2] : "127.0.0.1:8091");
    ctl("/scenario?name=https_portal");
    printf("relay: Portal to phone, HTTPS sign-in page\n");

    /* 1. The phone's own check is answered with the venue's redirect, kept on http:// (port dropped). */
    httpd_req_t *r = phone("GET", "http://captive.apple.com/hotspot-detect.html", NULL, NULL);
    CHECK(status_is(r, 302), "probe -> 302 (%s)", r->status);
    const char *loc = resp_hdr(r, "Location", 0);
    CHECK(loc && !strcmp(loc, "http://secure.bench.test/login?src=probe"), "Location kept on http (%s)", loc ? loc : "-");
    CHECK(!resp_hdr(r, "Strict-Transport-Security", 0), "no HSTS");
    req_free(r);

    /* 2. The sign-in page: fetched over https :8443, links rewritten, cookies made HTTP-safe. */
    r = phone("GET", "http://secure.bench.test/login?src=probe", NULL, NULL);
    CHECK(status_is(r, 200), "login page 200 (%s) %s", r->status, r->body ? r->body : "");
    CHECK(resp_count(r, "Set-Cookie") == 1, "one cookie for the phone (%d)", resp_count(r, "Set-Cookie"));
    const char *sc = resp_hdr(r, "Set-Cookie", 0);
    CHECK(sc && !strcmp(sc, "sess=S1; Path=/"), "Secure / SameSite=None stripped (%s)", sc ? sc : "-");
    CHECK(!resp_hdr(r, "Content-Security-Policy", 0) && !resp_hdr(r, "Strict-Transport-Security", 0), "CSP / HSTS headers dropped");
    const char *b = r->body ? r->body : "";
    CHECK(!strstr(b, "https://") && !strstr(b, "https:\\/\\/"), "no https link left");
    CHECK(strstr(b, "action=\"http://secure.bench.test/accept\"") != NULL, "form target on http, no port");
    CHECK(strstr(b, "href=\"http://cdn.bench.test/s.css\" data-sri0=") != NULL, "stylesheet downgraded, integrity renamed");
    CHECK(strstr(b, "Content-Security-Ignore") != NULL, "CSP meta neutralised");
    CHECK(strstr(b, "\"http:\\/\\/api.bench.test\\/v1\"") != NULL, "script URL downgraded");
    char action[160] = "";
    const char *a = strstr(b, "action=\"");
    if (a) { a += 8; snprintf(action, sizeof action, "%.*s", (int)strcspn(a, "\""), a); }
    req_free(r);

    /* 3. The phone submits the form: the relay puts the watch-kept __Host- cookie back, and Origin / Referer
     * back on https :8443 (the portal refuses otherwise). */
    r = phone("POST", action, "csrf=K7&terms=1",
              "Origin: http://secure.bench.test\r\nReferer: http://secure.bench.test/login?src=probe\r\n");
    CHECK(status_is(r, 303), "accept -> 303 (%s: %s)", r->status, r->body ? r->body : "");
    loc = resp_hdr(r, "Location", 0);
    CHECK(loc && !strcmp(loc, "http://secure.bench.test/done"), "after-accept Location on http (%s)", loc ? loc : "-");
    CHECK(s_rechecks > 0, "the watch re-checks its own link after a relayed request");
    req_free(r);

    r = phone("GET", "http://secure.bench.test/done", NULL, NULL);
    CHECK(status_is(r, 200) && r->body && strstr(r->body, "online"), "done page (%s)", r->status);
    req_free(r);
    r = phone("GET", "http://captive.apple.com/hotspot-detect.html", NULL, NULL);
    CHECK(status_is(r, 200) && r->body && strstr(r->body, "Success"), "the phone's check now passes (%s)", r->status);
    req_free(r);

    /* 4. Sub-resources on another HTTPS host, learned from the page's links. */
    r = phone("GET", "http://cdn.bench.test/s.css", NULL, NULL);
    CHECK(status_is(r, 200) && !strncmp(r->ctype, "text/css", 8), "stylesheet (%s %s)", r->status, r->ctype);
    CHECK(r->body && strstr(r->body, "url(http://cdn.bench.test/bg.png)"), "stylesheet URL downgraded (%s)", r->body ? r->body : "");
    req_free(r);

    r = phone("GET", "http://cdn.bench.test/big.bin", NULL, NULL);
    bool same = r->blen == 200000;
    for (size_t i = 0; same && i < r->blen; i++) same = (unsigned char)r->body[i] == (unsigned char)((i * 7) % 251);
    CHECK(status_is(r, 200) && same && r->chunks > 0, "200 KB binary streamed untouched (%u B, %d chunks)", (unsigned)r->blen, r->chunks);
    req_free(r);

    size_t jl = 0;
    char *want = big_js(&jl);
    size_t cap = 96 * 1024;
    size_t head = pf_https_downgrade(want, cap, NULL, NULL);
    memmove(want + head, want + cap, jl - cap);
    size_t wl = head + (jl - cap);
    r = phone("GET", "http://cdn.bench.test/big.js", NULL, NULL);
    CHECK(status_is(r, 200) && r->blen == wl && !memcmp(r->body, want, wl),
          "130 KB script: first 96 KB rewritten, rest passed through (%u vs %u B)", (unsigned)r->blen, (unsigned)wl);
    free(want);
    req_free(r);

    /* 5. A host that only speaks HTTPS, never seen in a link: plain HTTP is refused, the relay tries HTTPS. */
    r = phone("GET", "http://tlsonly.bench.test/hello", NULL, NULL);
    CHECK(status_is(r, 200) && r->body && !strcmp(r->body, "hello over https"), "fell back to https (%s %s)", r->status, r->body ? r->body : "");
    req_free(r);

    /* 6. A certificate the watch can't check: a clear page, never an unchecked connection. */
    r = phone("GET", "http://tlsonly.badcert.test/", NULL, NULL);
    CHECK(status_is(r, 502) && r->body && strstr(r->body, "certificate"), "bad certificate -> 502 note (%s)", r->status);
    req_free(r);

    /* 7. More cookies than the phone gets: the rest stay on the watch and still reach the venue. */
    r = phone("GET", "http://secure.bench.test/many", NULL, NULL);
    CHECK(status_is(r, 200) && resp_count(r, "Set-Cookie") == 6 && !r->hdr_refused,
          "6 cookies to the phone, within the header cap (%d)", resp_count(r, "Set-Cookie"));
    req_free(r);
    r = phone("GET", "http://secure.bench.test/cookies", NULL, NULL);
    const char *cl = r->body ? r->body : "";
    CHECK(strstr(cl, "c1") && strstr(cl, "c6") && strstr(cl, "c7") && strstr(cl, "c8") && strstr(cl, "__Host-csrf"),
          "the venue gets all 8 + the __Host- cookie (%s)", cl);
    req_free(r);

    /* 8. Nothing in a query string is logged (it may carry what the owner typed). */
    host_log_clear();
    r = phone("GET", "http://secure.bench.test/done?code=SECRET123", NULL, NULL);
    CHECK(!strstr(host_log_text(), "SECRET123") && strstr(host_log_text(), "/done?..."), "query not logged: %s", host_log_text());
    req_free(r);

    /* 9. Too big a form: refused, not cut. */
    char *bigf = malloc(9001);
    memset(bigf, 'a', 9000);
    bigf[9000] = '\0';
    r = phone("POST", "http://secure.bench.test/accept", bigf, NULL);
    CHECK(status_is(r, 413), "oversized form -> 413 (%s)", r->status);
    free(bigf);
    req_free(r);

    /* 10. Another network: nothing learned on the last one is used (plain http again). */
    s_link++;
    host_log_clear();
    r = phone("GET", "http://secure.bench.test/login", NULL, NULL);
    CHECK(status_is(r, 400) && strstr(host_log_text(), "GET http://secure.bench.test/login"),
          "new link: hosts forgotten (%s) %s", r->status, host_log_text());
    req_free(r);

    nocsif_relay_reset();
    printf("%d passed, %d failed\n", s_pass, s_fail);
    return s_fail ? 1 : 0;
}
