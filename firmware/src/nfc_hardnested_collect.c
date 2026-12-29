/*
 * NocSif — hardnested nonce COLLECTION + Proxmark3 nonce-file serialization (see nfc_hardnested_collect.h).
 *
 * Pure data + serialization; no hardware, flash, or CRYPTO1 math. The live RF nested-auth capture that
 * feeds nocsif_hardnested_add() lives in nfc.cpp. Host-buildable with -DHARDNESTED_HOST_TEST so the
 * Proxmark3 on-disk layout can be validated off-target (zig cc).
 */

#include "nfc_hardnested_collect.h"

#include <string.h>

#ifndef HARDNESTED_HOST_TEST
#include "esp_heap_caps.h"
#include "esp_log.h"
static const char *TAG = "nfchard";
#define HN_ALLOC(n) heap_caps_malloc((n), MALLOC_CAP_SPIRAM)
#define HN_FREE(p)  heap_caps_free(p)
#define HN_LOGW(...) ESP_LOGW(TAG, __VA_ARGS__)
#else
#include <stdio.h>
#include <stdlib.h>
#define HN_ALLOC(n) malloc(n)
#define HN_FREE(p)  free(p)
#define HN_LOGW(...) ((void)0)
#endif

/* Big-endian store (Proxmark3 num_to_bytes): byte[0] = most-significant. */
static void put_be32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)(v);
}

uint8_t nocsif_hardnested_par_nibble(const uint8_t par[4])
{
    /* bit3 = parity of the nonce's MSB byte … bit0 = parity of its LSB byte (pm3 verify_key ordering). */
    return (uint8_t)(((par[0] & 1U) << 3) | ((par[1] & 1U) << 2) |
                     ((par[2] & 1U) << 1) | (par[3] & 1U));
}

void nocsif_hardnested_free(nocsif_hardnested_t *c)
{
    if (c == NULL) { return; }
    if (c->buf != NULL) { HN_FREE(c->buf); }
    memset(c, 0, sizeof *c);
}

bool nocsif_hardnested_init(nocsif_hardnested_t *c, uint32_t uid,
                            uint8_t trg_block, uint8_t trg_keytype, uint32_t count)
{
    if (c == NULL) { return false; }
    nocsif_hardnested_free(c);

    if (count < 2U) { count = 2U; }
    if (count > NOCSIF_HARDNESTED_MAX_NONCES) { count = NOCSIF_HARDNESTED_MAX_NONCES; }
    count &= ~1U;                                   /* nonces are written in pairs */

    size_t cap = NOCSIF_HARDNESTED_HEADER_LEN +
                 (size_t)(count / 2U) * NOCSIF_HARDNESTED_RECORD_LEN;
    uint8_t *buf = (uint8_t *)HN_ALLOC(cap);
    if (buf == NULL) {
        HN_LOGW("no PSRAM for a %u-byte nonce file", (unsigned)cap);
        return false;
    }

    /* Header: cuid[4] big-endian, trgBlockNo[1], trgKeyType[1] (0=A, 1=B). */
    put_be32(buf, uid);
    buf[4] = trg_block;
    buf[5] = (uint8_t)(trg_keytype ? 1U : 0U);

    c->buf          = buf;
    c->cap          = cap;
    c->len          = NOCSIF_HARDNESTED_HEADER_LEN;
    c->target       = count;
    c->count        = 0U;
    c->have_pending = false;
    c->pend_nt_enc  = 0U;
    c->pend_par     = 0U;
    return true;
}

uint32_t nocsif_hardnested_add(nocsif_hardnested_t *c, uint32_t nt_enc, const uint8_t par[4])
{
    if (c == NULL || c->buf == NULL) { return 0U; }
    if (c->count >= c->target) { return c->count; }     /* buffer is full */

    uint8_t nib = nocsif_hardnested_par_nibble(par);

    if (!c->have_pending) {
        /* First of a pair — hold it until its partner arrives. */
        c->pend_nt_enc  = nt_enc;
        c->pend_par     = nib;
        c->have_pending = true;
    } else {
        /* Second of a pair — emit a 9-byte record: nt_enc1[4] nt_enc2[4] par_enc[1]. */
        if (c->len + NOCSIF_HARDNESTED_RECORD_LEN <= c->cap) {
            uint8_t *r = c->buf + c->len;
            put_be32(r + 0, c->pend_nt_enc);
            put_be32(r + 4, nt_enc);
            r[8] = (uint8_t)((c->pend_par << 4) | (nib & 0x0FU));
            c->len += NOCSIF_HARDNESTED_RECORD_LEN;
        }
        c->have_pending = false;
    }
    c->count++;
    return c->count;
}

const uint8_t *nocsif_hardnested_blob(const nocsif_hardnested_t *c, size_t *len)
{
    if (c == NULL || c->buf == NULL) { if (len) { *len = 0U; } return NULL; }
    if (len) { *len = c->len; }
    return c->buf;
}

/* ---- self-test ------------------------------------------------------------------------------- */

static uint32_t be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  | (uint32_t)p[3];
}

bool nocsif_hardnested_selftest(void)
{
    /* Known inputs: uid, target, and four nonces with explicit raw parity bits. par[] is MSB-byte
     * first; expected nibble = (par[0]<<3)|(par[1]<<2)|(par[2]<<1)|par[3]. */
    const uint32_t uid      = 0x01234567U;
    const uint8_t  trgBlk   = 4U;
    const uint8_t  trgKey   = 1U;                 /* Key B */

    const uint32_t nt[4]    = { 0xAABBCCDDU, 0x11223344U, 0x55667788U, 0x99AABBCCU };
    const uint8_t  par[4][4] = {
        { 1, 0, 1, 0 },   /* -> 0xA */
        { 0, 1, 1, 1 },   /* -> 0x7 */
        { 1, 1, 0, 0 },   /* -> 0xC */
        { 0, 0, 0, 1 },   /* -> 0x1 */
    };
    const uint8_t expNib[4] = { 0xAU, 0x7U, 0xCU, 0x1U };

    bool ok = true;

    for (int i = 0; i < 4; i++) {
        if (nocsif_hardnested_par_nibble(par[i]) != expNib[i]) {
            HN_LOGW("par nibble %d wrong: got %02X want %02X", i,
                    nocsif_hardnested_par_nibble(par[i]), expNib[i]);
            ok = false;
        }
    }

    nocsif_hardnested_t c;
    memset(&c, 0, sizeof c);
    if (!nocsif_hardnested_init(&c, uid, trgBlk, trgKey, 4U)) {
        HN_LOGW("init failed (no memory)");
        return false;
    }
    for (int i = 0; i < 4; i++) { nocsif_hardnested_add(&c, nt[i], par[i]); }

    size_t len = 0;
    const uint8_t *buf = nocsif_hardnested_blob(&c, &len);

    /* Parse back with the exact Proxmark3 read_nonce_file() semantics. */
    size_t want_len = NOCSIF_HARDNESTED_HEADER_LEN + 2U * NOCSIF_HARDNESTED_RECORD_LEN; /* 4 nonces = 2 pairs */
    if (buf == NULL || len != want_len) {
        HN_LOGW("blob length wrong: got %u want %u", (unsigned)len, (unsigned)want_len);
        ok = false;
    } else {
        if (be32(buf) != uid)        { HN_LOGW("cuid mismatch"); ok = false; }
        if (buf[4] != trgBlk)        { HN_LOGW("trgBlock mismatch"); ok = false; }
        if (buf[5] != trgKey)        { HN_LOGW("trgKey mismatch"); ok = false; }

        const uint8_t *r0 = buf + NOCSIF_HARDNESTED_HEADER_LEN;
        const uint8_t *r1 = r0 + NOCSIF_HARDNESTED_RECORD_LEN;
        /* record 0 = nonces 0,1 */
        if (be32(r0 + 0) != nt[0])               { HN_LOGW("r0 nt_enc1"); ok = false; }
        if (be32(r0 + 4) != nt[1])               { HN_LOGW("r0 nt_enc2"); ok = false; }
        if ((uint8_t)(r0[8] >> 4) != expNib[0])  { HN_LOGW("r0 par1"); ok = false; }
        if ((uint8_t)(r0[8] & 0x0F) != expNib[1]){ HN_LOGW("r0 par2"); ok = false; }
        /* record 1 = nonces 2,3 */
        if (be32(r1 + 0) != nt[2])               { HN_LOGW("r1 nt_enc1"); ok = false; }
        if (be32(r1 + 4) != nt[3])               { HN_LOGW("r1 nt_enc2"); ok = false; }
        if ((uint8_t)(r1[8] >> 4) != expNib[2])  { HN_LOGW("r1 par1"); ok = false; }
        if ((uint8_t)(r1[8] & 0x0F) != expNib[3]){ HN_LOGW("r1 par2"); ok = false; }
    }

    /* Overflow guard: a 5th nonce past target must be ignored (count stays 4, len unchanged). */
    uint32_t after = nocsif_hardnested_add(&c, 0xDEADBEEFU, par[0]);
    if (after != 4U || c.len != want_len) {
        HN_LOGW("target overflow not clamped: count=%u len=%u", (unsigned)after, (unsigned)c.len);
        ok = false;
    }

    nocsif_hardnested_free(&c);

#ifdef HARDNESTED_HOST_TEST
    printf("nocsif_hardnested_selftest: %s\n", ok ? "PASS" : "FAIL");
#else
    HN_LOGW("hardnested format self-test: %s", ok ? "PASS" : "FAIL");
#endif
    return ok;
}

#ifdef HARDNESTED_HOST_TEST
int main(void)
{
    return nocsif_hardnested_selftest() ? 0 : 1;
}
#endif
