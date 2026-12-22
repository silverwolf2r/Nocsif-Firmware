#pragma once
/* Stand-in for ESP-IDF's esp_http_server: one request the bench builds by hand (a "phone" request) and the
 * answer the handler gives, captured for checking. Only the calls the Travel Router relay (relay.c) makes. */
#include <stdbool.h>
#include <stddef.h>
#include <sys/types.h>
#include "host_shim.h"

#define ESP_ERR_HTTPD_RESP_HDR  0xb005
#define HTTPD_RESP_USE_STRLEN   -1
#define HTTPD_MAX_RESP_HDRS     12      /* gateway.c http_start: max_resp_headers */

typedef enum { HTTP_DELETE = 0, HTTP_GET = 1, HTTP_HEAD = 2, HTTP_POST = 3 } httpd_method_t;

typedef struct httpd_req {
    int    method;
    char   uri[512];
    size_t content_len;
    /* bench: the request */
    const char *in_hdrs;                 /* "Key: value\r\n…"                                   */
    const char *in_body;
    size_t      in_pos;
    /* bench: the answer */
    char   status[48], ctype[128];
    char   hk[HTTPD_MAX_RESP_HDRS][32];
    char   hv[HTTPD_MAX_RESP_HDRS][1100];
    int    nh, sends, chunks;
    bool   hdr_refused, done;
    char  *body;
    size_t blen, bcap;
} httpd_req_t;

size_t    httpd_req_get_hdr_value_len(httpd_req_t *r, const char *field);
esp_err_t httpd_req_get_hdr_value_str(httpd_req_t *r, const char *field, char *val, size_t val_size);
int       httpd_req_recv(httpd_req_t *r, char *buf, size_t buf_len);
esp_err_t httpd_resp_set_status(httpd_req_t *r, const char *status);
esp_err_t httpd_resp_set_type(httpd_req_t *r, const char *type);
esp_err_t httpd_resp_set_hdr(httpd_req_t *r, const char *field, const char *value);
esp_err_t httpd_resp_send(httpd_req_t *r, const char *buf, ssize_t buf_len);
esp_err_t httpd_resp_send_chunk(httpd_req_t *r, const char *buf, ssize_t buf_len);
