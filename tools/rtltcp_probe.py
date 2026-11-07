#!/usr/bin/env python3
# SPDX-License-Identifier: MIT OR Apache-2.0
"""Minimal rtl_tcp client for checking an SDR-FOX node (or any rtl_tcp server).

  rtltcp_probe.py --host 192.168.4.1 --freq 403000000 --rate 250000 --seconds 10 \
                  [--out capture.cu8] [--cf32 capture.cf32] [--ppm 0] [--gain auto|<tenths dB>]

Prints the greeting, then per-second throughput and the measured sample rate
(bytes received / wall time / 2), which must match --rate for a client to
decode correctly. Optionally saves the stream as cu8 and/or cf32 (the latter
feeds straight into decoders such as libsonde's sonde_replay).
Standard library only; numpy is used for --cf32 and the power summary if present.
"""
import argparse
import socket
import struct
import sys
import time

CMD_FREQ, CMD_RATE, CMD_GAIN_MODE, CMD_GAIN, CMD_PPM = 0x01, 0x02, 0x03, 0x04, 0x05
TUNERS = {0: "unknown", 1: "E4000", 2: "FC0012", 3: "FC0013", 4: "FC2580", 5: "R820T", 6: "R828D"}


def cmd(sock, c, v):
    sock.sendall(struct.pack(">BI", c, v & 0xFFFFFFFF))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--host", default="192.168.4.1")
    ap.add_argument("--port", type=int, default=1234)
    ap.add_argument("--freq", type=int, default=403000000)
    ap.add_argument("--rate", type=int, default=250000)
    ap.add_argument("--seconds", type=float, default=10.0)
    ap.add_argument("--ppm", type=int, default=0)
    ap.add_argument("--gain", default="auto")
    ap.add_argument("--out", help="save raw cu8")
    ap.add_argument("--cf32", help="save as complex float32")
    a = ap.parse_args()

    s = socket.create_connection((a.host, a.port), timeout=5)
    s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
    g = b""
    while len(g) < 12:
        chunk = s.recv(12 - len(g))
        if not chunk:
            sys.exit("connection closed before greeting")
        g += chunk
    if g[:4] != b"RTL0":
        sys.exit(f"not an rtl_tcp server: {g!r}")
    tuner, ngain = struct.unpack(">II", g[4:])
    print(f"greeting: tuner={TUNERS.get(tuner, tuner)} gains={ngain}")

    cmd(s, CMD_RATE, a.rate)
    cmd(s, CMD_FREQ, a.freq)
    if a.ppm:
        cmd(s, CMD_PPM, a.ppm)
    if a.gain == "auto":
        cmd(s, CMD_GAIN_MODE, 0)
    else:
        cmd(s, CMD_GAIN_MODE, 1)
        cmd(s, CMD_GAIN, int(a.gain))

    out = open(a.out, "wb") if a.out else None
    keep = bytearray() if a.cf32 else None
    total = 0
    t0 = time.monotonic()
    last = t0
    last_total = 0
    gaps = 0
    while True:
        now = time.monotonic()
        if now - t0 >= a.seconds:
            break
        try:
            data = s.recv(65536)
        except socket.timeout:
            gaps += 1
            print("  read timeout (stall)")
            continue
        if not data:
            print("server closed the connection")
            break
        total += len(data)
        if out:
            out.write(data)
        if keep is not None:
            keep += data
        if now - last >= 1.0:
            rate = (total - last_total) / 2 / (now - last)
            print(f"  {now - t0:5.1f} s  {(total - last_total) * 8 / (now - last) / 1e6:6.2f} Mbit/s  "
                  f"{rate / 1e3:8.2f} kS/s")
            last, last_total = now, total
    elapsed = time.monotonic() - t0
    s.close()
    if out:
        out.close()
    meas = total / 2 / elapsed
    print(f"received {total} bytes in {elapsed:.2f} s: {meas:.0f} S/s "
          f"({(meas - a.rate) / a.rate * 1e6:+.0f} ppm vs requested {a.rate}), stalls={gaps}")
    try:
        import numpy as np
    except ImportError:
        if a.cf32:
            sys.exit("--cf32 needs numpy")
        return
    if keep is not None or out:
        raw = np.frombuffer(bytes(keep) if keep is not None else open(a.out, "rb").read(), dtype=np.uint8)
        raw = raw[: raw.size // 2 * 2]
        x = (raw.astype(np.float32) - 127.5) / 127.5
        iq = x[0::2] + 1j * x[1::2]
        rails = np.mean((raw == 0) | (raw == 255))
        print(f"mean |x|={np.mean(np.abs(iq)):.3f}  rail fraction={rails * 100:.2f}%")
        if iq.size > 4096:
            n = 4096
            frames = iq[: iq.size // n * n].reshape(-1, n) * np.hanning(n)
            p = np.mean(np.abs(np.fft.fftshift(np.fft.fft(frames, axis=1), axes=1)) ** 2, axis=0)
            k = int(np.argmax(p))
            print(f"strongest spectral peak: {(k - n // 2) * a.rate / n / 1e3:+.2f} kHz from centre, "
                  f"{10 * np.log10(p[k] / np.median(p)):.1f} dB over median")
        if a.cf32:
            x.astype(np.float32).tofile(a.cf32)
            print(f"wrote {a.cf32}")


if __name__ == "__main__":
    main()
