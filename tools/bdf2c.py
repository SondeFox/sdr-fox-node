#!/usr/bin/env python3
# SPDX-License-Identifier: MIT OR Apache-2.0
"""Convert a monospace BDF bitmap font to a C header (ASCII 32..126 by default).

Usage:
  python3 -I bdf2c.py FONT.bdf OUT.h --name font6x10 [--layout col|row]
                      [--first 32] [--last 126] [--source-url URL] [--preview]

Cell: width = FONTBOUNDINGBOX width (every converted glyph must have
DWIDTH == that width), height = FONT_ASCENT + FONT_DESCENT. Row 0 is the top
of the cell; the baseline is between rows ASCENT-1 and ASCENT.

Layouts (one glyph = BYTES_PER_GLYPH consecutive bytes, glyphs in code order):
  col (default): column-major, SSD1306 page style. For each column x = 0..W-1,
                 ceil(H/8) bytes; byte k of a column holds rows 8k..8k+7 with
                 bit 0 (LSB) = the upper row. Byte offset = x*ceil(H/8) + k.
  row          : row-major. For each row y = 0..H-1, ceil(W/8) bytes; bit 7
                 (MSB) of byte 0 = the leftmost pixel. Byte offset = y*ceil(W/8) + k.

Only the Python standard library is used; the BDF is parsed as text.
"""
import argparse
import hashlib
import os
import sys


def parse_bdf(path):
    props = {}
    glyphs = {}
    fbb = None
    font_name = None
    with open(path, "r", encoding="latin-1") as f:
        lines = f.read().splitlines()
    i = 0
    in_props = False
    while i < len(lines):
        line = lines[i].strip()
        if line.startswith("FONT ") and font_name is None:
            font_name = line[5:].strip()
        elif line.startswith("FONTBOUNDINGBOX"):
            fbb = tuple(int(v) for v in line.split()[1:5])
        elif line.startswith("STARTPROPERTIES"):
            in_props = True
        elif line.startswith("ENDPROPERTIES"):
            in_props = False
        elif in_props:
            key, _, val = line.partition(" ")
            val = val.strip()
            if val.startswith('"') and val.endswith('"'):
                val = val[1:-1].replace('""', '"')
            props[key] = val
        elif line.startswith("STARTCHAR"):
            g = {"name": line[9:].strip()}
            i += 1
            while not lines[i].startswith("BITMAP"):
                parts = lines[i].split()
                if parts[0] == "ENCODING":
                    g["enc"] = int(parts[1])
                elif parts[0] == "DWIDTH":
                    g["dwidth"] = int(parts[1])
                elif parts[0] == "BBX":
                    g["bbx"] = tuple(int(v) for v in parts[1:5])
                i += 1
            i += 1
            rows = []
            while not lines[i].startswith("ENDCHAR"):
                rows.append(lines[i].strip())
                i += 1
            g["rows"] = rows
            if g.get("enc", -1) >= 0:
                glyphs[g["enc"]] = g
        i += 1
    return font_name, fbb, props, glyphs


def render_cell(g, cell_w, cell_h, ascent):
    """Return cell_h x cell_w list of 0/1, plus number of clipped set pixels."""
    bw, bh, bx, by = g["bbx"]
    cell = [[0] * cell_w for _ in range(cell_h)]
    clipped = 0
    for r, hexrow in enumerate(g["rows"][:bh]):
        nbits = len(hexrow) * 4
        val = int(hexrow, 16) if hexrow else 0
        for c in range(bw):
            if not (val >> (nbits - 1 - c)) & 1:
                continue
            # glyph row r (0 = top of its bbx) sits at baseline-relative y:
            y_base = by + bh - 1 - r
            cy = ascent - 1 - y_base
            cx = bx + c
            if 0 <= cx < cell_w and 0 <= cy < cell_h:
                cell[cy][cx] = 1
            else:
                clipped += 1
    return cell, clipped


def pack(cell, w, h, layout):
    out = []
    if layout == "col":
        for x in range(w):
            for k in range((h + 7) // 8):
                b = 0
                for bit in range(8):
                    y = 8 * k + bit
                    if y < h and cell[y][x]:
                        b |= 1 << bit
                out.append(b)
    else:
        for y in range(h):
            for k in range((w + 7) // 8):
                b = 0
                for bit in range(8):
                    x = 8 * k + bit
                    if x < w and cell[y][x]:
                        b |= 0x80 >> bit
                out.append(b)
    return out


def c_char_comment(code):
    ch = chr(code)
    if ch == "\\":
        return "'\\\\'"
    if ch == "*":
        return "'*'"
    return "'%s'" % ch


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("bdf")
    ap.add_argument("out")
    ap.add_argument("--name", required=True, help="C identifier prefix, e.g. font6x10")
    ap.add_argument("--layout", choices=("col", "row"), default="col")
    ap.add_argument("--first", type=int, default=32)
    ap.add_argument("--last", type=int, default=126)
    ap.add_argument("--source-url", default="")
    ap.add_argument("--preview", action="store_true", help="print every glyph as ASCII art to stderr")
    a = ap.parse_args()

    raw = open(a.bdf, "rb").read()
    sha = hashlib.sha256(raw).hexdigest()
    font_name, fbb, props, glyphs = parse_bdf(a.bdf)
    if fbb is None:
        sys.exit("no FONTBOUNDINGBOX")
    cell_w = fbb[0]
    ascent = int(props.get("FONT_ASCENT", fbb[1] + fbb[3]))
    descent = int(props.get("FONT_DESCENT", -fbb[3]))
    cell_h = ascent + descent
    default_char = int(props.get("DEFAULT_CHAR", "-1"))
    copyright_ = props.get("COPYRIGHT", "")

    data = []
    problems = []
    previews = []
    for code in range(a.first, a.last + 1):
        g = glyphs.get(code)
        if g is None:
            problems.append("missing U+%04X, using DEFAULT_CHAR" % code)
            g = glyphs.get(default_char)
        if g is None:
            cell = [[0] * cell_w for _ in range(cell_h)]
            clipped = 0
        else:
            if g.get("dwidth", cell_w) != cell_w:
                problems.append("U+%04X DWIDTH %d != cell width %d" % (code, g["dwidth"], cell_w))
            cell, clipped = render_cell(g, cell_w, cell_h, ascent)
            if clipped:
                problems.append("U+%04X: %d pixel(s) outside the cell were clipped" % (code, clipped))
        data.append((code, pack(cell, cell_w, cell_h, a.layout)))
        previews.append((code, cell))

    bpg = len(data[0][1])
    total = bpg * len(data)
    N = a.name.upper()
    if a.layout == "col":
        layout_doc = ("column-major: for x = 0..%d, %d byte(s) per column; byte k holds rows 8k..8k+7,\n"
                      " *   bit 0 (LSB) = upper row. Byte index = glyph*%d + x*%d + k." % (
                          cell_w - 1, (cell_h + 7) // 8, bpg, (cell_h + 7) // 8))
    else:
        layout_doc = ("row-major: for y = 0..%d, %d byte(s) per row; bit 7 (MSB) of byte 0 = leftmost pixel.\n"
                      " *   Byte index = glyph*%d + y*%d + k." % (cell_h - 1, (cell_w + 7) // 8, bpg, (cell_w + 7) // 8))

    o = []
    o.append("// Generated by bdf2c.py -- do not edit by hand.")
    o.append("/*")
    o.append(" * Source : %s%s" % (os.path.basename(a.bdf), (" <" + a.source_url + ">") if a.source_url else ""))
    o.append(" * sha256 : %s" % sha)
    o.append(" * FONT   : %s" % font_name)
    o.append(" * Licence: BDF COPYRIGHT property: \"%s\"" % copyright_)
    o.append(" *          (X.Org misc-misc COPYING: \"Public domain font.  Share and enjoy.\")")
    o.append(" * Cell   : %d x %d px (ascent %d, descent %d), chars %d..%d, %d bytes/glyph, %d bytes total." % (
        cell_w, cell_h, ascent, descent, a.first, a.last, bpg, total))
    o.append(" * Layout : " + layout_doc)
    o.append(" */")
    o.append("#pragma once")
    o.append("#include <stdint.h>")
    o.append("")
    o.append("#define %s_WIDTH %d" % (N, cell_w))
    o.append("#define %s_HEIGHT %d" % (N, cell_h))
    o.append("#define %s_ASCENT %d" % (N, ascent))
    o.append("#define %s_FIRST %d" % (N, a.first))
    o.append("#define %s_LAST %d" % (N, a.last))
    o.append("#define %s_BYTES_PER_GLYPH %d" % (N, bpg))
    o.append("#define %s_COLUMN_MAJOR %d" % (N, 1 if a.layout == "col" else 0))
    o.append("")
    o.append("static const uint8_t %s[%d] = {" % (a.name, total))
    for code, bs in data:
        o.append("    " + ",".join("0x%02x" % b for b in bs) + ",  /* 0x%02x %s */" % (code, c_char_comment(code)))
    o.append("};")
    o.append("")
    with open(a.out, "w", encoding="ascii") as f:
        f.write("\n".join(o))

    print("%s: %s cell %dx%d, %d glyphs, %d bytes/glyph, %d bytes, layout=%s" % (
        a.out, font_name, cell_w, cell_h, len(data), bpg, total, a.layout))
    for p in problems:
        print("  note: " + p)
    if a.preview:
        for code, cell in previews:
            sys.stderr.write("0x%02x %r\n" % (code, chr(code)))
            for row in cell:
                sys.stderr.write("".join("#" if v else "." for v in row) + "\n")


if __name__ == "__main__":
    main()
