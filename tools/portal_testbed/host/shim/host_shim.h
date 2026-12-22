/*
 * NocSif bench: host stand-ins for the few ESP-IDF / FreeRTOS / NocSif calls signin.c makes, so the real
 * sign-in engine runs on the PC against the test portal (tools/portal_testbed/host/run_host.py).
 *
 * Single-threaded on purpose: a "task" runs inline when it is created, a timer fires only when the harness
 * says so, and a mutex that is taken twice without a give aborts (on the watch that is a deadlock).
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef int esp_err_t;
#define ESP_OK    0
#define ESP_FAIL  (-1)

/* harness controls */
void        host_set_connected(bool on);
void        host_set_gateway(const char *gw);       /* "127.0.0.1:8081": the router-root fallback  */
void        host_set_ssid(const char *ssid);
void        host_set_trmode(bool on);
bool        host_timer_fire(const char *name);      /* fire an armed timer now; false if not armed */
const char *host_log_text(void);                    /* everything the engine logged since the clear */
void        host_log_clear(void);
int         host_resyncs(void);                      /* time re-sync + weather kicks (online edges)  */
void        host_log_line(char level, const char *tag, const char *fmt, ...);
/* Relay bench: send EVERY host to this "ip:port" (NULL/"" = off) and tell it the scheme in X-Bench-Scheme.
 * While routed, https:// works, except to a host with "badcert" in its name (a certificate the watch can't
 * check); plain http:// to a host starting "tlsonly." is refused (a venue host that only speaks HTTPS). */
void        host_set_route(const char *hostport);
