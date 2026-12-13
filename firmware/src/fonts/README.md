# Embedded UI fonts (M-UI-shell P1)

LVGL v9 bitmap fonts for the on-watch UI (design spec §3). Generated with `lv_font_conv` 1.5.3 at
**4 bpp**, `--no-compress` (so no dependency on `LV_USE_FONT_COMPRESSED`). Serif titles over mono data is
the identity — titles/captions must select the serif explicitly or LVGL falls back to Montserrat.

## Why these faces (license-driven substitution)
The design spec named **Recia / Boska** (Fontshare). Their Fontshare **Free Font EULA** forbids extracting
the font, restricts derivative works, and limits embedding to read-only PDFs — so rasterizing them into an
LVGL bitmap committed to this repo (slated to go public later) is **not permitted**. Georgia / Times /
Consolas (Windows) are proprietary too. We therefore ship **SIL OFL 1.1** faces, which explicitly permit
bitmap conversion, embedding, modification, and redistribution bundled with software:

| Role | Face | License | Source |
|---|---|---|---|
| Serif (titles/wordmark/captions) | **Fraunces** — old-style, high-contrast, editorial (antique character; opsz axis stays legible small) | OFL 1.1 | `github.com/google/fonts` `ofl/fraunces` |
| Mono (all data) | **JetBrains Mono** Regular | OFL 1.1 | `github.com/JetBrains/JetBrainsMono` v2.304 |

**Fraunces was chosen on-panel over Playfair Display** (the P1 A/B, both OFL) and the Playfair cut was dropped;
its `nocsif_serif_21_alt.c` and OFL text are removed. The reproduce step below still shows how to regenerate an
alternate for a future re-evaluation.

License texts are in `LICENSES/`. Fraunces & Playfair are variable; static cuts were instantiated with
`fonttools varLib.instancer` before conversion (their variable default is Black/9 pt, so axes **must** be
pinned). Panel is ~314 ppi, so display optical sizes anti-alias cleanly at 4 bpp even at 13 px.

## Generated fonts
| C symbol | px | Face / static instance | Glyph set |
|---|---|---|---|
| `nocsif_serif_30` | 30 | Fraunces opsz=144 wght=400 | A–Z + space (boot wordmark only) |
| `nocsif_serif_21/23/26/28/30f` | 21/23/26/28/30 | Fraunces opsz=72 wght=400 | text set (serif) |
| `nocsif_serif_13i/16i/20i` | 13/16/20 | Fraunces **Italic** opsz=40 wght=400 | text set (serif) |
| `nocsif_mono_11/12/13/14/15/16/18/20/22` | 11–22 | JetBrains Mono Regular | text set (mono) |
| `nocsif_num_48/64` | 48/64 | JetBrains Mono Regular | `0–9` and `:` only (hero clock) |

### Text glyph set
Every text cut has printable ASCII (`-r 0x20-0x7F`) plus the non-ASCII glyphs below. A label
character outside this set draws as a **blank box** on the watch: use one of these, an ASCII
stand-in (`...`, `-`), or an icon-font glyph (`NOCSIF_ICON_*`, `icons/`).

| Glyph | Codepoint | Serif | Mono | Typical use |
|---|---|---|---|---|
| `°` | U+00B0 | yes | yes | `NOCSIF_DEG`; temperatures, bearings |
| `·` | U+00B7 | yes | yes | `NOCSIF_DOT`; caption separators |
| `–` | U+2013 | yes | yes | `NOCSIF_NDASH`; ranges ("902–928 MHz") |
| `±` | U+00B1 | yes | yes | LoRa omit tolerance ("±25 kHz") |
| `µ` | U+00B5 | yes | yes | Sub-GHz "TE (µs)" |
| `—` | U+2014 | yes | yes | "ready — tap Sync now", help text |
| `…` | U+2026 | yes | yes | progress ("Writing…", "waiting for GNSS time…") |
| `−` | U+2212 | yes | yes | "stored as −dBm" |
| `→` | U+2192 | no | yes | captions ("track → microSD") |
| `◉` | U+25C9 | no | yes | CW / sweep "◉ EMITTING" banner |
| `⚠` | U+26A0 | no | yes | Wi-Fi twin, out-of-band warnings |

The mono-only three are missing from Fraunces, so they're only safe in mono labels (captions,
status lines). None is used in a serif title today. `lv_font_conv` refuses a single-codepoint
`-r` that the face lacks, so `gen_fonts.py` stops there instead of shipping a box.

Not in any text font: `●` (U+25CF; JetBrains Mono has it, but no label uses it), `☰` (U+2630;
only in a Wi-Fi web page, which the phone's browser renders) and `✦` (U+2726; the engraved star
is an image asset (P2), not a text glyph). The `num` cuts are digits and `:` only, so anything
else on a hero-number label (`-`, `—`, `%`) draws a box.

## Reproduce
`python gen_fonts.py` is the reproducible path: it fetches the OFL sources into the gitignored
`.fontwork/`, instances the serif cuts, and converts every cut with the ranges above (`RANGES` +
mono-only `MONO_EXTRA`; append new codepoints at the end). The current upstream sources (Fraunces
1.000, JetBrains Mono 2.305) reproduce the original ASCII glyph data byte-for-byte. The manual
steps it automates:
```bash
# 1. static serif cuts (variable default is Black/9pt — pin the axes)
python -c "from fontTools.ttLib import TTFont; from fontTools.varLib.instancer import instantiateVariableFont as I; \
  f=TTFont('Fraunces[SOFT,WONK,opsz,wght].ttf'); I(f,{'opsz':72,'wght':400,'SOFT':0,'WONK':0},inplace=True); f.save('Fraunces-Disp72.ttf')"
# 2. convert (repeat per size; --no-compress; symbols via codepoints — see "Text glyph set";
#    mono cuts add -r 0x2192 -r 0x25C9 -r 0x26A0)
npx lv_font_conv --font Fraunces-Disp72.ttf --size 21 --bpp 4 --format lvgl --no-compress \
  -r 0x20-0x7F -r 0xB0 -r 0xB7 -r 0x2013 -r 0xB1 -r 0xB5 -r 0x2014 -r 0x2026 -r 0x2212 \
  --lv-font-name nocsif_serif_21 -o nocsif_serif_21.c
```
The generated `#ifdef LV_LVGL_H_INCLUDE_SIMPLE …` include block is normalized to a plain `#include "lvgl.h"`
(matches `ui.c`; avoids the `lvgl/lvgl.h` path guard under the managed component).
