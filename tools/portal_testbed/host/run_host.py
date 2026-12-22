#!/usr/bin/env python3
"""
NocSif bench, no watch needed: run the real sign-in engine (firmware/src/signin.c + portal_form.c) on this PC
against the test portal, every scenario, including the on-watch "Fill in" path.

    python tools/portal_testbed/host/run_host.py             # all scenarios + the Travel Router relay bench
    python tools/portal_testbed/host/run_host.py voucher     # one sign-in scenario
    python tools/portal_testbed/host/run_host.py relay       # only the relay bench (relay_host.c)

It starts portal_testbed.py on 127.0.0.1:8081 (control :8091), builds the engine with the stand-ins in
shim/ using `python -m ziglang cc` (the host C compiler here), runs it, prints the portal's verdicts, and
stops the portal. Exit code 0 = everything passed. Build output goes to the system temp folder.
"""
import json
import os
import shutil
import subprocess
import sys
import tempfile
import time
import urllib.request

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, "..", "..", ".."))
SRC = os.path.join(ROOT, "firmware", "src")
PORT, CTL = 8081, 8091


def build(out_dir):
    # The firmware files are copied next to nothing else, so their "wifi.h"-style includes resolve to the
    # stand-ins in shim/ (a quoted include looks in the source file's own folder first). Never the whole
    # firmware/src folder: its qos.h would shadow the system one.
    for f in ("signin.c", "signin.h", "portal_form.c", "portal_form.h", "relay.c", "relay.h"):
        shutil.copy(os.path.join(SRC, f), os.path.join(out_dir, f))
    flags = ["-std=gnu11", "-O1", "-g", "-Wall", "-Wextra", "-Wno-unused-parameter",
             "-Wno-missing-field-initializers", "-I", os.path.join(HERE, "shim"), "-I", out_dir]
    libs = ["-lws2_32"] if os.name == "nt" else []
    exes = {}
    for name, srcs in (("signin_host", [os.path.join(out_dir, "signin.c"), os.path.join(HERE, "signin_host.c")]),
                       ("relay_host", [os.path.join(out_dir, "relay.c"), os.path.join(HERE, "relay_host.c")])):
        exe = os.path.join(out_dir, name + ".exe")
        cmd = ([sys.executable, "-m", "ziglang", "cc"] + flags + srcs +
               [os.path.join(out_dir, "portal_form.c"), os.path.join(HERE, "host_shim.c"), "-o", exe] + libs)
        r = subprocess.run(cmd, capture_output=True, text=True)
        sys.stdout.write(r.stdout + r.stderr)
        if r.returncode != 0:
            sys.exit("build failed: " + name)
        exes[name] = exe
    return exes


def main():
    only = sys.argv[1:2]
    out_dir = tempfile.mkdtemp(prefix="nocsif_signin_host_")
    exes = build(out_dir)
    tb = subprocess.Popen([sys.executable, os.path.join(HERE, "..", "portal_testbed.py"), "--bind", "127.0.0.1",
                           "--port", str(PORT), "--ctl-port", str(CTL)],
                          stdout=subprocess.DEVNULL, stderr=subprocess.STDOUT)
    try:
        for _ in range(50):
            try:
                urllib.request.urlopen("http://127.0.0.1:%d/status" % CTL, timeout=0.5).read()
                break
            except OSError:
                time.sleep(0.1)
        rc = 0
        if only != ["relay"]:
            rc |= subprocess.run([exes["signin_host"], "127.0.0.1:%d" % PORT, "127.0.0.1:%d" % CTL] + only).returncode
        if not only or only == ["relay"]:
            rc |= subprocess.run([exes["relay_host"], "127.0.0.1:%d" % PORT, "127.0.0.1:%d" % CTL]).returncode
        log = json.loads(urllib.request.urlopen("http://127.0.0.1:%d/log?n=200" % CTL, timeout=2).read())
        print("\nportal verdicts:")
        for e in log:
            if e.get("result", "").startswith(("GRANTED", "REFUSED")):
                print("  %-5s %-16s %s" % (e["method"], e["path"], e["result"]))
    finally:
        tb.terminate()
        tb.wait(5)
        shutil.rmtree(out_dir, ignore_errors=True)
    sys.exit(rc)


if __name__ == "__main__":
    main()
