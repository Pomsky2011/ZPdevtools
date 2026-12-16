#!/usr/bin/env python3
"""Checks a frame of the terminal example (examples/terminal built with -DSTATIC_TEST) pixel for pixel.

  check_terminal.py <build-dir> <frame.rgba>

The screen the example must show is known: build/expected.json (written by demo_text.py: [char, pair] for every cell) and the font sheet. This draws
it from those (a cell's glyph from the sheet, ink in the pair's foreground colour, the rest in its background colour; the colours come from the
set_colour() calls of examples/terminal/src/main.c) and compares the whole 24 x 8 cell box with the frame, then checks that everything outside the box is one
flat colour (the empty layers screen). Exit status 0 when every pixel matches."""
import collections
import json
import os
import re
import sys

from PIL import Image

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
BOX_COL, BOX_ROW = 4, 12                              # zpt_open(4, 12, ...) in main.c


def ex(v):
    return (v << 3) | (v >> 2)


def pal_rgb(n, table):
    r, g, b = table[n]
    return (ex(r), ex(g), ex(b), 255)


def main():
    build, frame = sys.argv[1], sys.argv[2]
    exp = json.load(open(os.path.join(build, "expected.json")))
    src = open(os.path.join(ROOT, "examples/terminal/src/main.c")).read()
    table = {int(m.group(1)): (int(m.group(2)), int(m.group(3)), int(m.group(4)))
             for m in re.finditer(r"set_colour\((\d+),\s*(\d+),\s*(\d+),\s*(\d+)\)", src)}
    sheet = Image.open(os.path.join(ROOT, "game-template/assets/font.png")).convert("RGBA")
    spx = sheet.load()
    bg = collections.Counter(spx[x, y] for y in range(sheet.size[1]) for x in range(sheet.size[0])).most_common(1)[0][0]
    first = 32
    data = open(frame, "rb").read()
    if len(data) != 256 * 256 * 4:
        print("  FAIL: %s is not a 256 x 256 RGBA frame" % frame)
        return 1
    px = lambda x, y: tuple(data[4 * (y * 256 + x):4 * (y * 256 + x) + 4])
    W, H = exp["w"], exp["h"]
    bad = 0
    first_bad = None
    for r in range(H):
        for c in range(W):
            ch, pair = exp["cells"][r][c]
            fg, bgc = exp["pairs"][pair]
            g = ord(ch) - first
            gx, gy = (g % 16) * 8, (g // 16) * 8
            for y in range(8):
                for x in range(8):
                    ink = spx[gx + x, gy + y] != bg
                    want = pal_rgb(fg if ink else bgc, table)
                    got = px(8 * (BOX_COL + c) + x, 8 * (BOX_ROW + r) + y)
                    if got != want:
                        bad += 1
                        if first_bad is None:
                            first_bad = (r, c, ch, pair, x, y, got, want)
    # outside the box: one colour
    outside = collections.Counter()
    for y in range(256):
        for x in range(256):
            if not (8 * BOX_COL <= x < 8 * (BOX_COL + W) and 8 * BOX_ROW <= y < 8 * (BOX_ROW + H)):
                outside[px(x, y)] += 1
    if len(outside) != 1:
        print("  FAIL: outside the box the frame has %d colours (%s)" % (len(outside), outside.most_common(3)))
        bad += 1
    if bad:
        print("  FAIL: %d pixels differ%s" % (bad, "; first: cell row %d col %d %r pair %d pixel (%d,%d) got %s want %s" % first_bad if first_bad else ""))
        return 1
    print("  ok   : all %d cells of the %d x %d box match (%d glyph pixels each)" % (W * H, W, H, 64))
    return 0


if __name__ == "__main__":
    sys.exit(main())
