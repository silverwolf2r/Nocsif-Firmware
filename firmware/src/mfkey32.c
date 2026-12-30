/*
 * NocSif — mfkey32 sector-key recovery (NFC TL2 / P3).  See mfkey32.h for the device-class framing.
 *
 * Compact port of the classic crapto1 recovery (Copyright (C) 2008 bla <blapost@gmail.com>, GPL) —
 * the same cipher representation (odd/even LFSR halves, filter LUT constants) already present in the
 * repo's forward path (rfal_mf1.cpp).  Only the pieces mfkey32 needs are vendored: lfsr_recovery32
 * + its table helpers, lfsr_rollback_word, the forward word/prng, and the mfkey32 driver.  The nested /
 * static-nested recoveries (TL3/TL4) reuse the SAME crapto1 core (nocsif_nested_solve at the foot of
 * this file — one keystream word per captured nonce, intersected across nonces).  The darkside and
 * 64-bit recoveries are intentionally omitted (out of scope — desktop offload).
 *
 * Embedded adaptations vs. the desktop reference:
 *   - No 1 MB filter LUT: filter() is computed inline (the T-Watch's 8 MB PSRAM is QUAD/80 MHz, so a
 *     random-indexed LUT in PSRAM would be slower than the five-term inline form, and 1 MB of
 *     internal RAM is unavailable — it is the int-DMA pool).
 *   - The meet-in-the-middle half-state tables are caller-allocated PSRAM, bounded by MFKEY_HALF_CAP
 *     with an in-loop overflow guard (measured peak over 2500+ random vectors is ~0.63 M entries;
 *     the cap is sized well above that, and an overflow fails the solve cleanly rather than running
 *     past the buffer).
 *   - Candidate states are checked via a callback the instant recover() produces them, so no third
 *     "statelist" buffer is held.
 *   - quicksort is iterative (explicit bounded stack, smaller-partition-first) — the recursive
 *     reference could nest O(n) deep on a degenerate partition and overflow a small task stack.
 *   - A progress callback is pumped through the hot loops so a multi-second solve on a watchdog-
 *     watched task can yield.
 */
#include "mfkey32.h"

#include <stdlib.h>
#include <string.h>

#ifndef MFKEY_HOST_TEST
#include "esp_heap_caps.h"
#include "esp_log.h"
static const char *TAG = "mfkey32";
#else
#include <stdio.h>
#endif

/* ---- cipher primitives (match rfal_mf1.cpp / crapto1) ---------------------------------------- */
#define LF_POLY_ODD  (0x29CE5Cu)
#define LF_POLY_EVEN (0x870804u)
#define BIT(x, n)    ((x) >> (n) & 1u)
#define BEBIT(x, n)  BIT(x, (n) ^ 24)

static inline int filter(uint32_t x) {
    uint32_t f;
    f  = 0xf22c0u >> (x       & 0xf) & 16u;
    f |= 0x6c9c0u >> (x >>  4 & 0xf) &  8u;
    f |= 0x3c8b0u >> (x >>  8 & 0xf) &  4u;
    f |= 0x1e458u >> (x >> 12 & 0xf) &  2u;
    f |= 0x0d938u >> (x >> 16 & 0xf) &  1u;
    return (int)(0xEC57E80Au >> f & 1u);
}
static inline uint8_t parityb(uint32_t x) { return (uint8_t)__builtin_parity(x); }

typedef struct { uint32_t odd, even; } cstate_t;

static void crypto1_init(cstate_t *s, uint64_t key) {
    s->odd = s->even = 0;
    for (int i = 47; i > 0; i -= 2) {
        s->odd  = s->odd  << 1 | (uint32_t)BIT(key, (i - 1) ^ 7);
        s->even = s->even << 1 | (uint32_t)BIT(key, i ^ 7);
    }
}
static void crypto1_get_lfsr(const cstate_t *s, uint64_t *lfsr) {
    uint64_t v = 0;
    for (int i = 23; i >= 0; --i) {
        v = v << 1 | (uint64_t)BIT(s->odd,  i ^ 3);
        v = v << 1 | (uint64_t)BIT(s->even, i ^ 3);
    }
    *lfsr = v;
}
static uint8_t crypto1_bit(cstate_t *s, uint8_t in, int is_encrypted) {
    uint32_t feedin;
    uint8_t ret = (uint8_t)filter(s->odd);
    feedin  = (uint32_t)(ret & !!is_encrypted);
    feedin ^= (uint32_t)!!in;
    feedin ^= LF_POLY_ODD  & s->odd;
    feedin ^= LF_POLY_EVEN & s->even;
    s->even = s->even << 1 | parityb(feedin);
    { uint32_t t = s->odd; s->odd = s->even; s->even = t; }   /* swap odd<->even */
    return ret;
}
static uint32_t crypto1_word(cstate_t *s, uint32_t in, int is_encrypted) {
    uint32_t ret = 0;
    for (uint32_t i = 0; i < 32; ++i)
        ret |= (uint32_t)crypto1_bit(s, (uint8_t)BEBIT(in, i), is_encrypted) << (i ^ 24);
    return ret;
}
#define SWAPENDIAN(x) (x = (x >> 8 & 0xff00ffu) | (x & 0xff00ffu) << 8, x = x >> 16 | x << 16)
static uint32_t prng_successor(uint32_t x, uint32_t n) {
    SWAPENDIAN(x);
    while (n--) x = x >> 1 | (x >> 16 ^ x >> 18 ^ x >> 19 ^ x >> 21) << 31;
    return SWAPENDIAN(x);
}
static uint8_t lfsr_rollback_bit(cstate_t *s, uint32_t in, int fb) {
    int out; uint8_t ret;
    s->odd &= 0xffffffu;
    { uint32_t t = s->odd; s->odd = s->even; s->even = t; }   /* swap odd<->even */
    out  = (int)(s->even & 1);
    out ^= (int)(LF_POLY_EVEN & (s->even >>= 1));
    out ^= (int)(LF_POLY_ODD & s->odd);
    out ^= (int)!!in;
    out ^= (ret = (uint8_t)filter(s->odd)) & !!fb;
    s->even |= (uint32_t)parityb((uint32_t)out) << 23;
    return ret;
}
static uint32_t lfsr_rollback_word(cstate_t *s, uint32_t in, int fb) {
    uint32_t ret = 0;
    for (int i = 31; i >= 0; --i)
        ret |= (uint32_t)lfsr_rollback_bit(s, (uint32_t)BEBIT(in, i), fb) << (i ^ 24);
    return ret;
}

/* ---- recovery scratch + overflow guard ------------------------------------------------------- */
/* Peak half-table fill measured 0.644 M entries across 2500 random (key,uid,nt,nr) vectors (the
 * enumerate seeds ~2^19 and the extends grow it ~20%); the distribution is tight. Cap at 786 K
 * entries = 3 MB per table (1.22x over the measured peak); two tables = 6 MB of PSRAM, allocated
 * per-solve and freed after. The in-loop overflow guard fails the solve cleanly (NO_MEMORY) on the
 * rare input that would exceed the cap, and a short NULL alloc fails gracefully if PSRAM is full. */
#define MFKEY_HALF_CAP   (0xC0000u)      /* 786432 entries per half-table — RAM-rich ceiling (3 MB)  */
#define MFKEY_HALF_FLOOR (0xA0000u)      /* 655360 entries (2.5 MB) — floor kept just above the ~0.644 M
                                            measured peak; below this a solve returns NO_MEMORY rather
                                            than risk the overflow guard tripping on a normal input.    */

/* Overflow sentinels: extend_*() stop and flag if a table would reach its limit (never expected). */
static uint32_t *g_odd_base, *g_odd_lim, *g_even_base, *g_even_lim;
static int       g_overflow;

#ifndef MFKEY_HOST_TEST
/* The two half-tables are ~3 MB each at the full cap = 6 MB of PSRAM, which can no longer be satisfied
 * once the UI / mirror / Wi-Fi have taken their share (free settles ~5.98 MB < 6 MB), so a solve used to
 * fail NO_MEMORY before it began. Pick a per-table entry cap that FITS current free PSRAM while leaving a
 * reserve for the rest of the system, clamped to [FLOOR, CAP]; the per-solve tables are transient (freed
 * the moment the solve ends). Returns 0 when PSRAM is too tight even for the floor. */
static uint32_t mfkey_pick_half_cap(void) {
    size_t free_sp = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    const size_t reserve = 512u * 1024u;          /* headroom kept free while the tables are allocated */
    if (free_sp <= reserve) return 0;
    size_t cap = (free_sp - reserve) / (2u * sizeof(uint32_t));
    if (cap > MFKEY_HALF_CAP)   cap = MFKEY_HALF_CAP;
    if (cap < MFKEY_HALF_FLOOR) return 0;
    return (uint32_t)cap;
}

/* Allocate both half-tables in PSRAM at the picked cap, shrinking toward the floor (PSRAM may be
 * fragmented, so a block can fail even when the total free says it fits). Returns the cap actually
 * allocated, or 0 (both pointers left NULL) when it could not — the caller maps that to NO_MEMORY. */
static uint32_t mfkey_alloc_halves(uint32_t **odd, uint32_t **even) {
    *odd = *even = NULL;
    for (uint32_t cap = mfkey_pick_half_cap(); cap >= MFKEY_HALF_FLOOR; ) {
        uint32_t *o = (uint32_t *)heap_caps_malloc((size_t)cap * sizeof(uint32_t), MALLOC_CAP_SPIRAM);
        uint32_t *e = (uint32_t *)heap_caps_malloc((size_t)cap * sizeof(uint32_t), MALLOC_CAP_SPIRAM);
        if (o && e) { *odd = o; *even = e; return cap; }
        free(o); free(e);
        if (cap <= MFKEY_HALF_FLOOR) break;
        cap = (cap >= MFKEY_HALF_FLOOR + 0x8000u) ? (cap - 0x8000u) : MFKEY_HALF_FLOOR;
    }
    return 0;
}

/* Public: true when the recovery half-tables can be allocated in PSRAM right now. Lets the UI report an
 * honest "free up memory" instead of surfacing NO_MEMORY as a bare solver FAIL (the self-test and every
 * real recovery need this same ~5.8 MB scratch). */
bool nocsif_mfkey_scratch_ready(void) { return mfkey_pick_half_cap() != 0; }
#endif

#ifdef MFKEY_HOST_TEST
bool nocsif_mfkey_scratch_ready(void) { return true; }
#endif

static inline uint32_t *table_lim(uint32_t *base) {
    return (base == g_odd_base) ? g_odd_lim : g_even_lim;
}

/* Periodic keep-alive. recover() / quicksort() / extend_table() churn for several seconds over the
 * ~0.6 M-entry PSRAM tables with no natural yield, which starves the idle task and trips the 8 s task
 * watchdog on the worker (crash: task-wdt task=nfc). Pump the caller's progress/keep-alive callback
 * every ~256 K inner operations (<~40 ms apart) so a WDT-watched task yields a tick; the callback is
 * NULL off-device (and in the self-tests' host build), where pump() is just a masked counter bump. */
static nocsif_mfkey_progress_cb g_prog;
static void                    *g_progctx;
static uint32_t                 g_pump;
static inline void pump(void) {
    if (g_prog && ((++g_pump) & 0x3FFFFu) == 0u) g_prog(g_progctx, 0);
}

/* Iterative quicksort (smaller side first => O(log n) explicit stack, no deep native recursion). */
static void quicksort(uint32_t *lo, uint32_t *hi) {
    struct { uint32_t *lo, *hi; } stk[48];
    int sp = 0;
    stk[sp].lo = lo; stk[sp].hi = hi; sp++;
    while (sp > 0) {
        --sp;
        uint32_t *l = stk[sp].lo, *h = stk[sp].hi;
        while (l < h) {
            pump();
            uint32_t *i = l, *j = h;
            uint32_t pivot = *(l + ((h - l) >> 1));
            while (i <= j) {
                while (*i < pivot) ++i;
                while (*j > pivot) --j;
                if (i <= j) { uint32_t t = *i; *i = *j; *j = t; ++i; --j; }
            }
            /* recurse into the smaller partition, loop on the larger (bounded stack) */
            if ((j - l) < (h - i)) {
                if (l < j && sp < 48) { stk[sp].lo = l; stk[sp].hi = j; sp++; }
                l = i;
            } else {
                if (i < h && sp < 48) { stk[sp].lo = i; stk[sp].hi = h; sp++; }
                h = j;
            }
        }
    }
}
static inline uint32_t *binsearch(uint32_t *start, uint32_t *stop) {
    uint32_t mid, val = *stop & 0xff000000u;
    while (start != stop) {
        if (start[mid = (uint32_t)((stop - start) >> 1)] > val) stop = &start[mid];
        else start += mid + 1;
    }
    return start;
}
static inline void update_contribution(uint32_t *item, uint32_t mask1, uint32_t mask2) {
    uint32_t p = *item >> 25;
    p = p << 1 | parityb(*item & mask1);
    p = p << 1 | parityb(*item & mask2);
    *item = p << 24 | (*item & 0xffffffu);
}
static inline void extend_table(uint32_t *tbl, uint32_t **end, int bit, uint32_t m1, uint32_t m2, uint32_t in) {
    uint32_t *lim = table_lim(tbl);
    in <<= 24;
    for (*tbl <<= 1; tbl <= *end; *++tbl <<= 1) {
        if (*end >= lim) { g_overflow = 1; return; }
        pump();
        if (filter(*tbl) ^ filter(*tbl | 1)) {
            *tbl |= (uint32_t)(filter(*tbl) ^ bit);
            update_contribution(tbl, m1, m2);
            *tbl ^= in;
        } else if (filter(*tbl) == bit) {
            *++*end = tbl[1];
            tbl[1] = tbl[0] | 1;
            update_contribution(tbl, m1, m2);
            *tbl++ ^= in;
            update_contribution(tbl, m1, m2);
            *tbl ^= in;
        } else {
            *tbl-- = *(*end)--;
        }
    }
}
static inline void extend_table_simple(uint32_t *tbl, uint32_t **end, int bit) {
    uint32_t *lim = table_lim(tbl);
    for (*tbl <<= 1; tbl <= *end; *++tbl <<= 1) {
        if (*end >= lim) { g_overflow = 1; return; }
        pump();
        if (filter(*tbl) ^ filter(*tbl | 1)) {
            *tbl |= (uint32_t)(filter(*tbl) ^ bit);
        } else if (filter(*tbl) == bit) {
            *++*end = *++tbl;
            *tbl = tbl[-1] | 1;
        } else {
            *tbl-- = *(*end)--;
        }
    }
}

/* candidate consumer: each recovered pre-ks2 state is handed here */
typedef void (*cand_cb)(const cstate_t *s, void *ctx);

static void recover(uint32_t *o_head, uint32_t *o_tail, uint32_t oks,
                    uint32_t *e_head, uint32_t *e_tail, uint32_t eks, int rem,
                    uint32_t in, cand_cb cb, void *ctx) {
    uint32_t *o, *e, i;
    if (g_overflow) return;
    if (rem == -1) {
        for (e = e_head; e <= e_tail; ++e) {
            *e = *e << 1 ^ parityb(*e & LF_POLY_EVEN) ^ (uint32_t)!!(in & 4);
            for (o = o_head; o <= o_tail; ++o) {
                pump();
                cstate_t st;
                st.even = *o;
                st.odd  = *e ^ parityb(*o & LF_POLY_ODD);
                cb(&st, ctx);
            }
        }
        return;
    }
    for (i = 0; i < 4 && rem--; i++) {
        extend_table(o_head, &o_tail, (int)((oks >>= 1) & 1),
                     LF_POLY_EVEN << 1 | 1, LF_POLY_ODD << 1, 0);
        if (g_overflow || o_head > o_tail) return;
        extend_table(e_head, &e_tail, (int)((eks >>= 1) & 1),
                     LF_POLY_ODD, LF_POLY_EVEN << 1 | 1, (in >>= 2) & 3);
        if (g_overflow || e_head > e_tail) return;
    }
    quicksort(o_head, o_tail);
    quicksort(e_head, e_tail);
    while (o_tail >= o_head && e_tail >= e_head) {
        pump();
        if (((*o_tail ^ *e_tail) >> 24) == 0) {
            o_tail = binsearch(o_head, o = o_tail);
            e_tail = binsearch(e_head, e = e_tail);
            recover(o_tail--, o, oks, e_tail--, e, eks, rem, in, cb, ctx);
            if (g_overflow) return;
        } else if (*o_tail > *e_tail) {
            o_tail = binsearch(o_head, o_tail) - 1;
        } else {
            e_tail = binsearch(e_head, e_tail) - 1;
        }
    }
}

/* lfsr_recovery32 over caller buffers, streaming candidates to cb. Returns false on overflow. */
static bool lfsr_recovery32_cb(uint32_t ks2, uint32_t in,
                               uint32_t *odd_buf, uint32_t *even_buf, uint32_t half_cap,
                               cand_cb cb, void *ctx,
                               nocsif_mfkey_progress_cb prog, void *progctx) {
    uint32_t *odd_head = odd_buf, *odd_tail = odd_buf, oks = 0;
    uint32_t *even_head = even_buf, *even_tail = even_buf, eks = 0;
    int i;
    g_overflow = 0;
    g_prog = prog; g_progctx = progctx; g_pump = 0;
    g_odd_base = odd_buf;  g_odd_lim  = odd_buf  + half_cap - 2;
    g_even_base = even_buf; g_even_lim = even_buf + half_cap - 2;

    for (i = 31; i >= 0; i -= 2) oks = oks << 1 | (uint32_t)BEBIT(ks2, i);
    for (i = 30; i >= 0; i -= 2) eks = eks << 1 | (uint32_t)BEBIT(ks2, i);

    odd_tail--; even_tail--;
    for (i = 1 << 20; i >= 0; --i) {
        if ((i & 0xffff) == 0 && prog) prog(progctx, (int)(((1 << 20) - i) * 700LL / (1 << 20)));
        if (odd_tail  >= g_odd_lim || even_tail >= g_even_lim) { g_overflow = 1; return false; }
        if (filter((uint32_t)i) == (int)(oks & 1)) *++odd_tail  = (uint32_t)i;
        if (filter((uint32_t)i) == (int)(eks & 1)) *++even_tail = (uint32_t)i;
    }
    for (i = 0; i < 4; i++) {
        extend_table_simple(odd_head,  &odd_tail,  (int)((oks >>= 1) & 1));
        extend_table_simple(even_head, &even_tail, (int)((eks >>= 1) & 1));
        if (g_overflow) return false;
    }
    if (prog) prog(progctx, 750);
    in = (in >> 16 & 0xff) | (in << 16) | (in & 0xff00);
    recover(odd_head, odd_tail, oks, even_head, even_tail, eks, 11, in << 1, cb, ctx);
    if (prog) prog(progctx, 980);
    return !g_overflow;
}

/* ---- mfkey32 driver -------------------------------------------------------------------------- */
typedef struct {
    uint32_t uid, nt, p640;
    const nocsif_mfkey_pair_t *pairs;  /* pairs[0] is the recovery pair; [1..n-1] verify           */
    int      n_pairs;
    uint64_t key;       /* the single matching key (valid when matches>=1 && !conflict) */
    int      matches;   /* candidates passing ALL verify pairs                          */
    int      conflict;  /* a second, DIFFERENT key also validated => not unique         */
} mfkey_ctx_t;

static void mfkey_consume(const cstate_t *s, void *vctx) {
    mfkey_ctx_t *c = (mfkey_ctx_t *)vctx;
    cstate_t t = *s;
    uint64_t key;
    /* roll back the recovery pair (pairs[0]) to the key */
    lfsr_rollback_word(&t, 0, 0);
    lfsr_rollback_word(&t, c->pairs[0].nr, 1);
    lfsr_rollback_word(&t, c->uid ^ c->nt, 0);
    crypto1_get_lfsr(&t, &key);
    /* the candidate must reproduce EVERY other captured pair's {ar} (same nt) */
    for (int p = 1; p < c->n_pairs; p++) {
        cstate_t v; crypto1_init(&v, key);
        crypto1_word(&v, c->uid ^ c->nt, 0);
        crypto1_word(&v, c->pairs[p].nr, 1);      /* is_encrypted: cipher feeds plaintext nr from nr_enc */
        if (c->pairs[p].ar != (crypto1_word(&v, 0, 0) ^ c->p640)) return;
    }
    /* Several candidate STATES can roll back to the same KEY (still one key, a success);
     * only a second DIFFERENT key means the pairs don't pin it down (capture another). */
    if (c->matches == 0)    c->key = key;
    else if (key != c->key) c->conflict = 1;
    c->matches++;
}

nocsif_mfkey_result_t nocsif_mfkey32_solve(uint32_t uid, uint32_t nt,
                                           const nocsif_mfkey_pair_t *pairs, int n_pairs,
                                           uint8_t key_out[6],
                                           nocsif_mfkey_progress_cb progress, void *ctx) {
    if (key_out == NULL || pairs == NULL || n_pairs < NOCSIF_MFKEY_MIN_PAIRS)
        return NOCSIF_MFKEY_BAD_PARAM;

    uint32_t *odd_buf, *even_buf, half_cap;
#ifdef MFKEY_HOST_TEST
    half_cap = MFKEY_HALF_CAP;
    odd_buf  = (uint32_t *)malloc((size_t)half_cap * sizeof(uint32_t));
    even_buf = (uint32_t *)malloc((size_t)half_cap * sizeof(uint32_t));
    if (odd_buf == NULL || even_buf == NULL) {
        free(odd_buf); free(even_buf);
        return NOCSIF_MFKEY_NO_MEMORY;
    }
#else
    half_cap = mfkey_alloc_halves(&odd_buf, &even_buf);
    if (half_cap == 0) return NOCSIF_MFKEY_NO_MEMORY;
#endif

    mfkey_ctx_t c;
    c.uid = uid; c.nt = nt; c.pairs = pairs; c.n_pairs = n_pairs;
    c.p640 = prng_successor(nt, 64);
    c.key = 0; c.matches = 0; c.conflict = 0;

    bool ok = lfsr_recovery32_cb(pairs[0].ar ^ c.p640, 0, odd_buf, even_buf, half_cap,
                                 mfkey_consume, &c, progress, ctx);
    free(odd_buf); free(even_buf);

    if (!ok) return NOCSIF_MFKEY_NO_MEMORY;        /* overflow => treat as scratch exhaustion */
    if (c.matches < 1 || c.conflict) return NOCSIF_MFKEY_NO_SOLUTION;

    for (int i = 0; i < 6; i++) key_out[i] = (uint8_t)(c.key >> (40 - 8 * i));
    return NOCSIF_MFKEY_OK;
}

/* ---- on-device known-answer self-test (P3 proof) --------------------------------------------- */
bool nocsif_mfkey32_selftest(nocsif_mfkey_progress_cb progress, void *ctx) {
    /* Baked-in vector generated by the forward cipher (same nt for both pairs — the emulation case).
     * key=0xA0B1C2D3E4F5  uid=0x11223344  nt=0xCAFEBABE  nr0=0x01020304  nr1=0x89ABCDEF. */
    const uint8_t want[6] = { 0xA0, 0xB1, 0xC2, 0xD3, 0xE4, 0xF5 };
    uint8_t key[6] = {0};
    const nocsif_mfkey_pair_t pairs[2] = {
        { 0x8AB65722u /*nr0_enc*/, 0xA9A9F726u /*ar0_enc*/ },
        { 0x0267DC8Au /*nr1_enc*/, 0xDBBF2A46u /*ar1_enc*/ },
    };
    nocsif_mfkey_result_t r = nocsif_mfkey32_solve(0x11223344u, 0xCAFEBABEu, pairs, 2, key, progress, ctx);
    bool pass = (r == NOCSIF_MFKEY_OK) && (memcmp(key, want, 6) == 0);
#ifndef MFKEY_HOST_TEST
    if (pass) {
        ESP_LOGW(TAG, "mfkey32 self-test PASS — recovered %02X%02X%02X%02X%02X%02X",
                 key[0], key[1], key[2], key[3], key[4], key[5]);
    } else {
        ESP_LOGW(TAG, "mfkey32 self-test FAIL (result=%d, key=%02X%02X%02X%02X%02X%02X)",
                 (int)r, key[0], key[1], key[2], key[3], key[4], key[5]);
    }
#endif
    return pass;
}

/* ================ Nested / static-nested recovery (TL3 / TL4) ================================= *
 *
 * Reuses the crapto1 core above.  The card, while in an encrypted session, answers a nested AUTH by
 * sending its tag nonce encrypted under the UNKNOWN target key: the 32-bit keystream it uses is the
 * cipher's FIRST word, generated from crypto1_init(key) while the plaintext (nt ^ uid) is fed in:
 *
 *     nt_enc = nt ^ crypto1_word(crypto1_init(key), nt ^ uid, 0)
 *
 * so ks1 = nt_enc ^ nt is exactly that first keystream word with feed-in (nt ^ uid).  lfsr_recovery32
 * recovers the cipher state AFTER that word; rolling the one nonce word back lands on crypto1_init(key),
 * whose LFSR IS the key.  One nonce leaves ~2^16 candidates (a 32-bit window on a 48-bit state), so each
 * candidate is forward-verified against EVERY captured nonce (regenerate nt_enc + the 4 encrypted parity
 * bits, compare); two or more DISTINCT nonces collapse it to the unique key.  The parity flaw matches the
 * card's own encoding: parity byte i is filter(odd) at bit 8i+8 XOR the plaintext nonce byte's odd
 * parity, the same convention rfal_mf1.cpp uses (buildEncryptedFrame / decryptNonceWord). */

/* odd parity bit of a byte (1 when the byte has an even popcount), matching rfal_mf1.cpp oddParity8. */
static inline uint8_t odd_parity8(uint8_t b) { return (uint8_t)(1u ^ __builtin_parity((unsigned)b)); }

/* Forward model of the card's nested-nonce output: encrypt `nt` under `key`+`uid` exactly as the PICC
 * does, returning the encrypted nonce and its 4 encrypted parity bits.  Mirrors rfal_mf1.cpp's
 * decryptNonceWord (keystream = filter(odd) per bit, feed = nt_bit ^ uid_bit) plus the parity flaw. */
static uint32_t nested_encrypt_nonce(uint64_t key, uint32_t uid, uint32_t nt, uint8_t par_out[4]) {
    cstate_t s; crypto1_init(&s, key);
    uint32_t nt_enc = 0;
    uint8_t  ntb = 0;
    for (int b = 0; b < 32; b++) {
        uint8_t ntbit  = (uint8_t)BEBIT(nt, b);
        uint8_t uidbit = (uint8_t)BEBIT(uid, b);
        uint8_t ks     = crypto1_bit(&s, (uint8_t)(ntbit ^ uidbit), 0);  /* filter(odd) pre-advance */
        nt_enc |= (uint32_t)(ntbit ^ ks) << (b ^ 24);
        ntb = (uint8_t)(ntb << 1 | ntbit);
        if ((b & 7) == 7 && par_out != NULL) {
            /* keystream bit at position 8i+8 (state does NOT advance for the parity bit) */
            par_out[b >> 3] = (uint8_t)(filter(s.odd) ^ odd_parity8(ntb));
            ntb = 0;
        }
    }
    return nt_enc;
}

typedef struct {
    uint32_t uid;
    const nocsif_nested_nonce_t *nonces;
    int      n;
    uint64_t key;       /* the single matching key (valid when matches>=1 && !conflict) */
    int      matches;   /* candidate keys passing ALL nonce checks                      */
    int      conflict;  /* a second, DIFFERENT key also validated => not unique         */
} nested_ctx_t;

/* candidate consumer: roll the one nonce word back to the key, then forward-verify every nonce. */
static void nested_consume(const cstate_t *st, void *vctx) {
    nested_ctx_t *c = (nested_ctx_t *)vctx;
    cstate_t t = *st;
    uint64_t key;
    lfsr_rollback_word(&t, c->uid ^ c->nonces[0].nt, 0);   /* undo the nonce feed -> crypto1_init(key) */
    crypto1_get_lfsr(&t, &key);
    /* the candidate key must reproduce EVERY captured nonce (encrypted nonce + 4 parity bits) */
    for (int p = 0; p < c->n; p++) {
        uint8_t par[4];
        uint32_t enc = nested_encrypt_nonce(key, c->uid, c->nonces[p].nt, par);
        if (enc != c->nonces[p].nt_enc) return;
        if (par[0] != (c->nonces[p].par[0] & 1) || par[1] != (c->nonces[p].par[1] & 1) ||
            par[2] != (c->nonces[p].par[2] & 1) || par[3] != (c->nonces[p].par[3] & 1)) return;
    }
    if (c->matches == 0)    c->key = key;
    else if (key != c->key) c->conflict = 1;
    c->matches++;
}

nocsif_mfkey_result_t nocsif_nested_solve(uint32_t uid,
                                          const nocsif_nested_nonce_t *nonces, int n,
                                          uint8_t key_out[6],
                                          nocsif_mfkey_progress_cb progress, void *ctx) {
    if (key_out == NULL || nonces == NULL || n < NOCSIF_NESTED_MIN_NONCES)
        return NOCSIF_MFKEY_BAD_PARAM;
    if (n > NOCSIF_NESTED_MAX_NONCES) n = NOCSIF_NESTED_MAX_NONCES;

    uint32_t *odd_buf, *even_buf, half_cap;
#ifdef MFKEY_HOST_TEST
    half_cap = MFKEY_HALF_CAP;
    odd_buf  = (uint32_t *)malloc((size_t)half_cap * sizeof(uint32_t));
    even_buf = (uint32_t *)malloc((size_t)half_cap * sizeof(uint32_t));
    if (odd_buf == NULL || even_buf == NULL) {
        free(odd_buf); free(even_buf);
        return NOCSIF_MFKEY_NO_MEMORY;
    }
#else
    half_cap = mfkey_alloc_halves(&odd_buf, &even_buf);
    if (half_cap == 0) return NOCSIF_MFKEY_NO_MEMORY;
#endif

    nested_ctx_t c;
    c.uid = uid; c.nonces = nonces; c.n = n;
    c.key = 0; c.matches = 0; c.conflict = 0;

    /* ks1 = nt_enc ^ nt is the first keystream word; feed-in during it is (nt ^ uid). */
    uint32_t ks1 = nonces[0].nt_enc ^ nonces[0].nt;
    uint32_t in  = nonces[0].nt ^ uid;
    bool ok = lfsr_recovery32_cb(ks1, in, odd_buf, even_buf, half_cap, nested_consume, &c, progress, ctx);
    free(odd_buf); free(even_buf);

    if (!ok) return NOCSIF_MFKEY_NO_MEMORY;            /* overflow => treat as scratch exhaustion */
    if (c.matches < 1 || c.conflict) return NOCSIF_MFKEY_NO_SOLUTION;

    for (int i = 0; i < 6; i++) key_out[i] = (uint8_t)(c.key >> (40 - 8 * i));
    return NOCSIF_MFKEY_OK;
}

/* ---- on-device known-answer self-test (TL3/TL4 proof) ---------------------------------------- */
bool nocsif_nested_selftest(nocsif_mfkey_progress_cb progress, void *ctx) {
    /* Two DISTINCT plaintext nonces encrypted by the forward model under the same target key.
     * key=0x112233445566  uid=0xA1B2C3D4  nt0=0x5A5A5A5A  nt1=0x12345678.  nt_enc/par are what the
     * card would send; recovering `key` from them proves the nested solver end-to-end. */
    const uint8_t want[6] = { 0x11, 0x22, 0x33, 0x44, 0x55, 0x66 };
    uint8_t key[6] = {0};
    const nocsif_nested_nonce_t nonces[2] = {
        { 0x5A5A5A5Au, 0xDE2BE05Bu, { 0,1,0,0 } },   /* nt_enc0/par0 from the forward model (host-baked) */
        { 0x12345678u, 0x86149D0Au, { 1,1,1,0 } },   /* nt_enc1/par1 from the forward model (host-baked) */
    };
    nocsif_mfkey_result_t r = nocsif_nested_solve(0xA1B2C3D4u, nonces, 2, key, progress, ctx);
    bool pass = (r == NOCSIF_MFKEY_OK) && (memcmp(key, want, 6) == 0);
#ifndef MFKEY_HOST_TEST
    if (pass) {
        ESP_LOGW(TAG, "nested self-test PASS — recovered %02X%02X%02X%02X%02X%02X",
                 key[0], key[1], key[2], key[3], key[4], key[5]);
    } else {
        ESP_LOGW(TAG, "nested self-test FAIL (result=%d, key=%02X%02X%02X%02X%02X%02X)",
                 (int)r, key[0], key[1], key[2], key[3], key[4], key[5]);
    }
#endif
    return pass;
}
