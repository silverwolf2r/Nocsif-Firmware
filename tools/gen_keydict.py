#!/usr/bin/env python3
# Generate firmware/src/keydict_big_data.h from the Momentum dictionary assets.
#  - MIFARE Classic: 6-byte CRYPTO1 keys  -> KD_BIG[][6]
#  - Ultralight-C:   16-byte 2K-3DES keys -> KD_ULC[][16]
# Input lines are "one hex key per line", '#'-comments and blanks ignored.
import re, sys, os

SRC = os.path.join(os.path.dirname(__file__), "momentum")
OUT = sys.argv[1] if len(sys.argv) > 1 else os.path.join(os.path.dirname(__file__), "keydict_big_data.h")

def load(path, nbytes):
    keys = []
    seen = set()
    with open(path, "r", encoding="utf-8", errors="replace") as f:
        for raw in f:
            s = raw.strip()
            if not s or s.startswith("#"):
                continue
            if not re.fullmatch(r"[0-9A-Fa-f]{%d}" % (nbytes * 2), s):
                continue  # drop malformed / wrong-length lines
            u = s.upper()
            if u in seen:
                continue
            seen.add(u)
            keys.append(bytes.fromhex(u))
    return keys

classic = load(os.path.join(SRC, "mf_classic_dict.nfc"), 6)
ulc     = load(os.path.join(SRC, "mf_ultralight_c_dict.nfc"), 16)

def emit(keys, name, nbytes):
    lines = []
    lines.append("static const uint8_t %s[][%d] = {" % (name, nbytes))
    for k in keys:
        body = ",".join("0x%02X" % b for b in k)
        lines.append("    {%s}," % body)
    lines.append("};")
    lines.append("#define %s_N ((int)(sizeof %s / sizeof %s[0]))" % (name, name, name))
    return "\n".join(lines)

with open(OUT, "w", encoding="utf-8", newline="\n") as f:
    f.write("/*\n")
    f.write(" * keydict_big_data.h  --  GENERATED, do not hand-edit.\n")
    f.write(" *\n")
    f.write(" * Extended CRYPTO1 + Ultralight-C key dictionaries, lifted verbatim from the public\n")
    f.write(" * Momentum-Firmware assets (themselves sourced from the Proxmark3 Iceman default lists):\n")
    f.write(" *   Next-Flip/Momentum-Firmware applications/main/nfc/resources/nfc/assets/\n")
    f.write(" *     mf_classic_dict.nfc        (%d unique 6-byte CRYPTO1 keys)\n" % len(classic))
    f.write(" *     mf_ultralight_c_dict.nfc   (%d unique 16-byte 2K-3DES keys)\n" % len(ulc))
    f.write(" *\n")
    f.write(" * const => lives in flash/.rodata (no .bss/.data, so NO cost against the contiguous\n")
    f.write(" * internal-DMA pool). Regenerate with tools/gen_keydict.py.\n")
    f.write(" */\n")
    f.write("#pragma once\n#include <stdint.h>\n\n")
    f.write("/* ---- MIFARE Classic extended tier (the big dictionary) ---- */\n")
    f.write(emit(classic, "KD_BIG", 6))
    f.write("\n\n")
    f.write("/* ---- Ultralight-C 2K-3DES key dictionary (16-byte keys, NOT 4-byte UL-EV1 PWDs) ---- */\n")
    f.write(emit(ulc, "KD_ULC", 16))
    f.write("\n")

print("classic:", len(classic), "ulc:", len(ulc))
print("wrote", OUT, os.path.getsize(OUT), "bytes")
