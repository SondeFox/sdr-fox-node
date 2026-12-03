#!/usr/bin/env python3
# SPDX-License-Identifier: MIT OR Apache-2.0
"""Drive and inspect the node's on-device UI over HTTP (docs/UI.md §14-15.8).

Standard library only. Default node: http://192.168.7.1 (USB); use
--base http://192.168.4.1 over Wi-Fi.

  ui_probe.py status                 panel, state, rows of the current screen
  ui_probe.py ev short|long|...|home post a classified event, print the screen
  ui_probe.py press MS               virtual press of MS ms through the debouncer
  ui_probe.py screen OUT.pbm         save the canonical frame (lit = white)
  ui_probe.py walk OUTDIR            HOME, then tap through every page, saving each
  ui_probe.py hold [MS]              press MS (1500) and print the hold feedback
  ui_probe.py isolation SECONDS      presses + page walks while counting LR2021
                                     FIFO losses and engine drops (stream separately)
"""
import argparse
import json
import os
import sys
import time
import urllib.error
import urllib.request


def http(base, path, data=None, timeout=5):
    req = urllib.request.Request(base + path, data=data.encode() if isinstance(data, str) else data,
                                 method="POST" if data is not None else "GET")
    try:
        with urllib.request.urlopen(req, timeout=timeout) as r:
            return r.status, r.read(), dict(r.headers)
    except urllib.error.HTTPError as e:
        return e.code, e.read(), dict(e.headers)


def get_json(base, path):
    code, body, _ = http(base, path)
    return code, json.loads(body.decode() or "null")


def show(ui):
    if not ui or "rows" not in ui:
        print(ui)
        return
    print("state %-22s panel %-6s addr 0x%02x i2c_errors %d  screen_on %s dimmed %s shift %d frame %d" % (
        ui["state"], ui["panel"], ui.get("addr", 0), ui.get("i2c_errors", 0), ui["screen_on"], ui["dimmed"],
        ui["shift"], ui["frame"]))
    inv = ui.get("inv_rows", 0)
    for r, row in enumerate(ui["rows"]):
        mark = "inv" if inv >> r & 1 else ("cells" if ui["inv_cells"][r] else "")
        print("  %s%d |%s| %s" % ("Y" if r < 2 else "B", r, row.replace("\x7f", "#"), mark))
    if ui.get("big"):
        print("  big: row %d %r%s" % (ui["big"]["row"], ui["big"]["text"], " grouped" if ui["big"]["grouped"] else ""))
    if ui.get("qr"):
        q = ui["qr"]
        print("  qr: v%d x%d at (%d,%d) %r" % (q["version"], q["scale"], q["x"], q["y"], q["payload"]))
    if ui.get("pending_restart"):
        print("  pending restart:", ", ".join(ui["pending_restart"]))


def cmd_status(a):
    code, ui = get_json(a.base, "/api/ui")
    if code != 200:
        sys.exit("no UI: %s %s" % (code, ui))
    show(ui)


def cmd_ev(a):
    code, body, _ = http(a.base, "/api/ui/press", "ev=" + a.name)
    if code != 200:
        sys.exit("%s %s" % (code, body.decode()))
    show(json.loads(body))


def cmd_press(a):
    code, body, _ = http(a.base, "/api/ui/press", "ms=%d" % a.ms)
    print(code, body.decode())


def save_screen(base, path):
    code, body, hdr = http(base, "/api/screen?fmt=pbm")
    if code != 200:
        sys.exit("screen: %s" % code)
    with open(path, "wb") as f:
        f.write(body)
    return hdr.get("X-UI-State", "?")


def cmd_screen(a):
    print(save_screen(a.base, a.out), "->", a.out)


MAX_PAGES = 8  # more than the carousel ever has (7 with TRACKER)


def cmd_walk(a):
    os.makedirs(a.outdir, exist_ok=True)
    http(a.base, "/api/ui/press", "ev=home")
    seen = []
    for i in range(MAX_PAGES):
        code, ui = get_json(a.base, "/api/ui")
        page = ui["page"]
        if page in seen:
            break
        seen.append(page)
        st = save_screen(a.base, os.path.join(a.outdir, "%d_%s.pbm" % (i, page)))
        print("%-6s %-14s |%s|" % (page, st, ui["rows"][0]))
        http(a.base, "/api/ui/press", "ev=short")
        time.sleep(0.1)
    http(a.base, "/api/ui/press", "ev=home")
    print("pages:", " -> ".join(seen))


def cmd_hold(a):
    http(a.base, "/api/ui/press", "ev=home")
    http(a.base, "/api/ui/press", "ev=short")  # WI-FI: a hold there opens a menu
    code, body, _ = http(a.base, "/api/ui/press", "ms=%d" % a.ms)
    if code != 200:
        sys.exit(body.decode())
    t0 = time.time()
    last = None
    while time.time() - t0 < a.ms / 1000 + 1.0:
        _, ui = get_json(a.base, "/api/ui")
        cur = (ui["hold"]["phase"], ui["rows"][1])
        if cur != last:
            print("%5.2f s  %-6s |%s|  %s" % (time.time() - t0, cur[0], cur[1].replace("\x7f", "#"), ui["state"]))
            last = cur
        time.sleep(0.05)
    http(a.base, "/api/ui/press", "ev=home")


def cmd_isolation(a):
    _, s0 = get_json(a.base, "/api/status")
    t0 = time.time()
    n = 0
    while time.time() - t0 < a.seconds:
        http(a.base, "/api/ui/press", "ev=home")
        # Once round the carousel: tap until HOME shows again (4 to 7 pages by
        # board and firmware), so the hold below lands on HOME (screen off).
        home = False
        for _ in range(MAX_PAGES):
            code, body, _ = http(a.base, "/api/ui/press", "ev=short")
            if code == 200 and json.loads(body).get("page") == "home":
                home = True
                break
        if not home:
            http(a.base, "/api/ui/press", "ev=home")
        code, _, _ = http(a.base, "/api/ui/press", "ms=2500")  # 20 Hz row-1 updates
        time.sleep(2.8)
        http(a.base, "/api/ui/press", "ev=home")
        n += 1
    _, s1 = get_json(a.base, "/api/status")
    print("cycles %d in %.0f s" % (n, time.time() - t0))
    print("lr2021 losses %d -> %d, engine blocks dropped %d -> %d, usb tx_drops %d -> %d" % (
        s0["lr2021"]["losses"], s1["lr2021"]["losses"], s0["blocks_dropped"], s1["blocks_dropped"],
        s0["usb"]["tx_drops"], s1["usb"]["tx_drops"]))
    _, ui = get_json(a.base, "/api/ui")
    print("i2c errors", ui.get("i2c_errors"), "panel", ui.get("panel"))


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--base", default="http://192.168.7.1")
    sub = p.add_subparsers(dest="cmd", required=True)
    sub.add_parser("status")
    e = sub.add_parser("ev")
    e.add_argument("name")
    pr = sub.add_parser("press")
    pr.add_argument("ms", type=int)
    sc = sub.add_parser("screen")
    sc.add_argument("out")
    w = sub.add_parser("walk")
    w.add_argument("outdir")
    h = sub.add_parser("hold")
    h.add_argument("ms", type=int, nargs="?", default=1500)
    i = sub.add_parser("isolation")
    i.add_argument("seconds", type=int)
    a = p.parse_args()
    {"status": cmd_status, "ev": cmd_ev, "press": cmd_press, "screen": cmd_screen, "walk": cmd_walk,
     "hold": cmd_hold, "isolation": cmd_isolation}[a.cmd](a)


if __name__ == "__main__":
    main()
