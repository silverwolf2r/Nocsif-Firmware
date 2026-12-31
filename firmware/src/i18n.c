/*
 * NocSif — languages. See i18n.h.
 */
#include "i18n.h"
#include "i18n_data.h"

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "miniz.h"          /* the inflate in ROM */
#include "settings.h"

static const char *TAG = "i18n";

#define KEY_LANG "ui.lang"

static const nocsif_lang_t k_english = { "en", "English", "English", "englisch ingles anglais inglese ingles engels" };

/* One block for the life of the boot, sized for the largest language and never freed: code may still hold a pointer
 * from before a switch, and it must go on pointing at terminated text. */
static char      *s_text;
static uint32_t  *s_off;            /* per key: offset into s_text, 0 = not translated */
static volatile bool s_on;
static int        s_cur;            /* 0 = English, else pack index + 1 */

static uint32_t fnv1a(const char *s)
{
    uint32_t h = 2166136261u;
    while (*s) h = (h ^ (uint8_t)*s++) * 16777619u;
    return h;
}

static const char *lookup(const char *key)
{
    const uint32_t h = fnv1a(key);
    uint32_t lo = 0, hi = nocsif_i18n_key_n;
    while (lo < hi) {
        const uint32_t mid = (lo + hi) / 2, k = nocsif_i18n_keys[mid];
        if (k == h) return s_off[mid] ? s_text + s_off[mid] : NULL;
        if (k < h) lo = mid + 1;
        else hi = mid;
    }
    return NULL;
}

const char *nocsif_tr(const char *en)
{
    if (!s_on || en == NULL || en[0] == '\0') return en;
    const char *t = lookup(en);
    return t ? t : en;
}

const char *nocsif_tr_ctx(const char *ctx_en)
{
    const char *t = s_on ? lookup(ctx_en) : NULL;
    if (t) return t;
    const char *en = strchr(ctx_en, '\x04');
    return en ? en + 1 : ctx_en;
}

static bool unpack(const nocsif_i18n_pack_t *p)
{
    if (s_text == NULL) {
        /* [0] stays '\0' so that offset 0 can mean "none"; the last byte is a terminator nothing overwrites. */
        s_text = heap_caps_calloc(1, nocsif_i18n_raw_max + 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        s_off = heap_caps_calloc(nocsif_i18n_key_n, sizeof *s_off, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (s_text == NULL || s_off == NULL) {
            heap_caps_free(s_text);
            heap_caps_free(s_off);
            s_text = NULL;
            s_off = NULL;
            return false;
        }
    }
    tinfl_decompressor *d = heap_caps_malloc(sizeof *d, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (d == NULL) return false;
    s_on = false;
    tinfl_init(d);
    size_t in = p->z_len, out = p->raw_len;
    uint8_t *dst = (uint8_t *)s_text + 1;
    const tinfl_status st = tinfl_decompress(d, p->z, &in, dst, dst, &out,
                                             TINFL_FLAG_PARSE_ZLIB_HEADER | TINFL_FLAG_USING_NON_WRAPPING_OUTPUT_BUF);
    heap_caps_free(d);
    if (st != TINFL_STATUS_DONE || out != p->raw_len) {
        ESP_LOGE(TAG, "%s: unpack failed (%d, %u of %u B)", p->lang.code, (int)st, (unsigned)out, (unsigned)p->raw_len);
        return false;
    }
    s_text[1 + out] = '\0';
    uint32_t at = 1, have = 0;
    for (uint32_t i = 0; i < nocsif_i18n_key_n; i++) {
        const size_t len = at <= out ? strlen(s_text + at) : 0;
        s_off[i] = len ? at : 0;
        have += len != 0;
        at += len + 1;
    }
    s_on = true;
    ESP_LOGI(TAG, "%s: %u of %u texts, %u B in PSRAM", p->lang.code, (unsigned)have, (unsigned)nocsif_i18n_key_n,
             (unsigned)(nocsif_i18n_raw_max + 2 + nocsif_i18n_key_n * sizeof *s_off));
    return true;
}

static bool activate(int i)
{
    if (i == 0) {
        s_on = false;
        s_cur = 0;
        return true;
    }
    const bool was = s_on;
    if (!unpack(&nocsif_i18n_packs[i - 1])) {
        /* A refused allocation left the old text whole; a broken stream did not. */
        if (!(s_on = s_on && was)) s_cur = 0;
        return false;
    }
    s_cur = i;
    return true;
}

void nocsif_i18n_init(void)
{
    char code[8];
    nocsif_settings_get_str(KEY_LANG, code, sizeof code, "en");
    for (int i = 1; i < nocsif_lang_count(); i++) {
        if (strcmp(nocsif_lang(i)->code, code) != 0) continue;
        if (!activate(i)) ESP_LOGE(TAG, "'%s' could not be loaded: English for this boot", code);
        return;
    }
}

int nocsif_lang_count(void) { return 1 + (int)nocsif_i18n_pack_n; }
int nocsif_lang_current(void) { return s_cur; }

const nocsif_lang_t *nocsif_lang(int i)
{
    if (i < 0 || i >= nocsif_lang_count()) return NULL;
    return i == 0 ? &k_english : &nocsif_i18n_packs[i - 1].lang;
}

bool nocsif_lang_set(int i)
{
    if (nocsif_lang(i) == NULL) return false;
    if (i != s_cur && !activate(i)) return false;
    nocsif_settings_set_str(KEY_LANG, nocsif_lang(i)->code);
    ESP_LOGI(TAG, "language = %s", nocsif_lang(i)->code);
    return true;
}

/* ---- search: lower case, no accents -------------------------------------------------------------------------- */

/* The next character of *s folded to one code: a..z for Latin letters with or without an accent, lower case for
 * Cyrillic, itself for the rest. 0 at the end. */
static uint32_t next_folded(const char **s)
{
    const uint8_t *p = (const uint8_t *)*s;
    if (p[0] == 0) return 0;
    uint32_t c = p[0];
    int n = 1;
    if ((c & 0xE0) == 0xC0 && (p[1] & 0xC0) == 0x80) { c = ((c & 0x1F) << 6) | (p[1] & 0x3F); n = 2; }
    else if ((c & 0xF0) == 0xE0 && p[1] && p[2]) { c = ((c & 0x0F) << 12) | ((p[1] & 0x3Fu) << 6) | (p[2] & 0x3F); n = 3; }
    *s += n;
    if (c >= 'A' && c <= 'Z') return c + 32;
    if (c >= 0xC0 && c <= 0xFF) {
        static const char fold[] = "aaaaaaaceeeeiiiidnooooo*ouuuuypsaaaaaaaceeeeiiiidnooooo/ouuuuypy";
        return (uint8_t)fold[c - 0xC0];
    }
    if (c >= 0x410 && c <= 0x42F) return c + 0x20;
    if (c == 0x401 || c == 0x451) return 0x435;
    return c;
}

static bool contains(const char *hay, const char *needle)
{
    for (;;) {
        const char *h = hay, *n = needle;
        uint32_t want;
        while ((want = next_folded(&n)) != 0 && next_folded(&h) == want) { }
        if (want == 0) return true;
        if (next_folded(&hay) == 0) return false;
    }
}

bool nocsif_lang_matches(int i, const char *query)
{
    const nocsif_lang_t *l = nocsif_lang(i);
    if (l == NULL) return false;
    while (*query == ' ') query++;
    return contains(l->name, query) || contains(l->english, query) || contains(l->search, query) || contains(l->code, query);
}

/* ---- text helpers ------------------------------------------------------------------------------------------- */

int nocsif_snprintf(char *out, size_t n, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    const int want = vsnprintf(out, n, fmt, ap);
    va_end(ap);
    if (want < 0 || n == 0 || (size_t)want < n) return want;
    /* Full: if the last character is cut short, drop what is there of it. */
    size_t end = n - 1, i = end;
    while (i > 0 && end - i < 4 && ((uint8_t)out[i - 1] & 0xC0) == 0x80) i--;
    if (i > 0) {
        const uint8_t lead = (uint8_t)out[i - 1];
        const size_t need = lead >= 0xF0 ? 4 : lead >= 0xE0 ? 3 : lead >= 0xC0 ? 2 : 1;
        if (need > 1 && end - (i - 1) < need) out[i - 1] = '\0';
    }
    return want;
}

const char *nocsif_wday_short(int wday)
{
    switch (wday) {
    case 0:  return TRC("day", "Sun");
    case 1:  return TRC("day", "Mon");
    case 2:  return TRC("day", "Tue");
    case 3:  return TRC("day", "Wed");
    case 4:  return TRC("day", "Thu");
    case 5:  return TRC("day", "Fri");
    case 6:  return TRC("day", "Sat");
    default: return "--";
    }
}

const char *nocsif_mon_short(int mon)
{
    switch (mon) {
    case 0:  return TRC("month", "Jan");
    case 1:  return TRC("month", "Feb");
    case 2:  return TRC("month", "Mar");
    case 3:  return TRC("month", "Apr");
    case 4:  return TRC("month", "May");
    case 5:  return TRC("month", "Jun");
    case 6:  return TRC("month", "Jul");
    case 7:  return TRC("month", "Aug");
    case 8:  return TRC("month", "Sep");
    case 9:  return TRC("month", "Oct");
    case 10: return TRC("month", "Nov");
    case 11: return TRC("month", "Dec");
    default: return "--";
    }
}
