#!/usr/bin/env python3
# SPDX-License-Identifier: MIT OR Apache-2.0
"""Convert an Intel HEX file to UF2 for the Adafruit nRF52 bootloader.

  uf2conv.py app.hex -o app.uf2 [--family 0xADA52840]

UF2 format per https://github.com/microsoft/uf2 (512-byte blocks, 256 bytes
of payload each, family ID flag). Standard library only.
"""
import argparse
import struct
import sys

UF2_MAGIC0, UF2_MAGIC1, UF2_MAGIC_END = 0x0A324655, 0x9E5D5157, 0x0AB16F30
FLAG_FAMILY = 0x00002000


def read_hex(path):
    data, base = {}, 0
    with open(path) as f:
        for line in f:
            line = line.strip()
            if not line.startswith(":"):
                continue
            rec = bytes.fromhex(line[1:])
            n, addr, typ = rec[0], (rec[1] << 8) | rec[2], rec[3]
            payload = rec[4:4 + n]
            if (sum(rec) & 0xFF) != 0:
                sys.exit(f"bad checksum in {path}: {line}")
            if typ == 0:
                for i, b in enumerate(payload):
                    data[base + addr + i] = b
            elif typ == 2:
                base = ((payload[0] << 8) | payload[1]) << 4
            elif typ == 4:
                base = ((payload[0] << 8) | payload[1]) << 16
            elif typ == 1:
                break
    return data


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("hex")
    ap.add_argument("-o", "--out", required=True)
    ap.add_argument("--family", type=lambda s: int(s, 0), default=0xADA52840)
    a = ap.parse_args()
    data = read_hex(a.hex)
    if not data:
        sys.exit("empty hex")
    pages = sorted({addr & ~0xFF for addr in data})
    blocks = []
    for i, page in enumerate(pages):
        chunk = bytes(data.get(page + k, 0xFF) for k in range(256))
        hdr = struct.pack("<IIIIIIII", UF2_MAGIC0, UF2_MAGIC1, FLAG_FAMILY, page, 256, i, len(pages), a.family)
        blk = hdr + chunk + bytes(512 - 32 - 256 - 4) + struct.pack("<I", UF2_MAGIC_END)
        assert len(blk) == 512
        blocks.append(blk)
    with open(a.out, "wb") as f:
        f.write(b"".join(blocks))
    print(f"{a.out}: {len(blocks)} blocks, 0x{pages[0]:05x}-0x{pages[-1] + 255:05x}")


if __name__ == "__main__":
    main()
