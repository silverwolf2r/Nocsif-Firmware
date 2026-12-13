#!/usr/bin/env python3
"""
NocSif bench: a captive-portal ("sign-in page") test server for the watch's Wi-Fi sign-in engine.

Run it on the PC that shares its internet over a Windows Mobile Hotspot (the watch joins that hotspot). It
plays one scenario at a time: every client that has not signed in gets the scenario's sign-in page, and
after a correct submission that client is "granted" and the probe answers 204 (online).

The watch reaches it through its bench-only probe override (RAM, cleared on reboot):
    wifi a=signin_probe url=http://192.168.137.1/generate_204
so no PC system settings change. (The hotspot shares real internet, so without the override the watch's
public check would simply read "online".)

    python tools/portal_testbed/portal_testbed.py                 # serve on 192.168.137.1:80
    python tools/portal_testbed/portal_testbed.py --bind 0.0.0.0  # all interfaces

Control (localhost only, port 8099):
    curl "http://127.0.0.1:8099/scenario?name=checkbox_terms"     # switch scenario (clears grants)
    curl  http://127.0.0.1:8099/revoke                            # expire every sign-in (session expiry test)
    curl  http://127.0.0.1:8099/status                            # scenario, granted clients
    curl  http://127.0.0.1:8099/log                               # last requests (method, path, cookies, body)
    curl  http://127.0.0.1:8099/clearlog

The request log is capped (last 200 requests, bodies cut at 400 chars) and lives in memory only.
Stdlib only.
"""
import argparse
import collections
import http.server
import json
import os
import secrets
import socketserver
import threading
import time
import urllib.parse

HERE = os.path.dirname(os.path.abspath(__file__))
SCEN_DIR = os.path.join(HERE, "scenarios")

TOK = "7f3a9c"

# scenario -> how a not-yet-signed-in client's probe is answered and which page is the portal
#   probe: "redirect" (302 to /portal) | "stub:<file>" (200 with that page) | "drop" (close, no answer)
SCENARIOS = {
    "click_through":  {"probe": "redirect", "portal": "click_through.html"},
    "checkbox_terms": {"probe": "redirect", "portal": "checkbox_terms.html"},
    "meta_refresh":   {"probe": "stub:meta_refresh_stub.html", "portal": "click_through.html"},
    "js_redirect":    {"probe": "stub:js_redirect_stub.html", "portal": "click_through.html"},
    "multi_form":     {"probe": "redirect", "portal": "multi_form.html"},
    "two_step":       {"probe": "redirect", "portal": "two_step_1.html"},
    "cookie_session": {"probe": "redirect", "portal": "click_through.html", "cookie_hop": True},
    "radio_select":   {"probe": "redirect", "portal": "radio_select.html"},
    "router_root":    {"probe": "drop", "portal": "click_through.html"},
    "expiry":         {"probe": "redirect", "portal": "click_through.html"},
    "room_lastname":  {"probe": "redirect", "portal": "room_lastname.html"},
    "email_gate":     {"probe": "redirect", "portal": "email_gate.html"},
    "voucher":        {"probe": "redirect", "portal": "voucher.html"},
    "js_only":        {"probe": "redirect", "portal": "js_only.html"},
}

LOCK = threading.Lock()
STATE = {"scenario": "click_through", "granted": {}, "sessions": {}}
LOG = collections.deque(maxlen=200)


def page(name):
    with open(os.path.join(SCEN_DIR, name), "rb") as f:
        return f.read()


def log(entry):
    entry["t"] = time.strftime("%H:%M:%S")
    with LOCK:
        LOG.append(entry)
    flag = entry.get("result", "")
    print("{t} {client:<15} {method:<4} {path} {cookie}{body}{res}".format(
        t=entry["t"], client=entry["client"], method=entry["method"], path=entry["path"],
        cookie=("cookie=[" + entry["cookie"] + "] ") if entry.get("cookie") else "",
        body=("body=[" + entry["body"] + "] ") if entry.get("body") else "",
        res=("-> " + flag) if flag else ""), flush=True)


class Portal(http.server.BaseHTTPRequestHandler):
    server_version = "BenchPortal/1.0"
    protocol_version = "HTTP/1.1"

    # ---- plumbing --------------------------------------------------------------------------
    def log_message(self, fmt, *args):   # quiet: we print our own capped log
        pass

    def client(self):
        return self.client_address[0]

    def granted(self):
        with LOCK:
            return self.client() in STATE["granted"]

    def grant(self):
        with LOCK:
            STATE["granted"][self.client()] = time.strftime("%H:%M:%S")

    def cookies(self):
        out = {}
        for part in (self.headers.get("Cookie") or "").split(";"):
            if "=" in part:
                k, v = part.split("=", 1)
                out[k.strip()] = v.strip()
        return out

    def send(self, code, body=b"", ctype="text/html; charset=utf-8", headers=None):
        self.send_response(code)
        for k, v in (headers or []):
            self.send_header(k, v)
        if code != 204:
            self.send_header("Content-Type", ctype)
            self.send_header("Content-Length", str(len(body)))
        else:
            self.send_header("Content-Length", "0")
        self.send_header("Cache-Control", "no-store")
        self.send_header("Connection", "close")
        self.end_headers()
        if body and code != 204:
            self.wfile.write(body)
        self.close_connection = True

    def redirect(self, where, extra=None):
        host = self.headers.get("Host") or "192.168.137.1"
        loc = where if where.startswith("http") else "http://%s%s" % (host, where)
        self.send(302, b"<a href='%s'>moved</a>" % loc.encode(), headers=[("Location", loc)] + (extra or []))

    def scen(self):
        with LOCK:
            name = STATE["scenario"]
        return name, SCENARIOS[name]

    def entry(self, body=""):
        return {"client": self.client(), "method": self.command, "path": self.path,
                "cookie": self.headers.get("Cookie") or "", "body": body[:400],
                "ua": (self.headers.get("User-Agent") or "")[:80]}

    # ---- GET ----------------------------------------------------------------------------------
    def do_GET(self):
        e = self.entry()
        name, sc = self.scen()
        path = urllib.parse.urlsplit(self.path).path

        if path in ("/generate_204", "/gen_204", "/hotspot-detect.html"):
            if self.granted():
                e["result"] = "online"
                log(e)
                if path == "/hotspot-detect.html":
                    return self.send(200, b"<HTML><HEAD><TITLE>Success</TITLE></HEAD><BODY>Success</BODY></HTML>")
                return self.send(204)
            how = sc["probe"]
            if how == "drop":
                e["result"] = "dropped (no answer until signed in)"
                log(e)
                self.close_connection = True
                return
            if how.startswith("stub:"):
                e["result"] = "stub page"
                log(e)
                return self.send(200, page(how[5:]))
            e["result"] = "302 -> /portal"
            log(e)
            return self.redirect("/portal")

        if self.granted() and path in ("/", "/portal", "/granted"):
            log(e)
            return self.send(200, page("granted.html"))
        if path == "/granted":
            log(e)
            return self.send(200, page("granted.html"))

        if path == "/terms":
            log(e)
            return self.send(200, b"<html><body><h1>Terms of use</h1><p>Be nice.</p></body></html>")

        if path in ("/portal", "/") or (path == "/portal2" and sc.get("cookie_hop")):
            if sc.get("cookie_hop"):
                c = self.cookies()
                if path != "/portal2":
                    sid = secrets.token_hex(6)
                    with LOCK:
                        STATE["sessions"][sid] = self.client()
                    e["result"] = "302 -> /portal2 + Set-Cookie sid"
                    log(e)
                    return self.redirect("/portal2", extra=[("Set-Cookie", "sid=%s; Path=/; HttpOnly" % sid),
                                                            ("Set-Cookie", "lang=en; Path=/")])
                if c.get("sid") not in STATE["sessions"]:
                    e["result"] = "no session cookie -> back to /portal"
                    log(e)
                    return self.redirect("/portal")
            e["result"] = "portal page (%s)" % sc["portal"]
            log(e)
            return self.send(200, page(sc["portal"]))

        # Everything else, for a client that hasn't signed in: bounce to the portal (like a real one).
        if not self.granted():
            e["result"] = "302 -> /portal"
            log(e)
            return self.redirect("/portal")
        log(e)
        return self.send(404, b"not found")

    # ---- POST ---------------------------------------------------------------------------------
    def do_POST(self):
        n = int(self.headers.get("Content-Length") or 0)
        raw = self.rfile.read(n).decode("utf-8", "replace") if n > 0 else ""
        e = self.entry(raw)
        f = {k: v[0] for k, v in urllib.parse.parse_qs(raw, keep_blank_values=True).items()}
        name, sc = self.scen()
        path = urllib.parse.urlsplit(self.path).path
        c = self.cookies()

        def ok(why):
            self.grant()
            e["result"] = "GRANTED (%s)" % why
            log(e)
            return self.redirect("/granted")

        def bad(why):
            e["result"] = "REFUSED: " + why
            log(e)
            return self.send(200, page(sc["portal"]))

        if path == "/accept":
            if name == "two_step":
                if f.get("s") != "2" or c.get("step") != "2":
                    return bad("step 2 without step 1 (s=%r step-cookie=%r)" % (f.get("s"), c.get("step")))
                return ok("two-step done")
            if name == "checkbox_terms":
                if f.get("tok") != TOK or f.get("tos") != "on":
                    return bad("need tok + tos=on")
                return ok("terms ticked%s" % (" + newsletter (!)" if "newsletter" in f else ", no newsletter"))
            if name == "radio_select":
                want = {"plan": "day", "region": "es", "aup": "on"}
                miss = {k: f.get(k) for k, v in want.items() if f.get(k) != v}
                return bad("fields %r" % miss) if miss else ok("radio/select/checkbox defaults")
            if name == "cookie_session":
                if c.get("sid") not in STATE["sessions"]:
                    return bad("no session cookie on submit")
            if f.get("tok") != TOK:
                return bad("bad token")
            return ok("terms accepted")

        if path == "/step2" and name == "two_step":
            if f.get("s") != "1" or f.get("agree") != "1":
                return bad("step 1 needs agree=1")
            e["result"] = "step 1 ok -> step 2 page + Set-Cookie step=2"
            log(e)
            body = page("two_step_2.html")
            self.send_response(200)
            self.send_header("Set-Cookie", "step=2; Path=/")
            self.send_header("Content-Type", "text/html; charset=utf-8")
            self.send_header("Content-Length", str(len(body)))
            self.send_header("Connection", "close")
            self.end_headers()
            self.wfile.write(body)
            self.close_connection = True
            return

        if path == "/login" and name == "multi_form":
            if f.get("action") != "accept" or f.get("tok") != TOK:
                return bad("need action=accept + tok")
            return ok("picked the accept form")

        if path == "/guest/login" and name == "room_lastname":
            if not f.get("room_no") or not f.get("guest_last"):
                return bad("room + last name required")
            return ok("room %s / %s" % (f.get("room_no"), f.get("guest_last")))

        if path == "/register" and name == "email_gate":
            if "@" not in f.get("email", ""):
                return bad("email required")
            return ok("email given")

        if path == "/voucher" and name == "voucher":
            if f.get("code", "").upper() != "BENCH123":
                return bad("wrong code")
            return ok("voucher")

        if path == "/api/authorize" and name == "js_only":
            return ok("script call")

        return bad("unexpected POST %s for scenario %s" % (path, name))


class Control(http.server.BaseHTTPRequestHandler):
    def log_message(self, fmt, *args):
        pass

    def reply(self, obj):
        b = json.dumps(obj, indent=1).encode()
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(b)))
        self.end_headers()
        self.wfile.write(b)

    def do_GET(self):
        u = urllib.parse.urlsplit(self.path)
        q = {k: v[0] for k, v in urllib.parse.parse_qs(u.query).items()}
        if u.path == "/scenario":
            name = q.get("name", "")
            if name not in SCENARIOS:
                return self.reply({"error": "unknown scenario", "scenarios": sorted(SCENARIOS)})
            with LOCK:
                STATE["scenario"] = name
                STATE["granted"].clear()
                STATE["sessions"].clear()
            print("== scenario -> %s (grants cleared)" % name, flush=True)
        elif u.path == "/revoke":
            with LOCK:
                STATE["granted"].clear()
                STATE["sessions"].clear()
            print("== grants revoked (session expiry)", flush=True)
        elif u.path == "/log":
            with LOCK:
                return self.reply(list(LOG)[-int(q.get("n", "40")):])
        elif u.path == "/clearlog":
            with LOCK:
                LOG.clear()
        with LOCK:
            return self.reply({"scenario": STATE["scenario"], "granted": dict(STATE["granted"]),
                               "scenarios": sorted(SCENARIOS)})


class Threaded(socketserver.ThreadingMixIn, http.server.HTTPServer):
    daemon_threads = True
    allow_reuse_address = True


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--bind", default="192.168.137.1", help="portal address (default: the hotspot's)")
    ap.add_argument("--port", type=int, default=80)
    ap.add_argument("--ctl-port", type=int, default=8099)
    ap.add_argument("--scenario", default="click_through", choices=sorted(SCENARIOS))
    a = ap.parse_args()
    STATE["scenario"] = a.scenario
    ctl = Threaded(("127.0.0.1", a.ctl_port), Control)
    threading.Thread(target=ctl.serve_forever, daemon=True).start()
    srv = Threaded((a.bind, a.port), Portal)
    print("bench portal on http://%s:%d  (scenario %s)  control http://127.0.0.1:%d"
          % (a.bind, a.port, a.scenario, a.ctl_port), flush=True)
    try:
        srv.serve_forever()
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    main()
