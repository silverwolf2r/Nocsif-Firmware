r"""
NocSif Desktop Bridge — command line (PLAN §4.15). Exposes the same actions as the GUI app, meant for
scripting and automated tests.

    python bridge_cli.py [--port COM7] ping | version | status | health | test tone [hz [ms [vol]]]|nfc|lora|lora-reset|gnss
    python bridge_cli.py ls [/sd/path] | get <remote> <local> | put <local> <remote> | rm <p> | mkdir <p>
    python bridge_cli.py sd info | sd format --yes | sd rescan
    python bridge_cli.py ctl launch <id> | ctl back | ctl home | ctl type "<text>" | ctl key enter|backspace
                         ctl bright <0-255> | ctl vol <0-255> | ctl button fn|pwr [--long] | ctl touch x y s
    python bridge_cli.py menu | state | screenshot out.png | log [n] | usb detached|cdc|hid|msc | reboot
    python bridge_cli.py gw [status] | gw mirror [fps=N] [q=N] [pause=0|1] [prio=1..4] [hi=MS] [lo=MS] [tos=N] [sub=420|422] [blk=0|1] [fwd=MS] [codec=0|1] [diff=0|1] [early=0|1] [nodelay=0|1] [txb=BYTES] [idle=MS] [pace=0|1] | gw dns (hotspot DNS relay + NAT table + IP drops) | gw clients (per-device usage + priority) | gw reload | gw share|filter|tunnel|portal|dnst|remote on|off
    python bridge_cli.py mem [fails|blocks|psram|stacks] [ext=N]   (RAM: pools, failed-allocation ring, block maps, malloc threshold)
    python bridge_cli.py wifi [dump|rejoin] [ps=0|1|2] [coex=0|1|2] [btc=0|1]   (station: RSSI / channel / router link check; dump = driver statistics to the log;
                                                  ps / coex / btc = runtime radio A/B knobs: power save, coexistence preference, Bluetooth controller off/on)
    python bridge_cli.py wifi tune [srx=2..6] [stx=2..8] [rxq=2..64] [agg=0|1] [atx=0|1] [reset=1]   (lean Wi-Fi buffer set, next boot)
    python bridge_cli.py wifi [park=0|1|2] [bgl=0|1] [bgw=MS] [bgi=MS]   (hotspot-viewer router park; lite background BLE scan beside the web remote)
    python bridge_cli.py home [snap=0|1] [lbl=0|1] [ic=0|1] [bg=0|1]   (render profile since the last `home`: per-frame
                                                  refresh/draw/flush/layout us + dirty rects/px; A/B: cached planet icons,
                                                  hide names / icons / wallpaper — diagnostics, not persisted)
    python bridge_cli.py tr [on|off] | tr tune [srx=] [stx=] [cache=] [rxq=] [ba=] [atx=] [amsdu=] [reset=1]   (Travel Router mode)
    python bridge_cli.py gw signin | gw autoaccept on|off | gw passthru on|off   (uplink captive-portal sign-in)
    python bridge_cli.py tail                    (live log until Ctrl-C)
"""
import argparse
import hashlib
import json
import os
import sys
import time

import nbridge


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--port", default=None, help="serial port (default: the first ESP32-S3 USB-Serial/JTAG port)")
    ap.add_argument("--quiet-log", action="store_true", help="do not echo the watch's log lines")
    ap.add_argument("cmd", nargs="+")
    a = ap.parse_args()

    port = a.port or nbridge.default_port()
    if not port:
        sys.exit("no serial port found — plug the watch in (ports: %s)" % nbridge.find_ports())
    log = None if a.quiet_log else (lambda l: print("   | " + l))
    b = nbridge.Bridge(port, log_cb=log)
    c = a.cmd
    t0 = time.time()
    try:
        if c[0] == "ping":
            print(b.ping())
        elif c[0] == "version":
            print(json.dumps(b.version(), indent=2))
        elif c[0] == "status":
            print(json.dumps(b.status(), indent=2))
        elif c[0] == "health":
            final, checks = b.health()
            for k in checks:
                ok = k.get("ok")
                mark = "PASS" if ok is True else ("FAIL" if ok is False else "skip")
                print("%-5s %-12s %s" % (mark, k["n"], k.get("d", "")))
            print("pass=%d fail=%d skip=%d" % (final.get("pass", 0), final.get("fail", 0), final.get("skip", 0)))
        elif c[0] == "test":
            # test tone [hz [ms [vol]]] — a speaker sine (default 1 kHz / 250 ms); used as the tuner's
            # acoustic loopback source (speaker -> mic) so a pitch check needs no human.
            extra = {}
            if c[1] == "tone":
                if len(c) > 2: extra["hz"] = int(c[2])
                if len(c) > 3: extra["ms"] = int(c[3])
                if len(c) > 4: extra["vol"] = int(c[4])
            print(b.test(c[1], **extra))
        elif c[0] == "ls":
            final, ents = b.ls(c[1] if len(c) > 1 else "/sd")
            for e in ents:
                print("  %s %10s  %s" % ("d" if e["d"] else "-", "" if e["d"] else nbridge.human_size(e["s"]), e["n"]))
            print("%s: %d entries%s" % (final.get("path"), final.get("n", 0), " (truncated)" if final.get("trunc") else ""))
        elif c[0] == "get":
            n = b.get(c[1], c[2], progress=lambda d, t: print("\r  %s / %s" % (nbridge.human_size(d), nbridge.human_size(t)), end=""))
            print("\n  %d bytes in %.1f s  sha256 %s" % (n, time.time() - t0, hashlib.sha256(open(c[2], "rb").read()).hexdigest()[:16]))
        elif c[0] == "put":
            n = b.put(c[1], c[2], progress=lambda d, t: print("\r  %s / %s" % (nbridge.human_size(d), nbridge.human_size(t)), end=""))
            print("\n  %d bytes in %.1f s  sha256 %s" % (n, time.time() - t0, hashlib.sha256(open(c[1], "rb").read()).hexdigest()[:16]))
        elif c[0] == "rm":
            print(b.rm(c[1]))
        elif c[0] == "mkdir":
            print(b.mkdir(c[1]))
        elif c[0] == "sd":
            if c[1] == "info":
                i = b.sd_info()
                print("present=%s total=%s free=%s" % (i.get("present"), nbridge.human_size(i.get("total")), nbridge.human_size(i.get("free"))))
            elif c[1] == "format":
                if "--yes" not in c:
                    sys.exit("refusing: this erases the whole card — add --yes")
                print(b.sd_format())
            elif c[1] == "rescan":
                print(b.sd_rescan())
        elif c[0] == "ctl":
            act = c[1]
            if act == "launch":
                print(b.ctl("launch", app=c[2]))
            elif act in ("back", "home"):
                print(b.ctl(act))
            elif act == "type":
                print(b.ctl("type", text=c[2]))
            elif act == "key":
                print(b.ctl("key", key=c[2]))
            elif act == "bright":
                print(b.ctl("bright", v=int(c[2])))
            elif act == "vol":
                print(b.ctl("vol", v=int(c[2])))
            elif act == "button":
                print(b.ctl("button", k=c[2], l=1 if "--long" in c else 0))
            elif act == "touch":
                print(b.ctl("touch", x=int(c[2]), y=int(c[3]), s=int(c[4])))
            elif act == "cast":
                print(b.ctl("cast", on=int(c[2])))
            elif act in ("wake", "reset"):
                print(b.ctl(act))
            else:
                sys.exit("unknown ctl action")
        elif c[0] == "menu":
            print(json.dumps(b.menu(), indent=1)[:4000])
        elif c[0] == "state":
            print(json.dumps(b.state(), indent=2))
        elif c[0] == "screenshot":
            w, h, data = b.screenshot()
            with open(c[1], "wb") as fh:
                fh.write(nbridge.rgb565_to_png(w, h, data))
            print("  %dx%d frame (%d bytes) in %.1f s -> %s" % (w, h, len(data), time.time() - t0, c[1]))
        elif c[0] == "log":
            print(b.log_tail(int(c[1]) if len(c) > 1 else 2048))
        elif c[0] == "usb":
            print(b.usb(c[1]))
        elif c[0] == "gw":
            # network gateway (travel router): gw status | reload | <cap> on|off
            #   cap = share | filter | tunnel | portal | dnst
            #   uplink captive-portal sign-in: gw signin | gw autoaccept on|off | gw passthru on|off
            args = {}
            act = c[1] if len(c) > 1 else "status"
            if act in ("share", "filter", "tunnel", "portal", "dnst", "remote", "autoaccept", "passthru"):
                if len(c) > 2:
                    args["on"] = 1 if c[2] in ("on", "1", "true") else 0
            elif act == "mirror":
                # gw mirror [fps=N] [q=N] [pause=0|1] [prio=1..4] [hi=MS] [lo=MS] [tos=N]  — tuning knobs (non-persisted); bare `gw mirror` = telemetry
                for kv in c[2:]:
                    if "=" in kv:
                        k, v = kv.split("=", 1)
                        if k in ("fps", "q", "pause", "prio", "hi", "lo", "tos", "sub", "blk", "fwd", "imem", "codec", "diff", "early", "nodelay", "txb", "idle", "pace"):
                            args[k] = int(v)
            print(json.dumps(b.request("gw", a=act, **args)[0], indent=2))
        elif c[0] == "mem":
            # internal-RAM diagnostics: `mem` = pools + heap histogram, `mem fails` = failed-allocation ring,
            # `mem blocks` / `mem psram` = largest used + free blocks, `mem stacks` = where each task stack lives,
            # `mem ext=N` = live malloc internal-first threshold
            args = {}
            for kv in c[1:]:
                if "=" in kv:
                    k, v = kv.split("=", 1)
                    args[k] = int(v)
                else:
                    args["a"] = kv
            final, _, entries, _ = b.request("mem", **args)
            for e in entries:
                print(json.dumps(e))
            print(json.dumps(final, indent=2))
        elif c[0] == "wifi":
            # station link: `wifi` = RSSI / channel / link check, `wifi dump` = + driver statistics (log),
            # `wifi rejoin` = drop + re-join now
            # `wifi tune srx=N stx=N rxq=N agg=0|1 atx=0|1 [reset=1]` = save the lean Wi-Fi buffer set (applies at the next boot)
            # `wifi ps=0|1|2 coex=0|1|2 btc=0|1` = radio A/B knobs (runtime only; see bridge.c cmd_wifi)
            # `wifi park=0|1|2 bgl=0|1 bgw=MS bgi=MS` = hotspot-viewer router park (never/auto/always) + lite background BLE scan
            args = {k: int(v) for k, v in (kv.split("=", 1) for kv in c[1:] if "=" in kv)}
            act = next((kv for kv in c[1:] if "=" not in kv), "")
            print(json.dumps(b.request("wifi", a=act, **args)[0], indent=2))
        elif c[0] == "home":
            # Home render profile + A/B: `home` = per-frame cost since the previous `home`; `home snap=0|1 lbl= ic= bg=`
            args = {k: int(v) for k, v in (kv.split("=", 1) for kv in c[1:] if "=" in kv)}
            print(json.dumps(b.request("home", **args)[0], indent=2))
        elif c[0] == "link":
            # CPU idle per core + radio link modes: `link [ms=1500]`
            args = {k: int(v) for k, v in (kv.split("=", 1) for kv in c[1:] if "=" in kv)}
            print(json.dumps(b.request("link", **args)[0], indent=2))
        elif c[0] == "tr":
            # Travel Router mode: `tr` = status, `tr on|off` = save + restart, `tr tune srx=N stx=N cache=N rxq=N ba=N atx=0|1 amsdu=0|1 [reset=1]`
            act = c[1] if len(c) > 1 else "status"
            args = {k: int(v) for k, v in (kv.split("=", 1) for kv in c[2:] if "=" in kv)}
            print(json.dumps(b.request("tr", a=act, **args)[0], indent=2))
        elif c[0] == "reboot":
            print(b.reboot())
        elif c[0] == "sd-backup":
            # copies every file on the microSD card into a local folder (bridge throughput: ~150 KB/s)
            dest = c[1] if len(c) > 1 else "sd_backup"
            dirs, files = b.walk("/sd", progress=lambda nd, nf: print("\r  scanning… %d folders, %d files" % (nd, nf), end=""))
            total = sum(s for _, s in files)
            print("\n  %d files, %s" % (len(files), nbridge.human_size(total)))
            done = 0
            for remote, size in files:
                local = os.path.join(dest, remote[len("/sd/"):].replace("/", os.sep))
                os.makedirs(os.path.dirname(local), exist_ok=True)
                b.get(remote, local)
                done += size
                print("\r  %s / %s  %s" % (nbridge.human_size(done), nbridge.human_size(total), remote), end="")
            print("\n  saved to %s in %.0f s" % (dest, time.time() - t0))
        elif c[0] == "sd-restore":
            src = c[1]
            n = 0
            for root, _, names in os.walk(src):
                rel = os.path.relpath(root, src).replace(os.sep, "/")
                remote_dir = "/sd" if rel == "." else "/sd/" + rel
                if remote_dir != "/sd":
                    try:
                        b.mkdir(remote_dir)
                    except nbridge.BridgeError:
                        pass
                for name in names:
                    b.put(os.path.join(root, name), remote_dir + "/" + name)
                    n += 1
                    print("\r  %d files  %s" % (n, remote_dir + "/" + name), end="")
            print("\n  restored %d files in %.0f s" % (n, time.time() - t0))
        elif c[0] == "mirror-bench":
            secs = float(c[1]) if len(c) > 1 and c[1].replace(".", "").isdigit() else 10.0
            scale = 2 if "half" in c else 1                 # `mirror-bench 10 half` selects the 2:1 downscaled mode
            seq, full, frames, none, byts, t_end = 0, True, 0, 0, 0, time.time() + secs
            biggest = 0
            while time.time() < t_end:
                final, raw = b.mirror_poll(seq, full=full, scale=scale)
                full = False
                if final.get("none"):
                    none += 1
                    time.sleep(0.05)
                    continue
                seq = final["seq"]
                frames += 1
                byts += int(final.get("raw", 0))
                biggest = max(biggest, int(final.get("raw", 0)))
                print("  frame %d: %dx%d at (%d,%d) raw %s%s" % (frames, final["w"], final["h"], final["x"], final["y"],
                                                                 nbridge.human_size(final.get("raw", 0)), " FULL" if final.get("full") else ""))
            print("%d frames + %d no-change polls in %.0f s -> %.1f fps of changes; %s raw total, biggest %s"
                  % (frames, none, secs, frames / secs, nbridge.human_size(byts), nbridge.human_size(biggest)))
        elif c[0] == "tail":
            b.log_cb = lambda l: print(l)
            print("-- live log on %s (Ctrl-C to stop) --" % port)
            while True:
                b.pump_log(1.0)
        else:
            sys.exit("unknown command %s" % c[0])
    except nbridge.BridgeError as e:
        sys.exit("bridge: %s" % e)
    except KeyboardInterrupt:
        pass
    finally:
        b.close()


if __name__ == "__main__":
    main()
