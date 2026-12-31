#!/usr/bin/env python3
"""
Regenerates the committed fonts/*.c LVGL bitmap fonts from their OFL source faces.

Serif = Fraunces (OFL); mono = JetBrains Mono Regular (OFL). Fraunces is variable —
its default instance is Black/9pt, so the display cuts MUST be instanced (axes pinned)
before conversion. Everything is 4bpp, --no-compress (no LV_USE_FONT_COMPRESSED dep),
glyph range ASCII 0x20-0x7F plus the spec glyphs `deg 0xB0 / middot 0xB7 / en-dash 0x2013`
and the label glyphs `± µ — … −` (both faces) / `→ ◉ ⚠` (mono only) — see RANGES below.

This is the single reproducible source for the fonts/*.c committed next to it: it fetches
the OFL sources if absent (into a gitignored work dir), instances the serif cuts, runs
`npx lv_font_conv`, and normalizes the generated `#ifdef LV_LVGL_H_INCLUDE_SIMPLE` block
to a plain `#include "lvgl.h"` (matches ui.c; avoids the managed-component path guard).

    python gen_fonts.py            # regenerate every cut in FONTS
    python gen_fonts.py serif_23   # regenerate just the named cut(s)
"""
import os
import re
import subprocess
import sys
import urllib.request

HERE = os.path.dirname(os.path.abspath(__file__))
WORK = os.path.join(HERE, ".fontwork")          # gitignored download/instance cache

# OFL source faces to fetch (see LICENSES/). Fraunces roman and italic ship as
# separate variable files, so the italic cut is instanced from Fraunces-Italic
# rather than from an 'ital' axis on the roman VF (which has none).
SOURCES = {
    "Fraunces": ("https://github.com/google/fonts/raw/main/ofl/fraunces/"
                 "Fraunces%5BSOFT%2CWONK%2Copsz%2Cwght%5D.ttf"),
    "Fraunces-Italic": ("https://github.com/google/fonts/raw/main/ofl/fraunces/"
                        "Fraunces-Italic%5BSOFT%2CWONK%2Copsz%2Cwght%5D.ttf"),
    "JetBrainsMono": ("https://github.com/JetBrains/JetBrainsMono/raw/master/"
                      "fonts/ttf/JetBrainsMono-Regular.ttf"),
}

# Static Fraunces instances derived from the variable font (default instance is
# Black/9pt, so weight/optical-size axes must be pinned). opsz 72/144 are the two
# display optical sizes; the italic instances come from the separate italic VF.
INSTANCES = {
    "Fraunces-Disp72":  ("Fraunces",        {"opsz": 72,  "wght": 400, "SOFT": 0, "WONK": 0}),
    "Fraunces-Disp144": ("Fraunces",        {"opsz": 144, "wght": 400, "SOFT": 0, "WONK": 0}),
    "Fraunces-Ital40":  ("Fraunces-Italic", {"opsz": 40,  "wght": 400, "SOFT": 0, "WONK": 0}),
}

RANGES = ["0x20-0x7F", "0xB0", "0xB7", "0x2013",   # ASCII + deg + middot + en-dash
          # Non-ASCII glyphs the UI's label strings actually use (both faces have them). Before these
          # were added each one drew as a blank box on the watch. APPEND new codepoints at the end.
          "0xB1",     # ± plus-minus   (LoRa omit list "±25 kHz")
          "0xB5",     # µ micro sign   (Sub-GHz "TE (µs)")
          "0x2014",   # — em dash      ("ready — tap Sync now", help text)
          "0x2026",   # … ellipsis     ("Writing…", "waiting for GNSS time…")
          "0x2212"]   # − minus sign   (LoRa alert threshold "stored as −dBm")

# Languages (de es fr it nl pt): the Western-European accented letters, Spanish/French punctuation,
# typographic quotes and the Euro sign. Both faces carry these (Fraunces covers Latin-1 + Latin Extended-A).
# ×(0xD7) and ÷(0xF7) are deliberately skipped. See docs/I18N.md.
LATIN_EXT = ["0xA1",        # ¡ inverted exclamation (Spanish)
             "0xAB", "0xBB",# « » guillemets (French/Spanish/Portuguese quotes)
             "0xBF",        # ¿ inverted question (Spanish)
             "0xC0-0xD6",   # À..Ö  (accented capitals, up to Ö)
             "0xD8-0xF6",   # Ø..ö  (skips × 0xD7)
             "0xF8-0xFF",   # ø..ÿ  (skips ÷ 0xF7)
             "0x152", "0x153", "0x178",            # Œ œ Ÿ (French)
             "0x2018", "0x2019", "0x201C-0x201E",  # ‘ ’ “ ” „ curly quotes
             "0x20AC"]      # € euro
# Russian: the Cyrillic block the Russian texts use. Fraunces has no Cyrillic, so for the SERIF cuts these
# glyphs come from the mono face as a fallback (a mono-styled Cyrillic title is the accepted trade-off); the
# mono cuts carry them directly. Kept to the Russian letters to hold the flash cost down.
CYRILLIC = ["0x401",        # Ё
            "0x410-0x44F",  # А..я
            "0x451"]        # ё
# Label glyphs only the MONO face has (Fraunces has no arrows / geometric shapes / dingbats). They
# appear only in mono captions and status lines, never in a serif title, so serif cuts skip them.
MONO_EXTRA = ["0x2192",   # → arrow        ("track → microSD", portal "log → /sd/…")
              "0x25C9",   # ◉ fisheye      (CW / sweep "◉ EMITTING" banner)
              "0x26A0"]   # ⚠ warning sign (Wi-Fi twin, omit list, out-of-band notes)
MONO_FACE = "JetBrainsMono"

# Font cuts to generate: symbol -> (pixel size, source face/instance, [glyph range override])
FONTS = {
    # serif (Fraunces) cuts
    "nocsif_serif_30":  (30, "Fraunces-Disp144", ["0x41-0x5A", "0x20"]),  # caps-only boot wordmark
    "nocsif_serif_21":  (21, "Fraunces-Disp72"),
    "nocsif_serif_23":  (23, "Fraunces-Disp72"),
    "nocsif_serif_26":  (26, "Fraunces-Disp72"),
    "nocsif_serif_28":  (28, "Fraunces-Disp72"),
    "nocsif_serif_30f": (30, "Fraunces-Disp72"),   # full charset, unlike the caps-only serif_30
    "nocsif_serif_13i": (13, "Fraunces-Ital40"),
    "nocsif_serif_16i": (16, "Fraunces-Ital40"),
    "nocsif_serif_20i": (20, "Fraunces-Ital40"),
    # mono (JetBrains Mono) cuts
    "nocsif_mono_11":   (11, "JetBrainsMono"),
    "nocsif_mono_12":   (12, "JetBrainsMono"),
    "nocsif_mono_13":   (13, "JetBrainsMono"),
    "nocsif_mono_14":   (14, "JetBrainsMono"),
    "nocsif_mono_15":   (15, "JetBrainsMono"),
    "nocsif_mono_16":   (16, "JetBrainsMono"),
    "nocsif_mono_18":   (18, "JetBrainsMono"),
    "nocsif_mono_20":   (20, "JetBrainsMono"),
    "nocsif_mono_22":   (22, "JetBrainsMono"),
    # numeric-only mono cuts (0-9 and ':') for large clock displays
    "nocsif_num_64":    (64, "JetBrainsMono", ["0x30-0x3A"]),
    "nocsif_num_48":    (48, "JetBrainsMono", ["0x30-0x3A"]),
}


def ensure_sources():
    os.makedirs(WORK, exist_ok=True)
    for name, url in SOURCES.items():
        dst = os.path.join(WORK, name + ".ttf")
        if not os.path.exists(dst):
            print(f"fetch {name} <- {url}")
            urllib.request.urlretrieve(url, dst)


def ensure_instance(inst_name):
    """Instance a static serif cut from the variable Fraunces (idempotent)."""
    out = os.path.join(WORK, inst_name + ".ttf")
    if os.path.exists(out):
        return out
    src_face, axes = INSTANCES[inst_name][0], INSTANCES[inst_name][1]
    from fontTools.ttLib import TTFont
    from fontTools.varLib.instancer import instantiateVariableFont
    f = TTFont(os.path.join(WORK, src_face + ".ttf"))
    # Drop axes the source font doesn't have, so pinning a missing axis is a no-op.
    have = {ax.axisTag for ax in f["fvar"].axes}
    a = {k: v for k, v in axes.items() if k in have}
    instantiateVariableFont(f, a, inplace=True)
    f.save(out)
    print(f"instanced {inst_name} from {src_face} {a}")
    return out


def face_path(face):
    if face in INSTANCES:
        return ensure_instance(face)
    return os.path.join(WORK, face + ".ttf")


def normalize_include(path):
    """Replace the generated #ifdef LV_LVGL_H_INCLUDE_SIMPLE block with a plain include."""
    with open(path, "r", encoding="utf-8") as fh:
        txt = fh.read()
    txt = re.sub(
        r'#ifdef LV_LVGL_H_INCLUDE_SIMPLE\s*\n#include "lvgl.h"\s*\n'
        r'#else\s*\n#include "lvgl/lvgl.h"\s*\n#endif',
        '#include "lvgl.h"', txt, count=1)
    with open(path, "w", encoding="utf-8", newline="\n") as fh:
        fh.write(txt)


def build(sym):
    px, face = FONTS[sym][0], FONTS[sym][1]
    rel = lambda p: os.path.relpath(p, HERE).replace("\\", "/")   # paths from HERE: no checkout path in the header
    # Font groups: [(ttf_path, [ranges])]. lv_font_conv applies each -r to the --font that precedes it, so a
    # later font fills codepoints the ranges name. Serif cuts take their Cyrillic from the mono face (fallback).
    if len(FONTS[sym]) > 2:                      # explicit, restricted range (wordmark / numeric cut): as-is
        groups = [(face_path(face), FONTS[sym][2])]
    elif face == MONO_FACE:                      # mono: Latin + mono-only symbols + Cyrillic, all one face
        groups = [(face_path(face), RANGES + LATIN_EXT + MONO_EXTRA + CYRILLIC)]
    else:                                        # serif: Latin from Fraunces, Cyrillic from the mono face
        groups = [(face_path(face), RANGES + LATIN_EXT),
                  (face_path(MONO_FACE), CYRILLIC)]
    out = os.path.join(HERE, sym + ".c")
    cmd = ["npx", "-y", "lv_font_conv@1.5.3", "--size", str(px),
           "--bpp", "4", "--format", "lvgl", "--no-compress"]
    for src, ranges in groups:
        cmd += ["--font", rel(src)]
        for r in ranges:
            cmd += ["-r", r]
    cmd += ["--lv-font-name", sym, "-o", rel(out)]
    print("conv", sym, f"({px}px, {', '.join(os.path.basename(s) for s, _ in groups)})")
    subprocess.run(cmd, check=True, shell=(os.name == "nt"), cwd=HERE)
    normalize_include(out)


def main():
    ensure_sources()
    want = sys.argv[1:] or list(FONTS)
    want = [w if w.startswith("nocsif_") else "nocsif_" + w for w in want]
    for sym in want:
        if sym not in FONTS:
            print(f"skip unknown {sym}")
            continue
        build(sym)
    print("done:", ", ".join(want))


if __name__ == "__main__":
    main()
