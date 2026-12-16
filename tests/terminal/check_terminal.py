#!/usr/bin/env python3
"""Checks a frame of the terminal example (examples/terminal built with -DSTATIC_TEST) pixel for pixel.

  check_terminal.py <build-dir> <frame.rgba>

The screen the example must show is known: build/expected.json (written by demo_text.py: [char, pair] for every cell) and the font sheet. This draws
it from those (a cell's glyph from the sheet, ink in the pair's foreground colour, the rest in its background colour; the colours come from the
set_colour() calls of examples/terminal/src/main.c) and compares the whole 24 x 8 cell box with the frame. The proportional text label (sprites) is checked too:
its glyph advances are recomputed from the sheet and compared with widths.bin, then everything outside the box must be one flat colour plus the label's ink. Exit status 0 when every pixel matches."""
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
    # the sprite label: its advances are recomputed here from the sheet (the documented rule) and must equal mkfont's widths.bin; the label is then drawn
    # (ink only, over the flat colour of the layers screen, later characters over earlier ones) and the whole frame outside the box compared with it
    widths = open(os.path.join(build, "widths.bin"), "rb").read()
    n_glyphs = (sheet.size[0] // 8) * (sheet.size[1] // 8)
    def adv(g):
        gx, gy = (g % 16) * 8, (g // 16) * 8
        cols = [x for y in range(8) for x in range(8) if spx[gx + x, gy + y] != bg]
        return max(cols) + 1 + 1 if cols else 4
    if [adv(g) for g in range(n_glyphs)] != list(widths[:n_glyphs]):
        print("  FAIL: widths.bin does not follow the advance rule (ink to the right edge + 1 pixel, 4 for a blank)")
        bad += 1
    labs = exp["labels"]
    def place(lab):
        """where each character of a label goes, from the documented wrap rule (docs/sdk/text.md): a word that does not fit on the rest of the line starts the
        next one 8 pixels down (the blanks before it are dropped), a word wider than the whole width breaks where it overflows, a newline ends the line"""
        x0, maxx = lab["x"], lab["x"] + (lab["w"] or (256 - lab["x"]))
        text, out = lab["text"], []
        cx, y, i = x0, lab["y"], 0
        while i < len(text):
            if text[i] == "\n":
                cx, y, i = x0, y + 8, i + 1
                continue
            if text[i] == " ":
                cx, i = cx + adv(32 - first), i + 1
                continue
            j = i
            while j < len(text) and text[j] not in " \n":
                j += 1
            if cx > x0 and cx + sum(adv(ord(c) - first) for c in text[i:j]) > maxx:
                cx, y = x0, y + 8
            for ch in text[i:j]:
                a = adv(ord(ch) - first)
                if cx > x0 and cx + a > maxx:
                    cx, y = x0, y + 8
                out.append((ch, cx, y))
                cx += a
            i = j
        return out
    placed = [place(l) for l in labs]
    labrows = [(ly, ly + 8) for p in placed for _, _, ly in p]
    flat = collections.Counter(px(x, y) for y in range(256) for x in range(256)
                               if not (8 * BOX_COL <= x < 8 * (BOX_COL + W) and 8 * BOX_ROW <= y < 8 * (BOX_ROW + H))
                               and not any(a <= y < b for a, b in labrows)).most_common(1)[0][0]
    want = {}
    endx = 0
    for lab, chars in zip(labs, placed):
        fgidx = exp["pairs"][lab["pair"]][0]
        for ch, lx, ly in chars:
            g = ord(ch) - first
            gx, gy = (g % 16) * 8, (g // 16) * 8
            for y in range(8):
                for x in range(8):
                    if spx[gx + x, gy + y] != bg:
                        want[(lx + x, ly + y)] = pal_rgb(fgidx, table)
    mismatch = 0
    for y in range(256):
        for x in range(256):
            if 8 * BOX_COL <= x < 8 * (BOX_COL + W) and 8 * BOX_ROW <= y < 8 * (BOX_ROW + H):
                continue
            if px(x, y) != want.get((x, y), flat):
                mismatch += 1
                if mismatch == 1:
                    print("  first label/background mismatch at (%d,%d): got %s want %s" % (x, y, px(x, y), want.get((x, y), flat)))
    if mismatch:
        print("  FAIL: %d pixels outside the box differ from the flat colour plus the label" % mismatch)
        bad += 1
    if bad:
        print("  FAIL: %d pixels differ%s" % (bad, "; first: cell row %d col %d %r pair %d pixel (%d,%d) got %s want %s" % first_bad if first_bad else ""))
        return 1
    print("  ok   : all %d cells of the %d x %d box match; %d labels and the flat screen around them match" % (W * H, W, H, len(labs)))
    return 0


if __name__ == "__main__":
    sys.exit(main())
