/*
 * NocSif — languages.
 *
 * The English text stays in the code and is also the key: TR("Saved") returns the active language's text, or the
 * English one when there is no translation yet. A new feature therefore shows in English until it is translated; it
 * never shows a blank or an id. docs/I18N.md is the how-to.
 *
 *   TR("Saved")            text that goes to the screen, printf formats included
 *   TRC("day", "Sun")      the same with a context, for a word that means two things
 *   TRN("Saved")           only a mark, for text in a static table: the code that shows it calls TR(table[i].name)
 *
 * Not for ids, keys, paths, log lines, or text the logic compares.
 *
 * The languages are translated in firmware/i18n/<code>.po and packed into i18n_data.c by the build. A pack lies
 * compressed in flash; the active one is unpacked once into PSRAM (~150 KB, nothing for English). No internal RAM
 * beyond a few pointers. A lookup hashes the English text and searches a sorted table: a few microseconds, no
 * allocation, safe from any task (not from an ISR, and not while the flash cache is off).
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    const char *code;      /* "de": the stored setting, and the name of its .po file   */
    const char *name;      /* in the language itself: "Deutsch"                         */
    const char *english;   /* "German"                                                  */
    const char *search;    /* other words the language search should find it by         */
} nocsif_lang_t;

/* Read the saved choice and unpack it. After nocsif_settings_init, before any screen is built. */
void nocsif_i18n_init(void);

int                  nocsif_lang_count(void);       /* English included, always index 0 */
const nocsif_lang_t *nocsif_lang(int i);            /* NULL out of range                */
int                  nocsif_lang_current(void);

/* Switch now and store the choice. False when PSRAM is short: the language stays as it was. LVGL task only; the caller
 * rebuilds the screens that stay alive. */
bool nocsif_lang_set(int i);

/* Does the search text match this language? Case and accents are ignored; "" matches all. */
bool nocsif_lang_matches(int i, const char *query);

const char *nocsif_tr(const char *en) __attribute__((format_arg(1)));
const char *nocsif_tr_ctx(const char *ctx_en) __attribute__((format_arg(1)));

#define TR(s)      nocsif_tr(s)
#define TRC(c, s)  nocsif_tr_ctx(c "\x04" s)
#define TRN(s)     s

/* snprintf that never leaves half a UTF-8 character at the end of a full buffer (it would draw as a box). It takes
 * snprintf's place where translated text might overflow a fixed buffer. Call it explicitly; it is not a global
 * override (that would rewrite snprintf inside framework headers too). */
int nocsif_snprintf(char *out, size_t n, const char *fmt, ...) __attribute__((format(printf, 3, 4)));

/* "Wed", "Aug" for the active language; wday 0 = Sunday, mon 0 = January. */
const char *nocsif_wday_short(int wday);
const char *nocsif_mon_short(int mon);

#ifdef __cplusplus
}
#endif
