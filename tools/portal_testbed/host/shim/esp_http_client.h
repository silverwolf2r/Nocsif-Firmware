#pragma once
/* Plain-HTTP (no TLS) stand-in for ESP-IDF's esp_http_client: the calls and event the sign-in engine uses.
 * An https:// URL fails to open, like a portal whose certificate the watch can't check. */
#include "host_shim.h"

typedef struct esp_http_client *esp_http_client_handle_t;

typedef enum { HTTP_METHOD_GET = 0, HTTP_METHOD_POST, HTTP_METHOD_HEAD } esp_http_client_method_t;

typedef enum {
    HTTP_EVENT_ERROR = 0,
    HTTP_EVENT_ON_CONNECTED,
    HTTP_EVENT_HEADERS_SENT,
    HTTP_EVENT_ON_HEADER,
    HTTP_EVENT_ON_DATA,
    HTTP_EVENT_ON_FINISH,
    HTTP_EVENT_DISCONNECTED,
    HTTP_EVENT_REDIRECT,
} esp_http_client_event_id_t;

typedef struct esp_http_client_event {
    esp_http_client_event_id_t event_id;
    esp_http_client_handle_t   client;
    void                      *data;
    int                        data_len;
    void                      *user_data;
    char                      *header_key;
    char                      *header_value;
} esp_http_client_event_t;

typedef esp_err_t (*http_event_handle_cb)(esp_http_client_event_t *evt);

typedef struct {
    const char              *url;
    esp_http_client_method_t method;
    int                      timeout_ms;
    bool                     disable_auto_redirect;
    http_event_handle_cb     event_handler;
    void                    *user_data;
    int                      buffer_size;
    int                      buffer_size_tx;
    const char              *user_agent;
    bool                     keep_alive_enable;
} esp_http_client_config_t;

esp_http_client_handle_t esp_http_client_init(const esp_http_client_config_t *cfg);
esp_err_t esp_http_client_set_header(esp_http_client_handle_t c, const char *key, const char *value);
esp_err_t esp_http_client_open(esp_http_client_handle_t c, int write_len);
int       esp_http_client_write(esp_http_client_handle_t c, const char *buf, int len);
int64_t   esp_http_client_fetch_headers(esp_http_client_handle_t c);
int       esp_http_client_get_status_code(esp_http_client_handle_t c);
int       esp_http_client_read(esp_http_client_handle_t c, char *buf, int len);
esp_err_t esp_http_client_close(esp_http_client_handle_t c);
esp_err_t esp_http_client_cleanup(esp_http_client_handle_t c);
