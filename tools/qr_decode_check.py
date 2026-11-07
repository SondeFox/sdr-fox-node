#!/usr/bin/env python3
# SPDX-License-Identifier: MIT OR Apache-2.0
"""Decode the JOIN QR screens and compare them with the expected payloads.

`make -C host screens` writes host/build/screens/qr_*.pbm (the canonical
128x64 frame, lit pixels white as on the panel) and, next to each, a
.payload file with the WIFI: string the screen should carry. This script
decodes every qr_*.pbm with zxing-cpp and checks the text.

Needs only the standard library to run; decoding needs the optional
zxing-cpp and Pillow packages (pip install zxing-cpp pillow). Without them
it validates the files and reports the decode as skipped (exit 0).

Usage: tools/qr_decode_check.py [SCREENS_DIR]
"""
import glob
import os
import sys


def read_pbm(path):
    """Returns (width, height, rows) for a binary P4 file; rows[y][x] is True when lit (white)."""
    with open(path, "rb") as f:
        data = f.read()
    fields, pos = [], 0
    while len(fields) < 3:
        while data[pos:pos + 1].isspace():
            pos += 1
        if data[pos:pos + 1] == b"#":
            while data[pos:pos + 1] not in (b"\n", b""):
                pos += 1
            continue
        start = pos
        while not data[pos:pos + 1].isspace():
            pos += 1
        fields.append(data[start:pos])
    pos += 1  # the single whitespace after the height
    if fields[0] != b"P4":
        raise ValueError(f"{path}: not a binary PBM")
    w, h = int(fields[1]), int(fields[2])
    stride = (w + 7) // 8
    if len(data) - pos < stride * h:
        raise ValueError(f"{path}: truncated")
    rows = []
    for y in range(h):
        line = data[pos + y * stride: pos + (y + 1) * stride]
        # PBM bit 1 is black; the screens are written with lit = white (bit 0).
        rows.append([not (line[x >> 3] >> (7 - (x & 7))) & 1 for x in range(w)])
    return w, h, rows


def decode(rows, scale):
    from PIL import Image  # optional
    import zxingcpp  # optional

    h, w = len(rows), len(rows[0])
    img = Image.new("L", (w, h))
    img.putdata([255 if lit else 0 for row in rows for lit in row])
    if scale != 1:
        img = img.resize((w * scale, h * scale), Image.NEAREST)
    return [r.text for r in zxingcpp.read_barcodes(img)]


def main():
    here = os.path.dirname(os.path.abspath(__file__))
    screens = sys.argv[1] if len(sys.argv) > 1 else os.path.join(here, "..", "host", "build", "screens")
    files = sorted(glob.glob(os.path.join(screens, "qr_*.pbm")))
    if not files:
        print(f"no qr_*.pbm in {screens}: run 'make -C host screens' first")
        return 1
    try:
        import zxingcpp  # noqa: F401
        from PIL import Image  # noqa: F401
        can_decode = True
    except ImportError as e:
        can_decode = False
        print(f"skip decode: {e.name} is not importable (pip install zxing-cpp pillow)")
    bad = 0
    for path in files:
        name = os.path.basename(path)
        w, h, rows = read_pbm(path)
        with open(path[:-4] + ".payload", encoding="utf-8") as f:
            want = f.read()
        if (w, h) != (128, 64):
            print(f"FAIL {name}: {w}x{h}, want 128x64")
            bad += 1
            continue
        # The field (x 0-64) is lit around the code, x 65 is the dark gap.
        if not all(rows[y][0] for y in range(h)) or any(rows[y][65] for y in range(h)):
            print(f"FAIL {name}: field or gap not as drawn")
            bad += 1
            continue
        if not can_decode:
            print(f"ok   {name}: valid frame (decode skipped), expect {want!r}")
            continue
        # As rendered (1x), and enlarged without resampling (4x).
        results = {scale: decode(rows, scale) for scale in (1, 4)}
        for scale, got in results.items():
            if got == [want]:
                print(f"ok   {name} at {scale}x: {got[0]!r}")
            else:
                print(f"FAIL {name} at {scale}x: got {got!r}, want {want!r}")
                bad += 1
    print("QR decode check:", "FAILED" if bad else "passed")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
