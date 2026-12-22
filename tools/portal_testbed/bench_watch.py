#!/usr/bin/env python3
"""
NocSif on-watch bench: Wi-Fi sign-in pages (captive portals), run end to end on the real watch.

    python tools/portal_testbed/bench_watch.py plan [--bench home|venue|phone]   # what a run does; touches nothing
    python tools/portal_testbed/bench_watch.py selftest                         # this script's own parts, no watch
    python tools/portal_testbed/bench_watch.py run --bench home  --port COM15
    python tools/portal_testbed/bench_watch.py run --bench venue --port COM15 --use-adapter [--real-probe]
    python tools/portal_testbed/bench_watch.py run --bench phone --port COM15 --use-adapter [--watch-ap NAME] [--switch-tr]

Benches
  home   The watch stays on the home Wi-Fi. The test portal runs on this PC's Ethernet address and the watch's
         internet check is pointed at it (bench-only override, RAM, cleared on reboot). Every scenario except
         router_root (that one needs the portal to BE the router). No Wi-Fi adapter needed.
  venue  The PC's Wi-Fi adapter hosts the Windows Mobile Hotspot and the test portal answers on it (192.168.137.1):
         the watch joins a real sign-in network. All scenarios. --real-probe skips the override; it needs a hosts
         entry "192.168.137.1 connectivitycheck.gstatic.com" on this PC, added by the owner.
  phone  Travel Router. The watch's uplink is the home Wi-Fi, held behind the test portal (override), with Portal to
         phone on. The PC's Wi-Fi adapter joins the WATCH's hotspot and plays the phone: DNS gate, the venue page
         through the relay, a hop to a real HTTPS page (example.com) through the relay, the sign-in, then the online
         flip, the DNS cache flush and real internet through the watch.

Safety
  - Never flashes, never types a Wi-Fi password: for venue the watch must already know the PC hotspot; for phone this
    PC must already have a saved Windows profile for the watch's hotspot (--watch-ap, default = its SSID).
  - Touches the PC's Wi-Fi adapter / hotspot only with --use-adapter, and puts the hotspot back as it found it. For
    phone it refuses to stay joined if Windows would route this PC's own traffic through the watch.
  - Puts back everything it changes on the watch (auto-accept, check switch, per-network switch, check override,
    re-check period, Portal to phone; Travel Router mode with --switch-tr, which restarts the watch twice).
  - One serial connection for the whole run (re-opening the S3 USB port can reset the watch), lines deasserted.
  - Nothing typed into a sign-in page may show up in the watch's log: every fill scenario checks the live log.

Output: report.md, results.json, screenshots (PNG) and the portal's request log, in --out
(default: %TEMP%/nocsif_bench/<bench>-<time>). Exit code 0 = every check passed.
"""
import argparse
import datetime
import json
import os
import random
import re
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
import urllib.parse
import urllib.request
import zlib

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, "..", ".."))
CTL_PORT = 8099
HOTSPOT_IP = "192.168.137.1"
DEFAULT_PROBE = "http://connectivitycheck.gstatic.com/generate_204"

STATES = ["NONE", "CHECKING", "ONLINE", "SIGNIN", "SIGNING", "SIGNED", "NEEDS_INPUT", "FAILED", "OFFLINE"]
SETTLED = {"ONLINE", "SIGNIN", "SIGNED", "NEEDS_INPUT", "FAILED", "OFFLINE"}
EVT_ACCEPTED, EVT_NEEDED = 1, 2


# ============================ scenarios (mirror tools/portal_testbed/host/signin_host.c) ==============
def S(name, first, final=None, auto=True, first_detail=None, wrong=None, right=None, final_detail=None,
      secrets=(), venue_only=False):
    return {"name": name, "first": first, "final": final or first, "auto": auto, "first_detail": first_detail,
            "wrong": wrong, "right": right, "final_detail": final_detail, "secrets": secrets,
            "venue_only": venue_only}


SCENARIOS = [
    S("click_through", "SIGNED", first_detail="automatically"),
    S("checkbox_terms", "SIGNED"),
    S("meta_refresh", "SIGNED"),
    S("js_redirect", "SIGNED"),
    S("multi_form", "SIGNED"),
    S("two_step", "SIGNED"),
    S("cookie_session", "SIGNED"),
    S("radio_select", "SIGNED"),
    S("router_root", "SIGNED", venue_only=True),
    S("click_through", "SIGNIN", final="SIGNED", auto=False, first_detail="tap Accept terms"),
    S("js_only", "FAILED", first_detail="full browser"),
    S("captcha", "FAILED", first_detail="robot check"),
    S("social_login", "FAILED", first_detail="social account"),
    S("room_lastname", "NEEDS_INPUT", final="SIGNED", first_detail="Room number",
      wrong={"room_no": "999", "guest_last": "Nobody"}, right={"room_no": "101", "guest_last": "Tester"},
      final_detail="signed in", secrets=("Nobody", "Tester")),
    S("email_gate", "NEEDS_INPUT", final="SIGNED", first_detail="email",
      right={"email": "bench.owner@example.com"}, secrets=("bench.owner",)),
    S("voucher", "NEEDS_INPUT", final="SIGNED", first_detail="Access code",
      wrong={"code": "WRONG42"}, right={"code": "BENCH123"}, secrets=("WRONG42", "BENCH123")),
    S("plan_email", "NEEDS_INPUT", final="SIGNED", first_detail="Email address",
      right={"email": "air.bench@example.org", "plan": "day", "stay": "3"}, secrets=("air.bench",)),
    S("terms_then_code", "NEEDS_INPUT", final="SIGNED", first_detail="Receipt code",
      wrong={"rcode": "NOPE77"}, right={"rcode": "BENCH123"}, secrets=("NOPE77", "BENCH123")),
    S("voucher_get", "NEEDS_INPUT", final="SIGNED", first_detail="Wi-Fi code",
      wrong={"code": "BADGET9"}, right={"code": "BENCH123"}, secrets=("BADGET9", "BENCH123")),
    S("member_login", "NEEDS_INPUT", final="SIGNED", first_detail="PIN",
      wrong={"member": "4242", "pin": "1111"}, right={"member": "4242", "pin": "2468"},
      secrets=("1111", "2468", "4242")),
]


# ============================ small helpers ==========================================================
def say(*a):
    print(*a, flush=True)


def write_png(path, w, h, raw):
    """RGB565-LE frame -> PNG, standard library only."""
    need = w * h * 2
    if len(raw) < need:
        raw = bytes(raw) + bytes(need - len(raw))
    rows = bytearray()
    for y in range(h):
        rows.append(0)
        base = y * w * 2
        for x in range(w):
            v = raw[base + 2 * x] | (raw[base + 2 * x + 1] << 8)
            rows += bytes((((v >> 11) & 31) * 255 // 31, ((v >> 5) & 63) * 255 // 63, (v & 31) * 255 // 31))

    def chunk(t, d):
        return struct.pack(">I", len(d)) + t + d + struct.pack(">I", zlib.crc32(t + d) & 0xFFFFFFFF)

    with open(path, "wb") as f:
        f.write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)) +
                chunk(b"IDAT", zlib.compress(bytes(rows), 6)) + chunk(b"IEND", b""))


def dechunk(b):
    out, i = bytearray(), 0
    while True:
        j = b.find(b"\r\n", i)
        if j < 0:
            break
        try:
            n = int(b[i:j].split(b";")[0].strip() or b"0", 16)
        except ValueError:
            break
        i = j + 2
        if n == 0:
            break
        out += b[i:i + n]
        i += n + 2
    return bytes(out)


def secret_in(lines, secret):
    """A typed value showing up as a whole token in any log line (digits inside a bigger number don't count)."""
    pat = re.compile(r"(?<![0-9A-Za-z])" + re.escape(secret) + r"(?![0-9A-Za-z])")
    return [ln for ln in lines if pat.search(ln)]


def ps(cmd, timeout=60):
    r = subprocess.run(["powershell", "-NoProfile", "-Command", cmd], capture_output=True, text=True,
                       timeout=timeout)
    return r.stdout.strip()


def ipv4_of(alias):
    return ps("(Get-NetIPAddress -InterfaceAlias '%s' -AddressFamily IPv4 -ErrorAction SilentlyContinue | "
              "Where-Object { $_.IPAddress -notlike '169.254.*' } | Select-Object -First 1).IPAddress" % alias)


def default_route_metrics():
    """{interface alias: effective metric} for IPv4 default routes (lower wins)."""
    out = ps("Get-NetRoute -DestinationPrefix 0.0.0.0/0 -AddressFamily IPv4 -ErrorAction SilentlyContinue | "
             "ForEach-Object { '{0}|{1}' -f $_.InterfaceAlias, ($_.RouteMetric + (Get-NetIPInterface "
             "-InterfaceIndex $_.ifIndex -AddressFamily IPv4).InterfaceMetric) }")
    m = {}
    for ln in out.splitlines():
        a, _, v = ln.partition("|")
        if v.strip().isdigit():
            m[a.strip()] = min(int(v), m.get(a.strip(), 1 << 30))
    return m


def hotspot(action):
    """Windows Mobile Hotspot: on | off | status -> {'state': 'On'|'Off', 'ssid': ..., 'clients': ...}."""
    out = subprocess.run(["powershell", "-NoProfile", "-ExecutionPolicy", "Bypass", "-File",
                          os.path.join(HERE, "hotspot.ps1"), action], capture_output=True, text=True,
                         timeout=90).stdout
    info = {"raw": out.strip()}
    m = re.search(r"state=(\S+) ssid=(.*?) clients=(\S+)", out)
    if m:
        info.update(state=m.group(1), ssid=m.group(2), clients=m.group(3))
    return info


# ============================ the "phone" (Travel Router bench) ======================================
def dns_query(name, server, src=None, port=53, timeout=4.0):
    """One A query -> list of IPv4 strings (UDP, from src if given)."""
    qid = random.randint(0, 0xFFFF)
    q = struct.pack(">HHHHHH", qid, 0x0100, 1, 0, 0, 0)
    q += b"".join(bytes([len(p)]) + p.encode() for p in name.strip(".").split(".")) + b"\0" + struct.pack(">HH", 1, 1)
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.settimeout(timeout)
    try:
        if src:
            s.bind((src, 0))
        s.sendto(q, (server, port))
        data, _ = s.recvfrom(2048)
    finally:
        s.close()
    if len(data) < 12 or struct.unpack(">H", data[:2])[0] != qid:
        return []
    qd, an = struct.unpack(">HH", data[4:8])

    def skip_name(off):
        while off < len(data):
            n = data[off]
            if n == 0:
                return off + 1
            if n & 0xC0 == 0xC0:
                return off + 2
            off += 1 + n
        return off

    off = 12
    for _ in range(qd):
        off = skip_name(off) + 4
    ips = []
    for _ in range(an):
        off = skip_name(off)
        if off + 10 > len(data):
            break
        typ, _cls, _ttl, rdlen = struct.unpack(">HHIH", data[off:off + 10])
        off += 10
        if typ == 1 and rdlen == 4:
            ips.append(socket.inet_ntoa(data[off:off + 4]))
        off += rdlen
    return ips


def answer_complete(buf, method="GET"):
    """True once an HTTP answer in `buf` is whole (Content-Length, chunked end, or a body-less status). The watch's
    web server keeps connections open (HTTP/1.1), so waiting for it to close would stall every request."""
    he = buf.find(b"\r\n\r\n")
    if he < 0:
        return False
    head = bytes(buf[:he]).decode("latin-1").lower()
    body = bytes(buf[he + 4:])
    m = re.search(r"\ncontent-length:\s*(\d+)", head)
    if m:
        return len(body) >= int(m.group(1))
    if re.search(r"\ntransfer-encoding:\s*chunked", head):
        return body.startswith(b"0\r\n\r\n") or b"\r\n0\r\n\r\n" in body
    return method == "HEAD" or bool(re.match(r"http/1\.\d (1\d\d|204|304)\b", head))


class Resp:
    def __init__(self, status, headers, body, url):
        self.status, self.headers, self.body, self.url = status, headers, body, url

    def hdr(self, k):
        for hk, hv in self.headers:
            if hk.lower() == k.lower():
                return hv
        return None

    def text(self):
        return self.body.decode("utf-8", "replace")


class Phone:
    """A minimal browser on a chosen source address: cookies per host, redirects, chunked bodies."""

    def __init__(self, src=None, via=None):
        self.src, self.via, self.jar = src, via, {}

    def request(self, method, url, body=None, connect_ip=None, extra=None, timeout=20.0):
        u = urllib.parse.urlsplit(url)
        host, port = u.hostname, u.port or 80
        path = (u.path or "/") + ("?" + u.query if u.query else "")
        s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        s.settimeout(timeout)
        try:
            if self.src:
                s.bind((self.src, 0))
            s.connect((connect_ip or self.via or host, port))
            h = ["%s %s HTTP/1.1" % (method, path), "Host: %s" % (u.netloc), "User-Agent: NocSifBenchPhone/1.0",
                 "Accept: text/html,*/*", "Connection: close"]
            jar = self.jar.get(host.lower(), {})
            if jar:
                h.append("Cookie: " + "; ".join("%s=%s" % kv for kv in jar.items()))
            for k, v in (extra or {}).items():
                h.append("%s: %s" % (k, v))
            data = body.encode() if isinstance(body, str) else body
            if data is not None:
                h.append("Content-Type: application/x-www-form-urlencoded")
                h.append("Content-Length: %d" % len(data))
            s.sendall(("\r\n".join(h) + "\r\n\r\n").encode() + (data or b""))
            buf = bytearray()
            while not answer_complete(buf, method):
                try:
                    c = s.recv(65536)
                except socket.timeout:
                    if buf:
                        break
                    raise
                except ConnectionResetError:
                    if buf:                     # the answer came, then the link went: judge what arrived
                        break
                    raise
                if not c:
                    break
                buf += c
        finally:
            s.close()
        head, _, rest = bytes(buf).partition(b"\r\n\r\n")
        lines = head.decode("latin-1").split("\r\n")
        try:
            status = int(lines[0].split()[1])
        except (IndexError, ValueError):
            status = 0
        headers = []
        for ln in lines[1:]:
            k, _, v = ln.partition(":")
            headers.append((k.strip(), v.strip()))
        r = Resp(status, headers, rest, url)
        if (r.hdr("Transfer-Encoding") or "").lower() == "chunked":
            r.body = dechunk(rest)
        elif r.hdr("Content-Length") and r.hdr("Content-Length").isdigit():
            r.body = rest[:int(r.hdr("Content-Length"))]
        for k, v in headers:
            if k.lower() == "set-cookie":
                nv = v.split(";", 1)[0]
                n, _, val = nv.partition("=")
                self.jar.setdefault(host.lower(), {})[n.strip()] = val.strip()
        return r

    def follow(self, method, url, body=None, connect_ip=None, extra=None, max_hops=6):
        """Follow http:// redirects; stops at anything else (an https:// Location is returned as is)."""
        hops = []
        for _ in range(max_hops):
            r = self.request(method, url, body, connect_ip, extra)
            hops.append("%s %s -> %d" % (method, url, r.status))
            loc = r.hdr("Location")
            if r.status in (301, 302, 303, 307, 308) and loc:
                nxt = urllib.parse.urljoin(url, loc)
                if not nxt.lower().startswith("http://"):
                    r.hops = hops
                    return r
                if r.status in (301, 302, 303):
                    method, body = "GET", None
                url = nxt
                continue
            r.hops = hops
            return r
        r.hops = hops
        return r


# ============================ the test portal ========================================================
class Portal:
    def __init__(self, bind, port=80, ctl_port=CTL_PORT):
        self.ctl_port = ctl_port
        self.addr = "%s:%d" % (bind, port) if port != 80 else bind
        self.proc = subprocess.Popen([sys.executable, os.path.join(HERE, "portal_testbed.py"), "--bind", bind,
                                      "--port", str(port), "--ctl-port", str(ctl_port)],
                                     stdout=subprocess.DEVNULL, stderr=subprocess.STDOUT)
        for _ in range(60):
            try:
                self.ctl("/status")
                return
            except OSError:
                if self.proc.poll() is not None:
                    break
                time.sleep(0.2)
        self.stop()
        raise RuntimeError("the test portal didn't start on %s (port in use, or the address isn't up)" % self.addr)

    def ctl(self, path):
        with urllib.request.urlopen("http://127.0.0.1:%d%s" % (self.ctl_port, path), timeout=3) as r:
            return json.loads(r.read())

    def scenario(self, name):
        r = self.ctl("/scenario?name=" + name)
        if r.get("scenario") != name:
            raise RuntimeError("the test portal has no scenario %r" % name)
        self.ctl("/clearlog")

    def revoke(self):
        self.ctl("/revoke")

    def log(self):
        return self.ctl("/log?n=200")

    def stop(self):
        if self.proc and self.proc.poll() is None:
            self.proc.terminate()
            try:
                self.proc.wait(5)
            except subprocess.TimeoutExpired:
                self.proc.kill()


# ============================ the watch ==============================================================
class Watch:
    """One persistent bridge connection (tools/nocsif_bridge/nbridge.py) + a capture of the live log."""

    def __init__(self, port):
        sys.path.insert(0, os.path.join(ROOT, "tools", "nocsif_bridge"))
        import nbridge  # noqa: E402  (pyserial)
        self.nb, self.port = nbridge, port
        self.lines, self.base = [], 0
        self.br = nbridge.Bridge(port, log_cb=self._log)

    def _log(self, line):
        if isinstance(line, (bytes, bytearray)):
            line = line.decode("utf-8", "replace")
        self.lines.append(line.rstrip())
        if len(self.lines) > 20000:
            drop = len(self.lines) - 15000
            del self.lines[:drop]
            self.base += drop

    def mark(self):
        return self.base + len(self.lines)

    def lines_since(self, m):
        return self.lines[max(0, m - self.base):]

    def cmd(self, c, timeout=12.0, **kw):
        final, _, entries, _ = self.br.request(c, timeout=timeout, **kw)
        out = dict(final)
        if entries:
            out["entries"] = entries
        return out

    def wifi(self, a, **kw):
        return self.cmd("wifi", a=a, **kw)

    def status(self):
        return self.wifi("signin_status")

    def shot(self, path):
        try:
            self.cmd("ctl", a="wake")
            w, h, raw = self.br.screenshot()
            write_png(path, w, h, raw)
            return path
        except Exception as e:  # noqa: BLE001
            say("   (screenshot failed: %s)" % e)
            return None

    def launch(self, app):
        self.cmd("ctl", a="wake")
        self.cmd("ctl", a="launch", app=app)
        time.sleep(2.0)

    def reopen(self, settle=20.0, timeout=90.0):
        """After a deliberate restart (Travel Router on/off): the USB port re-enumerates."""
        try:
            self.br.close()
        except Exception:  # noqa: BLE001
            pass
        time.sleep(settle)
        end = time.time() + timeout
        while time.time() < end:
            try:
                self.br = self.nb.Bridge(self.port, log_cb=self._log)
                self.br.ping()
                return True
            except Exception:  # noqa: BLE001
                time.sleep(3.0)
        return False

    def close(self):
        try:
            self.br.close()
        except Exception:  # noqa: BLE001
            pass


def state_of(r):
    i = r.get("state", 0)
    return STATES[i] if isinstance(i, int) and 0 <= i < len(STATES) else "?"


def wait_settled(w, since_gen, timeout=60.0, need_cycle=False, poll=1.0):
    """Poll the sign-in state until it settles after `since_gen`: a settled state seen twice in a row, the gen moved
    on, and (need_cycle, after a re-join) a fresh check was seen first."""
    t0 = time.time()
    cycled, last, same, r = not need_cycle, None, 0, {}
    while time.time() - t0 < timeout:
        try:
            r = w.status()
        except Exception as e:  # noqa: BLE001  (the link to the watch hiccups during a re-join: keep polling)
            say("   (status: %s)" % e)
            time.sleep(poll)
            continue
        st = state_of(r)
        if st in ("NONE", "CHECKING", "SIGNING"):
            cycled = True
        if st != last:
            say("   %5.1fs %-11s %s" % (time.time() - t0, st, r.get("detail", "")))
            last, same = st, 0
        else:
            same += 1
        if st in SETTLED and r.get("gen") != since_gen and cycled and same >= 1:
            return st, r
        time.sleep(poll)
    return "TIMEOUT", r


# ============================ one run ================================================================
class Run:
    def __init__(self, args, w, portal, out):
        self.args, self.w, self.portal, self.out = args, w, portal, out
        self.results, self.notes = [], []
        self.cur = None
        os.makedirs(os.path.join(out, "shots"), exist_ok=True)
        os.makedirs(os.path.join(out, "portal"), exist_ok=True)

    # ---- bookkeeping -------------------------------------------------------------------------------
    def begin(self, name):
        self.cur = {"name": name, "ok": True, "checks": [], "shots": [], "t0": time.time()}
        self.results.append(self.cur)
        say("\n== %s" % name)

    def check(self, cond, what):
        self.cur["checks"].append([bool(cond), what])
        if not cond:
            self.cur["ok"] = False
        say("   %s %s" % ("ok  " if cond else "FAIL", what))
        return bool(cond)

    def shot(self, tag):
        if self.args.no_shots:
            return
        n = len([r for r in self.results for _ in r["shots"]]) + 1
        p = os.path.join(self.out, "shots", "%02d_%s_%s.png" % (n, re.sub(r"\W+", "_", self.cur["name"]), tag))
        if self.w.shot(p):
            self.cur["shots"].append(os.path.relpath(p, self.out))

    def save_portal_log(self):
        try:
            log = self.portal.log()
        except OSError:
            return []
        p = os.path.join(self.out, "portal", re.sub(r"\W+", "_", self.cur["name"]) + ".json")
        with open(p, "w") as f:
            json.dump(log, f, indent=1)
        return log

    # ---- the sign-in scenarios (home / venue) -------------------------------------------------------
    def scenario(self, sc, expect_ssid=None):
        w = self.w
        self.begin(sc["name"] + ("" if sc["auto"] else " (auto-accept off)"))
        self.portal.scenario(sc["name"])
        w.wifi("signin_auto", on=1 if sc["auto"] else 0)
        r0 = w.status()
        m = w.mark()
        w.wifi("rejoin")
        st, r = wait_settled(w, r0.get("gen"), timeout=self.args.join_timeout, need_cycle=True)
        if expect_ssid:
            self.check(r.get("ssid") == expect_ssid, "on %r (got %r)" % (expect_ssid, r.get("ssid")))
        self.check(st == sc["first"], "on join: %s (want %s) - %s" % (st, sc["first"], r.get("detail", "")))
        if sc["first_detail"]:
            self.check(sc["first_detail"] in r.get("detail", "") or sc["first_detail"] in r.get("needs", ""),
                       "says %r (detail %r, needs %r)" % (sc["first_detail"], r.get("detail"), r.get("needs")))
        self.check(bool(r.get("can_fill")) == (sc["first"] == "NEEDS_INPUT"), "Fill in offered only when asking")
        want_evt = EVT_ACCEPTED if (sc["first"] == "SIGNED") else EVT_NEEDED
        self.check(r.get("evt_gen") != r0.get("evt_gen") and r.get("evt") == want_evt,
                   "alert posted (%s)" % ("accepted terms" if want_evt == EVT_ACCEPTED else "sign-in needed"))
        w.launch("wifi.signin")
        self.shot("join")

        if sc["wrong"] or sc["right"]:
            try:
                f = w.wifi("signin_form")
                fields = f.get("entries", [])
            except Exception as e:  # noqa: BLE001
                fields = []
                self.check(False, "form readable over the bridge (%s)" % e)
            self.cur["form"] = [{k: x.get(k) for k in ("kind", "name", "label", "req")} for x in fields]
            names = {x.get("name") for x in fields}
            self.check(bool(fields), "form published (%d fields: %s)" % (len(fields), ", ".join(sorted(n for n in names if n))))
            for k in (sc["right"] or {}):
                self.check(k in names, "the form has %r" % k)
            if sc["wrong"]:
                st, r = self.fill(sc["wrong"])
                self.check(st == "NEEDS_INPUT", "a refused fill asks again (%s)" % st)
                self.check("didn't accept" in r.get("detail", ""), "says the details weren't accepted (%r)" % r.get("detail"))
            if sc["right"]:
                st, r = self.fill(sc["right"])
        if not sc["auto"]:
            self.check(bool(r.get("can_accept")), "Accept terms offered")
            g = w.status().get("gen")
            w.wifi("signin", accept=1)
            st, r = wait_settled(w, g, timeout=40)
        self.check(st == sc["final"], "final: %s (want %s) - %s" % (st, sc["final"], r.get("detail", "")))
        if sc["final_detail"]:
            self.check(sc["final_detail"] in r.get("detail", ""), "final says %r (%r)" % (sc["final_detail"], r.get("detail")))
        if st != "NEEDS_INPUT":
            self.check(not r.get("can_fill") and not r.get("form"), "no form left once done")
        lines = w.lines_since(m)
        for s in sc["secrets"]:
            hits = secret_in(lines, s)
            self.check(not hits, "typed %r never logged%s" % (s, (": " + hits[0][:120]) if hits else ""))
        log = self.save_portal_log()
        results = [e.get("result", "") for e in log]
        if sc["final"] == "SIGNED":
            self.check(any(x.startswith("GRANTED") for x in results), "the portal granted the watch")
        if sc["wrong"]:
            self.check(any(x.startswith("REFUSED") for x in results), "the portal refused the wrong details")
        if sc["first"] == "NEEDS_INPUT" and not sc["right"]:
            self.check(not any(e.get("method") == "POST" for e in log), "nothing sent without the owner")
        self.shot("final")

    def fill(self, vals):
        g = self.w.status().get("gen")
        try:
            self.w.wifi("signin_fill", vals=vals)
        except Exception as e:  # noqa: BLE001
            self.check(False, "fill handed over (%s)" % e)
            return "ERROR", {}
        return wait_settled(self.w, g, timeout=45)

    def expiry(self, expect_ssid=None):
        w = self.w
        self.begin("expiry (session ends, the watch signs in again)")
        self.portal.scenario("expiry")
        w.wifi("signin_auto", on=1)
        g = w.status().get("gen")
        w.wifi("rejoin")
        st, _ = wait_settled(w, g, timeout=self.args.join_timeout, need_cycle=True)
        self.check(st == "SIGNED", "signed in first (%s)" % st)
        self.portal.revoke()
        # bench knob (RAM): a 20 s re-check period. It applies to the next timer the watch sets, so set it
        # before "Check again", whose result arms the re-check below.
        w.wifi("signin_probe", recheck=20)
        g = w.status().get("gen")
        w.wifi("signin", accept=1)                    # "Check again"
        st, _ = wait_settled(w, g, timeout=40)
        self.check(st == "SIGNED", "Check again signs in again (%s)" % st)
        # the periodic re-check, sped up: revoke and wait without a nudge
        n0 = sum(1 for e in self.portal.log() if e.get("result", "").startswith("GRANTED"))
        self.portal.revoke()
        end, ok = time.time() + 75, False
        while time.time() < end and not ok:
            time.sleep(3)
            ok = sum(1 for e in self.portal.log() if e.get("result", "").startswith("GRANTED")) > n0
        w.wifi("signin_probe", recheck=0)
        self.check(ok, "the periodic re-check signed in again by itself")
        self.save_portal_log()

    def per_network(self, ssid):
        w = self.w
        self.begin("per-network: auto-accept off here")
        self.portal.scenario("click_through")
        w.wifi("signin_auto", on=1)
        w.wifi("signin_net", ssid=ssid, on=0)
        try:
            g = w.status().get("gen")
            w.wifi("rejoin")
            st, r = wait_settled(w, g, timeout=self.args.join_timeout, need_cycle=True)
            self.check(st == "SIGNIN", "left for the owner on this network (%s - %s)" % (st, r.get("detail")))
            self.check(not r.get("net_auto"), "the status shows auto-accept off here")
            self.check(not any(e.get("method") == "POST" for e in self.portal.log()), "nothing sent")
        finally:
            w.wifi("signin_net", ssid=ssid, on=1)
        self.save_portal_log()

    # ---- Travel Router: the PC plays the phone ------------------------------------------------------
    def ensure_joined(self, ap_ip, profile, iface):
        """Windows may drop a Wi-Fi network it rates as having no internet while Ethernet has it (seen: a leave +
        re-join about 15 s in). Re-join before each step and say so in the report."""
        net = ap_ip.rsplit(".", 1)[0] + "."
        ip = ipv4_of(iface)
        if ip and ip.startswith(net) and profile in ps("netsh wlan show interfaces"):
            return ip
        self.notes.append("this PC had left the watch's hotspot before '%s': re-joined" % self.cur["name"])
        ps('netsh wlan connect name="%s" interface="%s"' % (profile, iface))
        for _ in range(30):
            ip = ipv4_of(iface)
            if ip and ip.startswith(net):
                time.sleep(1.0)
                return ip
            time.sleep(1)
        return ip

    def phone_bench(self, eth_ip, ap_ip, src_ip, profile, iface):
        w = self.w
        ph = Phone(src=src_ip, via=ap_ip)
        venue = "http://%s" % eth_ip

        def step(name, fn):
            self.begin(name)
            try:
                ph.src = self.ensure_joined(ap_ip, profile, iface) or ph.src
                fn()
            except Exception as e:  # noqa: BLE001  (one step failing must not hide the others)
                self.check(False, "step aborted: %r" % e)

        def blocked():
            ips = dns_query("connectivitycheck.gstatic.com", ap_ip, src=ph.src)
            self.check(ips == [ap_ip], "every name points at the watch while blocked (%s)" % ips)
            r = ph.follow("GET", venue + "/hotspot-detect.html")
            self.check(r.status == 200 and b'name="code"' in r.body, "the venue page arrives through the relay (%s)"
                       % " | ".join(r.hops))

        def secure():
            m = w.mark()
            r = ph.follow("GET", venue + "/go-secure")
            text = r.text()
            self.check(r.status == 200 and "Example Domain" in text, "the HTTPS page arrives over plain HTTP (%s)"
                       % " | ".join(r.hops))
            self.check("https://" not in text.lower(), "its links were kept on http://")
            time.sleep(1.0)
            rl = [ln for ln in w.lines_since(m) if "relay" in ln and "https://example.com" in ln]
            self.check(any("-> 200" in ln for ln in rl),
                       "the watch fetched it over HTTPS (%s)" % (rl[-1][:100] if rl else "no relay line"))

        def sign_in():
            g = w.status().get("gen")
            r = ph.follow("POST", venue + "/voucher", body="code=BENCH123")
            self.check(r.status == 200, "the code is accepted (%s)" % " | ".join(r.hops))
            st, rs = wait_settled(w, g, timeout=40)
            self.check(st in ("SIGNED", "ONLINE"), "the watch sees it's online (%s - %s)" % (st, rs.get("detail")))
            ips, end = [], time.time() + 20
            while time.time() < end:
                ips = dns_query("example.com", ap_ip, src=ph.src)
                if ips and ap_ip not in ips:
                    break
                time.sleep(2)
            self.check(bool(ips) and ap_ip not in ips, "DNS answers for real again (%s)" % ips)
            if ips and ap_ip not in ips:
                r = ph.request("GET", "http://example.com/", connect_ip=ips[0])
                self.check(r.status == 200 and b"Example Domain" in r.body,
                           "real internet through the watch (%d)" % r.status)

        step("phone: blocked uplink - DNS gate + relayed page", blocked)
        step("phone: HTTPS page through the relay (example.com)", secure)
        step("phone: sign in through the relay, then real internet", sign_in)
        self.save_portal_log()


# ============================ run / plan / selftest ===================================================
PLANS = {
    "home": [
        "start the test portal on this PC's Ethernet address :80 (control 127.0.0.1:8099)",
        "watch: read the sign-in settings (to put back later), check on, check override -> the portal",
        "each scenario (router_root skipped): switch it, re-join, wait for the result, compare; fill-in ones: "
        "read the form, a wrong value then the right one; screenshots of Sign-in Pages; typed values must not "
        "appear in the watch log; the portal's log must show what the watch sent",
        "expiry: revoke -> Check again; then a 20 s re-check period and revoke with no nudge",
        "per-network: auto-accept off here -> left for the owner",
        "put back: auto-accept, check, per-network, override, re-check period; stop the portal",
    ],
    "venue": [
        "Windows hotspot on (only if it's off; --use-adapter), wait for 192.168.137.1",
        "start the test portal on 192.168.137.1:80",
        "watch: re-join and confirm it picked the hotspot (it must already know it)",
        "same scenarios as home, plus router_root (the portal is the router here); --real-probe = no override",
        "expiry + per-network, as home",
        "put back the watch settings; hotspot back off if it was off; stop the portal",
    ],
    "phone": [
        "Travel Router: confirm it's on (--switch-tr turns it on now and off at the end; each restarts the watch)",
        "Windows hotspot off if on (the adapter becomes the phone); start the test portal on the Ethernet address",
        "watch: check override -> the portal, voucher page, Portal to phone on, Check now -> needs your info",
        "this PC joins the watch's hotspot with its saved profile; refuse if Windows would route its own traffic there",
        "as the phone: DNS gate, the venue page through the relay, /go-secure -> example.com over HTTPS through "
        "the relay, submit the code, then: the watch online, DNS real again, a real page through the watch",
        "disconnect from the watch's hotspot; put back Portal to phone, override, Travel Router mode, hotspot state",
    ],
}


def cmd_plan(args):
    for b in ([args.bench] if args.bench else ["home", "venue", "phone"]):
        say("\n[%s]" % b)
        for i, step in enumerate(PLANS[b], 1):
            say("  %d. %s" % (i, step))
    return 0


def write_report(run, meta):
    res = run.results
    n_ok = sum(1 for r in res if r["ok"])
    with open(os.path.join(run.out, "results.json"), "w") as f:
        json.dump({"meta": meta, "results": res, "notes": run.notes}, f, indent=1)
    L = ["# NocSif sign-in bench - %s" % meta.get("bench"), "",
         "%s | firmware %s | %d/%d sections passed" % (meta.get("when"), meta.get("firmware", "?"), n_ok, len(res)), ""]
    for k in ("health_before", "health_after"):
        if k in meta:
            L.append("- %s: %s" % (k.replace("_", " "), meta[k]))
    L += ["", "| section | result | first failure |", "|---|---|---|"]
    for r in res:
        bad = next((c[1] for c in r["checks"] if not c[0]), "")
        L.append("| %s | %s | %s |" % (r["name"], "pass" if r["ok"] else "FAIL", bad.replace("|", "/")[:140]))
    for r in res:
        L += ["", "## %s" % r["name"]] + ["- %s %s" % ("ok" if c[0] else "**FAIL**", c[1]) for c in r["checks"]]
        if r.get("form"):
            L.append("- form: " + ", ".join("%s(%s%s)" % (x["name"], x["kind"], ", needed" if x.get("req") else "") for x in r["form"]))
        L += ["- screenshot: %s" % s for s in r["shots"]]
    if run.notes:
        L += ["", "## notes"] + ["- " + n for n in run.notes]
    with open(os.path.join(run.out, "report.md"), "w", encoding="utf-8") as f:
        f.write("\n".join(L) + "\n")
    return n_ok == len(res)


def health(w):
    v, s = w.cmd("version"), w.cmd("status")
    return {"boot": v.get("boot"), "uptime_s": v.get("uptime_s"), "crash": v.get("crash"), "elf": v.get("elf"),
            "heap_int": s.get("heap_int"), "dma_free": s.get("dma_free"), "dma_largest": s.get("dma_largest")}


def cmd_run(args):
    if args.bench in ("venue", "phone") and not args.use_adapter:
        say("the %s bench uses this PC's Wi-Fi adapter: add --use-adapter (only once the owner said it's free)" % args.bench)
        return 2
    when = datetime.datetime.now().strftime("%Y%m%d-%H%M%S")
    out = args.out or os.path.join(tempfile.gettempdir(), "nocsif_bench", "%s-%s" % (args.bench, when))
    os.makedirs(out, exist_ok=True)
    meta = {"bench": args.bench, "when": when, "port": args.port}
    undo = []                                   # (description, fn) run in reverse at the end
    portal = w = run = None
    try:
        eth_ip = ipv4_of(args.eth)
        if args.bench in ("home", "phone") and not eth_ip:
            say("no IPv4 address on %r (--eth)" % args.eth)
            return 2
        hs0 = hotspot("status") if args.use_adapter else {}
        if args.bench == "venue" and hs0.get("state") != "On":
            say("hotspot on: %s" % hotspot("on").get("raw"))
            undo.append(("hotspot off", lambda: hotspot("off")))
            for _ in range(30):
                if ps("(Get-NetIPAddress -IPAddress %s -ErrorAction SilentlyContinue).IPAddress" % HOTSPOT_IP):
                    break
                time.sleep(1)
        if args.bench == "phone" and hs0.get("state") == "On":
            say("hotspot off (the adapter plays the phone): %s" % hotspot("off").get("raw"))
            undo.append(("hotspot back on", lambda: hotspot("on")))
        portal = Portal(HOTSPOT_IP if args.bench == "venue" else eth_ip, 80)
        say("test portal on http://%s/ (control 127.0.0.1:%d)" % (portal.addr, CTL_PORT))

        w = Watch(args.port)
        v = w.cmd("version")
        meta["firmware"] = "%s (%s)" % (v.get("version", "?"), v.get("build", "?"))
        meta["health_before"] = health(w)
        run = Run(args, w, portal, out)
        st0 = w.status()
        meta["signin_before"] = {k: st0.get(k) for k in ("auto", "check", "net_auto", "probe", "recheck_s", "ssid")}
        undo.append(("auto-accept back", lambda: w.wifi("signin_auto", on=st0.get("auto", 1))))
        undo.append(("check switch back", lambda: w.wifi("signin_check", on=st0.get("check", 1))))
        undo.append(("check override + re-check period back", lambda: w.wifi(
            "signin_probe", url="" if st0.get("probe") == DEFAULT_PROBE else st0.get("probe"), recheck=0)))
        w.wifi("signin_check", on=1)

        if args.bench in ("home", "venue"):
            probe = None if (args.bench == "venue" and args.real_probe) else "http://%s/generate_204" % portal.addr
            if probe:
                w.wifi("signin_probe", url=probe)
            expect = None
            if args.bench == "venue":
                expect = hs0.get("ssid") or hotspot("status").get("ssid")
                portal.scenario("click_through")
                g = w.status().get("gen")
                w.wifi("rejoin")
                _, r = wait_settled(w, g, timeout=args.join_timeout, need_cycle=True)
                if r.get("ssid") != expect:
                    say("the watch joined %r, not the hotspot %r: join the hotspot on the watch once (it saves it), "
                        "then run again" % (r.get("ssid"), expect))
                    run.notes.append("aborted: the watch didn't pick the hotspot")
                    return 3
            only = set(args.only.split(",")) if args.only else None
            for sc in SCENARIOS:
                if only and sc["name"] not in only:
                    continue
                if sc["venue_only"] and args.bench != "venue":
                    run.notes.append("%s skipped: needs the venue bench (the portal has to be the router)" % sc["name"])
                    continue
                try:
                    run.scenario(sc, expect)
                except Exception as e:  # noqa: BLE001
                    run.check(False, "scenario aborted: %r" % e)
            if not only or "expiry" in only:
                run.expiry()
            if not only or "per_network" in only:
                net = w.status().get("ssid", "")
                net_was = bool(w.status().get("net_auto", 1))
                undo.append(("per-network switch back", lambda: w.wifi("signin_net", ssid=net, on=1 if net_was else 0)))
                run.per_network(net)

        else:                                   # phone
            tr = w.cmd("tr")
            if not tr.get("active"):
                if not args.switch_tr:
                    say("the watch isn't in Travel Router mode: turn it on, or pass --switch-tr (restarts the watch)")
                    return 3
                w.cmd("tr", a="on")
                if not w.reopen():
                    say("the watch didn't come back after turning Travel Router on")
                    return 4
                undo.append(("Travel Router off (restarts the watch)", lambda: (w.cmd("tr", a="off"), w.reopen())))
            gw0 = w.cmd("gw")
            undo.append(("Portal to phone back", lambda: w.cmd("gw", a="passthru", on=gw0.get("up_pxy", 0))))
            w.wifi("signin_probe", url="http://%s/generate_204" % portal.addr)
            portal.scenario("voucher")
            w.cmd("gw", a="passthru", on=1)
            g = w.status().get("gen")
            w.wifi("signin", accept=1)
            st, r = wait_settled(w, g, timeout=60)
            if st != "NEEDS_INPUT":
                say("the uplink didn't end up behind the voucher page (%s - %s)" % (st, r.get("detail")))
                return 3
            gw = w.cmd("gw")
            ap_ip, ap_ssid = gw.get("ap_ip"), gw.get("ap_ssid")
            profile = args.watch_ap or ap_ssid
            if profile not in ps("netsh wlan show profiles"):
                say("this PC has no saved Wi-Fi profile %r: join the watch's hotspot from this PC once, then run again" % profile)
                return 3
            before = default_route_metrics()
            ps('netsh wlan connect name="%s" interface="%s"' % (profile, args.wifi))
            undo.append(("leave the watch's hotspot", lambda: ps('netsh wlan disconnect interface="%s"' % args.wifi)))
            src = ""
            for _ in range(40):
                src = ipv4_of(args.wifi)
                if src and src.rsplit(".", 1)[0] == (ap_ip or "").rsplit(".", 1)[0]:
                    break
                time.sleep(1)
            if not src:
                say("this PC didn't get an address from the watch's hotspot")
                return 3
            after = default_route_metrics()
            if args.wifi in after and args.eth in after and after[args.wifi] <= after[args.eth]:
                say("Windows would route this PC's own traffic through the watch (%s): leaving" % after)
                return 3
            meta["routes"] = {"before": before, "after": after}
            say("phone: this PC on %r as %s, watch %s" % (ap_ssid, src, ap_ip))
            run.phone_bench(eth_ip, ap_ip, src, profile, args.wifi)
        meta["health_after"] = health(w)
        ha, hb = meta["health_after"], meta["health_before"]
        if args.bench != "phone" or not args.switch_tr:
            run.begin("watch health")
            run.check(ha.get("boot") == hb.get("boot") and (ha.get("uptime_s") or 0) >= (hb.get("uptime_s") or 0),
                      "no restart during the run (boot %s, uptime %s -> %s)" % (ha.get("boot"), hb.get("uptime_s"), ha.get("uptime_s")))
        return 0
    finally:
        for desc, fn in reversed(undo):
            try:
                say("put back: %s" % desc)
                fn()
            except Exception as e:  # noqa: BLE001
                say("   could not: %s" % e)
                if run:
                    run.notes.append("could not put back: %s (%s)" % (desc, e))
        if w:
            try:                                # the live watch log, last 8,000 lines, kept with the report
                with open(os.path.join(out, "watch_log.txt"), "w", encoding="utf-8") as f:
                    f.write("\n".join(w.lines[-8000:]) + "\n")
            except OSError:
                pass
            try:                                # re-join the home network: a fresh link drops the bench's
                if args.bench == "home":        # "terms accepted" state and its re-check timer
                    w.wifi("rejoin")
            except Exception:  # noqa: BLE001
                pass
            w.close()
        if portal:
            portal.stop()
        if run:
            ok = write_report(run, meta)
            say("\nreport: %s  (%s)" % (os.path.join(out, "report.md"), "all passed" if ok else "FAILURES"))


# ---- selftest: the parts that don't need the watch or the adapter ------------------------------------
class FakeWatch:
    """Scripted sign-in states for one scenario, to exercise the run logic without a watch."""

    def __init__(self, script, leak=None):
        self.script, self.leak = script, leak
        self.gen, self.evt_gen, self.st, self.queue, self.lines, self.base = 1, 1, {"state": 2}, [], [], 0
        self.calls = []

    def _push(self, states):
        self.queue = list(states)

    def _snap(self):
        r = {"gen": self.gen, "evt_gen": self.evt_gen, "ssid": "Bench Net", "net_auto": 1, "probe": DEFAULT_PROBE}
        r.update(self.st)
        return r

    def status(self):
        if self.queue:
            nxt = self.queue.pop(0)
            self.gen += 1
            if nxt.get("evt"):
                self.evt_gen += 1
            self.st = nxt
        return self._snap()

    def wifi(self, a, **kw):
        self.calls.append((a, kw))
        key = a if a != "signin_fill" else "fill:" + json.dumps(kw.get("vals"), sort_keys=True)
        if key in self.script:
            self._push(self.script[key])
            if self.leak and a == "signin_fill":
                self.lines.append("I (1) signin: sending " + self.leak)
        if a == "signin_form":
            return {"entries": self.script.get("form", [])}
        return self._snap()                    # the reply is the state now; polling moves the script on

    def cmd(self, c, **kw):
        return {}

    def launch(self, app):
        pass

    def shot(self, path):
        return None

    def mark(self):
        return len(self.lines)

    def lines_since(self, m):
        return self.lines[m:]


class FakePortal:
    def __init__(self, log):
        self._log = log

    def scenario(self, name):
        pass

    def revoke(self):
        pass

    def log(self):
        return self._log


def cmd_selftest(args):
    fails = []

    def ok(cond, what):
        say("  %s %s" % ("ok  " if cond else "FAIL", what))
        if not cond:
            fails.append(what)

    say("png")
    d = tempfile.mkdtemp(prefix="nocsif_bench_selftest_")
    p = os.path.join(d, "t.png")
    write_png(p, 2, 1, bytes([0x00, 0xF8, 0x1F, 0x00]))           # red, blue
    raw = open(p, "rb").read()
    idat = raw[raw.index(b"IDAT") + 4:raw.index(b"IEND") - 8]
    ok(zlib.decompress(idat) == bytes([0, 255, 0, 0, 0, 0, 255]), "RGB565 -> PNG pixels")

    say("chunked + secrets")
    ok(dechunk(b"4\r\nWiki\r\n5;x=1\r\npedia\r\n0\r\n\r\n") == b"Wikipedia", "de-chunk")
    ok(secret_in(["free 41111 bytes", "pin=1111 sent"], "1111") == ["pin=1111 sent"], "secret match is whole-token")
    ok(answer_complete(b"HTTP/1.1 302 Found\r\nContent-Length: 0\r\nLocation: /x\r\n\r\n") and
       not answer_complete(b"HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\nabc") and
       answer_complete(b"HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n3\r\nabc\r\n0\r\n\r\n") and
       not answer_complete(b"HTTP/1.1 200 OK\r\nContent-Type: text/html\r\n\r\nabc"), "keep-alive answer framing")

    say("dns")
    srv = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    srv.bind(("127.0.0.1", 0))
    port = srv.getsockname()[1]

    def responder():
        q, addr = srv.recvfrom(512)
        end = 12
        while q[end]:
            end += 1 + q[end]
        end += 5
        a = struct.pack(">HHIH", 1, 1, 60, 4) + socket.inet_aton("10.1.2.3")
        srv.sendto(q[:2] + struct.pack(">HHHHH", 0x8180, 1, 1, 0, 0) + q[12:end] + b"\xc0\x0c" + a, addr)

    t = threading.Thread(target=responder, daemon=True)
    t.start()
    ok(dns_query("captive.example.test", "127.0.0.1", port=port) == ["10.1.2.3"], "A answer parsed (compressed name)")
    srv.close()

    say("phone vs the test portal (127.0.0.1:8095)")
    portal = Portal("127.0.0.1", 8095, ctl_port=8096)
    try:
        ph = Phone(src="127.0.0.1")
        portal.scenario("cookie_session")
        r = ph.follow("GET", "http://127.0.0.1:8095/portal")
        ok(r.status == 200 and r.url.endswith("/portal2") and "sid" in ph.jar.get("127.0.0.1", {}),
           "redirect + cookie hop (%s)" % " | ".join(r.hops))
        portal.scenario("voucher")
        r = ph.follow("POST", "http://127.0.0.1:8095/voucher", body="code=BENCH123")
        ok(r.status == 200 and "127.0.0.1" in portal.ctl("/status").get("granted", {}), "POST + 302 -> granted")
        r = ph.follow("GET", "http://127.0.0.1:8095/go-secure")
        ok(r.status == 302 and r.hdr("Location") == "https://example.com/", "an https:// hop is returned, not followed")
    finally:
        portal.stop()

    say("run logic (scripted watch)")

    class A:
        join_timeout, no_shots = 10, True

    def run_one(sc, script, log, leak=None):
        fw = FakeWatch(script, leak)
        rn = Run(A(), fw, FakePortal(log), d)
        orig = time.sleep
        time.sleep = lambda s: None                # no waiting in the scripted run
        try:
            rn.scenario(sc)
        finally:
            time.sleep = orig
        return rn.results[-1]

    sig = {"state": 5, "detail": "accepted the terms automatically", "evt": EVT_ACCEPTED}
    r = run_one(SCENARIOS[0], {"rejoin": [{"state": 0}, {"state": 1}, sig, sig]},
                [{"result": "GRANTED (terms accepted)", "method": "POST"}])
    ok(r["ok"], "click_through passes on a good sequence")
    r = run_one(SCENARIOS[0], {"rejoin": [{"state": 0}, {"state": 7, "detail": "x", "evt": EVT_NEEDED}] * 2}, [])
    ok(not r["ok"], "click_through fails when the watch gives up")
    v = next(s for s in SCENARIOS if s["name"] == "voucher")
    need = {"state": 6, "detail": "needs your info", "needs": "Access code", "can_fill": 1, "form": 3, "evt": EVT_NEEDED}
    again = {"state": 6, "detail": "the page didn't accept those details", "can_fill": 1, "form": 3}
    done = {"state": 5, "detail": "signed in - online"}
    script = {"rejoin": [{"state": 0}, need, need],
              "form": [{"kind": "text", "name": "code", "label": "Access code", "req": 1}],
              "fill:" + json.dumps(v["wrong"], sort_keys=True): [{"state": 4}, again, again],
              "fill:" + json.dumps(v["right"], sort_keys=True): [{"state": 4}, done, done]}
    plog = [{"result": "REFUSED: wrong code", "method": "POST"}, {"result": "GRANTED (voucher)", "method": "POST"}]
    r = run_one(v, script, plog)
    ok(r["ok"], "voucher: wrong then right passes")
    r = run_one(v, script, plog, leak="code=BENCH123")
    ok(not r["ok"] and any("never logged" in c[1] and not c[0] for c in r["checks"]), "a typed value in the log fails the run")

    say("report")
    rn = Run(A(), FakeWatch({}), FakePortal([]), d)
    rn.begin("click_through")
    rn.check(True, "fine")
    rn.begin("voucher")
    rn.check(False, "a | pipe in a failure")
    write_report(rn, {"bench": "home", "when": "now", "firmware": "test"})
    rep = open(os.path.join(d, "report.md"), encoding="utf-8").read()
    ok("| click_through | pass |" in rep and "| voucher | FAIL | a / pipe" in rep and "1/2 sections" in rep,
       "report.md written")
    say("\n%s" % ("selftest passed" if not fails else "selftest FAILED: %d" % len(fails)))
    return 1 if fails else 0


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    p = sub.add_parser("plan")
    p.add_argument("--bench", choices=sorted(PLANS))
    sub.add_parser("selftest")
    r = sub.add_parser("run")
    r.add_argument("--bench", choices=sorted(PLANS), required=True)
    r.add_argument("--port", required=True, help="the watch's serial port (COM15)")
    r.add_argument("--use-adapter", action="store_true", help="allowed to use this PC's Wi-Fi adapter / hotspot")
    r.add_argument("--real-probe", action="store_true", help="venue: no check override (needs the hosts entry)")
    r.add_argument("--switch-tr", action="store_true", help="phone: turn Travel Router on now, off at the end")
    r.add_argument("--watch-ap", help="phone: this PC's saved Wi-Fi profile for the watch's hotspot")
    r.add_argument("--only", help="comma-separated scenario names (+ expiry, per_network)")
    r.add_argument("--eth", default="Ethernet", help="this PC's wired adapter (default Ethernet)")
    r.add_argument("--wifi", default="Wi-Fi", help="this PC's Wi-Fi adapter (default Wi-Fi)")
    r.add_argument("--join-timeout", type=float, default=75.0)
    r.add_argument("--no-shots", action="store_true")
    r.add_argument("--out")
    a = ap.parse_args()
    return {"plan": cmd_plan, "selftest": cmd_selftest, "run": cmd_run}[a.cmd](a)


if __name__ == "__main__":
    sys.exit(main())
