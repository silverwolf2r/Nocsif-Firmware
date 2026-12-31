#!/usr/bin/env python3
"""Mark the UI's text for translation: "Saved" -> TR("Saved") where the text goes to the screen.

    python wrap.py            # list what would change
    python wrap.py --write    # change the sources

Safe to run again (after a merge, for instance): text that is already marked is left alone. Text in
static tables cannot call a function, so it gets TRN() (a marker only) and the code that shows it calls TR().
"""
import collections
import glob
import os
import re
import sys

from csrc import SRC, has_words, literals, string_macros

UI = [SRC + "/ui.c", SRC + "/ui_nav.c", SRC + "/ui_theme.c"] + sorted(glob.glob(SRC + "/apps/*.c"))

# Calls whose text is logic, a key, a path, a log line or a file: never shown.
DENY = re.compile(
    r"^(str(n?case)?n?cmp|strn?cmp|strstr|strchr|strcspn|strspn|memcmp|sscanf|sg_ci_has|ESP_\w+|printf|fprintf|fputs|fopen|mkdir|stat|"
    r"unlink|remove|rename|opendir|_Static_assert|nocsif_settings_\w+|alert_cfg_\w+|app_(drill|get|ensure|get_or_stub)|"
    r"nocsif_app_launch|COMP_SUB|peek_face_\w+|_FACE_\w+|onoff_tag|bg_alert_set|lv_textarea_set_accepted_chars|"
    r"lv_textarea_set_password_bullet|lv_roller_\w+|nocsif_ducky_\w+|nocsif_ndef_smart_poster|httpd_\w+|cJSON_\w+|xTask\w+|"
    r"lock_\w+|dial_\w+|ring_\w+|car_\w+|theme_i32\w*|wp_\w*key|nocsif_ltemode_app_paused|nocsif_trmode_app_paused|"
    r"has_ext|strcat|strlcat|memcpy|assert|abort|getenv|pool|TR|TRN|TRC)$")
# Text that is data even in a display call: paths, file formats, key=value, HTML, commands. A sentence that
# only mentions a path is text, so most of these apply to strings without a space.
DATA = re.compile(r"\r\n|<\w+[ >/]|^\{?\"|\{\"|^%s\{|Filetype:|^GUI |^DELAY |^(Version|Preset|Protocol|Frequency|Node|Mod|Frames): [%\w]*\n?$|"
                  r"^Mod: |^0123456789|^ABCDEFGH|^abcdefgh|^https?://%?s?$|^http://%s\.local$")
DATA_TOKEN = re.compile(r"^/|/%s|%s/|^\w+=|^\.\w|^[a-z0-9]+[._][a-z0-9_%][a-z0-9._%]*$|\w\.(wav|pcap|sub|txt|gpx|csv|bin|nfc|conf|json|html?)$|"
                        r"^[a-z]{1,3}_[a-z%]|^wp%|^memo-|^\w+_%|^https?://")
SKIP_FUNC = {"grab_build_ducky", "grab_b64", "keymap_click_cb", "wifi_apd_fill_net", "lte_route", "alert_open_entry",
             "usb_hid_badge_str", "ie_name", "ad_type_name", "nd_preview", "nd_pick_cb", "nt_svc_parse", "build_specimen_screen", "nocsif_pick_font",
             "lang_current_name"}  # returns the active language's own name (endonym) — its "English" fallback must not be translated
# Tables whose text is shown. rowspec_t, app_t and nocsif_app_desc_t need no mark: i18n.py reads them by type.
TABLES = [  # (part of the declaration, fields that hold shown text; None = all of them)
    ("n [ ALERT_KIND_N ]", None), ("k_ap_filter_labels", None), ("k_nt_portscan", (0,)), ("k_det_cam", (0, 1)), ("k_det_glass", (0, 1)),
    ("PM [ 4 ]", None), ("NFC_OP_META", None), ("k_nd_wifi_sec", None), ("k_nd_specs", None), ("k_lora_bands", (2,)),
    ("k [ NOCSIF_HOLD_N ]", None), ("k_cities", (0,)), ("k_rep_name", None), ("k_menu_cats", (1,)), ("k_spk_vol", (0,)),
    ("k_scr_timeout", (0,)), ("k_mic_sens", (0,)), ("s_planet_icons", (2,)), ("ev [ 4 ]", (1,)), ("k [ 8 ]", None),
    ("s_accent_names", None), ("s_ts_names", None), ("k_cm_bands", (0,)), ("k_bands", (3,)), ("unavail", None), ("hunt_profile_t p", None),
    ("k_lte [ ]", (1,)), ("k_nr [ ]", (1,)), ("k_find", (1,)), ("k_learn", (1,)), ("what [ ]", None), ("k_name [ 3 ]", None),
    ("k_instruments", (0,)),
]


def by_type(decl):
    return re.search(r"\b(rowspec_t|app_t|nocsif_app_desc_t)\b", decl) is not None


# English plural endings handed to a "%s": a translation drops the argument with %.0s instead.
SUFFIX = re.compile(r" ?(s|es|ies|y|is|s are)$")


def decide(L):
    if L.ctx == "init" and not L.wrapped and has_words(L.text) and not by_type(L.decl):
        for name, fields in TABLES:
            if name in L.decl:
                return "TRN" if fields is None or L.field in fields else ""
    if L.wrapped or not has_words(L.text) or DATA.search(L.text) or not L.infn:
        return ""
    if " " not in L.text.strip() and DATA_TOKEN.search(L.text):
        return ""
    if any(re.match(r"call:(ESP_\w+|TRN?|TRC|_Static_assert|" + "nocsif_settings_\w+)$", z) for z in L.stack):
        return ""
    if L.func in SKIP_FUNC or SUFFIX.match(L.text) or '":' in L.text:
        return ""
    if L.ctx.startswith("call:"):
        name = L.ctx[5:].split("#")[0]
        return "" if DENY.match(name) or name.isupper() and name not in ("SGI_HDR",) else "TR"
    if L.ctx == "return":
        return "TR"
    if L.ctx == "assign":
        return "" if re.search(r"\bstatic\b|\bTAG\b|\[\s*\w*\s*\]\s*=$|\b(id|key|dir|path|ext|mode_id)\s*=", L.decl) else "TR"
    return ""


def main():
    write = "--write" in sys.argv
    macros = string_macros()
    total = 0
    for f in UI:
        src, lits = literals(f, macros)
        edits, skipped = [], collections.OrderedDict()
        for L in lits:
            w = decide(L)
            if w:
                edits.append((L, w))
            elif not L.wrapped and has_words(L.text) and L.infn and L.ctx != "init":
                skipped.setdefault(L.ctx, []).append(L)
        total += len(edits)
        b = os.path.basename(f)
        print("%-16s wrap %d, leave %d" % (b, len(edits), sum(map(len, skipped.values()))))
        if "-v" in sys.argv:
            for c, v in skipped.items():
                print("   leave %-34s %s" % (c, " | ".join(x.text[:40].replace("\n", "\\n").replace("\r", "\\r") for x in v[:60])))
        if "-w" in sys.argv:
            g = collections.OrderedDict()
            for L, w in edits:
                g.setdefault(L.ctx, []).append(L)
            for c, v in g.items():
                print("   wrap  %-34s %s" % (c, " | ".join(x.text[:36].replace("\n", "\\n") for x in v[:int(os.environ.get("N", 4))])))
        if write and edits:
            for L, w in reversed(edits):
                src = src[:L.start] + w + "(" + src[L.start:L.end] + ")" + src[L.end:]
            with open(f, "w", encoding="utf-8", newline="") as fh:
                fh.write(src)
    print("total", total, "written" if write else "(dry run)")


if __name__ == "__main__":
    main()
