/*
 * NocSif bench: host implementations of the stand-ins in shim/ (see host_shim.h). Plain HTTP over sockets,
 * inline "tasks", harness-fired timers, an in-memory settings store, and a log capture the harness searches
 * for anything the owner typed (it must never be logged).
 */
#include "host_shim.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "freertos/idf_additions.h"
#include "esp_timer.h"
#include "esp_http_client.h"
#include "wifi.h"
#include "weather.h"
#include "settings.h"
#include "trmode.h"
#include "reliability.h"

#ifdef _WIN32
#  include <winsock2.h>
#  include <ws2tcpip.h>
#  include <windows.h>
typedef SOCKET sock_t;
#  define SOCK_BAD INVALID_SOCKET
#  define sock_close closesocket
static void sleep_ms(unsigned ms) { Sleep(ms); }
#else
#  include <netdb.h>
#  include <sys/socket.h>
#  include <sys/time.h>
#  include <unistd.h>
typedef int sock_t;
#  define SOCK_BAD (-1)
#  define sock_close close
static void sleep_ms(unsigned ms) { usleep(ms * 1000u); }
#endif

/* ---- harness state ------------------------------------------------------------------------------ */
static bool s_conn = true, s_tr;
static char s_gw[64] = "127.0.0.1", s_ssid[33] = "Bench Net";
static int  s_resyncs;
static char *s_log;
static size_t s_log_len, s_log_cap;

void host_set_connected(bool on)      { s_conn = on; }
void host_set_gateway(const char *gw) { snprintf(s_gw, sizeof s_gw, "%s", gw ? gw : ""); }
void host_set_ssid(const char *ssid)  { snprintf(s_ssid, sizeof s_ssid, "%s", ssid ? ssid : ""); }
void host_set_trmode(bool on)         { s_tr = on; }

static char s_route_host[64], s_route_port[8];
void host_set_route(const char *hp)
{
    s_route_host[0] = s_route_port[0] = '\0';
    if (!hp || !hp[0]) return;
    const char *c = strchr(hp, ':');
    snprintf(s_route_host, sizeof s_route_host, "%.*s", c ? (int)(c - hp) : (int)strlen(hp), hp);
    snprintf(s_route_port, sizeof s_route_port, "%s", c ? c + 1 : "80");
}
int  host_resyncs(void)               { return s_resyncs; }

void host_log_clear(void) { s_log_len = 0; if (s_log) s_log[0] = '\0'; }
const char *host_log_text(void) { return s_log ? s_log : ""; }

void host_log_line(char level, const char *tag, const char *fmt, ...)
{
    char line[1024];
    int n = snprintf(line, sizeof line, "%c (%s) ", level, tag);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line + n, sizeof line - (size_t)n, fmt, ap);
    va_end(ap);
    printf("    | %s\n", line);
    size_t l = strlen(line);
    if (s_log_len + l + 2 > s_log_cap) {
        s_log_cap = (s_log_len + l + 2) * 2;
        s_log = realloc(s_log, s_log_cap);
    }
    memcpy(s_log + s_log_len, line, l);
    s_log_len += l;
    s_log[s_log_len++] = '\n';
    s_log[s_log_len] = '\0';
}

/* ---- FreeRTOS ----------------------------------------------------------------------------------- */
struct host_mutex { int held; };

SemaphoreHandle_t xSemaphoreCreateMutex(void) { return calloc(1, sizeof(struct host_mutex)); }

BaseType_t xSemaphoreTake(SemaphoreHandle_t m, TickType_t wait)
{
    if (!m) return pdFALSE;
    if (m->held) {
        if (wait == portMAX_DELAY) {   /* single thread: nobody will ever give it back */
            fprintf(stderr, "FATAL: mutex taken twice with portMAX_DELAY (a deadlock on the watch)\n");
            abort();
        }
        return pdFALSE;
    }
    m->held = 1;
    return pdTRUE;
}

BaseType_t xSemaphoreGive(SemaphoreHandle_t m)
{
    if (!m || !m->held) { fprintf(stderr, "FATAL: give of a mutex that isn't held\n"); abort(); }
    m->held = 0;
    return pdTRUE;
}

void vTaskDelay(TickType_t ticks) { sleep_ms(ticks); }

BaseType_t xTaskCreateWithCaps(TaskFunction_t fn, const char *name, uint32_t stack, void *arg,
                               UBaseType_t prio, TaskHandle_t *out, uint32_t caps)
{
    (void)name; (void)stack; (void)prio; (void)caps;
    if (out) *out = NULL;
    fn(arg);
    return pdPASS;
}

void vTaskDeleteWithCaps(TaskHandle_t t) { (void)t; }

/* ---- timers ------------------------------------------------------------------------------------- */
struct host_timer { esp_timer_cb_t cb; void *arg; const char *name; bool active; struct host_timer *next; };
static struct host_timer *s_timers;

esp_err_t esp_timer_create(const esp_timer_create_args_t *a, esp_timer_handle_t *out)
{
    struct host_timer *t = calloc(1, sizeof *t);
    t->cb = a->callback; t->arg = a->arg; t->name = a->name;
    t->next = s_timers; s_timers = t;
    *out = t;
    return ESP_OK;
}
esp_err_t esp_timer_start_once(esp_timer_handle_t t, uint64_t us) { (void)us; if (t) t->active = true; return ESP_OK; }
esp_err_t esp_timer_stop(esp_timer_handle_t t)                    { if (t) t->active = false; return ESP_OK; }
bool      esp_timer_is_active(esp_timer_handle_t t)               { return t && t->active; }
int64_t   esp_timer_get_time(void)                                { return (int64_t)clock() * (1000000 / CLOCKS_PER_SEC); }

bool host_timer_fire(const char *name)
{
    for (struct host_timer *t = s_timers; t; t = t->next)
        if (t->name && !strcmp(t->name, name)) {
            if (!t->active) return false;
            t->active = false;
            t->cb(t->arg);
            return true;
        }
    return false;
}

/* ---- NocSif stand-ins --------------------------------------------------------------------------- */
bool        nocsif_wifi_connected(void)           { return s_conn; }
const char *nocsif_wifi_saved_ssid(void)          { return s_ssid; }
const char *nocsif_wifi_gateway_str(void)         { return s_gw; }
void        nocsif_wifi_request_time_resync(void) { s_resyncs++; }
void        nocsif_weather_request_refresh(bool f) { (void)f; s_resyncs++; }
bool        nocsif_trmode_active(void)            { return s_tr; }
bool        nocsif_reliability_safe_mode(void)    { return false; }

static struct { char k[16]; int32_t v; } s_kv[32];
static int s_nkv;
int32_t nocsif_settings_get_i32(const char *key, int32_t dflt)
{
    for (int i = 0; i < s_nkv; i++) if (!strcmp(s_kv[i].k, key)) return s_kv[i].v;
    return dflt;
}
esp_err_t nocsif_settings_set_i32(const char *key, int32_t val)
{
    for (int i = 0; i < s_nkv; i++) if (!strcmp(s_kv[i].k, key)) { s_kv[i].v = val; return ESP_OK; }
    if (s_nkv < 32) { snprintf(s_kv[s_nkv].k, sizeof s_kv[0].k, "%s", key); s_kv[s_nkv++].v = val; }
    return ESP_OK;
}

/* ---- HTTP client (plain HTTP/1.1, Connection: close) -------------------------------------------- */
struct esp_http_client {
    char host[128], port[8], path[1024];
    bool https;
    int  method, timeout_ms;
    http_event_handle_cb cb;
    void *ud;
    char ua[200];
    char hdrs[3072];
    sock_t s;
    int  status;
    long clen, got;
    char buf[16384];
    int  blen, bpos;
};

static void net_init(void)
{
#ifdef _WIN32
    static bool done;
    if (!done) { WSADATA w; WSAStartup(MAKEWORD(2, 2), &w); done = true; }
#endif
}

esp_http_client_handle_t esp_http_client_init(const esp_http_client_config_t *cfg)
{
    net_init();
    struct esp_http_client *c = calloc(1, sizeof *c);
    c->s = SOCK_BAD;
    c->method = cfg->method;
    c->timeout_ms = cfg->timeout_ms ? cfg->timeout_ms : 5000;
    c->cb = cfg->event_handler;
    c->ud = cfg->user_data;
    snprintf(c->ua, sizeof c->ua, "%s", cfg->user_agent ? cfg->user_agent : "host");
    const char *u = cfg->url, *p;
    if (!strncasecmp(u, "https://", 8)) { c->https = true; u += 8; }
    else if (!strncasecmp(u, "http://", 7)) u += 7;
    size_t hl = strcspn(u, "/?#");
    char hp[160];
    snprintf(hp, sizeof hp, "%.*s", (int)hl, u);
    if ((p = strchr(hp, ':'))) {
        snprintf(c->host, sizeof c->host, "%.*s", (int)(p - hp), hp);
        snprintf(c->port, sizeof c->port, "%s", p + 1);
    } else {
        snprintf(c->host, sizeof c->host, "%s", hp);
        snprintf(c->port, sizeof c->port, "%s", c->https ? "443" : "80");
    }
    snprintf(c->path, sizeof c->path, "%s", u[hl] == '/' ? u + hl : "/");
    if (u[hl] == '?') snprintf(c->path, sizeof c->path, "/%s", u + hl);
    char *h = strchr(c->path, '#');
    if (h) *h = '\0';
    return c;
}

esp_err_t esp_http_client_set_header(esp_http_client_handle_t c, const char *k, const char *v)
{
    size_t n = strlen(c->hdrs);
    snprintf(c->hdrs + n, sizeof c->hdrs - n, "%s: %s\r\n", k, v);
    return ESP_OK;
}

static bool send_all(sock_t s, const char *b, int n)
{
    while (n > 0) {
        int w = send(s, b, n, 0);
        if (w <= 0) return false;
        b += w; n -= w;
    }
    return true;
}

esp_err_t esp_http_client_open(esp_http_client_handle_t c, int write_len)
{
    const char *chost = c->host, *cport = c->port;
    const bool routed = s_route_host[0] != '\0';
    if (routed) {
        if (c->https && strstr(c->host, "badcert")) return ESP_FAIL;          /* certificate can't be checked */
        if (!c->https && !strncmp(c->host, "tlsonly.", 8)) return ESP_FAIL;   /* plain HTTP refused          */
        chost = s_route_host;
        cport = s_route_port;
    } else if (c->https) {
        return ESP_FAIL;   /* no TLS here: like a certificate the watch can't check */
    }
    struct addrinfo hints = { 0 }, *res = NULL;
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(chost, cport, &hints, &res) != 0 || !res) return ESP_FAIL;
    c->s = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (c->s == SOCK_BAD) { freeaddrinfo(res); return ESP_FAIL; }
#ifdef _WIN32
    DWORD tmo = (DWORD)c->timeout_ms;
    setsockopt(c->s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&tmo, sizeof tmo);
    setsockopt(c->s, SOL_SOCKET, SO_SNDTIMEO, (const char *)&tmo, sizeof tmo);
#else
    struct timeval tv = { c->timeout_ms / 1000, (c->timeout_ms % 1000) * 1000 };
    setsockopt(c->s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(c->s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
#endif
    int rc = connect(c->s, res->ai_addr, (int)res->ai_addrlen);
    freeaddrinfo(res);
    if (rc != 0) { sock_close(c->s); c->s = SOCK_BAD; return ESP_FAIL; }
    static char req[8192];
    const bool defport = !strcmp(c->port, c->https ? "443" : "80");
    int n = snprintf(req, sizeof req, "%s %s HTTP/1.1\r\nHost: %s%s%s\r\nUser-Agent: %s\r\n%s%s%s",
                     c->method == HTTP_METHOD_POST ? "POST" : "GET", c->path, c->host,
                     defport ? "" : ":", defport ? "" : c->port, c->ua, c->hdrs,
                     routed ? "X-Bench-Scheme: " : "", routed ? (c->https ? "https\r\n" : "http\r\n") : "");
    if (c->method == HTTP_METHOD_POST) n += snprintf(req + n, sizeof req - (size_t)n, "Content-Length: %d\r\n", write_len);
    n += snprintf(req + n, sizeof req - (size_t)n, "Connection: close\r\n\r\n");
    return send_all(c->s, req, n) ? ESP_OK : ESP_FAIL;
}

int esp_http_client_write(esp_http_client_handle_t c, const char *buf, int len)
{
    return (c->s != SOCK_BAD && send_all(c->s, buf, len)) ? len : -1;
}

int64_t esp_http_client_fetch_headers(esp_http_client_handle_t c)
{
    c->status = 0; c->clen = -1; c->got = 0; c->blen = c->bpos = 0;
    if (c->s == SOCK_BAD) return ESP_FAIL;
    char *end = NULL;
    while (!end) {
        if (c->blen >= (int)sizeof c->buf - 1) return ESP_FAIL;
        int r = recv(c->s, c->buf + c->blen, (int)sizeof c->buf - 1 - c->blen, 0);
        if (r <= 0) return ESP_FAIL;
        c->blen += r;
        c->buf[c->blen] = '\0';
        end = strstr(c->buf, "\r\n\r\n");
    }
    *end = '\0';
    c->bpos = (int)(end - c->buf) + 4;
    char *line = c->buf, *nl = strstr(line, "\r\n");
    if (nl) *nl = '\0';
    if (sscanf(line, "HTTP/%*d.%*d %d", &c->status) != 1) c->status = 0;
    for (line = nl ? nl + 2 : NULL; line && *line; line = nl ? nl + 2 : NULL) {
        nl = strstr(line, "\r\n");
        if (nl) *nl = '\0';
        char *colon = strchr(line, ':');
        if (!colon) continue;
        *colon = '\0';
        char *v = colon + 1;
        while (*v == ' ') v++;
        if (!strcasecmp(line, "Content-Length")) c->clen = atol(v);
        if (c->cb) {
            esp_http_client_event_t e = { .event_id = HTTP_EVENT_ON_HEADER, .client = c, .user_data = c->ud,
                                          .header_key = line, .header_value = v };
            c->cb(&e);
        }
    }
    return c->clen >= 0 ? c->clen : 0;
}

int esp_http_client_get_status_code(esp_http_client_handle_t c) { return c->status; }

int esp_http_client_read(esp_http_client_handle_t c, char *buf, int len)
{
    if (c->clen >= 0 && c->got >= c->clen) return 0;
    int n = 0;
    if (c->bpos < c->blen) {
        n = c->blen - c->bpos;
        if (n > len) n = len;
        memcpy(buf, c->buf + c->bpos, (size_t)n);
        c->bpos += n;
    } else if (c->s != SOCK_BAD) {
        n = recv(c->s, buf, len, 0);
        if (n < 0) n = 0;
    }
    c->got += n;
    return n;
}

esp_err_t esp_http_client_close(esp_http_client_handle_t c)
{
    if (c->s != SOCK_BAD) { sock_close(c->s); c->s = SOCK_BAD; }
    return ESP_OK;
}

esp_err_t esp_http_client_cleanup(esp_http_client_handle_t c) { esp_http_client_close(c); free(c); return ESP_OK; }
