/*
 * NocSif — Travel Router "Portal to phone": the venue's sign-in page, relayed to a phone on the watch's hotspot.
 *
 * While the watch's uplink is stuck behind a sign-in page and the owner turned Portal to phone on, the gateway's
 * DNS gate points every name a phone looks up at the watch, and its :80 server hands each request here. The relay
 * fetches the same address from the venue over the watch's own link (the venue then authorises the watch, i.e.
 * everyone behind it) and returns the answer to the phone.
 *
 * HTTPS sign-in pages: the phone only ever talks plain HTTP to the watch (the watch has no certificate for the
 * venue's name), so the relay fetches over HTTPS itself (certificates checked against the bundle) and keeps the
 * phone on http:// links — https:// links, redirects and form targets are rewritten, and the hosts seen that way
 * are remembered as HTTPS for the next request. A non-default port (:8443) is dropped from the link and
 * remembered too: the phone can only reach the watch on :80. Cookies a phone won't keep on plain HTTP
 * (__Host- / __Secure- names) are kept on the watch and sent upstream for it. Known limits: a phone that insists on HTTPS for a name (HSTS
 * preload, a typed https:// address) can't be relayed; pages that build https:// URLs in scripts at run time
 * from pieces may still escape.
 *
 * Runs on the gateway's httpd task (PSRAM stack, sockets + TLS only: no flash, no SD, no NVS). Its state lives in
 * PSRAM, allocated on the first relayed request and freed with nocsif_relay_reset().
 */
#pragma once

#include "esp_err.h"
#include "esp_http_server.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Relay one phone request (GET or POST) to the venue. Always answers the phone (an error page if the venue
 * can't be reached). */
esp_err_t nocsif_relay_handle(httpd_req_t *req);

/* Forget everything (hosts, cookies) and free the buffers. From the httpd task, or once it is stopped. */
void nocsif_relay_reset(void);

#ifdef __cplusplus
}
#endif
