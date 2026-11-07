#!/usr/bin/env python3
# SPDX-License-Identifier: MIT OR Apache-2.0
"""Spur survey over rtl_tcp, to compare two hardware states (e.g. the X1's GPS
module on and off).

  spur_survey.py sweep --host 192.168.7.1 --label gps-off --out off.json \\
      [--band 863e6:928e6:200e3 ...] [--lines 864e6,896e6,928e6]
  spur_survey.py compare off.json on.json [more.json ...]

sweep: steps the centre frequency through each --band (start:stop:step, Hz),
drops --settle seconds after every retune (a new LR2021 session), captures
--seconds of cu8 at 250 kS/s and averages a 4096-point Hann spectrum
(61 Hz bins). Peaks more than --thresh dB over the capture's median bin,
away from DC (+-250 Hz) and the band edges (outer 10 %), are spurs. Levels
are dBFS per bin (a full-scale cu8 tone is 0 dBFS). Gain is held fixed: a
manual rtl_tcp gain (--gain, tenths of a dB) and, for the time of the sweep,
a fixed digital scale (iq_shift, set over HTTP and put back afterwards), so
levels compare between runs.

--lines: longer captures centred on known lines (default the 16 MHz
multiples in 863-928 MHz), reporting the strongest peak within +-10 kHz with
sub-bin interpolation: the line's offset from nominal and its level, and
every peak within 10 kHz (in ppm of the line, which groups lines by the
clock that makes them).

compare: matches spurs by absolute frequency (within --tol Hz) and prints
counts, the spurs only one run has, and level changes of the common ones.

ab: switches a 0/1 setting (default gps) back and forth over HTTP on one
rtl_tcp connection and, in each state, measures the strongest peak within
--win Hz of each --at frequency (Hz; capture centred --center-off away so the
point is off DC). Alternating states minutes apart separates a real effect
from drift and from signals that come and go:

  spur_survey.py ab --at 928004600,892269620 --cycles 3

Standard library plus numpy.
"""
import argparse
import json
import socket
import struct
import sys
import time
import urllib.request

import numpy as np

RATE = 250000
NFFT = 4096


# ------------------------------------------------------------------ node
def http_json(host, path, body=None):
    req = urllib.request.Request(f"http://{host}{path}", data=body.encode() if body is not None else None,
                                 method="POST" if body is not None else "GET")
    with urllib.request.urlopen(req, timeout=5) as r:
        return json.loads(r.read())


def cmd(s, c, v):
    s.sendall(struct.pack(">BI", c, v & 0xFFFFFFFF))


GAPS = []


def recv_bytes(s, n, patience=15.0):
    """n bytes; a pause in the stream (a failed LR2021 session is retried by
    the node) is waited out up to `patience` seconds and recorded."""
    buf = bytearray()
    while len(buf) < n:
        t0 = time.monotonic()
        while True:
            try:
                d = s.recv(min(65536, n - len(buf)))
                break
            except socket.timeout:
                if time.monotonic() - t0 > patience:
                    sys.exit(f"no data for {patience:g} s")
        if not d:
            sys.exit("server closed the connection")
        if time.monotonic() - t0 > 1.0:
            GAPS.append(round(time.monotonic() - t0, 1))
        buf += d
    return bytes(buf)


def drain(s, seconds):
    end = time.monotonic() + seconds
    while time.monotonic() < end:
        try:
            if not s.recv(65536):
                sys.exit("server closed the connection")
        except socket.timeout:
            pass


# -------------------------------------------------------------- spectrum
def spectrum(raw):
    a = np.frombuffer(raw[: len(raw) // 2 * 2], dtype=np.uint8).astype(np.float32)
    iq = (a[0::2] - 127.5) + 1j * (a[1::2] - 127.5)
    w = np.hanning(NFFT).astype(np.float32)
    frames = iq[: iq.size // NFFT * NFFT].reshape(-1, NFFT) * w
    p = np.mean(np.abs(np.fft.fftshift(np.fft.fft(frames, axis=1), axes=1)) ** 2, axis=0)
    p = (p / (float(w.sum()) * 127.5) ** 2).astype(np.float64)  # a full-scale tone -> 1.0 (0 dBFS)
    clipped = int(np.count_nonzero((a == 0) | (a == 255)))
    return p, clipped, iq.size


def interp(p, k):
    if 0 < k < len(p) - 1:
        y0, y1, y2 = np.log(p[k - 1]), np.log(p[k]), np.log(p[k + 1])
        den = y0 - 2 * y1 + y2
        return float(0.5 * (y0 - y2) / den) if den else 0.0
    return 0.0


def bin_hz(k, d=0.0):
    return float((k + d - NFFT // 2) * RATE / NFFT)


def find_spurs(p, thresh_db):
    floor = float(np.median(p))
    offs = (np.arange(NFFT) - NFFT // 2) * RATE / NFFT
    ok = (np.abs(offs) > 250) & (np.abs(offs) < 0.45 * RATE)
    lim = floor * 10 ** (thresh_db / 10)
    out = []
    for k in np.nonzero(ok & (p > lim))[0]:
        lo, hi = max(0, k - 4), min(NFFT, k + 5)
        if p[k] < p[lo:hi].max():
            continue  # not the local maximum
        d = interp(p, int(k))
        out.append({"off_hz": round(bin_hz(int(k), d), 1), "dbfs": round(float(10 * np.log10(p[k])), 1),
                    "over_floor_db": round(float(10 * np.log10(p[k] / floor)), 1)})
    return floor, out


def parse_band(b):
    start, stop, step = (float(x) for x in b.split(":"))
    n = int(round((stop - start) / step))
    return [int(round(start + i * step)) for i in range(n + 1)]


# ----------------------------------------------------------------- sweep
def sweep(a):
    status0 = http_json(a.host, "/api/status")
    cfg0 = http_json(a.host, "/api/config")
    restore = None
    if a.iq_shift is not None and cfg0.get("iq_shift") != a.iq_shift:
        restore = cfg0["iq_shift"]
        r = http_json(a.host, "/api/config", f"iq_shift={a.iq_shift}")
        if not r.get("ok"):
            sys.exit(f"could not set iq_shift: {r}")
    s = socket.create_connection((a.host, a.port), timeout=5)
    s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
    s.settimeout(2.0)
    hdr = recv_bytes(s, 12)
    if hdr[:4] != b"RTL0":
        sys.exit(f"not an rtl_tcp server: {hdr!r}")
    cmd(s, 0x02, RATE)
    cmd(s, 0x03, 1)
    cmd(s, 0x04, a.gain)
    nbytes = 2 * int(RATE * a.seconds)
    caps = []
    freqs = [f for b in a.band for f in parse_band(b)]
    t0 = time.monotonic()
    try:
        # The first session after connecting and setting the gain needs
        # longer than a retune to settle.
        cmd(s, 0x01, freqs[0] if freqs else a.lines[0])
        drain(s, 1.5)
        for i, f in enumerate(freqs):
            cmd(s, 0x01, f)
            drain(s, a.settle)
            gaps0 = len(GAPS)
            p, clipped, n = spectrum(recv_bytes(s, nbytes))
            if len(GAPS) > gaps0:
                # The capture spans a session restart: take a fresh one.
                print(f"   {f / 1e6:.3f} MHz: stream paused {GAPS[-1]} s, capturing again", flush=True)
                drain(s, a.settle)
                p, clipped, n = spectrum(recv_bytes(s, nbytes))
            floor, spurs = find_spurs(p, a.thresh)
            caps.append({"center_hz": f, "floor_dbfs": round(float(10 * np.log10(floor)), 2), "clipped": clipped,
                         "spurs": spurs})
            if a.verbose or spurs:
                txt = ", ".join(f"{x['off_hz'] / 1e3:+.3f} kHz {x['dbfs']:.1f} dBFS (+{x['over_floor_db']:.0f})"
                                for x in sorted(spurs, key=lambda x: -x["dbfs"])[:4])
                print(f"[{i + 1}/{len(freqs)}] {f / 1e6:.3f} MHz floor {10 * np.log10(floor):.1f}: {txt}",
                      flush=True)
        lines = []
        for f in a.lines:
            cmd(s, 0x01, f)
            drain(s, a.settle)
            p, clipped, n = spectrum(recv_bytes(s, 2 * int(RATE * a.line_seconds)))
            floor = float(np.median(p))
            offs = (np.arange(NFFT) - NFFT // 2) * RATE / NFFT
            m = (np.abs(offs) > 250) & (np.abs(offs) < 10000)
            k = int(np.argmax(np.where(m, p, 0)))
            d = interp(p, k)
            near = sorted((x for x in find_spurs(p, a.thresh)[1] if abs(x["off_hz"]) < 10000),
                          key=lambda x: -x["dbfs"])[:5]
            lines.append({"line_hz": f, "off_hz": round(bin_hz(k, d), 1), "dbfs": round(float(10 * np.log10(p[k])), 1),
                          "over_floor_db": round(float(10 * np.log10(p[k] / floor)), 1), "near": near})
            print(f"line {f / 1e6:.3f} MHz: {bin_hz(k, d):+.1f} Hz, {10 * np.log10(p[k]):.1f} dBFS "
                  f"({10 * np.log10(p[k] / floor):.1f} dB over floor); peaks within 10 kHz: "
                  + ", ".join(f"{x['off_hz']:+.0f} Hz {x['dbfs']:.1f}" for x in near), flush=True)
    finally:
        s.close()
        time.sleep(0.3)
        status1 = http_json(a.host, "/api/status")
        if restore is not None:
            http_json(a.host, "/api/config", f"iq_shift={restore}")
    out = {"label": a.label, "time": time.strftime("%Y-%m-%dT%H:%M:%S%z"), "gain_tenth_db": a.gain,
           "iq_shift": a.iq_shift, "seconds": a.seconds, "thresh_db": a.thresh, "rbw_hz": RATE / NFFT,
           "elapsed_s": round(time.monotonic() - t0, 1), "gaps_s": GAPS, "status_before": status0, "status_after": status1,
           "captures": caps, "lines": lines}
    with open(a.out, "w") as fh:
        json.dump(out, fh, indent=1)
    n = sum(len(c["spurs"]) for c in caps)
    g = status1.get("gps")
    print(f"{a.label}: {len(caps)} captures, {n} spur detections, losses "
          f"{status1['lr2021']['losses'] - status0['lr2021']['losses']}, gps {g} -> {a.out}")


# --------------------------------------------------------------- compare
def unique_spurs(run):
    """Absolute-frequency spur list, overlapping captures merged (strongest kept)."""
    pts = sorted(({"hz": c["center_hz"] + x["off_hz"], **x, "center_hz": c["center_hz"]}
                  for c in run["captures"] for x in c["spurs"]), key=lambda x: x["hz"])
    out = []
    for x in pts:
        if out and abs(x["hz"] - out[-1]["hz"]) < 300:
            if x["dbfs"] > out[-1]["dbfs"]:
                out[-1] = x
            continue
        out.append(x)
    return out


def compare(a):
    runs = []
    for path in a.files:
        with open(path) as fh:
            runs.append(json.load(fh))
    base = runs[0]
    for r in runs:
        u = unique_spurs(r)
        floors = [c["floor_dbfs"] for c in r["captures"]]
        g = r["status_after"].get("gps", {})
        print(f"{r['label']}: {len(r['captures'])} captures, {len(u)} distinct spurs, "
              f"median floor {np.median(floors):.1f} dBFS/bin, gps on={g.get('on')} "
              f"sentences={g.get('sentences')}")
        for ln in r.get("lines", []):
            print(f"   line {ln['line_hz'] / 1e6:.3f} MHz: {ln['off_hz']:+.1f} Hz, {ln['dbfs']:.1f} dBFS, "
                  f"{ln['over_floor_db']:.1f} dB over floor")
            near = ln.get("near", [])
            if near:
                print("      peaks within 10 kHz (offset, ppm of the line, dBFS): "
                      + ", ".join(f"{x['off_hz']:+.0f} Hz {x['off_hz'] / ln['line_hz'] * 1e6:+.2f} ppm "
                                  f"{x['dbfs']:.1f}" for x in near))
    bu = unique_spurs(base)
    for r in runs[1:]:
        ru = unique_spurs(r)
        print(f"\n== {base['label']} vs {r['label']} (match within {a.tol:g} Hz)")
        used = set()
        common, only_b = [], []
        for x in bu:
            j = min(range(len(ru)), key=lambda j: abs(ru[j]["hz"] - x["hz"]), default=None)
            if j is not None and j not in used and abs(ru[j]["hz"] - x["hz"]) <= a.tol:
                used.add(j)
                common.append((x, ru[j]))
            else:
                only_b.append(x)
        only_r = [y for j, y in enumerate(ru) if j not in used]
        d = [y["dbfs"] - x["dbfs"] for x, y in common]
        print(f"common {len(common)}" + (f", level change median {np.median(d):+.1f} dB, "
                                        f"range {min(d):+.1f}..{max(d):+.1f} dB" if d else ""))
        for title, lst in ((f"only in {base['label']}", only_b), (f"only in {r['label']}", only_r)):
            print(f"{title}: {len(lst)}")
            for x in sorted(lst, key=lambda x: -x["over_floor_db"])[: a.show]:
                print(f"   {x['hz'] / 1e6:12.6f} MHz  {x['dbfs']:6.1f} dBFS  +{x['over_floor_db']:.1f} dB")
        big = sorted(common, key=lambda xy: -abs(xy[1]["dbfs"] - xy[0]["dbfs"]))[: a.show]
        if big:
            print("largest level changes among common spurs:")
            for x, y in big:
                print(f"   {x['hz'] / 1e6:12.6f} MHz  {x['dbfs']:6.1f} -> {y['dbfs']:6.1f} dBFS "
                      f"({y['dbfs'] - x['dbfs']:+.1f}), shift {y['hz'] - x['hz']:+.0f} Hz")


# -------------------------------------------------------------------- ab
def ab(a):
    pts = [int(float(x)) for x in a.at.split(",") if x.strip()]
    cfg0 = http_json(a.host, "/api/config")
    if a.key not in cfg0:
        sys.exit(f"/api/config has no {a.key}")
    s = socket.create_connection((a.host, a.port), timeout=5)
    s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
    s.settimeout(2.0)
    if recv_bytes(s, 12)[:4] != b"RTL0":
        sys.exit("not an rtl_tcp server")
    cmd(s, 0x02, RATE)
    cmd(s, 0x03, 1)
    cmd(s, 0x04, a.gain)
    restore = cfg0.get("iq_shift")
    http_json(a.host, "/api/config", f"iq_shift={a.iq_shift}")
    offs = (np.arange(NFFT) - NFFT // 2) * RATE / NFFT
    rows = {}
    try:
        for cyc in range(a.cycles):
            for state in (1, 0):
                r = http_json(a.host, "/api/config", f"{a.key}={state}")
                if not r.get("ok"):
                    sys.exit(f"could not set {a.key}: {r}")
                drain(s, a.wait)
                st = http_json(a.host, "/api/status")
                for f in pts:
                    c = int(round(f - a.center_off))
                    cmd(s, 0x01, c)
                    drain(s, a.settle)
                    p, clipped, n = spectrum(recv_bytes(s, 2 * int(RATE * a.seconds)))
                    floor = float(np.median(p))
                    m = np.abs(offs - a.center_off) <= a.win
                    k = int(np.argmax(np.where(m, p, 0)))
                    off = bin_hz(k, interp(p, k)) - a.center_off
                    lvl = float(10 * np.log10(p[k]))
                    rows.setdefault(f, []).append((state, lvl, lvl - float(10 * np.log10(floor)), off))
                    print(f"cycle {cyc + 1} {a.key}={state} ({'gps' in st and st['gps'].get('sentences')} NMEA): "
                          f"{f / 1e6:.6f} MHz peak {off:+7.1f} Hz {lvl:6.1f} dBFS "
                          f"(+{lvl - 10 * np.log10(floor):.1f} dB)", flush=True)
    finally:
        s.close()
        time.sleep(0.3)
        http_json(a.host, "/api/config", f"iq_shift={restore}&{a.key}={cfg0[a.key]}")
    print(f"\nsummary ({a.key}=1 vs 0, {a.cycles} cycles; peak within {a.win:g} Hz):")
    for f, rr in rows.items():
        on = [x for x in rr if x[0] == 1]
        off = [x for x in rr if x[0] == 0]
        def fmt(v):
            return (f"{np.mean([x[1] for x in v]):6.1f} dBFS (+{np.mean([x[2] for x in v]):4.1f} dB, "
                    f"{min(x[1] for x in v):.1f}..{max(x[1] for x in v):.1f}), offset "
                    f"{np.mean([x[3] for x in v]):+7.1f} Hz")
        print(f"  {f / 1e6:.6f} MHz  on: {fmt(on)}\n  {'':14s}off: {fmt(off)}")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="mode", required=True)
    sw = sub.add_parser("sweep")
    sw.add_argument("--host", default="192.168.7.1")
    sw.add_argument("--port", type=int, default=1234)
    sw.add_argument("--label", required=True)
    sw.add_argument("--out", required=True)
    sw.add_argument("--band", action="append", help="start:stop:step in Hz (repeatable)")
    sw.add_argument("--lines", default="864e6,880e6,896e6,912e6,928e6", help="comma list of Hz, or empty")
    sw.add_argument("--gain", type=int, default=475, help="manual gain, tenths of a dB (default 47.5 = step 12)")
    sw.add_argument("--iq-shift", type=int, default=2, help="fixed digital scale during the sweep (int16 >> n)")
    sw.add_argument("--seconds", type=float, default=0.5)
    sw.add_argument("--line-seconds", type=float, default=2.0)
    sw.add_argument("--settle", type=float, default=0.25)
    sw.add_argument("--thresh", type=float, default=10.0)
    sw.add_argument("-v", "--verbose", action="store_true")
    cp = sub.add_parser("compare")
    cp.add_argument("files", nargs="+")
    cp.add_argument("--tol", type=float, default=1000.0)
    cp.add_argument("--show", type=int, default=15)
    ab_ = sub.add_parser("ab")
    ab_.add_argument("--host", default="192.168.7.1")
    ab_.add_argument("--port", type=int, default=1234)
    ab_.add_argument("--key", default="gps")
    ab_.add_argument("--at", required=True, help="comma list of Hz")
    ab_.add_argument("--center-off", type=float, default=20000.0)
    ab_.add_argument("--win", type=float, default=1000.0)
    ab_.add_argument("--cycles", type=int, default=3)
    ab_.add_argument("--wait", type=float, default=10.0)
    ab_.add_argument("--seconds", type=float, default=1.0)
    ab_.add_argument("--settle", type=float, default=0.25)
    ab_.add_argument("--gain", type=int, default=475)
    ab_.add_argument("--iq-shift", type=int, default=2)
    a = ap.parse_args()
    if a.mode == "ab":
        ab(a)
    elif a.mode == "sweep":
        a.band = a.band or ["863e6:928e6:200e3"]
        a.lines = [int(float(x)) for x in a.lines.split(",") if x.strip()]
        sweep(a)
    else:
        compare(a)


if __name__ == "__main__":
    main()
