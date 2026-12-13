/*
 * NocSif — NDEF record composition (WR5 / WR6 / WR7 / WR8 / WR19).
 *
 * Serialises NFC-Forum NDEF records into an NDEF *message* (one self-contained record with the
 * Message-Begin and Message-End flags both set). Pure byte assembly — NO hardware, flash, SPI or
 * LVGL access — so it runs on any task and is validatable on a host compiler. The caller (ui.c)
 * builds the message from on-screen fields, size-checks it, and hands the raw bytes to the NFC
 * worker (nocsif_nfc_ndef_write), which wraps them for the target (T2T / NFC-V NDEF TLV or Type-4
 * NLEN prefix) and writes + verifies them on the operator's own tag.
 *
 * Record format per NFC Forum "NDEF" + the record-type definitions (URI RTD, Text RTD, the
 * Wi-Fi Simple Config and Bluetooth Secure-Simple-Pairing OOB media types, and vCard). Every
 * builder returns the number of bytes written to `out`, or 0 if the record does not fit in `cap`
 * (or an argument is invalid). `out` must be caller-provided; nothing is allocated.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Upper bound on a composed message this module will emit (fits the largest common T2T, NTAG216 =
 * 888 B of user memory). Callers can size a staging buffer with this. */
#define NOCSIF_NDEF_MSG_MAX 896

/* Wi-Fi authentication / encryption selectors for nocsif_ndef_wifi (WSC values). */
typedef enum {
    NOCSIF_NDEF_WIFI_OPEN = 0,   /* no auth, no encryption                 */
    NOCSIF_NDEF_WIFI_WEP,        /* legacy WEP                             */
    NOCSIF_NDEF_WIFI_WPA_PSK,    /* WPA-Personal (TKIP)                    */
    NOCSIF_NDEF_WIFI_WPA2_PSK,   /* WPA2-Personal (AES) — the common case  */
    NOCSIF_NDEF_WIFI_WPA2_MIXED, /* WPA/WPA2-Personal mixed (AES+TKIP)     */
} nocsif_ndef_wifi_auth_t;

/* WR5 — URI record (TNF Well-Known, type "U"). Picks the longest NFC-Forum URI abbreviation prefix
 * (http://, https://, tel:, mailto:, geo:, ...) so the payload stays compact. `uri` is NUL-terminated
 * UTF-8. */
size_t nocsif_ndef_uri(const char *uri, uint8_t *out, size_t cap);

/* WR8 — Text record (TNF Well-Known, type "T"), UTF-8. `lang` is the IANA language tag (e.g. "en",
 * "en-US"); NULL / empty defaults to "en". Returns 0 if `lang` is not a plausible tag (see
 * nocsif_ndef_lang_ok). */
size_t nocsif_ndef_text(const char *text, const char *lang, uint8_t *out, size_t cap);

/* Smart Poster (TNF Well-Known, type "Sp"): a URI record plus an optional title Text record in `lang`
 * (NULL / empty = "en"), nested as the poster's payload. Phones open the URI and show the title as its
 * label. `title` NULL / empty = a poster carrying only the URI. */
size_t nocsif_ndef_smart_poster(const char *uri, const char *title, const char *lang,
                                uint8_t *out, size_t cap);

/* SMS: an "sms:" URI record ("sms:<number>?body=<percent-encoded>"). `body` NULL / empty to omit. Spaces
 * in `number` are dropped (a URI can't carry them). */
size_t nocsif_ndef_sms(const char *number, const char *body, uint8_t *out, size_t cap);

/* True if `lang` is usable as a Text-record language tag: 1..63 bytes (the length lives in 6 bits) of
 * ASCII letters / digits / '-', starting with a letter and not ending in '-' (e.g. "en", "en-US",
 * "zh-Hant"). */
bool nocsif_ndef_lang_ok(const char *lang);

/* Bytes the T2T / NFC-V writer lays down for a `msg_len`-byte message: the NDEF-Message TLV (03, a 1-byte
 * length or FF + 2-byte length, the message) + the FE terminator, rounded up to `align` (page / block
 * size; 0 = none). Compare with the tag's Capability-Container data-area size to know whether it fits —
 * the same arithmetic the worker's writer uses. */
size_t nocsif_ndef_tlv_size(size_t msg_len, size_t align);

/* How many leading bytes of the NUL-terminated UTF-8 string `s` to keep so the copy is <= max_bytes
 * without splitting a multi-byte sequence (strlen(s) if it already fits). */
size_t nocsif_ndef_utf8_fit(const char *s, size_t max_bytes);

/* WR8 — e-mail: a "mailto:" URI record. `addr` is required; `subject` / `body` are optional
 * (NULL / empty to omit) and are percent-encoded into the query. */
size_t nocsif_ndef_email(const char *addr, const char *subject, const char *body,
                         uint8_t *out, size_t cap);

/* WR8 — phone number: a "tel:" URI record. `number` may include a leading '+' and separators; spaces are
 * dropped (a URI can't carry them). */
size_t nocsif_ndef_phone(const char *number, uint8_t *out, size_t cap);

/* WR8 — geo location: a "geo:lat,lon" URI record. Latitude / longitude as decimal-degree strings. */
size_t nocsif_ndef_geo(const char *lat, const char *lon, uint8_t *out, size_t cap);

/* WR8 — contact: a vCard 3.0 record (TNF Media-type, "text/vcard"). Any of name / tel / email may
 * be NULL / empty; at least one must be present. */
size_t nocsif_ndef_vcard(const char *name, const char *tel, const char *email,
                         uint8_t *out, size_t cap);

/* WR6 — Wi-Fi credential (TNF Media-type, "application/vnd.wfa.wsc"): a WSC Credential carrying the
 * SSID, authentication + encryption type and the pre-shared key, so a phone tapping the tag can join
 * the operator's own network. `pass` may be empty for an open network. */
size_t nocsif_ndef_wifi(const char *ssid, const char *pass, nocsif_ndef_wifi_auth_t auth,
                        uint8_t *out, size_t cap);

/* WR7 — Bluetooth out-of-band pairing carrier (TNF Media-type, "application/vnd.bluetooth.ep.oob"):
 * the device address plus an optional complete-local-name, the OOB block a handover uses to bootstrap
 * a BR/EDR link. `mac` is "AA:BB:CC:DD:EE:FF" (displayed order); `name` may be NULL / empty. */
size_t nocsif_ndef_bt_oob(const char *mac, const char *name, uint8_t *out, size_t cap);

/* ---- J4 — out-of-band handover READ side: decode the carrier a tapped tag carries ---------
 *
 * The mirror of the WR6 / WR7 composers: given the raw NDEF *message* read off a tag, pull out the
 * connection carrier(s) a Connection Handover (or a bare WSC / Bluetooth-OOB record) carries, so the
 * caller can hand the parameters to the Wi-Fi / Bluetooth bring-up. Pure byte parsing — NO hardware,
 * flash, SPI or LVGL access — so it runs on any task and is validatable on a host compiler. */

/* Decoded handover carrier(s). A single tag can carry a Wi-Fi credential, a Bluetooth OOB block, or
 * (via a Handover Select) both; each `has_*` flag says which were found + decoded. Strings are NUL-
 * terminated and bounded; the caller zero-inits nothing (the parser does). */
typedef struct {
    bool     has_wifi;
    char     wifi_ssid[33];
    char     wifi_pass[64];
    nocsif_ndef_wifi_auth_t wifi_auth;   /* best-effort mapping from the WSC auth/enc codes  */
    char     wifi_auth_label[16];        /* "open" / "WEP" / "WPA" / "WPA2" / "WPA/WPA2"      */

    bool     has_bt;
    uint8_t  bt_addr[6];                 /* display order (MSB first)                          */
    char     bt_name[32];                /* complete / shortened local name, or ""             */

    int      records;                    /* NDEF records walked (diagnostic)                   */
} nocsif_ndef_handover_t;

/* Parse an NDEF message for connection-handover carriers. Handles a bare WSC (vnd.wfa.wsc) or
 * Bluetooth-OOB (vnd.bluetooth.ep.oob / vnd.bluetooth.le.oob) record used as the whole message, AND a
 * Handover Select / Request record ("Hs" / "Hr") whose payload nests the carrier records (descended
 * one level). `out` is always zero-initialised first. Returns true iff at least one carrier decoded. */
bool nocsif_ndef_parse_handover(const uint8_t *msg, size_t len, nocsif_ndef_handover_t *out);

/* Locate the NDEF message inside a raw T2T / NFC-V tag dump (the CC + TLV walk the Read card uses),
 * so a caller holding a block/page image can feed nocsif_ndef_parse_handover. `fam_is_v` selects the
 * geometry: 0 = Type-2 (NFC-A, CC at page 3 / data from page 4), non-0 = Type-5 (NFC-V, CC at block 0).
 * On success *msg_off / *msg_len bound the message within `dump`. Returns false if not NDEF-formatted
 * or no NDEF-message TLV is present. */
bool nocsif_ndef_find_in_dump(const uint8_t *dump, size_t len, int fam_is_v,
                              size_t *msg_off, size_t *msg_len);

#ifdef __cplusplus
}
#endif
