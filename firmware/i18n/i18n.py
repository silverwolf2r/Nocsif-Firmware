#!/usr/bin/env python3
"""NocSif languages: collect the UI's text, keep the .po files in step, check them, pack them for the watch.

    python i18n.py update           # after adding or changing text: refresh every <code>.po (new text = empty msgstr)
    python i18n.py check            # what is unmarked, untranslated, or would break on the watch (exit 1 on an error)
    python i18n.py todo de          # the untranslated texts of one language, numbered, for a translator
    python i18n.py fill de FILE     # take translations back: lines "number<TAB>text" as `todo` printed them
    python i18n.py build            # write src/i18n_data.c (the PlatformIO build runs this itself)

Text is found by its mark, TR("...") / TRC("ctx", "...") / TRN("..."), and by type in the menu tables
(rowspec_t, app_t, nocsif_app_desc_t). See docs/I18N.md.
"""
import collections
import glob
import hashlib
import os
import re
import sys
import zlib

import csrc
from csrc import HERE, SRC

# code: (own name, English name, other words the search finds it by). English is built in and first on the watch.
LANGS = collections.OrderedDict([
    ("de", ("Deutsch", "German", "allemand aleman tedesco duits alemao немецкий")),
    ("es", ("Español", "Spanish", "spanisch espagnol spagnolo spaans espanhol castellano испанский")),
    ("fr", ("Français", "French", "französisch francés francese frans francês французский")),
    ("it", ("Italiano", "Italian", "italienisch italien italiaans итальянский")),
    ("nl", ("Nederlands", "Dutch", "niederländisch holländisch néerlandais neerlandés olandese holandês нидерландский")),
    ("pt", ("Português", "Portuguese", "portugiesisch portugais portugués portoghese portugees brasil brazil португальский")),
    ("ru", ("Русский", "Russian", "russisch russe ruso russo russkij")),
])
OUT = os.path.join(SRC, "i18n_data.c")
# Note: the space flag ("% d") is deliberately NOT accepted — the UI never uses it, and accepting it made a
# literal percent in prose ("100% of", "watch %") read as a conversion and mismatch across a translation.
SPEC = re.compile(r"%(?:%|[-+#0]*(?:\*|\d+)?(?:\.(?:\*|\d+))?(?:hh|h|ll|l|z|j|t)?[a-zA-Z])")


def esc(s):
    return "".join({"\n": "\\n", "\t": "\\t", "\r": "\\r", '"': '\\"', "\\": "\\\\"}.get(c, c if c >= " " else "\\x%02x" % ord(c)) for c in s)


def unesc(s):
    return re.sub(r"\\(x[0-9a-f]{2}|.)", lambda m: chr(int(m.group(1)[1:], 16)) if len(m.group(1)) == 3 else
                  {"n": "\n", "t": "\t", "r": "\r"}.get(m.group(1), m.group(1)), s)


def sources():
    fs = [f.replace("\\", "/") for f in glob.glob(SRC + "/**/*.c*", recursive=True)]
    skip = ("/fonts/", "/icons/", "/img/", "/i18n_data.c")
    first = SRC.replace("\\", "/") + "/ui.c"
    return sorted((f for f in fs if not any(s in f for s in skip)), key=lambda f: (f != first, "/apps/" not in f, f))


def collect(on_literal=None):
    """key -> source file, in reading order. A TRC key is context + \\x04 + text."""
    keys, macros = collections.OrderedDict(), csrc.string_macros()
    for f in sources():
        _, lits = csrc.literals(f, macros)
        ctx = None
        for L in lits:
            if on_literal:
                on_literal(f, L)
            k = None
            if L.wrapped == "TRC":
                if L.field == 0:
                    ctx = L.text
                else:
                    k = ctx + "\x04" + L.text
            elif L.wrapped in ("TR", "TRN"):
                k = L.text
            elif L.ctx == "init":
                if "rowspec_t" in L.decl and L.field in (1, 3) or re.search(r"\bapp_t\b", L.decl) and L.field == 1 \
                        or "nocsif_app_desc_t" in L.decl and L.field == ".title":
                    k = L.text
            if k and csrc.has_words(k.split("\x04")[-1]):
                keys.setdefault(k, os.path.basename(f))
    return keys


def read_po(code):
    path, out = os.path.join(HERE, code + ".po"), collections.OrderedDict()
    if not os.path.exists(path):
        return out
    cur, field = {}, None
    with open(path, encoding="utf-8") as fh:
        for line in list(fh) + ["\n"]:
            line = line.strip()
            m = re.match(r'(msgctxt|msgid|msgstr)?\s*"(.*)"$', line)
            if m:
                field = m.group(1) or field
                cur[field] = cur.get(field, "") + unesc(m.group(2))
            elif not line and cur:
                k = cur.get("msgid", "")
                if k:
                    out[(cur["msgctxt"] + "\x04" if "msgctxt" in cur else "") + k] = cur.get("msgstr", "")
                cur = {}
    return out


def write_po(code, keys, tr):
    name = LANGS[code][1]
    with open(os.path.join(HERE, code + ".po"), "w", encoding="utf-8", newline="\n") as fh:
        fh.write('# NocSif: %s. Edited by hand or with i18n.py; docs/I18N.md says how.\nmsgid ""\nmsgstr ""\n"Language: %s\\n"\n'
                 '"Content-Type: text/plain; charset=UTF-8\\n"\n' % (name, code))
        at = None
        for k, f in keys.items():
            fh.write("\n")
            if f != at:
                fh.write("# ---- %s ----\n" % f)
                at = f
            if "\x04" in k:
                fh.write('msgctxt "%s"\n' % esc(k.split("\x04")[0]))
            fh.write('msgid "%s"\nmsgstr "%s"\n' % (esc(k.split("\x04")[-1]), esc(tr.get(k, ""))))


def fnv1a(s):
    h = 2166136261
    for b in s.encode("utf-8"):
        h = ((h ^ b) * 16777619) & 0xFFFFFFFF
    return h


def specs(s):
    """The arguments a format takes. %.0s takes a string and prints nothing: how a translation drops a plural "s"."""
    return [re.sub(r"[-+ #0-9.]", "", x) for x in SPEC.findall(s) if x != "%%"]


def glyphs():
    """The characters the text fonts have, from the generator's ranges."""
    sys.path.insert(0, os.path.join(SRC, "fonts"))
    import gen_fonts
    have = {10}
    # The text cuts carry ASCII + the label symbols (RANGES/MONO_EXTRA) plus the language letters
    # (LATIN_EXT on both faces, CYRILLIC directly on mono and via the mono fallback on the serif cuts).
    for r in gen_fonts.RANGES + gen_fonts.LATIN_EXT + gen_fonts.CYRILLIC + gen_fonts.MONO_EXTRA:
        a = r.split("-")
        have.update(range(int(a[0], 16), int(a[-1], 16) + 1))
    return have


def problems(code, keys, tr, have):
    bad = []
    for k in keys:
        en, t = k.split("\x04")[-1], tr.get(k, "")
        if not t:
            continue
        if specs(en) != specs(t):
            bad.append((k, "format arguments differ: %s / %s" % (" ".join(specs(en)), " ".join(specs(t)))))
        if (en[:1] == " ") != (t[:1] == " ") or (en[-1:] == " ") != (t[-1:] == " "):
            bad.append((k, "leading or trailing space differs"))
        if en.count("\n") != t.count("\n") and len(en) < 60:
            bad.append((k, "line breaks differ"))
        miss = sorted({c for c in t if ord(c) not in have and not 0xE000 <= ord(c) <= 0xF8FF and c not in en})
        if miss:
            bad.append((k, "not in the fonts: " + " ".join("%s U+%04X" % (c, ord(c)) for c in miss)))
    return bad


def cmd_update():
    keys = collect()
    for code in LANGS:
        old = read_po(code)
        write_po(code, keys, old)
        gone = [k for k in old if k not in keys and old[k]]
        print("%s: %d texts, %d to translate, %d no longer used" % (code, len(keys), sum(not old.get(k) for k in keys), len(gone)))


def cmd_check():
    import wrap
    ui, loose = {u.replace("\\", "/") for u in wrap.UI}, []

    def look(f, L):
        if f in ui and wrap.decide(L):
            loose.append("%s:%d  %s" % (os.path.basename(f), L.line, esc(L.text)[:70]))
    keys, have, err = collect(look), glyphs(), 0
    print("%d texts" % len(keys))
    if loose:
        print("\nNot marked for translation (%d). TR(...) them, or `python wrap.py --write`:" % len(loose))
        print("\n".join("  " + x for x in loose[:40]))
    for code in LANGS:
        tr = read_po(code)
        miss = [k for k in keys if not tr.get(k)]
        bad = problems(code, keys, tr, have)
        err += len(bad)
        print("\n%s: %d untranslated (shown in English), %d errors" % (code, len(miss), len(bad)))
        for k, why in bad[:40]:
            print("  %s\n    en  %s\n    %s  %s" % (why, esc(k)[:110], code, esc(tr[k])[:110]))
        for k in miss[:5] if len(miss) < len(keys) else []:
            print("  untranslated: %s  (%s)" % (esc(k)[:80], keys[k]))
    return 1 if err else 0


def cmd_todo(code):
    keys, tr = collect(), read_po(code)
    for n, k in enumerate(keys):
        if not tr.get(k):
            print("%d\t%s" % (n, esc(k).replace("\\x04", " | ")))


def cmd_fill(code, path):
    keys, tr = collect(), read_po(code)
    order = list(keys)
    with open(path, encoding="utf-8") as fh:
        for line in fh:
            m = re.match(r"(\d+)\t(.*?)\r?\n?$", line)
            if m and m.group(2) and int(m.group(1)) < len(order):
                tr[order[int(m.group(1))]] = unesc(m.group(2))
    write_po(code, keys, tr)
    print("%s: %d of %d translated" % (code, sum(bool(tr.get(k)) for k in keys), len(keys)))


def cmd_build(quiet=False):
    """Deterministic, and leaves the file alone when nothing changed (so the build does not recompile it)."""
    sig = hashlib.sha256(open(__file__, "rb").read())
    for code in LANGS:
        p = os.path.join(HERE, code + ".po")
        sig.update(open(p, "rb").read() if os.path.exists(p) else b"-")
    sig = sig.hexdigest()[:16]
    if os.path.exists(OUT):
        with open(OUT, encoding="utf-8") as fh:
            if sig in fh.readline():
                return
    tables = {c: {k: t for k, t in read_po(c).items() if t} for c in LANGS}
    keys = {}
    for t in tables.values():
        for k in t:
            h = fnv1a(k)
            if keys.setdefault(h, k) != k:
                raise SystemExit("i18n: two texts share a hash, change one of them:\n  %r\n  %r" % (k, keys[h]))
    order, size, body, packs, raw_max = [keys[h] for h in sorted(keys)], 0, [], [], 1
    for code, (own, eng, more) in LANGS.items():
        t = tables[code]
        if not t:
            continue
        # A translation whose arguments do not match would read the wrong memory: leave it English.
        raw = b"".join((t[k] if k in t and specs(k) == specs(t[k]) else "").encode("utf-8") + b"\0" for k in order)
        z = zlib.compress(raw, 9)
        raw_max, size = max(raw_max, len(raw)), size + len(z)
        rows = "\n".join("    " + ",".join("%d" % b for b in z[i:i + 32]) + "," for i in range(0, len(z), 32))
        body.append("static const uint8_t z_%s[%d] = {\n%s\n};\n" % (code, len(z), rows))
        packs.append('    { { "%s", "%s", "%s", "%s" }, z_%s, %d, %d },' % (code, own, eng, more, code, len(z), len(raw)))
        if not quiet:
            print("i18n: %s %d of %d texts, %d B packed, %d B unpacked" % (code, len(t), len(order), len(z), len(raw)))
    hs = sorted(keys) or [0]
    with open(OUT, "w", encoding="utf-8", newline="\n") as fh:
        fh.write("/* Generated by firmware/i18n/i18n.py from the .po files (%s). Do not edit, do not commit. */\n" % sig)
        fh.write('#include "i18n_data.h"\n\n')
        fh.write("const uint32_t nocsif_i18n_key_n = %d;\nconst uint32_t nocsif_i18n_raw_max = %d;\n" % (len(keys), raw_max))
        fh.write("const uint32_t nocsif_i18n_keys[] = {\n%s\n};\n" %
                 "\n".join("    " + ",".join("0x%08xu" % h for h in hs[i:i + 10]) + "," for i in range(0, len(hs), 10)))
        fh.write("\n".join(body))
        fh.write("\nconst uint32_t nocsif_i18n_pack_n = %d;\nconst nocsif_i18n_pack_t nocsif_i18n_packs[] = {\n%s\n};\n" %
                 (len(packs), "\n".join(packs) or "    { { 0 }, 0, 0, 0 },"))
    print("i18n: %d texts, %d languages, %d B of text in flash" % (len(keys), len(packs), size + 4 * len(keys)))


def main():
    a = sys.argv[1:] or ["check"]
    if hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(encoding="utf-8")
    if a[0] == "update":
        return cmd_update()
    if a[0] == "check":
        return cmd_check()
    if a[0] == "todo" and len(a) == 2:
        return cmd_todo(a[1])
    if a[0] == "fill" and len(a) == 3:
        return cmd_fill(a[1], a[2])
    if a[0] == "build":
        return cmd_build()
    print(__doc__)
    return 2


if __name__ == "__main__":
    sys.exit(main())
