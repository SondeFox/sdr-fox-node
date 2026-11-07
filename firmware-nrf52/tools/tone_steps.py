#!/usr/bin/env python3
# SPDX-License-Identifier: MIT OR Apache-2.0
"""Retune check over rtl_tcp: step the centre frequency around a known
spectral line and measure where the line lands in each capture.

  tone_steps.py --host 192.168.7.1 --line 928000000 [--step 20000] [--n 2]

For each centre f = line + k*step (k = -n..n) it sets the frequency, drops
the first --settle seconds (the node starts a new LR2021 session per retune),
captures --seconds of cu8 at 250 kS/s and finds the strongest peak. A working
retune puts the line at (line - f): -40, -20, 0, +20, +40 kHz for the
defaults. The sign of the offsets also shows the spectrum orientation
(+offset = +frequency means not mirrored).

The LR2021's own 32 MHz reference makes lines at multiples of 32 MHz
(416, 448, ... 896, 928 MHz), which is what the W12 was checked with.
Standard library plus numpy.
"""
import argparse
import socket
import struct
import sys
import time

import numpy as np

RATE = 250000


def cmd(s, c, v):
    s.sendall(struct.pack(">BI", c, v & 0xFFFFFFFF))


def recv_for(s, seconds):
    end = time.monotonic() + seconds
    buf = bytearray()
    while time.monotonic() < end:
        try:
            d = s.recv(65536)
        except socket.timeout:
            continue
        if not d:
            sys.exit("server closed the connection")
        buf += d
    return bytes(buf)


def peak(raw):
    a = np.frombuffer(raw[: len(raw) // 2 * 2], dtype=np.uint8).astype(np.float32)
    iq = (a[0::2] - 127.5) + 1j * (a[1::2] - 127.5)
    iq -= iq.mean()
    n = 8192
    frames = iq[: iq.size // n * n].reshape(-1, n) * np.hanning(n)
    p = np.mean(np.abs(np.fft.fftshift(np.fft.fft(frames, axis=1), axes=1)) ** 2, axis=0)
    p[n // 2 - 2 : n // 2 + 3] = np.median(p)  # ignore residual DC
    k = int(np.argmax(p))
    # Parabolic interpolation around the bin.
    if 0 < k < n - 1:
        y0, y1, y2 = np.log(p[k - 1]), np.log(p[k]), np.log(p[k + 1])
        d = 0.5 * (y0 - y2) / (y0 - 2 * y1 + y2)
    else:
        d = 0.0
    f = (k + d - n // 2) * RATE / n
    return f, 10 * np.log10(p[k] / np.median(p)), iq.size


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--host", default="192.168.7.1")
    ap.add_argument("--port", type=int, default=1234)
    ap.add_argument("--line", type=int, default=928000000)
    ap.add_argument("--step", type=int, default=20000)
    ap.add_argument("--n", type=int, default=2)
    ap.add_argument("--settle", type=float, default=0.5)
    ap.add_argument("--seconds", type=float, default=2.0)
    ap.add_argument("--gain", type=int, default=-1, help="tenths of a dB; default: auto")
    a = ap.parse_args()
    s = socket.create_connection((a.host, a.port), timeout=5)
    s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
    s.settimeout(1.0)
    g = recv_for(s, 0.3)
    if g[:4] != b"RTL0":
        sys.exit(f"not an rtl_tcp server: {g[:12]!r}")
    cmd(s, 0x02, RATE)
    if a.gain < 0:
        cmd(s, 0x03, 0)
    else:
        cmd(s, 0x03, 1)
        cmd(s, 0x04, a.gain)
    print(f"line {a.line / 1e6:.6f} MHz, steps of {a.step / 1e3:g} kHz")
    worst = 0.0
    for k in range(-a.n, a.n + 1):
        f = a.line + k * a.step
        cmd(s, 0x01, f)
        recv_for(s, a.settle)
        raw = recv_for(s, a.seconds)
        got, snr, n = peak(raw)
        want = a.line - f
        err = got - want
        worst = max(worst, abs(err))
        print(f"  centre {f / 1e6:.6f} MHz: peak {got / 1e3:+8.3f} kHz (expected {want / 1e3:+8.3f}, "
              f"error {err:+7.1f} Hz), {snr:5.1f} dB over median, {n / a.seconds / 1e3:.1f} kS/s")
    s.close()
    print(f"worst error {worst:.1f} Hz")


if __name__ == "__main__":
    main()
