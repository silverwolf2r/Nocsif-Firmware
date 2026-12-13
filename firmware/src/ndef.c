/*
 * NocSif — NDEF record composition (WR5 / WR6 / WR7 / WR8 / WR19). See ndef.h.
 *
 * Pure byte assembly, no platform dependencies. Each public builder lays out one NDEF record as a
 * complete message (MB + ME set) and returns its length, or 0 if it does not fit `cap`.
 */
#include "ndef.h"
#include <string.h>

/* NDEF record header flag bits. */
#define NDEF_MB   0x80  /* Message Begin   */
#define NDEF_ME   0x40  /* Message End     */
#define NDEF_SR   0x10  /* Short Record (1-byte payload length) */
#define NDEF_TNF_WELLKNOWN 0x01
#define NDEF_TNF_MEDIA     0x02

/* ---- low-level assembly -------------------------------------------------------------------- */

/* Write one record HEADER (flags, type length, payload length, type) for a payload of `paylen` bytes
 * that the caller then writes straight after it — so a record can be assembled in place with no
 * payload staging buffer. `mbme` carries the Message-Begin / Message-End bits for this record's place
 * in its message. Uses a short record when the payload is < 256 bytes. Returns the header length, or 0
 * if header + payload do not fit `cap`. */
static size_t ndef_hdr(uint8_t mbme, uint8_t tnf, const char *type, size_t paylen,
                       uint8_t *out, size_t cap)
{
    size_t tl = type ? strlen(type) : 0;
    if (tl > 255 || paylen > 0x7FFFFFFFu) { return 0; }
    bool   sr  = (paylen < 256);
    size_t hdr = 1 /*flags*/ + 1 /*type len*/ + (sr ? 1 : 4) /*payload len*/ + tl;
    if (paylen > cap || hdr > cap - paylen) { return 0; }

    size_t i = 0;
    uint8_t flags = (uint8_t)((mbme & (NDEF_MB | NDEF_ME)) | (tnf & 0x07));
    if (sr) { flags |= NDEF_SR; }
    out[i++] = flags;
    out[i++] = (uint8_t)tl;
    if (sr) {
        out[i++] = (uint8_t)paylen;
    } else {
        out[i++] = (uint8_t)((paylen >> 24) & 0xFF);
        out[i++] = (uint8_t)((paylen >> 16) & 0xFF);
        out[i++] = (uint8_t)((paylen >>  8) & 0xFF);
        out[i++] = (uint8_t)( paylen        & 0xFF);
    }
    if (tl) { memcpy(out + i, type, tl); i += tl; }
    return i;
}

/* Emit one record as a stand-alone message (MB + ME both set). `type` is the NDEF type field
 * (e.g. "U", "T", "application/vnd.wfa.wsc"); `payload` may be NULL when `paylen` is 0. Returns the
 * total record length, or 0 on overflow. */
static size_t ndef_record(uint8_t tnf, const char *type, const uint8_t *payload, size_t paylen,
                          uint8_t *out, size_t cap)
{
    size_t h = ndef_hdr(NDEF_MB | NDEF_ME, tnf, type, paylen, out, cap);
    if (h == 0) { return 0; }
    if (paylen) { memcpy(out + h, payload, paylen); }
    return h + paylen;
}

/* ---- URI (WR5) + the schemes that reduce to a URI (WR8: tel / mailto / geo) --------------- */

/* NFC-Forum URI RTD abbreviation table (identifier code -> prefix). Index 0 = no prefix. Ordered as
 * the spec numbers them; the builder scans for the longest prefix that matches the URI. */
static const char *const k_uri_prefix[] = {
    "",                              /* 0x00 */
    "http://www.",                   /* 0x01 */
    "https://www.",                  /* 0x02 */
    "http://",                       /* 0x03 */
    "https://",                      /* 0x04 */
    "tel:",                          /* 0x05 */
    "mailto:",                       /* 0x06 */
    "ftp://anonymous:anonymous@",    /* 0x07 */
    "ftp://ftp.",                    /* 0x08 */
    "ftps://",                       /* 0x09 */
    "sftp://",                       /* 0x0A */
    "smb://",                        /* 0x0B */
    "nfs://",                        /* 0x0C */
    "ftp://",                        /* 0x0D */
    "dav://",                        /* 0x0E */
    "news:",                         /* 0x0F */
    "telnet://",                     /* 0x10 */
    "imap:",                         /* 0x11 */
    "rtsp://",                       /* 0x12 */
    "urn:",                          /* 0x13 */
    "pop:",                          /* 0x14 */
    "sip:",                          /* 0x15 */
    "sips:",                         /* 0x16 */
    "tftp:",                         /* 0x17 */
    "btspp://",                      /* 0x18 */
    "btl2cap://",                    /* 0x19 */
    "btgoep://",                     /* 0x1A */
    "tcpobex://",                    /* 0x1B */
    "irdaobex://",                   /* 0x1C */
    "file://",                       /* 0x1D */
    "urn:epc:id:",                   /* 0x1E */
    "urn:epc:tag:",                  /* 0x1F */
    "urn:epc:pat:",                  /* 0x20 */
    "urn:epc:raw:",                  /* 0x21 */
    "urn:epc:",                      /* 0x22 */
    "urn:nfc:",                      /* 0x23 */
};
#define URI_PREFIX_COUNT (sizeof k_uri_prefix / sizeof k_uri_prefix[0])

/* Split a URI into its NFC-Forum identifier code + the remainder: picks the longest matching prefix
 * so the stored bytes are minimal (code 0 = no abbreviation, *rest = the whole URI). */
static uint8_t uri_split(const char *uri, const char **rest)
{
    uint8_t code = 0;
    size_t  best = 0;                                 /* length of the chosen prefix */
    for (size_t c = 1; c < URI_PREFIX_COUNT; c++) {
        size_t pl = strlen(k_uri_prefix[c]);
        if (pl > best && strncmp(uri, k_uri_prefix[c], pl) == 0) { best = pl; code = (uint8_t)c; }
    }
    *rest = uri + best;
    return code;
}

/* One URI record (payload [identifier code][remaining UTF-8]) with the given MB / ME bits, assembled
 * in place. Returns the record length, or 0 on an empty URI / overflow. */
static size_t uri_record(uint8_t mbme, const char *uri, uint8_t *out, size_t cap)
{
    if (!uri || !uri[0]) { return 0; }
    const char *rest;
    uint8_t     code = uri_split(uri, &rest);
    size_t      rl   = strlen(rest);
    size_t      h    = ndef_hdr(mbme, NDEF_TNF_WELLKNOWN, "U", 1 + rl, out, cap);
    if (h == 0) { return 0; }
    out[h] = code;
    memcpy(out + h + 1, rest, rl);
    return h + 1 + rl;
}

size_t nocsif_ndef_uri(const char *uri, uint8_t *out, size_t cap)
{
    return uri_record(NDEF_MB | NDEF_ME, uri, out, cap);
}

/* Build "<scheme><number>" into dst, dropping whitespace from the number (tel: / sms: URIs can't
 * carry spaces; '+', digits and the RFC 3966 visual separators pass through). Returns the length, or
 * 0 if empty / it does not fit. */
static size_t dial_uri(const char *scheme, const char *number, char *dst, size_t cap)
{
    size_t i = strlen(scheme);
    if (i + 1 > cap) { return 0; }
    memcpy(dst, scheme, i);
    size_t kept = 0;                                  /* number characters kept (whitespace dropped) */
    for (const char *p = number; *p; p++) {
        if (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') { continue; }
        if (i + 1 >= cap) { return 0; }
        dst[i++] = *p;
        kept++;
    }
    if (kept == 0) { return 0; }
    dst[i] = '\0';
    return i;
}

size_t nocsif_ndef_phone(const char *number, uint8_t *out, size_t cap)
{
    if (!number || !number[0]) { return 0; }
    char uri[80];
    if (dial_uri("tel:", number, uri, sizeof uri) == 0) { return 0; }
    return nocsif_ndef_uri(uri, out, cap);
}

size_t nocsif_ndef_geo(const char *lat, const char *lon, uint8_t *out, size_t cap)
{
    if (!lat || !lat[0] || !lon || !lon[0]) { return 0; }
    char uri[80];
    int  ll = (int)strlen(lat), nl = (int)strlen(lon);
    if (4 + ll + 1 + nl + 1 > (int)sizeof uri) { return 0; }
    size_t i = 0;
    memcpy(uri + i, "geo:", 4);     i += 4;
    memcpy(uri + i, lat, (size_t)ll); i += (size_t)ll;
    uri[i++] = ',';
    memcpy(uri + i, lon, (size_t)nl); i += (size_t)nl;
    uri[i] = '\0';
    return nocsif_ndef_uri(uri, out, cap);
}

/* Percent-encode `s` into `dst` (RFC 3986: keep unreserved, escape the rest). Returns bytes written,
 * or SIZE_MAX on overflow. */
static size_t pct_encode(const char *s, char *dst, size_t cap)
{
    static const char hex[] = "0123456789ABCDEF";
    size_t o = 0;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        unsigned char c = *p;
        bool unreserved = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                          (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~';
        if (unreserved) {
            if (o + 1 > cap) { return (size_t)-1; }
            dst[o++] = (char)c;
        } else {
            if (o + 3 > cap) { return (size_t)-1; }
            dst[o++] = '%';
            dst[o++] = hex[c >> 4];
            dst[o++] = hex[c & 0x0F];
        }
    }
    return o;
}

size_t nocsif_ndef_email(const char *addr, const char *subject, const char *body,
                         uint8_t *out, size_t cap)
{
    if (!addr || !addr[0]) { return 0; }
    char uri[NOCSIF_NDEF_MSG_MAX];
    size_t i = 0;
    size_t an = strlen(addr);
    if (7 + an >= sizeof uri) { return 0; }
    memcpy(uri + i, "mailto:", 7); i += 7;
    memcpy(uri + i, addr, an);     i += an;
    char sep = '?';
    if (subject && subject[0]) {
        if (i + 9 >= sizeof uri) { return 0; }
        uri[i++] = sep; sep = '&';
        memcpy(uri + i, "subject=", 8); i += 8;
        size_t e = pct_encode(subject, uri + i, sizeof uri - i - 1);
        if (e == (size_t)-1) { return 0; }
        i += e;
    }
    if (body && body[0]) {
        if (i + 6 >= sizeof uri) { return 0; }
        uri[i++] = sep; sep = '&';
        memcpy(uri + i, "body=", 5); i += 5;
        size_t e = pct_encode(body, uri + i, sizeof uri - i - 1);
        if (e == (size_t)-1) { return 0; }
        i += e;
    }
    uri[i] = '\0';
    return nocsif_ndef_uri(uri, out, cap);
}

size_t nocsif_ndef_sms(const char *number, const char *body, uint8_t *out, size_t cap)
{
    if (!number || !number[0]) { return 0; }
    char   uri[NOCSIF_NDEF_MSG_MAX];
    size_t i = dial_uri("sms:", number, uri, 80);     /* number part capped like tel: */
    if (i == 0) { return 0; }
    if (body && body[0]) {
        if (i + 7 >= sizeof uri) { return 0; }
        memcpy(uri + i, "?body=", 6); i += 6;
        size_t e = pct_encode(body, uri + i, sizeof uri - i - 1);
        if (e == (size_t)-1) { return 0; }
        i += e;
    }
    uri[i] = '\0';
    return nocsif_ndef_uri(uri, out, cap);
}

/* ---- Text (WR8) + Smart Poster ------------------------------------------------------------ */

bool nocsif_ndef_lang_ok(const char *lang)
{
    if (!lang) { return false; }
    size_t n = strlen(lang);
    if (n == 0 || n > 63) { return false; }           /* the length lives in 6 bits of the status byte */
    char c0 = lang[0];
    if (!((c0 >= 'a' && c0 <= 'z') || (c0 >= 'A' && c0 <= 'Z'))) { return false; }
    if (lang[n - 1] == '-') { return false; }
    for (size_t k = 0; k < n; k++) {
        char c = lang[k];
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-';
        if (!ok) { return false; }
    }
    return true;
}

/* One Text record (status byte: bit7 = 0 -> UTF-8, bits5..0 = lang length; then lang; then text) with
 * the given MB / ME bits, assembled in place. Returns the record length, or 0 on a bad lang / overflow. */
static size_t text_record(uint8_t mbme, const char *text, const char *lang, uint8_t *out, size_t cap)
{
    if (!text) { text = ""; }
    if (!lang || !lang[0]) { lang = "en"; }
    if (!nocsif_ndef_lang_ok(lang)) { return 0; }
    size_t ll = strlen(lang);
    size_t tn = strlen(text);
    size_t h  = ndef_hdr(mbme, NDEF_TNF_WELLKNOWN, "T", 1 + ll + tn, out, cap);
    if (h == 0) { return 0; }
    out[h] = (uint8_t)(ll & 0x3F);
    memcpy(out + h + 1, lang, ll);
    memcpy(out + h + 1 + ll, text, tn);
    return h + 1 + ll + tn;
}

size_t nocsif_ndef_text(const char *text, const char *lang, uint8_t *out, size_t cap)
{
    return text_record(NDEF_MB | NDEF_ME, text, lang, out, cap);
}

size_t nocsif_ndef_smart_poster(const char *uri, const char *title, const char *lang,
                                uint8_t *out, size_t cap)
{
    if (!uri || !uri[0]) { return 0; }
    bool    has_title = (title && title[0]);
    /* The poster's payload is itself an NDEF message: the URI record (MB) then the title (ME). */
    uint8_t inner[NOCSIF_NDEF_MSG_MAX];
    size_t  n = uri_record((uint8_t)(NDEF_MB | (has_title ? 0 : NDEF_ME)), uri, inner, sizeof inner);
    if (n == 0) { return 0; }
    if (has_title) {
        size_t t = text_record(NDEF_ME, title, lang, inner + n, sizeof inner - n);
        if (t == 0) { return 0; }
        n += t;
    }
    return ndef_record(NDEF_TNF_WELLKNOWN, "Sp", inner, n, out, cap);
}

/* ---- sizing / string helpers for the compose UI ------------------------------------------- */

size_t nocsif_ndef_tlv_size(size_t msg_len, size_t align)
{
    size_t n = 1 /*03*/ + (msg_len < 0xFF ? 1 : 3) /*length*/ + msg_len + 1 /*FE*/;
    if (align > 1 && (n % align) != 0) { n += align - (n % align); }
    return n;
}

size_t nocsif_ndef_utf8_fit(const char *s, size_t max_bytes)
{
    if (!s) { return 0; }
    size_t n = strlen(s);
    if (n <= max_bytes) { return n; }
    size_t cut = max_bytes;
    /* back off continuation bytes (10xxxxxx) so the cut lands on a sequence boundary */
    while (cut > 0 && (((unsigned char)s[cut]) & 0xC0) == 0x80) { cut--; }
    return cut;
}

/* ---- vCard contact (WR8) ------------------------------------------------------------------ */

/* Append "s" to buf[o..cap) if it fits; returns the new offset or SIZE_MAX on overflow. */
static size_t vc_append(char *buf, size_t o, size_t cap, const char *s)
{
    size_t n = strlen(s);
    if (o + n > cap) { return (size_t)-1; }
    memcpy(buf + o, s, n);
    return o + n;
}

size_t nocsif_ndef_vcard(const char *name, const char *tel, const char *email,
                         uint8_t *out, size_t cap)
{
    bool have = (name && name[0]) || (tel && tel[0]) || (email && email[0]);
    if (!have) { return 0; }

    char vc[NOCSIF_NDEF_MSG_MAX];
    size_t o = 0;
    o = vc_append(vc, o, sizeof vc, "BEGIN:VCARD\r\nVERSION:3.0\r\n");
    if (name && name[0] && o != (size_t)-1) {
        o = vc_append(vc, o, sizeof vc, "N:");  o = (o==(size_t)-1)?o:vc_append(vc, o, sizeof vc, name);
        o = (o==(size_t)-1)?o:vc_append(vc, o, sizeof vc, "\r\nFN:");
        o = (o==(size_t)-1)?o:vc_append(vc, o, sizeof vc, name);
        o = (o==(size_t)-1)?o:vc_append(vc, o, sizeof vc, "\r\n");
    }
    if (tel && tel[0] && o != (size_t)-1) {
        o = vc_append(vc, o, sizeof vc, "TEL:");
        o = (o==(size_t)-1)?o:vc_append(vc, o, sizeof vc, tel);
        o = (o==(size_t)-1)?o:vc_append(vc, o, sizeof vc, "\r\n");
    }
    if (email && email[0] && o != (size_t)-1) {
        o = vc_append(vc, o, sizeof vc, "EMAIL:");
        o = (o==(size_t)-1)?o:vc_append(vc, o, sizeof vc, email);
        o = (o==(size_t)-1)?o:vc_append(vc, o, sizeof vc, "\r\n");
    }
    o = (o==(size_t)-1)?o:vc_append(vc, o, sizeof vc, "END:VCARD\r\n");
    if (o == (size_t)-1) { return 0; }
    return ndef_record(NDEF_TNF_MEDIA, "text/vcard", (const uint8_t *)vc, o, out, cap);
}

/* ---- Wi-Fi credential (WR6, Wi-Fi Simple Config) ------------------------------------------ */

/* WSC attribute IDs (2-byte big-endian type, 2-byte big-endian length, value). */
#define WSC_CREDENTIAL   0x100E
#define WSC_NET_INDEX    0x1026
#define WSC_SSID         0x1045
#define WSC_AUTH_TYPE    0x1003
#define WSC_ENC_TYPE     0x100F
#define WSC_NET_KEY      0x1027
#define WSC_MAC_ADDR     0x1020

/* WSC authentication / encryption 16-bit codes. */
#define WSC_AUTH_OPEN    0x0001
#define WSC_AUTH_WPAPSK  0x0002
#define WSC_AUTH_WPA2PSK 0x0020
#define WSC_AUTH_MIXED   0x0022   /* WPA/WPA2 Personal */
#define WSC_AUTH_SHARED  0x0004   /* WEP (shared key)  */
#define WSC_ENC_NONE     0x0001
#define WSC_ENC_WEP      0x0002
#define WSC_ENC_TKIP     0x0004
#define WSC_ENC_AES      0x0008
#define WSC_ENC_AESTKIP  0x000C

static size_t wsc_tlv16(uint8_t *b, size_t o, size_t cap, uint16_t type, uint16_t val)
{
    if (o + 6 > cap) { return (size_t)-1; }
    b[o++] = (uint8_t)(type >> 8); b[o++] = (uint8_t)type;
    b[o++] = 0x00; b[o++] = 0x02;
    b[o++] = (uint8_t)(val >> 8);  b[o++] = (uint8_t)val;
    return o;
}
static size_t wsc_tlv_bytes(uint8_t *b, size_t o, size_t cap, uint16_t type,
                            const uint8_t *v, size_t vl)
{
    if (o + 4 + vl > cap) { return (size_t)-1; }
    b[o++] = (uint8_t)(type >> 8); b[o++] = (uint8_t)type;
    b[o++] = (uint8_t)(vl >> 8);   b[o++] = (uint8_t)vl;
    if (vl) { memcpy(b + o, v, vl); o += vl; }
    return o;
}

size_t nocsif_ndef_wifi(const char *ssid, const char *pass, nocsif_ndef_wifi_auth_t auth,
                        uint8_t *out, size_t cap)
{
    if (!ssid || !ssid[0]) { return 0; }
    if (!pass) { pass = ""; }
    size_t sl = strlen(ssid), pl = strlen(pass);
    if (sl > 32 || pl > 64) { return 0; }

    uint16_t a, e;
    switch (auth) {
        case NOCSIF_NDEF_WIFI_OPEN:       a = WSC_AUTH_OPEN;    e = WSC_ENC_NONE;    break;
        case NOCSIF_NDEF_WIFI_WEP:        a = WSC_AUTH_SHARED;  e = WSC_ENC_WEP;     break;
        case NOCSIF_NDEF_WIFI_WPA_PSK:    a = WSC_AUTH_WPAPSK;  e = WSC_ENC_TKIP;    break;
        case NOCSIF_NDEF_WIFI_WPA2_MIXED: a = WSC_AUTH_MIXED;   e = WSC_ENC_AESTKIP; break;
        case NOCSIF_NDEF_WIFI_WPA2_PSK:
        default:                          a = WSC_AUTH_WPA2PSK; e = WSC_ENC_AES;     break;
    }

    /* Build the inner Credential body first, then wrap it in the 0x100E attribute. */
    uint8_t inner[160];
    size_t  io = 0;
    const uint8_t idx = 0x01, zero_mac[6] = {0};
    io = wsc_tlv_bytes(inner, io, sizeof inner, WSC_NET_INDEX, &idx, 1);
    if (io != (size_t)-1) { io = wsc_tlv_bytes(inner, io, sizeof inner, WSC_SSID, (const uint8_t *)ssid, sl); }
    if (io != (size_t)-1) { io = wsc_tlv16(inner, io, sizeof inner, WSC_AUTH_TYPE, a); }
    if (io != (size_t)-1) { io = wsc_tlv16(inner, io, sizeof inner, WSC_ENC_TYPE, e); }
    if (io != (size_t)-1) { io = wsc_tlv_bytes(inner, io, sizeof inner, WSC_NET_KEY, (const uint8_t *)pass, pl); }
    if (io != (size_t)-1) { io = wsc_tlv_bytes(inner, io, sizeof inner, WSC_MAC_ADDR, zero_mac, 6); }
    if (io == (size_t)-1) { return 0; }

    uint8_t pay[220];
    size_t  po = wsc_tlv_bytes(pay, 0, sizeof pay, WSC_CREDENTIAL, inner, io);
    if (po == (size_t)-1) { return 0; }
    return ndef_record(NDEF_TNF_MEDIA, "application/vnd.wfa.wsc", pay, po, out, cap);
}

/* ---- Bluetooth OOB pairing carrier (WR7) -------------------------------------------------- */

/* Parse "AA:BB:CC:DD:EE:FF" into 6 bytes (displayed order). Returns true on success. */
static bool parse_mac(const char *s, uint8_t mac[6])
{
    int vals[6], n = 0;
    const char *p = s;
    while (n < 6) {
        int hi = -1, lo = -1;
        for (int k = 0; k < 2 && *p; k++) {
            char c = *p;
            int d = (c >= '0' && c <= '9') ? c - '0' :
                    (c >= 'a' && c <= 'f') ? c - 'a' + 10 :
                    (c >= 'A' && c <= 'F') ? c - 'A' + 10 : -1;
            if (d < 0) { break; }
            if (hi < 0) { hi = d; } else { lo = d; }
            p++;
        }
        if (hi < 0) { return false; }
        vals[n++] = (lo < 0) ? hi : (hi << 4) | lo;
        if (*p == ':' || *p == '-') { p++; }
        else if (*p == '\0') { break; }
    }
    if (n != 6) { return false; }
    for (int i = 0; i < 6; i++) { mac[i] = (uint8_t)vals[i]; }
    return true;
}

size_t nocsif_ndef_bt_oob(const char *mac, const char *name, uint8_t *out, size_t cap)
{
    uint8_t ad[6];
    if (!mac || !parse_mac(mac, ad)) { return 0; }

    /* OOB data block: [2-byte LE total length][BD_ADDR little-endian][EIR: complete local name]. */
    uint8_t pay[160];
    size_t  i = 2;                                     /* reserve the 2 length bytes */
    for (int k = 0; k < 6; k++) { pay[i++] = ad[5 - k]; }   /* BD_ADDR is little-endian on the wire */
    if (name && name[0]) {
        size_t nl = strlen(name);
        if (nl > 100) { nl = 100; }
        if (i + 2 + nl > sizeof pay) { return 0; }
        pay[i++] = (uint8_t)(nl + 1);                  /* EIR length (type + value) */
        pay[i++] = 0x09;                               /* EIR type: Complete Local Name */
        memcpy(pay + i, name, nl); i += nl;
    }
    pay[0] = (uint8_t)(i & 0xFF);                      /* total OOB length, little-endian */
    pay[1] = (uint8_t)(i >> 8);
    return ndef_record(NDEF_TNF_MEDIA, "application/vnd.bluetooth.ep.oob", pay, i, out, cap);
}

/* ======================================================================================
 * J4 — out-of-band handover READ side (decode). All bounds-checked; no allocation.
 * ===================================================================================== */

/* Find a WSC TLV (2-byte big-endian type, 2-byte big-endian length) of `type` in [b, b+n). On a hit
 * *val points at the value, *vlen is its length, and true is returned. */
static bool wsc_find(const uint8_t *b, size_t n, uint16_t type, const uint8_t **val, uint16_t *vlen)
{
    size_t i = 0;
    while (i + 4 <= n) {
        uint16_t t = (uint16_t)((b[i] << 8) | b[i + 1]);
        uint16_t l = (uint16_t)((b[i + 2] << 8) | b[i + 3]);
        i += 4;
        if (i + l > n) { break; }               /* lying length -> stop */
        if (t == type) { if (val) { *val = b + i; } if (vlen) { *vlen = l; } return true; }
        i += l;
    }
    return false;
}

/* Map the WSC 16-bit authentication / encryption codes to our enum + a short display label. */
static void wsc_auth_map(uint16_t auth, uint16_t enc, nocsif_ndef_handover_t *out)
{
    const char *lbl;
    nocsif_ndef_wifi_auth_t a;
    switch (auth) {
        case 0x0001: a = NOCSIF_NDEF_WIFI_OPEN;       lbl = "open";       break;  /* Open      */
        case 0x0004: a = NOCSIF_NDEF_WIFI_WEP;        lbl = "WEP";        break;  /* Shared/WEP*/
        case 0x0002: a = NOCSIF_NDEF_WIFI_WPA_PSK;    lbl = "WPA";        break;  /* WPA-PSK   */
        case 0x0020: a = NOCSIF_NDEF_WIFI_WPA2_PSK;   lbl = "WPA2";       break;  /* WPA2-PSK  */
        case 0x0022: a = NOCSIF_NDEF_WIFI_WPA2_MIXED; lbl = "WPA/WPA2";   break;  /* mixed     */
        default:
            if (enc == 0x0001) { a = NOCSIF_NDEF_WIFI_OPEN; lbl = "open"; }
            else               { a = NOCSIF_NDEF_WIFI_WPA2_PSK; lbl = "WPA2"; }   /* safe default */
            break;
    }
    if (enc == 0x0001 && auth != 0x0004) { a = NOCSIF_NDEF_WIFI_OPEN; lbl = "open"; }
    out->wifi_auth = a;
    size_t ll = strlen(lbl);
    if (ll >= sizeof out->wifi_auth_label) { ll = sizeof out->wifi_auth_label - 1; }
    memcpy(out->wifi_auth_label, lbl, ll);
    out->wifi_auth_label[ll] = '\0';
}

/* A tiny bounded string copy from raw bytes (ndef.c keeps no <stdio.h>; avoids pulling snprintf in). */
static void nd_strlcpy(char *dst, size_t cap, const uint8_t *src, size_t n)
{
    size_t j = 0;
    if (cap == 0) { return; }
    for (; j < n && j + 1 < cap; j++) { dst[j] = (char)src[j]; }
    dst[j] = '\0';
}

static void decode_wsc(const uint8_t *pay, size_t plen, nocsif_ndef_handover_t *out)
{
    /* The credential may be wrapped in a Credential (0x100E) attribute, or laid out at the top level. */
    const uint8_t *scan = pay; size_t scanlen = plen;
    const uint8_t *cred; uint16_t credlen;
    if (wsc_find(pay, plen, 0x100E, &cred, &credlen)) { scan = cred; scanlen = credlen; }

    const uint8_t *v; uint16_t vl;
    bool have_ssid = false;
    if (wsc_find(scan, scanlen, 0x1045, &v, &vl)) {        /* SSID */
        nd_strlcpy(out->wifi_ssid, sizeof out->wifi_ssid, v, vl);
        have_ssid = (out->wifi_ssid[0] != '\0');
    }
    if (wsc_find(scan, scanlen, 0x1027, &v, &vl)) {        /* Network Key (passphrase) */
        nd_strlcpy(out->wifi_pass, sizeof out->wifi_pass, v, vl);
    }
    uint16_t auth = 0, enc = 0;
    if (wsc_find(scan, scanlen, 0x1003, &v, &vl) && vl >= 2) { auth = (uint16_t)((v[0] << 8) | v[1]); }
    if (wsc_find(scan, scanlen, 0x100F, &v, &vl) && vl >= 2) { enc  = (uint16_t)((v[0] << 8) | v[1]); }
    wsc_auth_map(auth, enc, out);

    if (have_ssid) { out->has_wifi = true; }
}

/* classic BR/EDR OOB: [2-byte LE total length][BD_ADDR 6, little-endian][EIR {len,type,value}...] */
static void decode_bt_ep(const uint8_t *pay, size_t plen, nocsif_ndef_handover_t *out)
{
    if (plen < 8) { return; }
    for (int k = 0; k < 6; k++) { out->bt_addr[k] = pay[2 + (5 - k)]; }   /* LE on the wire -> display */
    size_t i = 8;
    while (i < plen) {
        uint8_t l = pay[i];
        if (l == 0 || i + 1 + l > plen) { break; }
        uint8_t type = pay[i + 1];
        if (type == 0x09 || type == 0x08) {                               /* complete / short name */
            nd_strlcpy(out->bt_name, sizeof out->bt_name, pay + i + 2, (size_t)(l - 1));
        }
        i += 1 + l;
    }
    out->has_bt = true;
}

/* BLE OOB: a flat run of AD structures {len,type,value}. The LE device address rides AD type 0x1B
 * (6 address bytes little-endian + 1 address-type byte); the name is AD 0x09 / 0x08. */
static void decode_bt_le(const uint8_t *pay, size_t plen, nocsif_ndef_handover_t *out)
{
    size_t i = 0;
    bool have_addr = false;
    while (i < plen) {
        uint8_t l = pay[i];
        if (l == 0 || i + 1 + l > plen) { break; }
        uint8_t type = pay[i + 1];
        const uint8_t *v = pay + i + 2;
        uint8_t vl = (uint8_t)(l - 1);
        if (type == 0x1B && vl >= 6) {                                    /* LE Bluetooth Device Address */
            for (int k = 0; k < 6; k++) { out->bt_addr[k] = v[5 - k]; }
            have_addr = true;
        } else if (type == 0x09 || type == 0x08) {
            nd_strlcpy(out->bt_name, sizeof out->bt_name, v, vl);
        }
        i += 1 + l;
    }
    if (have_addr || out->bt_name[0]) { out->has_bt = true; }
}

static bool type_is(const uint8_t *type, uint8_t tlen, const char *lit)
{
    size_t ll = strlen(lit);
    return tlen == ll && memcmp(type, lit, ll) == 0;
}

/* Walk one NDEF message, decoding carrier records. Descends one level into a Handover Select / Request
 * ("Hs" / "Hr") record whose payload nests the carrier message. `depth` guards the recursion. */
static void parse_msg(const uint8_t *p, size_t n, nocsif_ndef_handover_t *out, int depth)
{
    size_t i = 0;
    int guard = 0;
    while (i < n && guard++ < 24) {
        uint8_t hdr = p[i++];
        if (i >= n) { break; }
        bool sr = (hdr & 0x10U) != 0;
        bool il = (hdr & 0x08U) != 0;
        uint8_t tnf  = (uint8_t)(hdr & 0x07U);
        uint8_t tlen = p[i++];
        size_t  plen;
        if (sr) { if (i >= n) { break; } plen = p[i++]; }
        else {
            if (i + 4 > n) { break; }
            plen = ((size_t)p[i] << 24) | ((size_t)p[i + 1] << 16) |
                   ((size_t)p[i + 2] << 8) | (size_t)p[i + 3];
            i += 4;
        }
        uint8_t idlen = 0;
        if (il) { if (i >= n) { break; } idlen = p[i++]; }
        if (i + tlen > n) { break; }
        const uint8_t *type = p + i; i += tlen;
        if (il) { if (i + idlen > n) { break; } i += idlen; }
        if (i + plen > n) { plen = (i <= n) ? n - i : 0; }
        const uint8_t *payload = p + i; i += plen;
        out->records++;

        if (tnf == 0x02) {                                      /* MIME media type */
            if (type_is(type, tlen, "application/vnd.wfa.wsc")) {
                decode_wsc(payload, plen, out);
            } else if (type_is(type, tlen, "application/vnd.bluetooth.ep.oob")) {
                decode_bt_ep(payload, plen, out);
            } else if (type_is(type, tlen, "application/vnd.bluetooth.le.oob")) {
                decode_bt_le(payload, plen, out);
            }
        } else if (tnf == 0x01 && tlen == 2 && type[0] == 'H' &&
                   (type[1] == 's' || type[1] == 'r') && depth < 2 && plen >= 1) {
            /* Handover Select / Request: 1 version byte, then a nested NDEF message of carriers. */
            parse_msg(payload + 1, plen - 1, out, depth + 1);
        }
        if (hdr & 0x40U) { break; }                             /* ME: message end */
    }
}

bool nocsif_ndef_parse_handover(const uint8_t *msg, size_t len, nocsif_ndef_handover_t *out)
{
    if (!out) { return false; }
    memset(out, 0, sizeof *out);
    if (!msg || len == 0) { return false; }
    parse_msg(msg, len, out, 0);
    return out->has_wifi || out->has_bt;
}

bool nocsif_ndef_find_in_dump(const uint8_t *dump, size_t len, int fam_is_v,
                              size_t *msg_off, size_t *msg_len)
{
    if (!dump || len < 4) { return false; }
    size_t cc_off, data_off;
    if (!fam_is_v) { cc_off = 12; data_off = 16; }                 /* Type 2: CC page 3, data page 4 */
    else           { cc_off = 0;  data_off = (len > 8 && dump[2] == 0x00) ? 8 : 4; }  /* Type 5 */
    if (cc_off + 3 >= len || data_off >= len) { return false; }
    uint8_t magic = dump[cc_off];
    if (magic != 0xE1 && magic != 0xE2) { return false; }          /* not NDEF-formatted */

    size_t i = data_off;
    int guard = 0;
    while (i < len && guard++ < 64) {
        uint8_t t = dump[i++];
        if (t == 0x00) { continue; }                               /* NULL TLV */
        if (t == 0xFE) { break; }                                  /* Terminator TLV */
        if (i >= len) { break; }
        size_t l = dump[i++];
        if (l == 0xFF) {                                           /* 3-byte length form */
            if (i + 2 > len) { break; }
            l = ((size_t)dump[i] << 8) | dump[i + 1];
            i += 2;
        }
        if (t == 0x03) {                                           /* NDEF message TLV */
            if (msg_off) { *msg_off = i; }
            if (msg_len) { *msg_len = (i + l <= len) ? l : (len - i); }
            return true;
        }
        i += l;
    }
    return false;
}
