"""Small C reader for the translation tools: finds string literals together with where they are used.

Not a compiler. It knows comments, literals, brackets and preprocessor lines, which is enough to tell
`lv_label_set_text(l, "Saved")` (text for the screen) from `strcmp(id, "saved")` (logic).
"""
import bisect
import glob
import os
import re

HERE = os.path.dirname(os.path.abspath(__file__))
SRC = os.path.normpath(os.path.join(HERE, "..", "src"))

_TOK = re.compile(r'//[^\n]*|/\*.*?\*/|"(?:\\.|[^"\\\n])*"|\'(?:\\.|[^\'\\])*\'|[A-Za-z_]\w*|\d[\w.]*|\s+|->'
                  r'|[<>=!&|+\-*/^%]=|&&|\|\||.', re.S)
_IDENT = re.compile(r"[A-Za-z_]\w*$")
_ESC = {"n": "\n", "t": "\t", "r": "\r", "0": "\0", "a": "\a", "b": "\b", "f": "\f", "v": "\v"}
_PRI = {"PRIu32": "lu", "PRId32": "ld", "PRIx32": "lx", "PRIX32": "lX", "PRIu64": "llu", "PRId64": "lld"}


def unescape(body):
    """C literal body -> str (UTF-8 escapes such as \\xC2\\xB7 become the character)."""
    out, i, b = bytearray(), 0, body
    while i < len(b):
        c = b[i]
        if c != "\\":
            out += c.encode("utf-8")
            i += 1
            continue
        n = b[i + 1]
        if n == "x":
            m = re.match(r"[0-9A-Fa-f]+", b[i + 2:])
            out.append(int(m.group(0), 16) & 0xFF)
            i += 2 + len(m.group(0))
        elif n in "01234567":
            m = re.match(r"[0-7]{1,3}", b[i + 1:])
            out.append(int(m.group(0), 8) & 0xFF)
            i += 1 + len(m.group(0))
        else:
            out += _ESC.get(n, n).encode("utf-8")
            i += 2
    return out.decode("utf-8", "replace")


def string_macros():
    """#define NAME "text" from every header and source (NOCSIF_DOT, the icons, ...)."""
    m = dict(_PRI)
    for f in glob.glob(SRC + "/**/*.[ch]", recursive=True):
        if os.path.basename(f) == "i18n_data.c":
            continue
        with open(f, encoding="utf-8") as fh:
            for name, lit in re.findall(r'^[ \t]*#[ \t]*define[ \t]+([A-Z]\w+)[ \t]+((?:"(?:\\.|[^"\\\n])*"[ \t]*)+)', fh.read(), re.M):
                m.setdefault(name, "".join(unescape(x) for x in re.findall(r'"((?:\\.|[^"\\\n])*)"', lit)))
    return m


class Lit:
    """One literal (adjacent pieces and string macros joined)."""
    __slots__ = ("start", "end", "text", "ctx", "stack", "infn", "func", "decl", "field", "line", "wrapped")


def _blank(m):
    return re.sub(r"[^\n]", " ", m.group(0))


def tokens(src):
    # comments first (one can start on a preprocessor line and run on), then the preprocessor lines
    src = re.sub(r'"(?:\\.|[^"\\\n])*"|\'(?:\\.|[^\'\\\n])*\'|//[^\n]*|/\*.*?\*/',
                 lambda m: m.group(0) if m.group(0)[0] in "\"'" else _blank(m), src, flags=re.S)
    src = re.sub(r"^[ \t]*#[^\n]*(?:\\\r?\n[^\n]*)*", _blank, src, flags=re.M)
    return [(m.start(), m.group(0)) for m in _TOK.finditer(src) if not m.group(0).isspace()]


def literals(path, macros):
    with open(path, encoding="utf-8", newline="") as fh:
        src = fh.read()
    t = tokens(src)
    nl = [m.start() for m in re.finditer("\n", src)]
    st, out, i = [], [], 0          # st: [kind, comma count, token index]
    func = decl = ""
    while i < len(t):
        p, x = t[i]
        if x in "([{":
            prev = t[i - 1][1] if i else ""
            if x == "(":
                call = _IDENT.match(prev) and prev not in ("return", "if", "while", "for", "switch", "sizeof", "case")
                kind = ("call:" if call else "paren:") + prev
                if not st and call:
                    func = prev
            elif x == "[":
                kind = "idx"
            else:
                kind = "block"
                if prev == "=" or (prev in (",", "{") and st and st[-1][0] == "init"):
                    kind = "init"
                elif prev == ")":           # (type){...} literal, or a function / control body
                    j, d = i - 1, 0
                    while j >= 0:
                        d += (t[j][1] == ")") - (t[j][1] == "(")
                        if d == 0:
                            break
                        j -= 1
                    if j > 0 and t[j - 1][1] in ("=", "return", ",", "(", "&", "?", ":") or (st and st[-1][0] == "init"):
                        kind = "init"
                if kind == "init" and not (st and st[-1][0] == "init"):
                    j = i - 1
                    while j >= 0 and t[j][1] not in (";", "{", "}"):
                        j -= 1
                    decl = " ".join(y for _, y in t[j + 1:i])
            st.append([kind, 0, i])
            i += 1
            continue
        if x in ")]}":
            if st:
                st.pop()
            i += 1
            continue
        if x == "," and st:
            st[-1][1] += 1
        if x[0] == '"' or (x in macros and x not in _PRI):
            a, txt, lit = i, "", False
            while i < len(t) and (t[i][1][0] == '"' or t[i][1] in macros):
                y = t[i][1]
                lit = lit or y[0] == '"'
                txt += unescape(y[1:-1]) if y[0] == '"' else macros[y]
                i += 1
            if not lit:
                continue
            k = len(st) - 1
            while k >= 0 and st[k][0].startswith("paren:"):
                k -= 1
            c = st[k] if k >= 0 else ["top", 0, 0]
            L = Lit()
            L.wrapped = c[0][5:] if c[0] in ("call:TR", "call:TRN", "call:TRC") else ""
            L.field = c[1]
            L.ctx = c[0] + ("#%d" % c[1] if c[0].startswith("call") else "")
            if c[0] in ("block", "top"):
                j = a - 1
                while j >= 0 and t[j][1] not in (";", "{", "}"):
                    j -= 1
                stm = [y for _, y in t[j + 1:a]]
                while stm[:1] in (["case"], ["default"]) and ":" in stm:
                    stm = stm[stm.index(":") + 1:]
                L.ctx = "return" if "return" in stm else "case" if stm[:1] == ["case"] else "assign" if "=" in stm else "stmt"
                L.decl = " ".join(stm)
            else:
                L.decl = decl if c[0] == "init" else ""
            if c[0] == "init" and t[a - 1][1] == "=" and t[a - 3][1] == ".":
                L.field = "." + t[a - 2][1]
            L.start, L.end, L.text = p, t[i - 1][0] + len(t[i - 1][1]), txt
            L.stack = [z[0] for z in st]
            L.infn = any(z[0] == "block" for z in st)
            L.func = func if L.infn else ""
            L.line = bisect.bisect(nl, p) + 1
            out.append(L)
            continue
        i += 1
    return src, out


def has_words(s):
    """Letters left once format specifiers and icon glyphs are taken out?"""
    s = re.sub(r"%[-+ #0-9.*]*[hlzjt]*[a-zA-Z%]", "", s)
    return re.search(r"[A-Za-z]{2}", s) is not None
