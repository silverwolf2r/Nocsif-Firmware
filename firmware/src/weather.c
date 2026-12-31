/*
 * Weather worker implementation, fetching from Open-Meteo over WiFi. See weather.h
 * for the overall design notes.
 *
 * The worker task parks on a task notification with a periodic timeout: a manual
 * request, or a location/init event, wakes it immediately, while the timeout drives
 * opportunistic auto-refresh — fetching only when a station link already exists and
 * the cache has gone stale. A fetch itself is one blocking HTTP GET to Open-Meteo,
 * parsed with cJSON, with the result published into a spinlock-guarded record for
 * the LVGL-side getters to read.
 */
#include "weather.h"

#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <math.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/idf_additions.h"   /* xTaskCreateWithCaps — the worker's PSRAM stack */
#include "esp_heap_caps.h"

#include "esp_log.h"
#include "esp_timer.h"
#include "esp_http_client.h"
#include "cJSON.h"

#include "wifi.h"
#include "settings.h"
#include "i18n.h"              /* translated weekday names for the forecast day labels */
#include "ltemode.h"        /* nocsif_radios_off(): safe mode, or LTE Mode has the radio */
#include "reliability.h"
#include "flash_safe.h"               /* NOCSIF_WX_STACK_PSRAM (RAM-BUDGET 4a) */
#include "coex.h"                     /* nocsif_viewer_dma_room — fetch beside a web-remote viewer */

static const char *TAG = "nocsif_wx";

/* ---- tunables ---- */
#define WX_TASK_STACK   8192          /* headroom for the HTTP fetch plus JSON parsing */
#define WX_TASK_PRIO    3
#define WX_TICK_MS      60000         /* auto-refresh poll cadence                          */
#define WX_STALE_S      900           /* consider the cache stale after 15 min              */
#define WX_WIFI_WAIT_MS 30000         /* how long a forced refresh waits for a station link: a
                                       * wake is stop -> start -> full scan -> join -> DHCP (8 s
                                       * measured with Bluetooth off, longer time-sliced under
                                       * it), so the old 12 s was a coin flip                 */
#define WX_HTTP_CAP     4096          /* response buffer (the query returns ~1.5 KB)        */
#define WX_MOVE_UD      3000          /* auto-follow: ~0.003° ≈ 300 m min move to re-store  */
#define WX_NOTE_MIN_US  30000000LL    /* auto-follow: ≤ one NVS write per 30 s while moving  */
#define GF_RADIUS_M     150.0f        /* geofence: "home area" radius                        */
#define GF_FETCH_MIN_US 300000000LL   /* geofence: ≤ one enter-triggered fetch per 5 min     */
#define WX_IPGEO_MIN_US 600000000LL   /* IP-geo (no-GPS) TZ/location bootstrap: ≤ 1 / 10 min */
#define WX_IPGEO_RECHECK_US 1800000000LL /* IP-geo re-check on a fresh Wi-Fi link: ≤ 1 / 30 min */
#define WX_ZONE_MOVE_KM   250.0       /* a network / fix this far from the stored location may sit in
                                       * another zone (IP geolocation is city-level, tens of km off) */
#define WX_MAX_TRAVEL_KMH 1000.0      /* faster than an airliner since the last GPS fix = not a real
                                       * move (VPN exit, mis-geolocated IP)                   */
#define WX_SOLAR_MIN_DIFF 120         /* a zone this many minutes off a fix's solar time is not
                                       * that fix's zone (real zones sit within ~1.5 h of it)  */
#define DEG2RAD         0.017453292519943295

/* NVS keys, all under the "nocsif" namespace and 15 characters or fewer. Lat/lon are stored as signed micro-degrees. */
#define K_WX_LAT     "wx_lat"
#define K_WX_LON     "wx_lon"
#define K_WX_HASLOC  "wx_hasloc"
#define K_WX_UNITS   "wx_units"       /* 0 means Fahrenheit/mph (default), 1 means Celsius/km-h */
#define K_WX_GFLAT   "wx_gflat"       /* the geofence anchor point, in micro-degrees */
#define K_WX_GFLON   "wx_gflon"
#define K_WX_GFSET   "wx_gfset"       /* 1 once a home anchor has been learned              */
#define K_WX_KEEP    "wx_keep"        /* 1 = keep the last reading on a failed fetch (dflt) */
#define K_WX_TZOFF   "wx_tzoff"       /* auto-detected UTC offset, minutes (timezone=auto)  */
#define K_WX_TZSET   "wx_tzset"       /* 1 once an offset has been detected (survives reboot)*/

/* ---- module state ---- */
static portMUX_TYPE       s_lock = portMUX_INITIALIZER_UNLOCKED;
static TaskHandle_t       s_task;
static nocsif_weather_t   s_wx;                 /* the published record, protected by the spinlock */
static bool               s_have;              /* whether a record has ever been published */
static int64_t            s_fetch_us;          /* esp_timer value at the last successful fetch */

/* config cached in RAM at init, written through to NVS whenever it changes */
static int32_t            s_lat_ud, s_lon_ud;  /* stored as micro-degrees */
static bool               s_has_loc;
static bool               s_metric;
static bool               s_keep_last = true;  /* keep the last reading on a failed fetch (default) */

/* Auto-detected timezone. The offset (minutes east of UTC) ALREADY includes DST for the location +
 * date — it comes from Open-Meteo's `utc_offset_seconds` (timezone=auto) or, with no location yet, an
 * ip-api.com IP-geo lookup. The time-sync layer (ui.c) reads this to set the home-local RTC when the
 * "auto timezone" setting is on. Persisted so it is known at the next boot before any fetch. */
static int                s_tz_off_min;
static bool               s_tz_valid;
static char               s_tz_name[40];       /* IANA zone ("America/Denver"); display only */
static volatile uint32_t  s_tz_gen;            /* bumps when the offset CHANGES (ui.c watches it) */
static int64_t            s_ipgeo_us;          /* last IP-geo lookup (rate-limit)                 */
static bool               s_ipgeo_due;         /* a fresh Wi-Fi link: re-check the network's zone */

/* The last GNSS position the worker adopted this boot (0 = none): the yardstick that vetoes an IP-geo
 * jump no real trip could have made since (weather task only). */
static int64_t            s_gps_us;
static int32_t            s_gps_lat_ud, s_gps_lon_ud;

/* Geofence: an auto-learned "last-connected" anchor (persisted) + live inside/outside state (RAM). */
static int32_t            s_gf_lat_ud, s_gf_lon_ud;
static bool               s_gf_set;
static bool               s_gf_inside;
static int64_t            s_gf_fetch_us;       /* the time of the last geofence-enter fetch, for rate-limiting */

/* pending request flags, set by the UI thread and consumed by the worker */
static volatile bool      s_req;
static volatile bool      s_req_force;

/* Auto-follow: the GNSS worker cheaply stashes a fresh position here and wakes
 * the weather task, which does the actual throttled NVS persist off the GPS hot
 * path. */
static volatile bool      s_pending_fix;
static volatile int32_t   s_pending_lat_ud, s_pending_lon_ud;
static int64_t            s_note_us;   /* the time of the last adopt, for rate-limiting; only touched on the weather task */

/* the peek chip's temperature string, module-owned and stable between updates */
static char               s_peek[8] = "--\xC2\xB0";

/* ---- small helpers ---- */

static void set_state(nocsif_weather_state_t st)
{
    taskENTER_CRITICAL(&s_lock);
    s_wx.state = st;
    taskEXIT_CRITICAL(&s_lock);
}

/* A failed fetch. Sets the state and, when keep-last is OFF, clears the reading so the screen blanks;
 * when ON (default) the last good record is left intact ("showing last"). */
static void fail_fetch(nocsif_weather_state_t st)
{
    taskENTER_CRITICAL(&s_lock);
    s_wx.state = st;
    if (!s_keep_last) { s_wx.valid = false; s_have = false; }
    taskEXIT_CRITICAL(&s_lock);
    if (!s_keep_last) strlcpy(s_peek, "--\xC2\xB0", sizeof s_peek);
}

/* Sakamoto's algorithm — weekday of a proleptic-Gregorian date (m in 1..12). */
static const char *wday3(int y, int m, int d)
{
    static const int t[] = { 0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4 };
    if (m < 1 || m > 12) return "";
    if (m < 3) y -= 1;
    int w = (y + y / 4 - y / 100 + y / 400 + t[m - 1] + d) % 7;
    if (w < 0) w += 7;
    return nocsif_wday_short(w);   /* active language; English when untranslated. w: 0=Sun */
}

const char *nocsif_weather_code_text(int c)
{
    switch (c) {
        case 0:                     return "Clear";
        case 1:                     return "Mainly clear";
        case 2:                     return "Partly cloudy";
        case 3:                     return "Overcast";
        case 45: case 48:           return "Fog";
        case 51: case 53: case 55:  return "Drizzle";
        case 56: case 57:           return "Freezing drizzle";
        case 61: case 63: case 65:  return "Rain";
        case 66: case 67:           return "Freezing rain";
        case 71: case 73: case 75:  return "Snow";
        case 77:                    return "Snow grains";
        case 80: case 81: case 82:  return "Showers";
        case 85: case 86:           return "Snow showers";
        case 95:                    return "Thunderstorm";
        case 96: case 99:           return "Thunderstorm, hail";
        default:                    return "\xE2\x80\x93";   /* an en dash, which is in the font's character set; an em dash is not */
    }
}

/* Formats the peek chip's text from the current temperature: rounded, with a unit-agnostic degree glyph. */
static void format_peek(float temp)
{
    int t = (int)lroundf(temp);
    snprintf(s_peek, sizeof s_peek, "%d\xC2\xB0", t);
}

/* Unit conversions. Open-Meteo already returns values in whatever unit was
 * requested, so these are only used when the user toggles units afterward — the
 * cached record is converted in place so the UI updates instantly with no
 * re-fetch needed. */
static float c_to_f(float c) { return c * 9.0f / 5.0f + 32.0f; }
static float f_to_c(float f) { return (f - 32.0f) * 5.0f / 9.0f; }
static float mph_to_kmh(float m) { return m * 1.609344f; }
static float kmh_to_mph(float k) { return k / 1.609344f; }

/* ---- NVS config ---- */
static void load_config(void)
{
    s_lat_ud  = nocsif_settings_get_i32(K_WX_LAT, 0);
    s_lon_ud  = nocsif_settings_get_i32(K_WX_LON, 0);
    s_has_loc = nocsif_settings_get_i32(K_WX_HASLOC, 0) != 0;
    s_metric  = nocsif_settings_get_i32(K_WX_UNITS, 0) != 0;
    s_gf_lat_ud = nocsif_settings_get_i32(K_WX_GFLAT, 0);
    s_gf_lon_ud = nocsif_settings_get_i32(K_WX_GFLON, 0);
    s_gf_set    = nocsif_settings_get_i32(K_WX_GFSET, 0) != 0;
    s_keep_last = nocsif_settings_get_i32(K_WX_KEEP, 1) != 0;   /* default ON */
    s_tz_off_min = nocsif_settings_get_i32(K_WX_TZOFF, 0);
    s_tz_valid   = nocsif_settings_get_i32(K_WX_TZSET, 0) != 0; /* last detected offset survives reboot */
}

/* True when the owner has "auto timezone" on (ui.c owns the key; default ON). Gates the IP-geo lookup
 * so turning auto off stops the IP-geolocation call entirely (privacy) and reverts to the manual zone. */
static bool tz_auto_on(void)
{
    return nocsif_settings_get_i32("tz_auto", 1) != 0;
}

/* Record a detected UTC offset (minutes) + optional IANA zone name. Bumps the generation + persists
 * only when the offset actually changes, so a DST flip / travel is caught but steady state is quiet.
 * Runs on the weather worker (NVS writes are already done here). */
static void apply_tz(int off_sec, const char *name)
{
    int m = (int)lround(off_sec / 60.0);
    taskENTER_CRITICAL(&s_lock);
    bool changed = (!s_tz_valid || s_tz_off_min != m);
    s_tz_off_min = m;
    s_tz_valid   = true;
    if (name) strlcpy(s_tz_name, name, sizeof s_tz_name);
    taskEXIT_CRITICAL(&s_lock);
    if (changed) {
        nocsif_settings_set_i32(K_WX_TZOFF, m);
        nocsif_settings_set_i32(K_WX_TZSET, 1);
        s_tz_gen++;
        ESP_LOGI(TAG, "timezone detected: UTC%+03d:%02d %s", m / 60, (m < 0 ? -m : m) % 60,
                 name ? name : "");
    }
}

/* An approximate great-circle distance between two micro-degree points (an equirectangular approximation, accurate enough at the roughly 150m geofence scale). */
static float gf_dist_m(int32_t alat_ud, int32_t alon_ud, int32_t blat_ud, int32_t blon_ud)
{
    double dlat = (alat_ud - blat_ud) / 1e6;
    double dlon = (alon_ud - blon_ud) / 1e6;
    double mlat = ((alat_ud + blat_ud) / 2.0) / 1e6;
    double x = dlat * 111320.0;
    double y = dlon * 111320.0 * cos(mlat * DEG2RAD);
    return (float)sqrt(x * x + y * y);
}

/* Great-circle distance in km (haversine) for the zone-scale checks — hundreds to thousands of km,
 * where the equirectangular gf_dist_m above breaks down; antimeridian-safe. */
static double geo_dist_km(int32_t alat_ud, int32_t alon_ud, int32_t blat_ud, int32_t blon_ud)
{
    double la1 = alat_ud / 1e6 * DEG2RAD, la2 = blat_ud / 1e6 * DEG2RAD;
    double dla = la2 - la1, dlo = ((double)blon_ud - (double)alon_ud) / 1e6 * DEG2RAD;
    double h = sin(dla / 2) * sin(dla / 2) + cos(la1) * cos(la2) * sin(dlo / 2) * sin(dlo / 2);
    if (h > 1.0) h = 1.0;
    return 2.0 * 6371.0 * asin(sqrt(h));
}

/* Queue a (non-forced) fetch from the worker itself; leaves a pending UI request — forced or not — alone. */
static void request_fetch_internal(void)
{
    if (!s_req) { s_req_force = false; s_req = true; }
}

/* True when the GPS position adopted this boot makes a jump to (lat, lon) faster than any real trip
 * since (plus the IP's own coarseness as slack). No fix this boot = no veto. */
static bool gps_vetoes(int32_t lat_ud, int32_t lon_ud, double *km, double *hours)
{
    if (!s_gps_us) return false;
    *hours = (double)(esp_timer_get_time() - s_gps_us) / 3.6e9;
    *km    = geo_dist_km(lat_ud, lon_ud, s_gps_lat_ud, s_gps_lon_ud);
    return *km > WX_MAX_TRAVEL_KMH * *hours + WX_ZONE_MOVE_KM;
}

/* ---- HTTP fetch + parse ------------------------------------------------------------ */

/* Performs one blocking HTTP GET into `buf`, which is left NUL-terminated.
 * Returns ESP_OK plus *out_len on a 200 response. This intentionally uses plain
 * HTTP rather than TLS: Open-Meteo serves its API over port 80, and weather data
 * is public anyway — this sidesteps the mbedTLS handshake, which on this board
 * (with WiFi already up) either can't allocate its ~20 KB of record buffers or
 * stalls partway through. No cert bundle, no TLS memory use, no handshake
 * round-trips. */
static esp_err_t http_get(const char *url, char *buf, int cap, int *out_len)
{
    esp_http_client_config_t cfg = {
        .url               = url,
        .method            = HTTP_METHOD_GET,
        .timeout_ms        = 10000,
        .buffer_size       = 1024,
        .buffer_size_tx    = 1024,
    };
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c) return ESP_FAIL;

    esp_err_t err = esp_http_client_open(c, 0);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "http open failed: %s", esp_err_to_name(err));
        esp_http_client_cleanup(c);
        return err;
    }
    esp_http_client_fetch_headers(c);
    int status = esp_http_client_get_status_code(c);

    int total = 0, n;
    while (total < cap - 1 &&
           (n = esp_http_client_read(c, buf + total, cap - 1 - total)) > 0) {
        total += n;
    }
    buf[total] = '\0';
    esp_http_client_close(c);
    esp_http_client_cleanup(c);

    if (status != 200) {
        ESP_LOGW(TAG, "http status %d (%d bytes)", status, total);
        return ESP_FAIL;
    }
    if (total <= 0) return ESP_FAIL;
    *out_len = total;
    return ESP_OK;
}

/* Safely reads a numeric JSON member, returning `dflt` if it's absent or not actually a number. */
static double jnum(const cJSON *obj, const char *key, double dflt)
{
    const cJSON *it = cJSON_GetObjectItemCaseSensitive(obj, key);
    return cJSON_IsNumber(it) ? it->valuedouble : dflt;
}

/* Parses an Open-Meteo forecast document into *w; the units already match whatever the query asked for. */
static bool parse_forecast(const char *json, bool metric, nocsif_weather_t *w)
{
    cJSON *root = cJSON_Parse(json);
    if (!root) { ESP_LOGW(TAG, "json parse failed"); return false; }

    /* timezone=auto also returns the location's current UTC offset (DST-included) + IANA zone — the
     * auto-timezone source. Top-level, independent of the weather fields; capture it either way. */
    const cJSON *tzo = cJSON_GetObjectItemCaseSensitive(root, "utc_offset_seconds");
    if (cJSON_IsNumber(tzo)) {
        const cJSON *tzn = cJSON_GetObjectItemCaseSensitive(root, "timezone");
        apply_tz(tzo->valueint, cJSON_IsString(tzn) ? tzn->valuestring : NULL);
    }

    bool ok = false;
    const cJSON *cur = cJSON_GetObjectItemCaseSensitive(root, "current");
    if (cJSON_IsObject(cur)) {
        memset(w, 0, sizeof *w);
        w->metric   = metric;
        w->temp     = (float)jnum(cur, "temperature_2m", 0);
        w->feels    = (float)jnum(cur, "apparent_temperature", jnum(cur, "temperature_2m", 0));
        w->humidity = (int)jnum(cur, "relative_humidity_2m", 0);
        w->wind     = (float)jnum(cur, "wind_speed_10m", 0);
        w->code     = (int)jnum(cur, "weather_code", -1);
        w->is_day   = jnum(cur, "is_day", 1) != 0;

        /* The daily arrays (weather_code, temperature_2m_max, temperature_2m_min, time), covering the first 3 days. */
        const cJSON *daily = cJSON_GetObjectItemCaseSensitive(root, "daily");
        const cJSON *dc  = cJSON_GetObjectItemCaseSensitive(daily, "weather_code");
        const cJSON *dhi = cJSON_GetObjectItemCaseSensitive(daily, "temperature_2m_max");
        const cJSON *dlo = cJSON_GetObjectItemCaseSensitive(daily, "temperature_2m_min");
        const cJSON *dt  = cJSON_GetObjectItemCaseSensitive(daily, "time");
        for (int i = 0; i < 3; i++) {
            const cJSON *ec = cJSON_IsArray(dc)  ? cJSON_GetArrayItem(dc,  i) : NULL;
            const cJSON *eh = cJSON_IsArray(dhi) ? cJSON_GetArrayItem(dhi, i) : NULL;
            const cJSON *el = cJSON_IsArray(dlo) ? cJSON_GetArrayItem(dlo, i) : NULL;
            const cJSON *et = cJSON_IsArray(dt)  ? cJSON_GetArrayItem(dt,  i) : NULL;
            w->d_code[i] = cJSON_IsNumber(ec) ? ec->valueint : -1;
            w->d_hi[i]   = cJSON_IsNumber(eh) ? (float)eh->valuedouble : 0;
            w->d_lo[i]   = cJSON_IsNumber(el) ? (float)el->valuedouble : 0;
            w->d_day[i][0] = '\0';
            if (cJSON_IsString(et) && et->valuestring) {
                int y, m, d;
                if (sscanf(et->valuestring, "%d-%d-%d", &y, &m, &d) == 3) {
                    const char *wd = (i == 0) ? "Today" : wday3(y, m, d);
                    strlcpy(w->d_day[i], wd, sizeof w->d_day[i]);
                }
            }
        }
        w->valid = true;
        ok = true;
    }
    cJSON_Delete(root);
    return ok;
}

/* Publishes a freshly parsed record; called from the worker task. */
static void publish(const nocsif_weather_t *w)
{
    taskENTER_CRITICAL(&s_lock);
    s_wx = *w;
    s_wx.state = NOCSIF_WX_OK;
    s_have = true;
    taskEXIT_CRITICAL(&s_lock);
    s_fetch_us = esp_timer_get_time();
    format_peek(w->temp);
}

/* IP-geolocation (no GPS needed): one plain-HTTP GET to ip-api.com resolves the watch's public IP to a
 * coarse lat/lon + IANA zone + exact UTC offset. Two jobs:
 *  - bootstrap: no location or zone yet -> take the zone, and the location if none (a GPS fix later
 *    refines it via auto-follow);
 *  - re-check, once per fresh Wi-Fi link: the stored location otherwise only moves on a GPS fix, and
 *    every Open-Meteo fetch re-derives the zone FROM it — so after a trip with no fix since (owner,
 *    2026-11: Chiang Rai on Sunday, then home in Denver indoors) the zone stayed Asia/Bangkok and the
 *    clock ran 14 h off on a perfectly good NTP time. If this network puts the watch in another zone AND
 *    > WX_ZONE_MOVE_KM from the stored location, the location + zone follow it (and weather refetches),
 *    unless a GPS fix this boot makes that jump faster than any real trip (a VPN exit / odd IP). Same zone
 *    or nearby -> nothing changes: the stored (possibly GPS-precise) location and Open-Meteo stay exact.
 * The caller rate-limits and gates on "auto timezone" (privacy — off means no IP call). Weather worker.
 * Returns true when the service answered (whatever it said), false on a failed lookup. */
static bool ipgeo_lookup(void)
{
    bool answered = false;
    char *buf = malloc(1024);
    if (!buf) return false;
    int len = 0;
    esp_err_t err = http_get("http://ip-api.com/json/?fields=status,lat,lon,timezone,offset",
                             buf, 1024, &len);
    if (err == ESP_OK) {
        cJSON *root = cJSON_Parse(buf);
        if (root) {
            const cJSON *st = cJSON_GetObjectItemCaseSensitive(root, "status");
            if (cJSON_IsString(st) && strcmp(st->valuestring, "success") == 0) {
                answered = true;
                const cJSON *off = cJSON_GetObjectItemCaseSensitive(root, "offset");
                const cJSON *tzn = cJSON_GetObjectItemCaseSensitive(root, "timezone");
                const cJSON *la  = cJSON_GetObjectItemCaseSensitive(root, "lat");
                const cJSON *lo  = cJSON_GetObjectItemCaseSensitive(root, "lon");
                const char *zone = cJSON_IsString(tzn) ? tzn->valuestring : NULL;
                const bool have_off = cJSON_IsNumber(off);
                const bool have_ll  = cJSON_IsNumber(la) && cJSON_IsNumber(lo);
                const int32_t ilat = have_ll ? (int32_t)lround(la->valuedouble * 1e6) : 0;
                const int32_t ilon = have_ll ? (int32_t)lround(lo->valuedouble * 1e6) : 0;

                if (!s_has_loc || !s_tz_valid) {
                    /* Bootstrap: take the zone; seed the location only when none exists. */
                    if (have_off) apply_tz(off->valueint, zone);
                    if (!s_has_loc && have_ll) {
                        s_lat_ud = ilat;
                        s_lon_ud = ilon;
                        s_has_loc = true;
                        nocsif_settings_set_i32(K_WX_LAT, s_lat_ud);
                        nocsif_settings_set_i32(K_WX_LON, s_lon_ud);
                        nocsif_settings_set_i32(K_WX_HASLOC, 1);
                        ESP_LOGI(TAG, "ip-geo: bootstrap location %.4f, %.4f",
                                 s_lat_ud / 1e6, s_lon_ud / 1e6);
                    }
                } else if (have_off && have_ll) {
                    const int    m  = (int)lround(off->valueint / 60.0);
                    const double km = geo_dist_km(ilat, ilon, s_lat_ud, s_lon_ud);
                    double gkm = 0, gh = 0;
                    if (m == s_tz_off_min || km <= WX_ZONE_MOVE_KM) {
                        ESP_LOGI(TAG, "ip-geo: re-check — network in the stored zone / area (%s, %.0f km), "
                                      "no change", zone ? zone : "?", km);
                    } else if (gps_vetoes(ilat, ilon, &gkm, &gh)) {
                        ESP_LOGW(TAG, "ip-geo: network says %s, %.0f km from a GPS fix %.1f h ago — "
                                      "faster than travel, ignored (VPN / mis-geolocated IP?)",
                                 zone ? zone : "?", gkm, gh);
                    } else {
                        ESP_LOGI(TAG, "ip-geo: re-check — network is %.0f km away in another zone (%s); "
                                      "location + zone follow", km, zone ? zone : "?");
                        s_lat_ud = ilat;
                        s_lon_ud = ilon;
                        nocsif_settings_set_i32(K_WX_LAT, s_lat_ud);
                        nocsif_settings_set_i32(K_WX_LON, s_lon_ud);
                        apply_tz(off->valueint, zone);
                        request_fetch_internal();       /* weather for the new place + Open-Meteo's exact zone */
                    }
                }
            }
            cJSON_Delete(root);
        }
    } else {
        ESP_LOGW(TAG, "ip-geo lookup failed: %s", esp_err_to_name(err));
    }
    free(buf);
    return answered;
}

/* The actual fetch: gate on location + WiFi, GET, parse, publish. */
static void do_fetch(bool force)
{
    if (!s_has_loc)                     { set_state(NOCSIF_WX_NOLOC);  return; }
    if (nocsif_radios_off()) { fail_fetch(NOCSIF_WX_NOWIFI); return; }

    if (!nocsif_wifi_connected()) {
        if (!force) { fail_fetch(NOCSIF_WX_NOWIFI); return; }
        nocsif_wifi_request_enable(true);        /* explicit tap: bring the radio up + wait */
        int waited = 0;
        while (!nocsif_wifi_connected() && waited < WX_WIFI_WAIT_MS) {
            vTaskDelay(pdMS_TO_TICKS(250));
            waited += 250;
        }
        if (!nocsif_wifi_connected()) { fail_fetch(NOCSIF_WX_NOWIFI); return; }
    }

    set_state(NOCSIF_WX_FETCHING);

    double lat = s_lat_ud / 1e6, lon = s_lon_ud / 1e6;
    bool metric = s_metric;
    char url[320];
    snprintf(url, sizeof url,
             "http://api.open-meteo.com/v1/forecast?latitude=%.4f&longitude=%.4f"
             "&current=temperature_2m,relative_humidity_2m,apparent_temperature,is_day,"
             "weather_code,wind_speed_10m"
             "&daily=weather_code,temperature_2m_max,temperature_2m_min"
             "&timezone=auto&forecast_days=3&temperature_unit=%s&wind_speed_unit=%s",
             lat, lon, metric ? "celsius" : "fahrenheit", metric ? "kmh" : "mph");

    char *buf = malloc(WX_HTTP_CAP);
    if (!buf) { fail_fetch(NOCSIF_WX_ERR); return; }

    int len = 0;
    esp_err_t err = http_get(url, buf, WX_HTTP_CAP, &len);
    if (err == ESP_OK) {
        nocsif_weather_t w;
        if (parse_forecast(buf, metric, &w)) {
            publish(&w);
            /* Learn or refresh the last-connected anchor point, since WiFi just connected
             * successfully here. Only re-persists when the current position has moved outside
             * the existing anchor's radius, i.e. this is a genuinely new WiFi location. */
            if (!s_gf_set || gf_dist_m(s_lat_ud, s_lon_ud, s_gf_lat_ud, s_gf_lon_ud) > GF_RADIUS_M) {
                s_gf_lat_ud = s_lat_ud;
                s_gf_lon_ud = s_lon_ud;
                s_gf_set = true;
                nocsif_settings_set_i32(K_WX_GFLAT, s_gf_lat_ud);
                nocsif_settings_set_i32(K_WX_GFLON, s_gf_lon_ud);
                nocsif_settings_set_i32(K_WX_GFSET, 1);
                ESP_LOGI(TAG, "geofence: last-connected anchor @ %.5f, %.5f",
                         s_gf_lat_ud / 1e6, s_gf_lon_ud / 1e6);
            }
            s_gf_inside = true;   /* we just fetched successfully here, so we must currently be at the anchor */
            ESP_LOGI(TAG, "fetch ok: %.0f\xc2\xb0 code %d (stack hwm %u)",
                     (double)w.temp, w.code, (unsigned)uxTaskGetStackHighWaterMark(NULL));
        } else {
            fail_fetch(NOCSIF_WX_ERR);
        }
    } else {
        fail_fetch(NOCSIF_WX_ERR);
    }
    free(buf);
}

/* ---- worker task ---- */
static bool cache_stale(void)
{
    if (!s_have) return true;
    int64_t age = (esp_timer_get_time() - s_fetch_us) / 1000000;
    return age >= WX_STALE_S;
}

/* Handle a GNSS-stashed position. Runs on the WEATHER task, so NVS/flash never touches the GPS hot
 * path. Jobs: (0) a fix far from the stored location (a trip) — rule out a zone that cannot be this
 * place's; (1) geofence enter → one forced fetch (evaluated on EVERY fix, precise);
 * (2) auto-follow — persist the fetch location on a meaningful move (rate-limited, except a far jump). */
static void adopt_fix(int32_t lat_ud, int32_t lon_ud)
{
    s_gps_us     = esp_timer_get_time();          /* the IP-geo re-check's travel-speed yardstick */
    s_gps_lat_ud = lat_ud;
    s_gps_lon_ud = lon_ud;

    /* (0) far jump. The zone was learned for the stored location; with no network to ask (GPS first,
     * Wi-Fi off), a zone >= 2 h off this fix's mean solar time (longitude / 15°) belongs somewhere else —
     * switch to that whole-hour estimate so the GPS-set clock is close (DST / odd zones aside) until the
     * next Open-Meteo fetch for this fix replaces it with the exact zone. A zone within 2 h of solar is
     * left alone (half-hour zones, wide zones like China / Spain, DST). */
    const double jump_km = s_has_loc ? geo_dist_km(lat_ud, lon_ud, s_lat_ud, s_lon_ud) : 0.0;
    const bool   far     = jump_km > WX_ZONE_MOVE_KM;
    if (far) {
        if (s_tz_valid && tz_auto_on()) {
            int solar = (int)lround(lon_ud / 1e6 / 15.0) * 60;
            if (abs(solar - s_tz_off_min) >= WX_SOLAR_MIN_DIFF) {
                ESP_LOGI(TAG, "GPS fix %.0f km from the stored location, zone %+d min off its solar time — "
                              "estimate UTC%+d until a fetch", jump_km, s_tz_off_min - solar, solar / 60);
                apply_tz(solar * 60, "GPS estimate");
            }
        }
        if (nocsif_wifi_connected()) request_fetch_internal();   /* exact zone + weather for here, now */
    }

    /* (1) geofence — re-entering the last-connected area wakes WiFi for one forced refresh. */
    if (s_gf_set) {
        bool inside = gf_dist_m(lat_ud, lon_ud, s_gf_lat_ud, s_gf_lon_ud) <= GF_RADIUS_M;
        if (inside && !s_gf_inside) {
            int64_t now2 = esp_timer_get_time();
            if (!s_gf_fetch_us || (now2 - s_gf_fetch_us) >= GF_FETCH_MIN_US) {
                s_gf_fetch_us = now2;
                s_req = true;
                s_req_force = true;                 /* wake WiFi and fetch now that we've arrived */
                ESP_LOGI(TAG, "geofence: re-entered last-connected area -> forced refresh");
            }
        }
        s_gf_inside = inside;
    }

    /* (2) auto-follow — persist the weather fetch location only on a meaningful move (rate-limited). A far
     * jump skips the rate limit: the next fetch must ask about HERE, or it would hand back the old zone. */
    bool first = !s_has_loc || far;
    bool moved = first ||
                 labs((long)(lat_ud - s_lat_ud)) > WX_MOVE_UD ||
                 labs((long)(lon_ud - s_lon_ud)) > WX_MOVE_UD;
    if (!moved) return;
    int64_t now = esp_timer_get_time();
    if (!first && s_note_us && (now - s_note_us) < WX_NOTE_MIN_US) return;
    s_note_us = now;

    s_lat_ud = lat_ud;
    s_lon_ud = lon_ud;
    bool was = s_has_loc;
    s_has_loc = true;
    nocsif_settings_set_i32(K_WX_LAT, s_lat_ud);
    nocsif_settings_set_i32(K_WX_LON, s_lon_ud);
    if (!was) nocsif_settings_set_i32(K_WX_HASLOC, 1);
    ESP_LOGI(TAG, "auto-follow: location <- %.5f, %.5f", lat_ud / 1e6, lon_ud / 1e6);
    /* the actual fetch happens via the auto-refresh branch below, once control returns to the loop */
}

static void wx_task(void *arg)
{
    (void)arg;
    for (;;) {
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(WX_TICK_MS));

        if (s_pending_fix) {
            s_pending_fix = false;
            adopt_fix(s_pending_lat_ud, s_pending_lon_ud);
        }

        /* IP-geo (ipgeo_lookup): the no-GPS bootstrap while we still lack a timezone or a location — what
         * makes "correct time on WiFi alone" work with no location ever captured — plus one re-check per
         * fresh Wi-Fi link (boot's first link included), so the zone follows a trip even with no GPS fix.
         * A link that drops + returns between two polls is missed; a trip's link gap is never that short.
         * Gated on "auto timezone" (privacy); a re-check stays pending while it is off or rate-limited. */
        /* A phone viewing the web remote: in 2026-10 the internal-DMA pool was ~7.7 KB with the hotspot + surface up,
         * an HTTPS fetch dipped it to ~180 B, and the Wi-Fi driver's failed small allocations ("wifi:mem fail" burst)
         * were followed within seconds by the radio's TX path wedging under mirror traffic (2026-10-12 soaks). The
         * pool is far larger since the 2026-11/12 RAM work, so opportunistic work now waits only while it is short
         * of room (coex.h nocsif_viewer_dma_room); a manual refresh always goes. */
        static bool was_linked;
        const bool linked = nocsif_wifi_connected();
        if (linked && !was_linked) s_ipgeo_due = true;
        was_linked = linked;
        const bool viewed = nocsif_wifi_companion_ws_clients() > 0 && !nocsif_viewer_dma_room();
        const bool boot   = !s_tz_valid || !s_has_loc;
        if ((boot || s_ipgeo_due) && linked && !viewed && tz_auto_on()) {
            int64_t now = esp_timer_get_time();
            if (!s_ipgeo_us || (now - s_ipgeo_us) >= (boot ? WX_IPGEO_MIN_US : WX_IPGEO_RECHECK_US)) {
                s_ipgeo_us  = now;
                s_ipgeo_due = !ipgeo_lookup();          /* a failed lookup retries after the window */
            }
        }

        if (s_req) {
            s_req = false;
            do_fetch(s_req_force);
        } else if (s_has_loc && nocsif_wifi_connected() && cache_stale() && !viewed) {
            do_fetch(false);   /* opportunistic — never forces the radio up */
        }
    }
}

/* ---- public API ---- */
esp_err_t nocsif_weather_init(void)
{
    if (s_task) return ESP_OK;                    /* idempotent */
    if (nocsif_radios_off()) {
        ESP_LOGW(TAG, "safe mode — weather worker disabled");
        return ESP_OK;
    }
    load_config();
    s_wx.state = s_has_loc ? NOCSIF_WX_IDLE : NOCSIF_WX_NOLOC;
#if NOCSIF_WX_STACK_PSRAM
    /* PSRAM stack (RAM-BUDGET row 4a): the worker's only flash ops are its settings get/set, which the
     * flash-safe shim runs on the shared internal stack; the rest is sockets (plain HTTP, no TLS) + cJSON
     * + wifi/reliability RAM getters + a posted Wi-Fi enable — no DMA from this stack. Never deleted, so
     * the WithCaps create needs no matching delete. Revert: -DNOCSIF_WX_STACK_PSRAM=0. */
    if (xTaskCreateWithCaps(wx_task, "nocsif_wx", WX_TASK_STACK, NULL, WX_TASK_PRIO, &s_task,
                            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
#else
    if (xTaskCreate(wx_task, "nocsif_wx", WX_TASK_STACK, NULL, WX_TASK_PRIO, &s_task) != pdPASS) {
#endif
        ESP_LOGE(TAG, "task create failed");
        s_task = NULL;
        return ESP_FAIL;
    }
    return ESP_OK;
}

bool nocsif_weather_available(void)
{
    return s_task != NULL;
}

bool nocsif_weather_has_location(void)
{
    return s_has_loc;
}

bool nocsif_weather_get_location(double *lat, double *lon)
{
    if (!s_has_loc) return false;
    if (lat) *lat = s_lat_ud / 1e6;
    if (lon) *lon = s_lon_ud / 1e6;
    return true;
}

void nocsif_weather_set_location(double lat, double lon)
{
    s_lat_ud  = (int32_t)lround(lat * 1e6);
    s_lon_ud  = (int32_t)lround(lon * 1e6);
    s_has_loc = true;
    nocsif_settings_set_i32(K_WX_LAT, s_lat_ud);
    nocsif_settings_set_i32(K_WX_LON, s_lon_ud);
    nocsif_settings_set_i32(K_WX_HASLOC, 1);
    nocsif_weather_request_refresh(true);         /* the user just set this explicitly, so fetch right away */
}

void nocsif_weather_note_fix(double lat, double lon)
{
    /* Deliberately cheap, since this runs on the GNSS worker's hot path: no NVS
     * access, nothing blocking. It just stashes the latest position and wakes the
     * weather task, which does the actual geofence evaluation and throttled persist.
     * Exact repeats are skipped so a stationary receiver doesn't wake the task every
     * single second, while every genuine change is still forwarded so the geofence
     * sees precise crossings. */
    int32_t lat_ud = (int32_t)lround(lat * 1e6);
    int32_t lon_ud = (int32_t)lround(lon * 1e6);
    if (lat_ud == s_pending_lat_ud && lon_ud == s_pending_lon_ud) return;
    s_pending_lat_ud = lat_ud;
    s_pending_lon_ud = lon_ud;
    s_pending_fix = true;
    if (s_task) xTaskNotifyGive(s_task);
}

bool nocsif_weather_metric(void)
{
    return s_metric;
}

void nocsif_weather_set_metric(bool metric)
{
    if (metric == s_metric) return;
    s_metric = metric;
    nocsif_settings_set_i32(K_WX_UNITS, metric ? 1 : 0);

    /* Converts the cached record in place, with no re-fetch, so the UI updates instantly. */
    taskENTER_CRITICAL(&s_lock);
    if (s_have) {
        s_wx.temp  = metric ? f_to_c(s_wx.temp)  : c_to_f(s_wx.temp);
        s_wx.feels = metric ? f_to_c(s_wx.feels) : c_to_f(s_wx.feels);
        s_wx.wind  = metric ? mph_to_kmh(s_wx.wind) : kmh_to_mph(s_wx.wind);
        for (int i = 0; i < 3; i++) {
            s_wx.d_hi[i] = metric ? f_to_c(s_wx.d_hi[i]) : c_to_f(s_wx.d_hi[i]);
            s_wx.d_lo[i] = metric ? f_to_c(s_wx.d_lo[i]) : c_to_f(s_wx.d_lo[i]);
        }
        s_wx.metric = metric;
    }
    float t = s_wx.temp;
    bool have = s_have;
    taskEXIT_CRITICAL(&s_lock);
    if (have) format_peek(t);
}

bool nocsif_weather_keep_last(void)
{
    return s_keep_last;
}

void nocsif_weather_set_keep_last(bool on)
{
    if (on == s_keep_last) return;
    s_keep_last = on;
    nocsif_settings_set_i32(K_WX_KEEP, on ? 1 : 0);
}

void nocsif_weather_request_refresh(bool force_wifi)
{
    s_req_force = force_wifi;
    s_req = true;
    if (s_task) xTaskNotifyGive(s_task);
}

bool nocsif_weather_snapshot(nocsif_weather_t *out)
{
    if (!out) return false;
    taskENTER_CRITICAL(&s_lock);
    bool have = s_have || s_wx.state != NOCSIF_WX_IDLE;
    *out = s_wx;
    taskEXIT_CRITICAL(&s_lock);
    if (s_have)
        out->age_s = (uint32_t)((esp_timer_get_time() - s_fetch_us) / 1000000);
    else
        out->age_s = 0;
    return have;
}

nocsif_weather_state_t nocsif_weather_state(void)
{
    taskENTER_CRITICAL(&s_lock);
    nocsif_weather_state_t st = s_wx.state;
    taskEXIT_CRITICAL(&s_lock);
    return st;
}

const char *nocsif_weather_temp_str(void)
{
    return s_peek;
}

bool nocsif_weather_tz(int *off_min, char *name, size_t name_n)
{
    taskENTER_CRITICAL(&s_lock);
    bool v = s_tz_valid;
    int  m = s_tz_off_min;
    if (v && name && name_n) strlcpy(name, s_tz_name, name_n);   /* bounded ≤40 B — spinlock-safe */
    taskEXIT_CRITICAL(&s_lock);
    if (!v) { if (name && name_n) name[0] = '\0'; return false; }
    if (off_min) *off_min = m;
    return true;
}

uint32_t nocsif_weather_tz_gen(void)
{
    return s_tz_gen;
}
