/*
 * NocSif — Travel Router "Portal to phone" relay. See relay.h.
 *
 * One phone request:
 *   Host + path -> the venue: https:// (and/or a non-default port) if a rewritten link, a redirect, or plain HTTP
 *   being refused said so, else http://. Redirects are NOT followed here: the phone gets them (rewritten to
 *   http://host/…) so its address bar, relative links and cookies follow the real flow.
 *   Text answers (HTML / CSS / JS / JSON) are buffered (<= RL_TEXT_CAP), rewritten (pf_https_downgrade) and
 *   sent; anything else streams through untouched.
 *   Request headers kept: User-Agent, Accept, Accept-Language, Content-Type, X-Requested-With, Referer / Origin
 *   (pointed back at the real scheme + port, as the venue expects), Cookie (the phone's + the ones kept on the
 *   watch).
 *   Answer headers kept: Content-Type, Content-Encoding, Location, Set-Cookie (made HTTP-safe); Cache-Control:
 *   no-store added. Everything else (HSTS, CSP, …) is dropped on purpose.
 */
#include "relay.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#if defined(CONFIG_MBEDTLS_CERTIFICATE_BUNDLE)
#  include "esp_crt_bundle.h"
#endif

#include "portal_form.h"
#include "signin.h"

static const char *TAG = "relay";

#define RL_HOSTS      16
#define RL_HOST_MAX   72
#define RL_JAR        768
#define RL_URL_MAX    1024
#define RL_SETC       6                   /* Set-Cookie headers relayed per answer (more -> kept on the watch) */
#define RL_SETC_MAX   512
#define RL_TEXT_CAP   (96 * 1024)         /* a page / script we rewrite whole (PSRAM)                   */
#define RL_POST_MAX   8192
#define RL_TMO_MS     8000

typedef struct {
    char     host[RL_HOST_MAX];           /* lower case, no port                                        */
    bool     tls;                         /* fetch over HTTPS                                           */
    uint16_t port;                        /* 0 = the scheme's default                                   */
    uint32_t used;                        /* LRU stamp                                                  */
    char     jar[RL_JAR];                 /* cookies the phone can't keep on HTTP (__Host- / __Secure-)  */
} rl_host_t;

typedef struct {
    uint32_t   link;                      /* nocsif_signin_link_id() the table belongs to               */
    uint32_t   tick;
    rl_host_t  h[RL_HOSTS];
    rl_host_t *cur;                       /* the host of the request in flight                          */
    char host[RL_HOST_MAX];               /* that host, lower case, no port                             */
    char url[RL_URL_MAX], loc[RL_URL_MAX], out_loc[RL_URL_MAX];
    char ctype[96], cenc[32], status[40];
    char setc[RL_SETC][RL_SETC_MAX];
    int  nsetc;
    char ua[200], accept[200], alang[96], ctin[96], xrw[48], ref[RL_URL_MAX], origin[200], tmp[RL_URL_MAX];
    char pcookie[1024], cookie[1536];
    char *text;                           /* [RL_TEXT_CAP + 1]                                          */
    char *post;                           /* [RL_POST_MAX + 1]                                          */
} rl_t;

static rl_t *s_rl;                        /* PSRAM; only the httpd task touches it (reset: same task or stopped) */

static void scpy(char *d, size_t n, const char *s) { snprintf(d, n, "%s", s ? s : ""); }

static bool ci_has(const char *s, const char *needle)   /* no portable strcasestr in this newlib */
{
    const size_t n = strlen(needle);
    for (; *s; s++) if (!strncasecmp(s, needle, n)) return true;
    return false;
}

/* ---- hosts ------------------------------------------------------------------------------------ */
static void host_key(const char *in, char *out, size_t n)
{
    size_t o = 0;
    for (; in && *in && *in != ':' && *in != '/' && o + 1 < n; in++) out[o++] = (char)tolower((unsigned char)*in);
    out[o] = '\0';
}

static rl_host_t *rl_find(rl_t *r, const char *host)
{
    char k[RL_HOST_MAX];
    host_key(host, k, sizeof k);
    for (int i = 0; i < RL_HOSTS; i++) if (r->h[i].host[0] && !strcmp(r->h[i].host, k)) return &r->h[i];
    return NULL;
}

/* Find or take a slot (least recently used, never the one in flight). */
static rl_host_t *rl_get(rl_t *r, const char *host)
{
    rl_host_t *e = rl_find(r, host);
    if (!e) {
        for (int i = 0; i < RL_HOSTS; i++) {
            rl_host_t *x = &r->h[i];
            if (x == r->cur) continue;
            if (!x->host[0]) { e = x; break; }
            if (!e || x->used < e->used) e = x;
        }
        if (!e) return NULL;
        memset(e, 0, sizeof *e);
        host_key(host, e->host, sizeof e->host);
    }
    e->used = ++r->tick;
    return e;
}

/* A rewritten link said where this host really is. */
static void rl_seen(const char *host, int port, bool tls, void *ctx)
{
    rl_t *r = (rl_t *)ctx;
    rl_host_t *e = rl_get(r, host);
    if (e) { e->tls = tls; e->port = (uint16_t)port; }
}

/* "scheme://host[:port]" for a known host. */
static void rl_origin(const rl_host_t *e, const char *host, char *out, size_t n)
{
    const bool tls = e && e->tls;
    if (e && e->port) snprintf(out, n, "%s://%s:%u", tls ? "https" : "http", host, (unsigned)e->port);
    else              snprintf(out, n, "%s://%s", tls ? "https" : "http", host);
}

/* Referer / Origin "http://H/…" -> the real "https://H[:port]/…", as the venue's own page would have sent it. */
static void rl_restore_ref(rl_t *r, char *v, size_t n)
{
    if (strncasecmp(v, "http://", 7)) return;
    char h[RL_HOST_MAX];
    pf_host_of(v, h, sizeof h);
    rl_host_t *e = rl_find(r, h);
    if (!e || (!e->tls && !e->port)) return;
    const char *rest = v + 7;
    while (*rest && *rest != '/' && *rest != '?' && *rest != '#') rest++;
    char o[160];
    rl_origin(e, h, o, sizeof o);
    snprintf(r->tmp, sizeof r->tmp, "%s%s", o, rest);
    scpy(v, n, r->tmp);
}

/* ---- the upstream request ----------------------------------------------------------------------- */
static esp_err_t rl_evt(esp_http_client_event_t *e)
{
    rl_t *r = (rl_t *)e->user_data;
    if (!r || e->event_id != HTTP_EVENT_ON_HEADER || !e->header_key || !e->header_value) return ESP_OK;
    const char *k = e->header_key, *v = e->header_value;
    if (!strcasecmp(k, "Location"))              scpy(r->loc, sizeof r->loc, v);
    else if (!strcasecmp(k, "Content-Type"))     scpy(r->ctype, sizeof r->ctype, v);
    else if (!strcasecmp(k, "Content-Encoding")) scpy(r->cenc, sizeof r->cenc, v);
    else if (!strcasecmp(k, "Set-Cookie")) {
        /* The phone keeps what it can (made HTTP-safe); the rest stays on the watch and goes upstream for it. */
        if (r->nsetc < RL_SETC && pf_cookie_downgrade(v, r->setc[r->nsetc], RL_SETC_MAX)) r->nsetc++;
        else if (r->cur) pf_jar_add(r->cur->jar, sizeof r->cur->jar, v);
    }
    return ESP_OK;
}

static void hdr_in(httpd_req_t *req, const char *k, char *out, size_t n)
{
    out[0] = '\0';
    if (httpd_req_get_hdr_value_len(req, k) > 0) httpd_req_get_hdr_value_str(req, k, out, n);
}

/* Cookie for the venue: the phone's, plus the ones kept on the watch for this host. */
static void rl_cookie(rl_t *r)
{
    scpy(r->cookie, sizeof r->cookie, r->pcookie);
    if (!r->cur) return;
    const char *p = r->cur->jar;
    char one[RL_SETC_MAX];
    while (*p) {
        const char *next = strstr(p, "; ");
        size_t n = next ? (size_t)(next - p) : strlen(p);
        if (n < sizeof one) { memcpy(one, p, n); one[n] = '\0'; pf_jar_add(r->cookie, sizeof r->cookie, one); }
        if (!next) break;
        p = next + 2;
    }
}

static esp_http_client_handle_t rl_open(rl_t *r, httpd_req_t *req, bool tls, bool post, int blen, int *status)
{
    const uint16_t port = r->cur ? r->cur->port : 0;
    if (port) snprintf(r->url, sizeof r->url, "%s://%s:%u%s", tls ? "https" : "http", r->host, (unsigned)port, req->uri);
    else      snprintf(r->url, sizeof r->url, "%s://%s%s", tls ? "https" : "http", r->host, req->uri);
    r->loc[0] = r->ctype[0] = r->cenc[0] = '\0';
    r->nsetc = 0;
    esp_http_client_config_t cfg = {
        .url = r->url,
        .method = post ? HTTP_METHOD_POST : HTTP_METHOD_GET,
        .timeout_ms = RL_TMO_MS,
        .disable_auto_redirect = true,
        .event_handler = rl_evt,
        .user_data = r,
        .buffer_size = 2048,
        .buffer_size_tx = 2048,
        .user_agent = r->ua[0] ? r->ua : "Mozilla/5.0",
        .keep_alive_enable = false,
#if defined(CONFIG_MBEDTLS_CERTIFICATE_BUNDLE)
        .crt_bundle_attach = esp_crt_bundle_attach,
#endif
    };
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c) return NULL;
    if (r->accept[0]) esp_http_client_set_header(c, "Accept", r->accept);
    if (r->alang[0])  esp_http_client_set_header(c, "Accept-Language", r->alang);
    if (r->xrw[0])    esp_http_client_set_header(c, "X-Requested-With", r->xrw);
    if (r->ref[0])    esp_http_client_set_header(c, "Referer", r->ref);
    if (r->origin[0]) esp_http_client_set_header(c, "Origin", r->origin);
    if (post)         esp_http_client_set_header(c, "Content-Type", r->ctin[0] ? r->ctin : "application/x-www-form-urlencoded");
    rl_cookie(r);
    if (r->cookie[0]) esp_http_client_set_header(c, "Cookie", r->cookie);
    *status = -1;
    if (esp_http_client_open(c, post ? blen : 0) == ESP_OK &&
        (!post || blen == 0 || esp_http_client_write(c, r->post, blen) == blen) &&
        esp_http_client_fetch_headers(c) >= 0)
        *status = esp_http_client_get_status_code(c);
    if (*status <= 0) {
        esp_http_client_cleanup(c);
        return NULL;
    }
    return c;
}

/* ---- the answer to the phone -------------------------------------------------------------------- */
static const char *reason(int st)
{
    switch (st) {
    case 200: return "OK";                 case 201: return "Created";
    case 204: return "No Content";         case 301: return "Moved Permanently";
    case 302: return "Found";              case 303: return "See Other";
    case 304: return "Not Modified";       case 307: return "Temporary Redirect";
    case 308: return "Permanent Redirect"; case 400: return "Bad Request";
    case 401: return "Unauthorized";       case 403: return "Forbidden";
    case 404: return "Not Found";          case 500: return "Internal Server Error";
    default:  return "Relayed";
    }
}

static bool is_text(const char *ct)
{
    if (!ct[0]) return true;   /* no type given: a page, most likely */
    return ci_has(ct, "text/") || ci_has(ct, "javascript") || ci_has(ct, "json") || ci_has(ct, "xml") ||
           ci_has(ct, "x-www-form-urlencoded");
}

static void send_note(httpd_req_t *req, const char *status, const char *msg)
{
    char b[512];
    snprintf(b, sizeof b,
             "<!doctype html><meta name=viewport content='width=device-width,initial-scale=1'>"
             "<body style='font-family:sans-serif;max-width:30em;margin:3em auto;text-align:center'>"
             "<h3>Wi-Fi sign-in page</h3><p>%s</p>", msg);
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "text/html");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_send(req, b, HTTPD_RESP_USE_STRLEN);
}

static bool rl_alloc(void)
{
    if (s_rl) return true;
    rl_t *r = heap_caps_calloc(1, sizeof *r, MALLOC_CAP_SPIRAM);
    if (!r) return false;
    r->text = heap_caps_malloc(RL_TEXT_CAP + 1, MALLOC_CAP_SPIRAM);
    r->post = heap_caps_malloc(RL_POST_MAX + 1, MALLOC_CAP_SPIRAM);
    if (!r->text || !r->post) { heap_caps_free(r->text); heap_caps_free(r->post); heap_caps_free(r); return false; }
    s_rl = r;
    return true;
}

static bool host_ok(const char *h)
{
    if (!h[0]) return false;
    for (; *h; h++)
        if (!isalnum((unsigned char)*h) && *h != '.' && *h != '-' && *h != '_' && *h != ':') return false;
    return true;
}

esp_err_t nocsif_relay_handle(httpd_req_t *req)
{
    if (!rl_alloc()) { send_note(req, "503 Service Unavailable", "The watch is short of memory - try again."); return ESP_OK; }
    rl_t *r = s_rl;
    const uint32_t link = nocsif_signin_link_id();
    if (link != r->link) {                        /* another network: nothing learned on the old one applies */
        memset(r->h, 0, sizeof r->h);
        r->link = link;
    }
    r->cur = NULL;
    hdr_in(req, "Host", r->tmp, sizeof r->tmp);
    if (!host_ok(r->tmp)) { send_note(req, "400 Bad Request", "Open any web address to reach the sign-in page."); return ESP_OK; }
    host_key(r->tmp, r->host, sizeof r->host);

    const bool post = req->method == HTTP_POST;
    int blen = 0;
    if (post) {
        if (req->content_len > RL_POST_MAX) { send_note(req, "413 Payload Too Large", "That form is too large to relay."); return ESP_OK; }
        while (blen < (int)req->content_len) {
            int n = httpd_req_recv(req, r->post + blen, req->content_len - blen);
            if (n <= 0) break;
            blen += n;
        }
        r->post[blen] = '\0';
    }
    hdr_in(req, "User-Agent", r->ua, sizeof r->ua);
    hdr_in(req, "Accept", r->accept, sizeof r->accept);
    hdr_in(req, "Accept-Language", r->alang, sizeof r->alang);
    hdr_in(req, "Content-Type", r->ctin, sizeof r->ctin);
    hdr_in(req, "X-Requested-With", r->xrw, sizeof r->xrw);
    hdr_in(req, "Referer", r->ref, sizeof r->ref);
    hdr_in(req, "Origin", r->origin, sizeof r->origin);
    hdr_in(req, "Cookie", r->pcookie, sizeof r->pcookie);
    rl_restore_ref(r, r->ref, sizeof r->ref);
    rl_restore_ref(r, r->origin, sizeof r->origin);

    r->cur = rl_get(r, r->host);
    bool tls = r->cur && r->cur->tls;
    int st = -1;
    esp_http_client_handle_t c = rl_open(r, req, tls, post, blen, &st);
    if (!c && !tls) {                             /* plain HTTP refused: a host that only speaks HTTPS */
        tls = true;
        c = rl_open(r, req, true, post, blen, &st);
    }
    const char *q = strchr(req->uri, '?');        /* never log a query: it may carry what the owner typed */
    char pstr[8] = "";
    if (r->cur && r->cur->port) snprintf(pstr, sizeof pstr, ":%u", (unsigned)r->cur->port);
    ESP_LOGI(TAG, "%s %s://%s%s%.*s%s -> %d", post ? "POST" : "GET", tls ? "https" : "http", r->host, pstr,
             q ? (int)(q - req->uri) : (int)strlen(req->uri), req->uri, q ? "?..." : "", st);
    if (!c) {
        send_note(req, "502 Bad Gateway", tls
            ? "The watch couldn't open this secure sign-in page (no answer, or its certificate couldn't be checked)."
            : "The watch couldn't reach the sign-in page. Try again in a moment.");
        r->cur = NULL;
        return ESP_OK;
    }
    if (tls && r->cur) r->cur->tls = true;

    snprintf(r->status, sizeof r->status, "%d %s", st, reason(st));
    httpd_resp_set_status(req, r->status);
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    for (int i = 0; i < r->nsetc; i++) httpd_resp_set_hdr(req, "Set-Cookie", r->setc[i]);

    const bool redirect = (st == 301 || st == 302 || st == 303 || st == 307 || st == 308) && r->loc[0];
    if (redirect) {
        pf_url_join(r->url, r->loc, r->out_loc, sizeof r->out_loc);
        pf_https_downgrade(r->out_loc, strlen(r->out_loc), rl_seen, r);
        httpd_resp_set_hdr(req, "Location", r->out_loc);
        httpd_resp_set_type(req, "text/html");
        httpd_resp_send(req, "", 0);
    } else {
        httpd_resp_set_type(req, r->ctype[0] ? r->ctype : "text/html");
        if (r->cenc[0]) httpd_resp_set_hdr(req, "Content-Encoding", r->cenc);
        int got = 0, n;
        if (!r->cenc[0] && is_text(r->ctype)) {
            while (got < RL_TEXT_CAP && (n = esp_http_client_read(c, r->text + got, RL_TEXT_CAP - got)) > 0) got += n;
            size_t len = pf_https_downgrade(r->text, (size_t)got, rl_seen, r);
            if (got < RL_TEXT_CAP) {
                httpd_resp_send(req, r->text, (ssize_t)len);
            } else {                              /* bigger than the buffer: the rest goes through as-is */
                httpd_resp_send_chunk(req, r->text, (ssize_t)len);
                while ((n = esp_http_client_read(c, r->text, 2048)) > 0)
                    if (httpd_resp_send_chunk(req, r->text, n) != ESP_OK) break;
                httpd_resp_send_chunk(req, NULL, 0);
            }
        } else {                                  /* images, fonts, compressed: stream untouched */
            while ((n = esp_http_client_read(c, r->text, 4096)) > 0)
                if (httpd_resp_send_chunk(req, r->text, n) != ESP_OK) break;
            httpd_resp_send_chunk(req, NULL, 0);
        }
    }
    esp_http_client_close(c);
    esp_http_client_cleanup(c);
    r->cur = NULL;
    nocsif_signin_recheck_soon();                 /* the sign-in may have just authorised the watch */
    return ESP_OK;
}

void nocsif_relay_reset(void)
{
    rl_t *r = s_rl;
    if (!r) return;
    s_rl = NULL;
    heap_caps_free(r->text);
    heap_caps_free(r->post);
    memset(r, 0, sizeof *r);                      /* cookies kept on the watch go with it */
    heap_caps_free(r);
}
