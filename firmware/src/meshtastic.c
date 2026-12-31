/*
 * NocSif — Meshtastic protocol layer. See meshtastic.h. Constants and layouts follow the Meshtastic firmware
 * (RadioInterface, MeshRadio.h, Channels, CryptoEngine) and its protobufs (mesh.proto, portnums.proto); the
 * code is written from those definitions, nothing is copied. Test on the PC:
 * tools/meshtastic_test/test_meshtastic.py.
 *
 * AES runs on the caller's stack (~600 B) and outside the lock.
 */
#include "meshtastic.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#include "mbedtls/aes.h"
#include "mbedtls/sha256.h"

#ifdef ESP_PLATFORM
#include "freertos/FreeRTOS.h"
#include "esp_heap_caps.h"
#include "esp_random.h"
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
#define LOCK()    portENTER_CRITICAL(&s_mux)
#define UNLOCK()  portEXIT_CRITICAL(&s_mux)
#define MT_ALLOC(n)  heap_caps_calloc(1, (n), MALLOC_CAP_SPIRAM)
#else
#include <stdlib.h>
#define LOCK()    ((void)0)
#define UNLOCK()  ((void)0)
#define MT_ALLOC(n)  calloc(1, (n))
uint32_t esp_random(void);                     /* the host test brings its own */
#endif

/* ---- presets --------------------------------------------------------------------------------------- */
static const nocsif_mt_preset_t k_preset[NOCSIF_MT_PRESETS] = {      /* the name is also the public channel's name */
    { "LongFast",   250.0f, 11, 5 },
    { "MediumFast", 250.0f,  9, 5 },
    { "MediumSlow", 250.0f, 10, 5 },
    { "LongMod",    125.0f, 11, 8 },
    { "LongSlow",   125.0f, 12, 8 },
    { "LongTurbo",  500.0f, 11, 8 },
    { "ShortFast",  250.0f,  7, 5 },
    { "ShortSlow",  250.0f,  8, 5 },
    { "ShortTurbo", 500.0f,  7, 5 },
};
const nocsif_mt_preset_t *nocsif_mt_preset(int i)
{
    return &k_preset[(i >= 0 && i < NOCSIF_MT_PRESETS) ? i : 0];
}

#define US_LO_MHZ 902.0f
#define US_HI_MHZ 928.0f
float nocsif_mt_freq_us(int preset, const char *name)
{
    const nocsif_mt_preset_t *p = nocsif_mt_preset(preset);
    uint32_t h = 5381;                                               /* djb2 */
    for (const char *c = name; *c; c++) h = ((h << 5) + h) + (uint8_t)*c;
    const uint32_t slots = (uint32_t)floorf((US_HI_MHZ - US_LO_MHZ) / (p->bw_khz / 1000.0f));
    return US_LO_MHZ + p->bw_khz / 2000.0f + (float)(h % slots) * (p->bw_khz / 1000.0f);
}

uint32_t nocsif_mt_airtime_ms(int preset, int len)
{
    const nocsif_mt_preset_t *p = nocsif_mt_preset(preset);
    const float tsym = (float)(1u << p->sf) / p->bw_khz;             /* ms */
    const int   de   = tsym >= 16.0f ? 1 : 0;                        /* low data rate optimisation, as RadioLib sets it */
    const float n    = ceilf((float)(8 * len - 4 * p->sf + 28 + 16) / (float)(4 * (p->sf - 2 * de)));
    return (uint32_t)((NOCSIF_MT_PREAMBLE + 4.25f + 8.0f + (n > 0 ? n : 0) * p->cr) * tsym + 0.5f);
}

/* ---- keys + channels ------------------------------------------------------------------------------- */
/* The published key of the public default channel: not a secret, every Meshtastic node has it. */
static const uint8_t k_public_key[16] = { 0xd4, 0xf1, 0xbb, 0x3a, 0x20, 0x29, 0x07, 0x59,
                                          0xf0, 0xbc, 0xff, 0xab, 0xcf, 0x4e, 0x69, 0x01 };
typedef struct {
    char    name[NOCSIF_MT_NAME_MAX + 1];
    uint8_t key[32];
    uint8_t key_len;      /* 0 (not encrypted), 16 or 32 */
    uint8_t hash;
    bool    used;
} mt_chan_t;

static uint8_t xor8(const uint8_t *p, size_t n) { uint8_t x = 0; while (n--) x ^= *p++; return x; }
static void chan_set(mt_chan_t *c, const char *name, const uint8_t *key, int len)
{
    memset(c, 0, sizeof *c);
    snprintf(c->name, sizeof c->name, "%s", name);
    if (len > 0) memcpy(c->key, key, (size_t)len);
    c->key_len = (uint8_t)len;
    c->hash = xor8((const uint8_t *)c->name, strlen(c->name)) ^ xor8(c->key, (size_t)len);
    c->used = true;
}

static const char k_b64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
int nocsif_mt_key_parse(const char *b64, uint8_t key[32])
{
    uint8_t  raw[33];
    int      n = 0, bits = 0;
    uint32_t acc = 0;
    if (!b64) return -1;
    for (const char *c = b64; *c && *c != '='; c++) {
        const char ch = *c == '-' ? '+' : *c == '_' ? '/' : *c;      /* the URL-safe spelling too */
        if (ch == ' ') continue;
        const char *p = strchr(k_b64, ch);
        if (!p) return -1;
        acc = (acc << 6) | (uint32_t)(p - k_b64);
        if ((bits += 6) >= 8) {
            bits -= 8;
            if (n >= (int)sizeof raw) return -1;
            raw[n++] = (uint8_t)(acc >> bits);
        }
    }
    if (n == 1) {                                                    /* the short form: 0 = none, k = a published key */
        if (raw[0] == 0) return 0;
        memcpy(key, k_public_key, 16);
        key[15] = (uint8_t)(key[15] + raw[0] - 1);
        return 16;
    }
    if (n != 16 && n != 32) return -1;
    memcpy(key, raw, (size_t)n);
    return n;
}

static void key_b64(const uint8_t key[16], char b64[48])
{
    uint8_t k[18] = { 0 };                                           /* 16 + 2 zero bytes: whole groups of three */
    memcpy(k, key, 16);
    int o = 0;
    for (int i = 0; i < 18; i += 3) {
        const uint32_t v = ((uint32_t)k[i] << 16) | ((uint32_t)k[i + 1] << 8) | k[i + 2];
        for (int s = 18; s >= 0; s -= 6) b64[o++] = k_b64[(v >> s) & 63];
    }
    b64[22] = b64[23] = '=';
    b64[24] = '\0';
}

void nocsif_mt_key_make(char b64[48])
{
    uint8_t k[16];
    for (int i = 0; i < 16; i += 4) { const uint32_t r = esp_random(); memcpy(k + i, &r, 4); }
    key_b64(k, b64);
}

void nocsif_mt_key_from_words(const char *words, char b64[48])
{
    uint8_t h[32];
    (void)mbedtls_sha256((const uint8_t *)words, strlen(words), h, 0);
    key_b64(h, b64);
}

/* AES-CTR both ways. Without a key the channel is not encrypted. */
static void mt_crypt(const uint8_t *key, int key_len, uint32_t from, uint32_t id, uint8_t *buf, int n)
{
    if (key_len == 0 || n <= 0) return;
    uint8_t ctr[16] = { 0 }, ks[16];
    for (int i = 0; i < 4; i++) { ctr[i] = (uint8_t)(id >> (8 * i)); ctr[8 + i] = (uint8_t)(from >> (8 * i)); }
    mbedtls_aes_context aes;
    mbedtls_aes_init(&aes);
    mbedtls_aes_setkey_enc(&aes, key, (unsigned)key_len * 8);
    for (int off = 0; off < n; off += 16) {
        mbedtls_aes_crypt_ecb(&aes, MBEDTLS_AES_ENCRYPT, ctr, ks);
        for (int i = 0; i < 16 && off + i < n; i++) buf[off + i] ^= ks[i];
        for (int i = 15; i >= 12 && ++ctr[i] == 0; i--) { }          /* 32-bit counter, high byte first */
    }
    mbedtls_aes_free(&aes);
}

/* ---- protobuf: just the two messages that are needed ----------------------------------------------- */
enum { PORT_TEXT = 1, PORT_NODEINFO = 4, PORT_MAX = 511 };

typedef struct { const uint8_t *p, *end; bool bad; } pb_t;
static uint64_t pb_varint(pb_t *b)
{
    uint64_t v = 0;
    for (int s = 0; s < 64; s += 7) {
        if (b->p >= b->end) break;
        const uint8_t c = *b->p++;
        v |= (uint64_t)(c & 0x7F) << s;
        if (!(c & 0x80)) return v;
    }
    b->bad = true;
    return 0;
}
/* The next field: its number (0 = the end, or broken: b->bad). *v = a number, or the length with *d = the bytes. */
static uint32_t pb_next(pb_t *b, int *wire, uint64_t *v, const uint8_t **d)
{
    if (b->p >= b->end || b->bad) return 0;
    const uint64_t tag = pb_varint(b);
    const uint32_t field = (uint32_t)(tag >> 3);
    *wire = (int)(tag & 7);
    *d = NULL;
    size_t n = 0;
    switch (*wire) {
    case 0: *v = pb_varint(b); break;
    case 1: n = 8; break;
    case 5: n = 4; break;
    case 2: *v = pb_varint(b); n = *v > 255 ? 256 : (size_t)*v; break;
    default: b->bad = true; break;
    }
    if (!b->bad && n) {
        if (n > (size_t)(b->end - b->p)) b->bad = true;
        else { *d = b->p; b->p += n; }
    }
    if (field == 0 || tag > 0xFFFF) b->bad = true;
    return b->bad ? 0 : field;
}

typedef struct { uint32_t port; const uint8_t *pay; int len; bool emoji; } mt_data_t;
/* Strict on purpose: a wrong key gives random bytes, and this decides whether the key was right. */
static bool data_decode(const uint8_t *p, int n, mt_data_t *out)
{
    pb_t b = { p, p + n, false };
    memset(out, 0, sizeof *out);
    int wire; uint64_t v = 0; const uint8_t *d;
    for (uint32_t f; (f = pb_next(&b, &wire, &v, &d)) != 0; ) {
        static const uint8_t want[11] = { 9, 0, 2, 0, 5, 5, 5, 5, 5, 0, 2 };   /* wire type of fields 1..10 */
        if (f <= 10 && wire != want[f]) return false;
        if (f == 1) out->port = v > PORT_MAX ? 0 : (uint32_t)v;
        else if (f == 2) { out->pay = d; out->len = (int)v; }
        else if (f == 8) out->emoji = d[0] || d[1] || d[2] || d[3];
    }
    return !b.bad && out->port != 0;
}

static int data_encode(uint8_t *o, uint32_t port, const uint8_t *pay, int len)
{
    int n = 0;
    o[n++] = 0x08; o[n++] = (uint8_t)port;                           /* portnum (both ports used are < 128) */
    o[n++] = 0x12;                                                   /* payload */
    if (len > 127) { o[n++] = (uint8_t)(len & 0x7F) | 0x80; o[n++] = (uint8_t)(len >> 7); }
    else o[n++] = (uint8_t)len;
    memcpy(o + n, pay, (size_t)len);
    n += len;
    o[n++] = 0x48; o[n++] = 0x00;                                    /* bitfield 0: not OK to pass on to the internet (MQTT) */
    return n;
}

static int put_str(uint8_t *o, int field, const char *s)
{
    const int l = (int)strlen(s);
    o[0] = (uint8_t)(field << 3 | 2); o[1] = (uint8_t)l;
    memcpy(o + 2, s, (size_t)l);
    return l + 2;
}
/* `User`: id, long name, short name, hardware 255 (private), role 1 (client mute: does not forward). */
static int user_encode(uint8_t *o, uint32_t node)
{
    char t[24];
    int n = 0;
    snprintf(t, sizeof t, "!%08lx", (unsigned long)node);            n += put_str(o + n, 1, t);
    snprintf(t, sizeof t, "NocSif %04lx", (unsigned long)(node & 0xFFFF)); n += put_str(o + n, 2, t);
    snprintf(t, sizeof t, "%04lx", (unsigned long)(node & 0xFFFF));  n += put_str(o + n, 3, t);
    o[n++] = 0x28; o[n++] = 0xFF; o[n++] = 0x01;
    o[n++] = 0x38; o[n++] = 0x01;
    return n;
}

void nocsif_mt_text_clean(char *out, size_t n, const uint8_t *in, size_t len)
{
    size_t o = 0;
    bool unknown = false;                                            /* the previous one was a '?': do not repeat it */
    for (size_t i = 0; i < len && o + 1 < n; ) {
        const uint8_t c = in[i];
        if (c < 0x80) { out[o++] = (c < 0x20 || c == 0x7F) ? ' ' : (char)c; i++; unknown = false; continue; }
        const int l = c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : c >= 0xC0 ? 2 : 1;
        uint32_t cp = l == 4 ? c & 7u : l == 3 ? c & 15u : c & 31u;
        int k = 1;
        while (k < l && i + (size_t)k < len && (in[i + k] & 0xC0) == 0x80) cp = cp << 6 | (in[i + k++] & 0x3Fu);
        i += (size_t)k;
        char r = '?';
        if (k == l && l > 1) {
            if (cp == 0x2018 || cp == 0x2019) r = '\'';
            else if (cp == 0x201C || cp == 0x201D) r = '"';
            else if (cp >= 0x2010 && cp <= 0x2015) r = '-';
            else if (cp == 0xA0) r = ' ';
            else if (cp == 0x2026) { for (int j = 0; j < 3 && o + 1 < n; j++) out[o++] = '.'; unknown = false; continue; }
            else if (cp == 0x200D || (cp >= 0xFE00 && cp <= 0xFE0F)) continue;   /* emoji joiners: invisible */
        }
        if (r == '?' && unknown) continue;
        unknown = r == '?';
        out[o++] = r;
    }
    if (n) out[o] = '\0';
}

/* ---- state ------------------------------------------------------------------------------------------ */
#define MT_NODES     64
#define MT_SEEN      64
#define MT_TXQ       4
#define MT_TRIES     3                       /* a text for the mesh: until another node passes it on, at most 3 times */
#define MT_NAME_US   (3LL * 3600 * 1000000)  /* our own name at most this often per channel */

typedef struct { uint32_t num; int64_t us; char name[26]; } mt_node_t;
typedef struct {
    bool     used, busy;                     /* busy: the worker has it on air */
    uint32_t seq, id;                        /* the list entry (0 = our name), the packet id (kept for repeats) */
    uint8_t  chan, tries, tries_max;
    int64_t  due;
} mt_tx_t;
typedef struct {
    nocsif_mt_cfg_t cfg;
    uint32_t  node;
    float     mhz;
    mt_chan_t chan[2];
    nocsif_mt_msg_t msg[NOCSIF_MT_MSGS];     /* ring: seq s sits at (s - 1) % MSGS */
    uint32_t  seq_last, seq_floor;           /* entries floor+1 .. last exist */
    mt_node_t nodes[MT_NODES];
    struct { uint32_t from, id; } seen[MT_SEEN];
    int       seen_i;
    mt_tx_t   tx[MT_TXQ];
    int64_t   name_us[2];                    /* our name last sent per channel */
    uint32_t  id_ctr;
    nocsif_mt_stats_t st;
} mt_state_t;
static mt_state_t *S;

bool nocsif_mt_configure(const nocsif_mt_cfg_t *cfg, uint32_t node)
{
    if (!S) {
        mt_state_t *s = MT_ALLOC(sizeof *s);
        if (!s) return false;
        S = s;
    }
    nocsif_mt_cfg_t c = *cfg;
    if (c.preset < 0 || c.preset >= NOCSIF_MT_PRESETS) c.preset = 0;
    c.hops = c.hops < 0 ? 0 : c.hops > 7 ? 7 : c.hops;
    c.dbm  = c.dbm < -9 ? -9 : c.dbm > 22 ? 22 : c.dbm;
    mt_chan_t ch[2];
    memset(ch, 0, sizeof ch);
    chan_set(&ch[0], k_preset[c.preset].name, k_public_key, sizeof k_public_key);
    bool ok = true;
    if (c.priv_name[0]) {
        uint8_t key[32];
        const int l = nocsif_mt_key_parse(c.priv_key, key);
        if (l > 0) chan_set(&ch[1], c.priv_name, key, l);
        else ok = false;                                             /* never fall back to an open channel */
    }
    const float mhz = nocsif_mt_freq_us(c.preset, ch[0].name);
    LOCK();
    S->cfg = c; S->node = node; S->mhz = mhz;
    memcpy(S->chan, ch, sizeof ch);
    UNLOCK();
    return ok;
}
void nocsif_mt_cfg_get(nocsif_mt_cfg_t *out)
{
    memset(out, 0, sizeof *out);
    if (!S) return;
    LOCK(); *out = S->cfg; UNLOCK();
}
float nocsif_mt_freq(void)        { return S ? S->mhz : 0.0f; }
bool  nocsif_mt_has_private(void) { return S && S->chan[1].used; }

/* ---- names (lock held) ---- */
static void name_of(uint32_t num, char *out, size_t n)
{
    for (int i = 0; i < MT_NODES; i++)
        if (S->nodes[i].num == num && S->nodes[i].name[0]) { snprintf(out, n, "%s", S->nodes[i].name); return; }
    snprintf(out, n, "!%08lx", (unsigned long)num);
}
static void name_learn(uint32_t num, const char *name, int64_t now)
{
    mt_node_t *e = &S->nodes[0];
    for (int i = 0; i < MT_NODES; i++) {
        if (S->nodes[i].num == num) { e = &S->nodes[i]; break; }
        if (S->nodes[i].us < e->us) e = &S->nodes[i];                /* else the one heard longest ago makes room */
    }
    if (e->num == 0) S->st.nodes++;
    e->num = num; e->us = now;
    snprintf(e->name, sizeof e->name, "%s", name);
    for (int i = 0; i < NOCSIF_MT_MSGS; i++)                         /* texts that came before the name */
        if (S->msg[i].seq && S->msg[i].from == num) snprintf(S->msg[i].who, sizeof S->msg[i].who, "%s", name);
}

static nocsif_mt_msg_t *msg_at(uint32_t seq)                         /* lock held */
{
    if (seq == 0 || seq <= S->seq_floor || seq > S->seq_last || S->seq_last - seq >= NOCSIF_MT_MSGS) return NULL;
    return &S->msg[(seq - 1) % NOCSIF_MT_MSGS];
}
static nocsif_mt_msg_t *msg_new(void)                                /* lock held */
{
    const uint32_t seq = ++S->seq_last;
    nocsif_mt_msg_t *m = &S->msg[(seq - 1) % NOCSIF_MT_MSGS];
    memset(m, 0, sizeof *m);
    m->seq = seq;
    return m;
}

/* ---- receive ---- */
static uint32_t rd32(const uint8_t *p) { return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static void wr32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i)); }

void nocsif_mt_rx_crc_error(void) { if (S) { LOCK(); S->st.crc_bad++; UNLOCK(); } }

nocsif_mt_rx_t nocsif_mt_rx(const uint8_t *f, int len, int rssi, int snr_x4, int64_t now)
{
    if (!S) return NOCSIF_MT_RX_BAD;
    if (len <= NOCSIF_MT_HDR_LEN || len > NOCSIF_MT_FRAME_MAX || rd32(f + 4) == 0 || rd32(f + 4) == NOCSIF_MT_BROADCAST) {
        LOCK(); S->st.bad++; UNLOCK();
        return NOCSIF_MT_RX_BAD;
    }
    const uint32_t to = rd32(f), from = rd32(f + 4), id = rd32(f + 8);
    const uint8_t  flags = f[12], hash = f[13];
    const int hop_limit = flags & 7, hop_start = flags >> 5;

    mt_chan_t ch[2];
    nocsif_mt_rx_t early = NOCSIF_MT_RX_BAD;
    LOCK();
    const uint32_t self = S->node;
    S->st.rx++;
    S->st.last_us = now; S->st.last_rssi = rssi; S->st.last_snr_x4 = snr_x4; S->st.last_from = from;
    if (from == self) {                                              /* our own packet comes back: it was passed on */
        early = NOCSIF_MT_RX_ECHO;
        for (int i = 0; i < MT_TXQ; i++) {
            mt_tx_t *t = &S->tx[i];
            if (t->used && t->id == id && t->tries > 0 && !t->busy) t->used = false;    /* no more repeats needed */
        }
        for (int i = 0; i < NOCSIF_MT_MSGS; i++) {
            nocsif_mt_msg_t *m = &S->msg[i];
            if (m->seq && m->from == self && m->id == id && m->state != NOCSIF_MT_RELAYED) { m->state = NOCSIF_MT_RELAYED; S->st.relayed++; }
        }
    } else {
        for (int i = 0; i < MT_SEEN; i++) if (S->seen[i].from == from && S->seen[i].id == id) { early = NOCSIF_MT_RX_DUP; S->st.dup++; break; }
        if (early == NOCSIF_MT_RX_BAD) {
            S->seen[S->seen_i].from = from; S->seen[S->seen_i].id = id;
            S->seen_i = (S->seen_i + 1) % MT_SEEN;
        }
    }
    memcpy(ch, S->chan, sizeof ch);
    UNLOCK();
    if (early != NOCSIF_MT_RX_BAD) return early;

    uint8_t   buf[NOCSIF_MT_FRAME_MAX];
    const int n = len - NOCSIF_MT_HDR_LEN;
    mt_data_t d;
    int c;
    for (c = 0; c < 2; c++) {
        if (!ch[c].used || ch[c].hash != hash) continue;
        memcpy(buf, f + NOCSIF_MT_HDR_LEN, (size_t)n);
        mt_crypt(ch[c].key, ch[c].key_len, from, id, buf, n);
        if (data_decode(buf, n, &d)) break;
    }
    if (c == 2) { LOCK(); S->st.sealed++; UNLOCK(); return NOCSIF_MT_RX_SEALED; }

    if (d.port == PORT_TEXT && d.len > 0 && (to == NOCSIF_MT_BROADCAST || to == self)) {     /* others' direct messages are not ours to show */
        char text[NOCSIF_MT_TEXT_RX + 1];
        nocsif_mt_text_clean(text, sizeof text, d.pay, (size_t)d.len);
        LOCK();
        nocsif_mt_msg_t *m = msg_new();
        m->from = from; m->to = to; m->id = id; m->us = now;
        m->rssi = (int16_t)rssi; m->snr_x4 = (int8_t)(snr_x4 < -128 ? -128 : snr_x4 > 127 ? 127 : snr_x4);
        m->hops = (uint8_t)(hop_start > hop_limit ? hop_start - hop_limit : 0);
        m->chan = (uint8_t)c; m->state = NOCSIF_MT_RECEIVED;
        name_of(from, m->who, sizeof m->who);
        memcpy(m->text, text, sizeof m->text);
        S->st.text++;
        UNLOCK();
        return NOCSIF_MT_RX_TEXT;
    }
    if (d.port == PORT_NODEINFO && d.len > 0) {
        pb_t b = { d.pay, d.pay + d.len, false };
        int wire; uint64_t v = 0; const uint8_t *p;
        char nm[26] = "";
        for (uint32_t fl; (fl = pb_next(&b, &wire, &v, &p)) != 0; )
            if (fl == 2 && wire == 2 && p) nocsif_mt_text_clean(nm, sizeof nm, p, (size_t)v);
        const bool good = !b.bad && nm[0];
        LOCK();
        if (good) { name_learn(from, nm, now); S->st.names++; } else S->st.other++;
        UNLOCK();
        return good ? NOCSIF_MT_RX_NAME : NOCSIF_MT_RX_OTHER;
    }
    LOCK(); S->st.other++; UNLOCK();
    return NOCSIF_MT_RX_OTHER;
}

/* ---- send ---- */
static uint32_t new_id(void)                                         /* lock held: 22 random bits + a 10-bit counter */
{
    if (S->id_ctr == 0) S->id_ctr = esp_random();
    const uint32_t id = (esp_random() << 10) | (++S->id_ctr & 0x3FF);
    return id ? id : 1;
}
static mt_tx_t *tx_free(void) { for (int i = 0; i < MT_TXQ; i++) if (!S->tx[i].used) return &S->tx[i]; return NULL; }

uint32_t nocsif_mt_send(const char *text, int chan, int64_t now)
{
    if (!S || !text || !text[0] || chan < 0 || chan > 1) return 0;
    uint32_t seq = 0;
    LOCK();
    mt_tx_t *t = S->chan[chan].used ? tx_free() : NULL;
    if (t) {
        nocsif_mt_msg_t *m = msg_new();
        seq = m->seq;
        m->from = S->node; m->to = NOCSIF_MT_BROADCAST; m->id = new_id(); m->us = now;
        m->chan = (uint8_t)chan; m->state = NOCSIF_MT_QUEUED;
        snprintf(m->who, sizeof m->who, "me");
        snprintf(m->text, NOCSIF_MT_TEXT_MAX + 1, "%s", text);
        *t = (mt_tx_t){ .used = true, .seq = seq, .id = m->id, .chan = (uint8_t)chan,
                        .tries_max = S->cfg.hops > 0 ? MT_TRIES : 1, .due = now };
        mt_tx_t *nm;
        if ((S->name_us[chan] == 0 || now - S->name_us[chan] > MT_NAME_US) && (nm = tx_free()) != NULL) {
            S->name_us[chan] = now;                                  /* our name first, so the text has a sender's name */
            *nm = (mt_tx_t){ .used = true, .id = new_id(), .chan = (uint8_t)chan, .tries_max = 1, .due = now - 1 };
        }
    }
    UNLOCK();
    return seq;
}

int nocsif_mt_tx_next(uint8_t out[NOCSIF_MT_FRAME_MAX], int *len, int64_t now)
{
    if (!S) return -1;
    char      text[NOCSIF_MT_TEXT_MAX + 1];
    mt_chan_t ch;
    int       h = -1, hops = 0;
    uint32_t  self = 0, id = 0, seq = 0;
    LOCK();
    for (int i = 0; i < MT_TXQ; i++)
        if (S->tx[i].used && !S->tx[i].busy && S->tx[i].due <= now && (h < 0 || S->tx[i].due < S->tx[h].due)) h = i;
    if (h >= 0) {
        mt_tx_t *t = &S->tx[h];
        const nocsif_mt_msg_t *m = msg_at(t->seq);
        if (!S->chan[t->chan].used || (t->seq && !m)) { t->used = false; h = -1; }     /* its channel or its entry is gone */
        else {
            t->busy = true;
            seq = t->seq; id = t->id; self = S->node; hops = S->cfg.hops; ch = S->chan[t->chan];
            if (m) memcpy(text, m->text, sizeof text);
        }
    }
    UNLOCK();
    if (h < 0) return -1;

    text[NOCSIF_MT_TEXT_MAX] = '\0';
    uint8_t user[64];
    const int n = seq ? data_encode(out + NOCSIF_MT_HDR_LEN, PORT_TEXT, (const uint8_t *)text, (int)strlen(text))
                      : data_encode(out + NOCSIF_MT_HDR_LEN, PORT_NODEINFO, user, user_encode(user, self));
    wr32(out, NOCSIF_MT_BROADCAST); wr32(out + 4, self); wr32(out + 8, id);
    out[12] = (uint8_t)(hops | (seq && hops ? 0x08 : 0) | hops << 5);   /* hop limit, want_ack, hop start */
    out[13] = ch.hash;
    out[14] = 0;
    out[15] = (uint8_t)self;                                            /* sent by us */
    mt_crypt(ch.key, ch.key_len, self, id, out + NOCSIF_MT_HDR_LEN, n);
    *len = NOCSIF_MT_HDR_LEN + n;
    return h;
}

void nocsif_mt_tx_result(int h, bool ok, int64_t now)
{
    if (!S || h < 0 || h >= MT_TXQ) return;
    const uint32_t r = esp_random();
    LOCK();
    mt_tx_t *t = &S->tx[h];
    if (t->used && t->busy) {
        nocsif_mt_msg_t *m = msg_at(t->seq);
        t->busy = false;
        t->tries++;
        if (ok) S->st.tx++; else S->st.tx_fail++;
        if (m && ok && m->state != NOCSIF_MT_RELAYED) m->state = NOCSIF_MT_SENT;
        if (t->tries >= t->tries_max || (m && m->state == NOCSIF_MT_RELAYED)) {
            t->used = false;
            if (m && m->state == NOCSIF_MT_QUEUED) m->state = NOCSIF_MT_FAILED;
        } else {                                                        /* others relay within a few packet lengths */
            t->due = now + (int64_t)(5000 + 4 * nocsif_mt_airtime_ms(S->cfg.preset, 80) + r % 3000) * 1000;
        }
    }
    UNLOCK();
}

bool nocsif_mt_tx_pending(void)
{
    bool p = false;
    if (S) { LOCK(); for (int i = 0; i < MT_TXQ; i++) p |= S->tx[i].used; UNLOCK(); }
    return p;
}

bool nocsif_mt_tx_due(int64_t now)
{
    bool p = false;
    if (S) { LOCK(); for (int i = 0; i < MT_TXQ; i++) p |= S->tx[i].used && !S->tx[i].busy && S->tx[i].due <= now; UNLOCK(); }
    return p;
}

/* ---- list + counters ---- */
int nocsif_mt_msg_count(void)
{
    if (!S) return 0;
    LOCK();
    const uint32_t n = S->seq_last - S->seq_floor;
    UNLOCK();
    return n > NOCSIF_MT_MSGS ? NOCSIF_MT_MSGS : (int)n;
}
bool nocsif_mt_msg_by_seq(uint32_t seq, nocsif_mt_msg_t *out)
{
    if (!S) return false;
    LOCK();
    const nocsif_mt_msg_t *m = msg_at(seq);
    if (m) *out = *m;
    UNLOCK();
    return m != NULL;
}
bool nocsif_mt_msg_get(int i, nocsif_mt_msg_t *out)
{
    const uint32_t last = nocsif_mt_msg_last_seq();
    return i >= 0 && (uint32_t)i < last && nocsif_mt_msg_by_seq(last - (uint32_t)i, out);
}
uint32_t nocsif_mt_msg_last_seq(void) { return S ? S->seq_last : 0; }
void nocsif_mt_msg_clear(void) { if (S) { LOCK(); S->seq_floor = S->seq_last; UNLOCK(); } }
const char *nocsif_mt_state_str(int st)
{
    static const char *const n[] = { "received", "waiting to send", "sent", "relayed", "not sent" };
    return st >= 0 && st < 5 ? n[st] : "";
}
void nocsif_mt_stats(nocsif_mt_stats_t *out)
{
    memset(out, 0, sizeof *out);
    if (S) { LOCK(); *out = S->st; UNLOCK(); }
}
