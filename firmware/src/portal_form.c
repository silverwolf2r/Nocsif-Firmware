/*
 * NocSif — Wi-Fi sign-in page (captive portal) parser. See portal_form.h.
 *
 * Grew out of gateway.c's Travel Router auto-accept helpers (ci_find / tag_attr / up_is_accept /
 * up_is_sensitive / up_urlenc / up_host_of / up_url_join), generalised for both modes: every form on the
 * page, proper attribute tokenising, checkbox / radio / select / textarea defaults, <label> text for the
 * on-watch fill-in, redirect stubs, and a cookie jar. Pure C: host-testable (tools/portal_testbed).
 */
#include "portal_form.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>

/* ---- string helpers ----------------------------------------------------------------------- */
static int pf_ncasecmp(const char *a, const char *b, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        int ca = tolower((unsigned char)a[i]), cb = tolower((unsigned char)b[i]);
        if (ca != cb) return ca - cb;
        if (!ca) return 0;
    }
    return 0;
}

/* Case-insensitive bounded substring search in [hay, end). */
static const char *ci_find(const char *hay, const char *end, const char *needle)
{
    size_t nl = strlen(needle);
    if (!nl) return hay;
    for (const char *p = hay; p + nl <= end; p++)
        if (pf_ncasecmp(p, needle, nl) == 0) return p;
    return NULL;
}

static void lower_copy(char *dst, size_t dstsz, const char *src)
{
    size_t o = 0;
    for (; src && *src && o + 1 < dstsz; src++) dst[o++] = (char)tolower((unsigned char)*src);
    dst[o] = '\0';
}

static void scopy(char *dst, size_t dstsz, const char *src)
{
    if (!dstsz) return;
    size_t n = src ? strlen(src) : 0;
    if (n >= dstsz) n = dstsz - 1;
    if (n) memcpy(dst, src, n);
    dst[n] = '\0';
}

/* Decode the HTML character references portals actually use in attributes and short texts (ASCII only;
 * anything else is left as-is). In place. */
static void decode_entities(char *s)
{
    char *w = s;
    for (char *r = s; *r; ) {
        if (*r == '&') {
            static const struct { const char *e; char c; } ents[] = {
                { "&amp;", '&' }, { "&quot;", '"' }, { "&apos;", '\'' }, { "&lt;", '<' },
                { "&gt;", '>' }, { "&nbsp;", ' ' },
            };
            bool hit = false;
            for (size_t i = 0; i < sizeof ents / sizeof ents[0]; i++) {
                size_t el = strlen(ents[i].e);
                if (!strncmp(r, ents[i].e, el)) { *w++ = ents[i].c; r += el; hit = true; break; }
            }
            if (hit) continue;
            if (r[1] == '#') {
                char *q = r + 2;
                unsigned v = 0;
                bool hex = (*q == 'x' || *q == 'X');
                if (hex) q++;
                char *digits = q;
                while (hex ? isxdigit((unsigned char)*q) : isdigit((unsigned char)*q)) {
                    int d = isdigit((unsigned char)*q) ? *q - '0' : tolower((unsigned char)*q) - 'a' + 10;
                    if (v < 0x10000) v = v * (hex ? 16u : 10u) + (unsigned)d;
                    q++;
                }
                if (q > digits && *q == ';' && v > 0 && v < 128) { *w++ = (char)v; r = q + 1; continue; }
            }
        }
        *w++ = *r++;
    }
    *w = '\0';
}

/* Does `s` contain `word` as a whole word (bounded by non-alphanumerics)? `s` is lowercase. */
static bool has_word(const char *s, const char *word)
{
    size_t wl = strlen(word);
    for (const char *p = strstr(s, word); p; p = strstr(p + 1, word)) {
        bool lb = (p == s) || !isalnum((unsigned char)p[-1]);
        bool rb = !isalnum((unsigned char)p[wl]);
        if (lb && rb) return true;
    }
    return false;
}

/* Long words match as substrings ("accepted"), short ones (≤ 3 chars: "ok", "go") only as whole words
 * so "book" / "facebook" never read as "ok". */
static bool has_token(const char *s, const char *tok)
{
    return strlen(tok) <= 3 ? has_word(s, tok) : (strstr(s, tok) != NULL);
}

/* ---- classifiers ---------------------------------------------------------------------------- */
bool pf_is_reject_text(const char *s)
{
    if (!s || !s[0]) return false;
    char t[96]; lower_copy(t, sizeof t, s);
    static const char *const no[] = {
        "cancel", "decline", "reject", "deny", "disagree", "do not", "don't", "no thanks", "back", "logout",
        "log out", "sign out", "exit", "close", "facebook", "google", "twitter", "apple", "instagram",
        "linkedin", "pay", "buy", "purchase", "premium", "upgrade", "subscribe", "card", NULL
    };
    for (int i = 0; no[i]; i++) if (has_token(t, no[i])) return true;
    return false;
}

bool pf_is_accept_text(const char *s)
{
    if (!s || !s[0]) return false;
    if (pf_is_reject_text(s)) return false;
    char t[96]; lower_copy(t, sizeof t, s);
    static const char *const yes[] = {
        "continue", "accept", "agree", "connect", "proceed", "start", "enter", "online", "free", "guest",
        "submit", "ok", "confirm", "allow", "access", "join", "go", NULL
    };
    for (int i = 0; yes[i]; i++) if (has_token(t, yes[i])) return true;
    return false;
}

bool pf_is_sensitive(const char *type, const char *name)
{
    char ty[24]; lower_copy(ty, sizeof ty, type ? type : "");
    if (!strcmp(ty, "password") || !strcmp(ty, "email") || !strcmp(ty, "tel")) return true;
    char nm[64]; lower_copy(nm, sizeof nm, name ? name : "");
    static const char *const bad[] = {
        "pass", "pwd", "user", "login", "mail", "phone", "mobile", "otp", "code", "pin", "card", "cvv", "cvc",
        "account", "ssn", "credit", "iban", "room", "surname", "lastname", "last_name", "birth", "dob",
        "zip", "postal", "voucher", "ticket", NULL
    };
    for (int i = 0; bad[i]; i++) if (strstr(nm, bad[i])) return true;
    return false;
}

/* A checkbox a person accepting the Terms would tick (and not a marketing opt-in). */
static bool terms_like(const pf_field_t *x)
{
    char t[PF_NAME_MAX + PF_LABEL_MAX + PF_VAL_MAX + 4];
    snprintf(t, sizeof t, "%s %s %s", x->name, x->label, x->value);
    char l[sizeof t]; lower_copy(l, sizeof l, t);
    static const char *const promo[] = { "news", "market", "promo", "subscri", "offer", "remember", "sms",
                                         "advert", "partner", "updates", NULL };
    for (int i = 0; promo[i]; i++) if (strstr(l, promo[i])) return false;
    static const char *const terms[] = { "agree", "accept", "term", "tos", "toc", "aup", "polic", "consent",
                                         "condition", "rule", "eula", "legal", "privacy", "gdpr", "confirm",
                                         "acknowledg", NULL };
    for (int i = 0; terms[i]; i++) if (has_token(l, terms[i])) return true;
    return false;
}

/* ---- tag tokenising -------------------------------------------------------------------------- */
/* Next tag at or after p: returns its '<' and fills nm (lowercase, "/x" for a close tag) and *te ('>').
 * A quote only opens after '=' (so a stray apostrophe in text can't swallow the page). Skips comments. */
static const char *next_tag(const char *p, const char *end, char *nm, size_t nmsz, const char **te)
{
    while (p < end) {
        const char *lt = memchr(p, '<', (size_t)(end - p));
        if (!lt) return NULL;
        const char *q = lt + 1;
        if (q + 3 <= end && !memcmp(q, "!--", 3)) {
            const char *ce = ci_find(q + 3, end, "-->");
            if (!ce) return NULL;
            p = ce + 3;
            continue;
        }
        size_t o = 0;
        if (q < end && *q == '/') { nm[o++] = '/'; q++; }
        while (q < end && (isalnum((unsigned char)*q) || *q == '-') && o + 1 < nmsz) nm[o++] = (char)tolower((unsigned char)*q++);
        nm[o] = '\0';
        if (o == 0 || (o == 1 && nm[0] == '/')) { p = lt + 1; continue; }   /* "<" in text, <!doctype …> */
        char quote = 0, prev = 0;
        const char *r = q;
        for (; r < end; r++) {
            char c = *r;
            if (quote) { if (c == quote) quote = 0; continue; }
            if ((c == '"' || c == '\'') && prev == '=') { quote = c; continue; }
            if (c == '>') break;
            if (!isspace((unsigned char)c)) prev = c;
        }
        if (r >= end) return NULL;
        *te = r;
        return lt;
    }
    return NULL;
}

/* Read attribute `name` of the tag [ts, te]. out may be NULL (presence test). Entity-decoded. */
static bool get_attr(const char *ts, const char *te, const char *name, char *out, size_t outsz)
{
    const char *p = ts + 1;
    if (p < te && *p == '/') p++;
    while (p < te && (isalnum((unsigned char)*p) || *p == '-')) p++;   /* tag name */
    size_t nl = strlen(name);
    while (p < te) {
        while (p < te && (isspace((unsigned char)*p) || *p == '/')) p++;
        if (p >= te) break;
        const char *an = p;
        while (p < te && !isspace((unsigned char)*p) && *p != '=' && *p != '/') p++;
        size_t al = (size_t)(p - an);
        while (p < te && isspace((unsigned char)*p)) p++;
        const char *vs = NULL;
        size_t vl = 0;
        if (p < te && *p == '=') {
            p++;
            while (p < te && isspace((unsigned char)*p)) p++;
            if (p < te && (*p == '"' || *p == '\'')) {
                char qc = *p++;
                vs = p;
                while (p < te && *p != qc) p++;
                vl = (size_t)(p - vs);
                if (p < te) p++;
            } else {
                vs = p;
                while (p < te && !isspace((unsigned char)*p)) p++;
                vl = (size_t)(p - vs);
            }
        }
        if (al == nl && al && pf_ncasecmp(an, name, nl) == 0) {
            if (out && outsz) {
                size_t n = vs ? (vl < outsz - 1 ? vl : outsz - 1) : 0;
                if (n) memcpy(out, vs, n);
                out[n] = '\0';
                decode_entities(out);
            }
            return true;
        }
        if (al == 0 && !vs) p++;   /* an unconsumable char: step over it */
    }
    if (out && outsz) out[0] = '\0';
    return false;
}

/* Visible text from `from` up to </closetag>, nested tags stripped, whitespace collapsed. Returns a pointer
 * past the closing tag (or end). */
static const char *inner_text(const char *from, const char *end, const char *closetag, char *out, size_t outsz)
{
    char pat[16];
    snprintf(pat, sizeof pat, "</%s", closetag);
    const char *close = ci_find(from, end, pat);
    const char *stop = close ? close : end;
    size_t o = 0;
    bool sp = false, in_tag = false;
    for (const char *p = from; p < stop; p++) {
        char c = *p;
        if (in_tag) { if (c == '>') in_tag = false; continue; }
        if (c == '<') { in_tag = true; continue; }
        if (isspace((unsigned char)c)) { sp = (o > 0); continue; }
        if (out && o + 2 < outsz) { if (sp) out[o++] = ' '; sp = false; out[o++] = c; }
    }
    if (out && outsz) { out[o] = '\0'; decode_entities(out); }
    if (!close) return end;
    const char *gt = memchr(close, '>', (size_t)(end - close));
    return gt ? gt + 1 : end;
}

/* Text from `from` to the next '<' (an <option> often has no closing tag). */
static void text_until_lt(const char *from, const char *end, char *out, size_t outsz)
{
    const char *lt = memchr(from, '<', (size_t)(end - from));
    const char *stop = lt ? lt : end;
    size_t o = 0;
    bool sp = false;
    for (const char *p = from; p < stop; p++) {
        if (isspace((unsigned char)*p)) { sp = (o > 0); continue; }
        if (o + 2 < outsz) { if (sp) out[o++] = ' '; sp = false; out[o++] = *p; }
    }
    out[o] = '\0';
    decode_entities(out);
}

static uint8_t input_type(const char *t)
{
    char l[16]; lower_copy(l, sizeof l, t);
    if (!l[0] || !strcmp(l, "text") || !strcmp(l, "search") || !strcmp(l, "url")) return PF_T_TEXT;
    if (!strcmp(l, "hidden"))   return PF_T_HIDDEN;
    if (!strcmp(l, "password")) return PF_T_PASSWORD;
    if (!strcmp(l, "email"))    return PF_T_EMAIL;
    if (!strcmp(l, "tel"))      return PF_T_TEL;
    if (!strcmp(l, "number"))   return PF_T_NUMBER;
    if (!strcmp(l, "checkbox")) return PF_T_CHECKBOX;
    if (!strcmp(l, "radio"))    return PF_T_RADIO;
    if (!strcmp(l, "submit"))   return PF_T_SUBMIT;
    if (!strcmp(l, "image"))    return PF_T_IMAGE;
    if (!strcmp(l, "button") || !strcmp(l, "reset") || !strcmp(l, "file")) return PF_T_BUTTON;
    return PF_T_TEXT;   /* date, time, … : a person types something */
}

static bool is_submit(const pf_field_t *x) { return x->type == PF_T_SUBMIT || x->type == PF_T_IMAGE; }

static bool is_visible_text(uint8_t t)
{
    return t == PF_T_TEXT || t == PF_T_PASSWORD || t == PF_T_EMAIL || t == PF_T_TEL ||
           t == PF_T_NUMBER || t == PF_T_TEXTAREA;
}

/* Label fallback: aria-label, then placeholder, then title. */
static void field_hint_label(const char *ts, const char *te, pf_field_t *x)
{
    if (get_attr(ts, te, "aria-label", x->label, sizeof x->label) && x->label[0]) return;
    if (get_attr(ts, te, "placeholder", x->label, sizeof x->label) && x->label[0]) return;
    get_attr(ts, te, "title", x->label, sizeof x->label);
}

/* ---- parse ----------------------------------------------------------------------------------- */
#define PF_MAX_LABELS 16
typedef struct { char id[PF_ID_MAX]; char text[PF_LABEL_MAX]; } pf_lab_t;

int pf_parse(const char *html, size_t len, pf_page_t *pg)
{
    memset(pg, 0, sizeof *pg);
    if (!html || !len) return 0;
    const char *end = html + len;

    /* Whole-page script signals (inline handlers count too). */
    pg->js_form_submit = ci_find(html, end, ".submit()") != NULL;
    pg->js_api = ci_find(html, end, "fetch(") || ci_find(html, end, "XMLHttpRequest") ||
                 ci_find(html, end, "$.post") || ci_find(html, end, "$.ajax") || ci_find(html, end, "axios");
    /* Things the watch can't do: a robot check, or signing in through a social account. */
    pg->captcha = ci_find(html, end, "captcha") || ci_find(html, end, "cf-turnstile");
    pg->social = ci_find(html, end, "oauth") || ci_find(html, end, "with facebook") ||
                 ci_find(html, end, "with google") || ci_find(html, end, "with apple") ||
                 ci_find(html, end, "with linkedin") || ci_find(html, end, "with instagram");

    pf_lab_t labs[PF_MAX_LABELS];
    int nlabs = 0;
    char wrap_text[PF_LABEL_MAX] = "";   /* a <label> with no for=: names the first field inside it */
    const char *wrap_end = NULL;

    int cur = -1;                         /* form index, -1 = outside any form, -2 = past PF_MAX_FORMS */
    int sel_field = -1;                   /* open <select> (field index in `cur`)                      */
    char nm[16];
    const char *te = NULL;
    const char *p = html;

    for (const char *ts; (ts = next_tag(p, end, nm, sizeof nm, &te)) != NULL; ) {
        p = te + 1;
        if (wrap_end && ts >= wrap_end) { wrap_text[0] = '\0'; wrap_end = NULL; }

        if (!strcmp(nm, "script") || !strcmp(nm, "style")) {
            p = inner_text(p, end, nm, NULL, 0);
            continue;
        }
        if (!strcmp(nm, "form")) {
            if (pg->nforms < PF_MAX_FORMS) {
                cur = pg->nforms++;
                pf_form_t *f = &pg->forms[cur];
                get_attr(ts, te, "action", f->action, sizeof f->action);
                char m[12];
                get_attr(ts, te, "method", m, sizeof m);
                f->post = (pf_ncasecmp(m, "post", 5) == 0);
            } else {
                cur = -2;
            }
            sel_field = -1;
            continue;
        }
        if (!strcmp(nm, "/form")) { cur = -1; sel_field = -1; continue; }
        if (!strcmp(nm, "/select")) { sel_field = -1; continue; }

        if (!strcmp(nm, "label")) {
            char forid[PF_ID_MAX], txt[PF_LABEL_MAX];
            const char *lab_close = ci_find(p, end, "</label");
            inner_text(p, end, "label", txt, sizeof txt);   /* text only; keep scanning inside */
            if (get_attr(ts, te, "for", forid, sizeof forid) && forid[0]) {
                if (nlabs < PF_MAX_LABELS) { scopy(labs[nlabs].id, PF_ID_MAX, forid); scopy(labs[nlabs].text, PF_LABEL_MAX, txt); nlabs++; }
            } else {
                scopy(wrap_text, sizeof wrap_text, txt);
                wrap_end = lab_close ? lab_close : end;
            }
            continue;
        }

        /* Accept-looking links / buttons outside any form: a script-driven portal's "button". */
        if (cur < 0 && (!strcmp(nm, "a") || !strcmp(nm, "button"))) {
            char txt[PF_LABEL_MAX];
            inner_text(p, end, nm, txt, sizeof txt);
            if (pf_is_accept_text(txt)) pg->has_accept_text = true;
            continue;
        }
        if (cur < 0 && !strcmp(nm, "input")) {
            char v[PF_VAL_MAX];
            get_attr(ts, te, "value", v, sizeof v);
            if (pf_is_accept_text(v)) pg->has_accept_text = true;
            continue;
        }
        if (cur >= 0 && !strcmp(nm, "a")) {   /* a link inside a script-submitted form */
            char txt[PF_LABEL_MAX];
            inner_text(p, end, "a", txt, sizeof txt);
            if (pf_is_accept_text(txt)) pg->has_accept_text = true;
            continue;
        }
        if (cur < 0) continue;

        pf_form_t *f = &pg->forms[cur];

        if (!strcmp(nm, "option")) {
            if (sel_field >= 0 && pg->nopts < PF_MAX_OPTS) {
                pf_opt_t *o = &pg->opts[pg->nopts++];
                o->form = (uint8_t)cur;
                o->field = (uint8_t)sel_field;
                o->selected = get_attr(ts, te, "selected", NULL, 0);
                text_until_lt(p, end, o->text, sizeof o->text);
                if (!get_attr(ts, te, "value", o->value, sizeof o->value)) scopy(o->value, sizeof o->value, o->text);
                pf_field_t *sx = &f->f[sel_field];
                if (o->selected || !sx->value[0]) {
                    /* first option is the default until a selected one turns up */
                    bool first = true;
                    for (int i = 0; i < pg->nopts - 1; i++)
                        if (pg->opts[i].form == o->form && pg->opts[i].field == o->field) { first = false; break; }
                    if (o->selected || first) scopy(sx->value, sizeof sx->value, o->value);
                }
            }
            continue;
        }

        bool is_input = !strcmp(nm, "input"), is_button = !strcmp(nm, "button");
        bool is_select = !strcmp(nm, "select"), is_area = !strcmp(nm, "textarea");
        if (!(is_input || is_button || is_select || is_area)) continue;
        if (get_attr(ts, te, "disabled", NULL, 0)) {          /* disabled controls are never submitted */
            if (is_button) p = inner_text(p, end, "button", NULL, 0);
            if (is_area)   p = inner_text(p, end, "textarea", NULL, 0);
            continue;
        }
        if (f->nfields >= PF_MAX_FIELDS) {
            if (is_button) p = inner_text(p, end, "button", NULL, 0);
            if (is_area)   p = inner_text(p, end, "textarea", NULL, 0);
            continue;
        }
        pf_field_t *x = &f->f[f->nfields];
        memset(x, 0, sizeof *x);
        get_attr(ts, te, "name", x->name, sizeof x->name);
        get_attr(ts, te, "id", x->id, sizeof x->id);
        x->required = get_attr(ts, te, "required", NULL, 0);
        char typestr[16] = "";
        get_attr(ts, te, "type", typestr, sizeof typestr);

        if (is_input) {
            x->type = input_type(typestr);
            get_attr(ts, te, "value", x->value, sizeof x->value);
            x->checked = get_attr(ts, te, "checked", NULL, 0);
            field_hint_label(ts, te, x);
            /* "<input type=checkbox> I accept the terms": the text right after a box is what it says (a
             * <label for=> still wins below). */
            if ((x->type == PF_T_CHECKBOX || x->type == PF_T_RADIO) && !x->label[0] && te + 1 < end)
                text_until_lt(te + 1, end, x->label, sizeof x->label);
            if (x->type == PF_T_IMAGE && !x->label[0]) get_attr(ts, te, "alt", x->label, sizeof x->label);
            if (x->type == PF_T_SUBMIT && !x->value[0]) scopy(x->value, sizeof x->value, "");
            if (x->type == PF_T_SUBMIT && !x->label[0]) scopy(x->label, sizeof x->label, x->value[0] ? x->value : "Submit");
        } else if (is_button) {
            char bt[12]; lower_copy(bt, sizeof bt, typestr);
            x->type = (!bt[0] || !strcmp(bt, "submit")) ? PF_T_SUBMIT : PF_T_BUTTON;
            get_attr(ts, te, "value", x->value, sizeof x->value);
            p = inner_text(p, end, "button", x->label, sizeof x->label);
            if (!x->label[0]) field_hint_label(ts, te, x);
        } else if (is_area) {
            x->type = PF_T_TEXTAREA;
            field_hint_label(ts, te, x);
            p = inner_text(p, end, "textarea", x->value, sizeof x->value);
        } else {   /* select */
            x->type = PF_T_SELECT;
            field_hint_label(ts, te, x);
            sel_field = f->nfields;
        }

        if (is_submit(x)) {
            char probe[PF_LABEL_MAX + PF_VAL_MAX + PF_NAME_MAX + 4];
            snprintf(probe, sizeof probe, "%s %s %s", x->label, x->value, x->name);
            x->reject = pf_is_reject_text(probe);
            x->accept = !x->reject && (pf_is_accept_text(x->label) || pf_is_accept_text(x->value) ||
                                       pf_is_accept_text(x->name));
        }
        if (wrap_end && ts < wrap_end && wrap_text[0] && x->type != PF_T_HIDDEN && !is_submit(x)) {
            scopy(x->label, sizeof x->label, wrap_text);
            wrap_text[0] = '\0';
        }
        f->nfields++;
    }

    /* Resolve <label for=…> onto fields; fall back to the field name; flag sensitive visible fields. */
    for (int fi = 0; fi < pg->nforms; fi++) {
        pf_form_t *f = &pg->forms[fi];
        for (int i = 0; i < f->nfields; i++) {
            pf_field_t *x = &f->f[i];
            if (x->id[0])
                for (int l = 0; l < nlabs; l++)
                    if (!strcmp(labs[l].id, x->id) && labs[l].text[0]) { scopy(x->label, sizeof x->label, labs[l].text); break; }
            if (!x->label[0]) scopy(x->label, sizeof x->label, x->name);
            if (is_visible_text(x->type)) {
                static const char *const tn[] = { "text", "hidden", "password", "email", "tel", "number" };
                const char *tstr = (x->type <= PF_T_NUMBER) ? tn[x->type] : "text";
                x->sensitive = pf_is_sensitive(tstr, x->name) || pf_is_sensitive("", x->label);
            }
        }
    }
    return pg->nforms;
}

/* ---- choose ---------------------------------------------------------------------------------- */
bool pf_form_needs_input(const pf_form_t *f)
{
    for (int i = 0; i < f->nfields; i++) {
        const pf_field_t *x = &f->f[i];
        if (is_visible_text(x->type) && (!x->value[0] || x->sensitive)) return true;
    }
    return false;
}

/* A site search box or a language picker — never the sign-in form. ("Go" reads as accept, so a language
 * form is recognised by having nothing BUT a language picker, whatever its button says.) */
static bool not_signin_form(const pf_form_t *f)
{
    int vis = 0, other = 0;
    bool searchy = false, langy = false;
    for (int i = 0; i < f->nfields; i++) {
        const pf_field_t *x = &f->f[i];
        if (is_submit(x) || x->type == PF_T_BUTTON || x->type == PF_T_HIDDEN) continue;
        char n[PF_NAME_MAX]; lower_copy(n, sizeof n, x->name);
        if ((x->type == PF_T_SELECT || x->type == PF_T_RADIO) &&
            (!strcmp(n, "lang") || !strcmp(n, "language") || !strcmp(n, "locale") || !strcmp(n, "l") ||
             !strcmp(n, "hl"))) { langy = true; continue; }
        other++;
        if (is_visible_text(x->type)) {
            vis++;
            if (!strcmp(n, "q") || !strcmp(n, "s") || !strcmp(n, "search") || !strcmp(n, "query") ||
                !strcmp(n, "keyword") || !strcmp(n, "keywords")) searchy = true;
        }
    }
    if (vis == 1 && other == 1 && searchy && !f->post) return true;
    if (langy && other == 0) return true;
    return false;
}

pf_verdict_t pf_pick(const pf_page_t *pg, int *form_idx, int *submit_idx)
{
    int acc_f = -1, acc_s = -1, gen_f = -1, gen_s = -1, js_f = -1, in_f = -1, in_s = -1;
    for (int i = 0; i < pg->nforms; i++) {
        const pf_form_t *f = &pg->forms[i];
        if (not_signin_form(f)) continue;
        int accept = -1, first_ok = -1;
        bool any_submit = false;
        for (int j = 0; j < f->nfields; j++) {
            const pf_field_t *x = &f->f[j];
            if (!is_submit(x)) continue;
            any_submit = true;
            if (x->reject) continue;
            if (x->accept && accept < 0) accept = j;
            if (first_ok < 0) first_ok = j;
        }
        bool ni = pf_form_needs_input(f);
        if (!ni) {
            if (accept >= 0 && acc_f < 0)                 { acc_f = i; acc_s = accept; }
            else if (accept < 0 && first_ok >= 0 && gen_f < 0) { gen_f = i; gen_s = first_ok; }
            else if (!any_submit && js_f < 0 && pg->js_form_submit && pg->has_accept_text) js_f = i;
        } else if ((first_ok >= 0 || (!any_submit && pg->js_form_submit)) && in_f < 0) {
            in_f = i;
            in_s = accept >= 0 ? accept : first_ok;
        }
    }
    int fi = -1, si = -1;
    pf_verdict_t v = PF_V_NONE;
    if (acc_f >= 0)      { fi = acc_f; si = acc_s; v = PF_V_ACCEPT; }
    else if (gen_f >= 0) { fi = gen_f; si = gen_s; v = PF_V_ACCEPT; }
    else if (js_f >= 0)  { fi = js_f;  si = -1;    v = PF_V_ACCEPT; }
    else if (in_f >= 0)  { fi = in_f;  si = in_s;  v = PF_V_INPUT;  }
    if (form_idx) *form_idx = fi;
    if (submit_idx) *submit_idx = si;
    return v;
}

/* ---- body ------------------------------------------------------------------------------------ */
bool pf_auto_checked(const pf_field_t *x)
{
    return x->checked || x->required || terms_like(x);
}

void pf_fill_init(pf_fill_t *fill)
{
    for (int i = 0; i < PF_MAX_FIELDS; i++) { fill->value[i] = NULL; fill->checked[i] = -1; }
}

void pf_urlenc_append(char *dst, size_t dstsz, const char *name, const char *val)
{
    if (!dstsz) return;
    size_t o = strlen(dst);
    static const char hx[] = "0123456789ABCDEF";
    const char *srcs[2] = { name ? name : "", val ? val : "" };
    for (int s = 0; s < 2; s++) {
        for (const char *p = srcs[s]; *p; p++) {
            unsigned char c = (unsigned char)*p;
            if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '*') {
                if (o + 1 >= dstsz) goto full;
                dst[o++] = (char)c;
            } else if (c == ' ') {
                if (o + 1 >= dstsz) goto full;
                dst[o++] = '+';
            } else {
                if (o + 3 >= dstsz) goto full;
                dst[o++] = '%'; dst[o++] = hx[c >> 4]; dst[o++] = hx[c & 15];
            }
        }
        if (s == 0) { if (o + 1 >= dstsz) goto full; dst[o++] = '='; }
    }
    if (o + 1 < dstsz) dst[o++] = '&';
full:
    dst[o] = '\0';
}

size_t pf_build_body(const pf_page_t *pg, int form_idx, int submit_idx, const pf_fill_t *fill,
                     bool auto_mode, char *out, size_t outsz)
{
    if (!outsz) return 0;
    out[0] = '\0';
    if (form_idx < 0 || form_idx >= pg->nforms) return 0;
    const pf_form_t *f = &pg->forms[form_idx];
    for (int i = 0; i < f->nfields; i++) {
        const pf_field_t *x = &f->f[i];
        const char *ov = (fill && fill->value[i]) ? fill->value[i] : NULL;
        int ck = fill ? fill->checked[i] : -1;
        switch (x->type) {
        case PF_T_TEXT: case PF_T_HIDDEN: case PF_T_PASSWORD: case PF_T_EMAIL: case PF_T_TEL:
        case PF_T_NUMBER: case PF_T_TEXTAREA: case PF_T_SELECT:
            if (x->name[0]) pf_urlenc_append(out, outsz, x->name, ov ? ov : x->value);
            break;
        case PF_T_CHECKBOX: {
            bool on = (ck >= 0) ? (ck != 0) : (x->checked || (auto_mode && (x->required || terms_like(x))));
            if (on && x->name[0]) pf_urlenc_append(out, outsz, x->name, x->value[0] ? x->value : "on");
            break;
        }
        case PF_T_RADIO: {
            if (!x->name[0]) break;
            bool seen = false;
            for (int j = 0; j < i; j++)
                if (f->f[j].type == PF_T_RADIO && !strcmp(f->f[j].name, x->name)) { seen = true; break; }
            if (seen) break;
            /* the owner's pick, else the checked one, else the first in the group */
            int pick = -1;
            for (int j = i; j < f->nfields && pick < 0; j++)
                if (f->f[j].type == PF_T_RADIO && !strcmp(f->f[j].name, x->name) && fill && fill->checked[j] > 0) pick = j;
            for (int j = i; j < f->nfields && pick < 0; j++)
                if (f->f[j].type == PF_T_RADIO && !strcmp(f->f[j].name, x->name) && f->f[j].checked) pick = j;
            if (pick < 0) pick = i;
            pf_urlenc_append(out, outsz, x->name, f->f[pick].value[0] ? f->f[pick].value : "on");
            break;
        }
        case PF_T_SUBMIT:
            if (i == submit_idx && x->name[0]) pf_urlenc_append(out, outsz, x->name, x->value);
            break;
        case PF_T_IMAGE:
            if (i == submit_idx) {
                char k[PF_NAME_MAX + 3];
                snprintf(k, sizeof k, "%s%sx", x->name, x->name[0] ? "." : "");
                pf_urlenc_append(out, outsz, k, "1");
                snprintf(k, sizeof k, "%s%sy", x->name, x->name[0] ? "." : "");
                pf_urlenc_append(out, outsz, k, "1");
            }
            break;
        default:
            break;
        }
    }
    size_t n = strlen(out);
    if (n && out[n - 1] == '&') out[--n] = '\0';
    return n;
}

/* ---- redirect stubs -------------------------------------------------------------------------- */
static bool take_quoted(const char *p, const char *end, char *out, size_t outsz)
{
    if (p >= end || (*p != '"' && *p != '\'' && *p != '`')) return false;
    char q = *p++;
    const char *s = p;
    while (p < end && *p != q && *p != '\n') p++;
    if (p >= end || *p != q || p == s) return false;
    size_t n = (size_t)(p - s);
    if (n >= outsz) n = outsz - 1;
    memcpy(out, s, n);
    out[n] = '\0';
    decode_entities(out);
    return pf_ncasecmp(out, "javascript:", 11) != 0 && out[0] != '#';
}

bool pf_find_redirect(const char *html, size_t len, char *out, size_t outsz)
{
    if (!html || !len || !outsz) return false;
    const char *end = html + len;
    char nm[16];
    const char *te;
    /* <meta http-equiv="refresh" content="0; url=…"> */
    for (const char *p = html, *ts; (ts = next_tag(p, end, nm, sizeof nm, &te)) != NULL; p = te + 1) {
        if (strcmp(nm, "meta")) continue;
        char he[16], content[PF_URL_MAX + 16];
        if (!get_attr(ts, te, "http-equiv", he, sizeof he) || pf_ncasecmp(he, "refresh", 8)) continue;
        if (!get_attr(ts, te, "content", content, sizeof content)) continue;
        const char *u = ci_find(content, content + strlen(content), "url=");
        if (!u) continue;
        u += 4;
        while (*u == ' ' || *u == '\'' || *u == '"') u++;
        size_t n = strlen(u);
        while (n && (u[n - 1] == '\'' || u[n - 1] == '"' || u[n - 1] == ' ')) n--;
        if (!n) continue;
        if (n >= outsz) n = outsz - 1;
        memcpy(out, u, n);
        out[n] = '\0';
        return true;
    }
    /* script: [window.|top.|document.]location[.href] = "…" | location.replace|assign("…") */
    for (const char *p = html; (p = ci_find(p, end, "location")) != NULL; p += 8) {
        const char *q = p + 8;
        if (q < end && *q == '.') {
            if (q + 5 <= end && !strncmp(q, ".href", 5)) q += 5;
            else if (q + 8 <= end && !strncmp(q, ".replace", 8)) q += 8;
            else if (q + 7 <= end && !strncmp(q, ".assign", 7)) q += 7;
            else continue;
        }
        while (q < end && isspace((unsigned char)*q)) q++;
        if (q < end && *q == '=' && !(q + 1 < end && q[1] == '=')) q++;
        else if (q < end && *q == '(') q++;
        else continue;
        while (q < end && isspace((unsigned char)*q)) q++;
        if (take_quoted(q, end, out, outsz)) return true;
    }
    return false;
}

/* ---- URLs ------------------------------------------------------------------------------------ */
void pf_host_of(const char *url, char *out, size_t outsz)
{
    if (!outsz) return;
    out[0] = '\0';
    if (!url) return;
    const char *h = strstr(url, "://");
    h = h ? h + 3 : url;
    size_t o = 0;
    while (*h && *h != '/' && *h != ':' && *h != '?' && *h != '#' && o + 1 < outsz) out[o++] = *h++;
    out[o] = '\0';
}

void pf_url_join(const char *base, const char *ref, char *out, size_t outsz)
{
    if (!outsz) return;
    if (!ref || !ref[0] || ref[0] == '#') { scopy(out, outsz, base); return; }
    if (!pf_ncasecmp(ref, "http://", 7) || !pf_ncasecmp(ref, "https://", 8)) { scopy(out, outsz, ref); return; }
    const char *sep = strstr(base, "://");
    size_t scheme_len = sep ? (size_t)(sep - base) : 4;
    char scheme[8];
    if (scheme_len >= sizeof scheme) scheme_len = sizeof scheme - 1;
    if (sep) { memcpy(scheme, base, scheme_len); scheme[scheme_len] = '\0'; } else scopy(scheme, sizeof scheme, "http");
    if (ref[0] == '/' && ref[1] == '/') { snprintf(out, outsz, "%s:%s", scheme, ref); return; }
    /* origin = scheme://host[:port] */
    const char *hs = sep ? sep + 3 : base;
    const char *he = hs;
    while (*he && *he != '/' && *he != '?' && *he != '#') he++;
    char origin[160];
    snprintf(origin, sizeof origin, "%s://%.*s", scheme, (int)(he - hs), hs);
    if (ref[0] == '/') { snprintf(out, outsz, "%s%s", origin, ref); return; }
    /* path part of base (without query / fragment) */
    const char *pe = he;
    while (*pe && *pe != '?' && *pe != '#') pe++;
    if (ref[0] == '?') { snprintf(out, outsz, "%.*s%s", (int)(pe - base), base, ref); return; }
    const char *slash = NULL;
    for (const char *q = he; q < pe; q++) if (*q == '/') slash = q;
    const char *r = ref;
    while (r[0] == '.' && r[1] == '/') r += 2;
    if (slash) snprintf(out, outsz, "%s%.*s/%s", origin, (int)(slash - he), he, r);
    else       snprintf(out, outsz, "%s/%s", origin, r);
}

/* ---- cookie jar ------------------------------------------------------------------------------ */
void pf_jar_add(char *jar, size_t jarsz, const char *sc)
{
    if (!jar || !jarsz || !sc) return;
    while (*sc == ' ') sc++;
    const char *eq = strchr(sc, '=');
    const char *semi = strchr(sc, ';');
    if (!eq || (semi && eq > semi)) return;
    char name[64], val[192];
    size_t nl = (size_t)(eq - sc);
    while (nl && sc[nl - 1] == ' ') nl--;
    if (!nl || nl >= sizeof name) return;
    memcpy(name, sc, nl); name[nl] = '\0';
    const char *vs = eq + 1;
    while (*vs == ' ') vs++;
    size_t vl = semi ? (size_t)(semi - vs) : strlen(vs);
    while (vl && vs[vl - 1] == ' ') vl--;
    if (vl >= sizeof val) vl = sizeof val - 1;
    memcpy(val, vs, vl); val[vl] = '\0';
    bool del = false;
    if (semi) {
        const char *attrs = semi;
        const char *ae = attrs + strlen(attrs);
        if (ci_find(attrs, ae, "max-age=0") || ci_find(attrs, ae, "1970")) del = true;
    }
    /* Drop any existing entry with this name: compact in place (the output only ever shrinks, so the
     * write cursor never passes the read cursor). */
    {
        char *w = jar;
        const char *r = jar;
        bool first = true;
        while (*r) {
            const char *next = strstr(r, "; ");
            size_t el = next ? (size_t)(next - r) : strlen(r);
            bool match = (el > nl && !strncmp(r, name, nl) && r[nl] == '=');
            if (!match) {
                if (!first) { *w++ = ';'; *w++ = ' '; }
                memmove(w, r, el);
                w += el;
                first = false;
            }
            if (!next) break;
            r = next + 2;
        }
        *w = '\0';
    }
    if (del || !val[0]) return;
    size_t jl = strlen(jar);
    size_t need = (jl ? 2 : 0) + nl + 1 + strlen(val);
    if (jl + need + 1 > jarsz) return;   /* full: keep what we have */
    snprintf(jar + jl, jarsz - jl, "%s%s=%s", jl ? "; " : "", name, val);
}

/* ---- Travel Router phone relay helpers --------------------------------------------------------- */
static bool host_char(char ch)
{
    return isalnum((unsigned char)ch) || ch == '.' || ch == '-' || ch == '_';
}

typedef struct { const char *in; size_t inl; const char *out; size_t outl; bool tls; } pf_scheme_t;

size_t pf_https_downgrade(char *buf, size_t len, pf_seen_fn seen, void *ctx)
{
    static const pf_scheme_t sch[] = {
        { "https://",     8,  "http://",    7, true  },
        { "https:\\/\\/", 10, "http:\\/\\/", 9, true  },
        { "http://",      7,  "http://",    7, false },
        { "http:\\/\\/",  9,  "http:\\/\\/", 9, false },
    };
    /* same-length stand-ins: the file never grows */
    static const char csp[] = "content-security-policy",   csp_to[] = "Content-Security-Ignore";
    static const char up[]  = "upgrade-insecure-requests", up_to[]  = "relay-allows-http-request";
    size_t i = 0, o = 0;
    while (i < len) {
        const char ch = buf[i];
        if (ch == 'h' || ch == 'H') {
            const pf_scheme_t *m = NULL;
            for (size_t k = 0; k < sizeof sch / sizeof sch[0] && !m; k++)
                if (len - i >= sch[k].inl && !pf_ncasecmp(buf + i, sch[k].in, sch[k].inl)) m = &sch[k];
            if (m) {
                i += m->inl;
                memcpy(buf + o, m->out, m->outl); o += m->outl;
                char host[96];
                size_t n = 0;
                while (i < len && host_char(buf[i])) {
                    if (n + 1 < sizeof host) host[n++] = buf[i];
                    buf[o++] = buf[i++];
                }
                host[n] = '\0';
                int port = 0;
                if (n && i + 1 < len && buf[i] == ':' && isdigit((unsigned char)buf[i + 1])) {
                    size_t k = i + 1;
                    long p = 0;
                    while (k < len && isdigit((unsigned char)buf[k]) && k - i <= 5) p = p * 10 + (buf[k++] - '0');
                    if ((k >= len || !isdigit((unsigned char)buf[k])) && p > 0 && p < 65536) {
                        port = (int)p;
                        i = k;                       /* the port is dropped from the link */
                    }
                }
                if ((m->tls ? port == 443 : port == 80)) port = 0;
                if (seen && n && (m->tls || port)) seen(host, port, m->tls, ctx);
                continue;
            }
        }
        if ((ch == 'c' || ch == 'C') && len - i >= sizeof csp - 1 && !pf_ncasecmp(buf + i, csp, sizeof csp - 1)) {
            memcpy(buf + o, csp_to, sizeof csp_to - 1); o += sizeof csp_to - 1; i += sizeof csp - 1;
            continue;
        }
        if ((ch == 'u' || ch == 'U') && len - i >= sizeof up - 1 && !pf_ncasecmp(buf + i, up, sizeof up - 1)) {
            memcpy(buf + o, up_to, sizeof up_to - 1); o += sizeof up_to - 1; i += sizeof up - 1;
            continue;
        }
        if ((ch == 'i' || ch == 'I') && len - i >= 10 && !pf_ncasecmp(buf + i, "integrity=", 10) && i > 0 &&
            isspace((unsigned char)buf[i - 1])) {
            memcpy(buf + o, "data-sri0=", 10); o += 10; i += 10;
            continue;
        }
        buf[o++] = buf[i++];
    }
    if (o < len) buf[o] = '\0';
    return o;
}

bool pf_cookie_downgrade(const char *in, char *out, size_t outsz)
{
    if (!outsz) return false;
    out[0] = '\0';
    if (!in) return false;
    while (*in == ' ') in++;
    if (!pf_ncasecmp(in, "__Secure-", 9) || !pf_ncasecmp(in, "__Host-", 7)) return false;
    size_t o = 0;
    bool first = true;
    for (const char *p = in; *p; ) {
        const char *semi = strchr(p, ';');
        size_t n = semi ? (size_t)(semi - p) : strlen(p);
        const char *a = p;
        size_t an = n;
        while (an && *a == ' ') { a++; an--; }
        while (an && a[an - 1] == ' ') an--;
        bool drop = !first && ((an == 6 && !pf_ncasecmp(a, "Secure", 6)) ||
                               (an == 11 && !pf_ncasecmp(a, "Partitioned", 11)) ||
                               (an >= 13 && !pf_ncasecmp(a, "SameSite=None", 13)));
        if (!drop && an) {
            int w = snprintf(out + o, outsz - o, "%s%.*s", first ? "" : "; ", (int)an, a);
            if (w < 0 || (size_t)w >= outsz - o) { out[0] = '\0'; return false; }   /* never a cut cookie */
            o += (size_t)w;
        }
        first = false;
        if (!semi) break;
        p = semi + 1;
    }
    return o > 0;
}
