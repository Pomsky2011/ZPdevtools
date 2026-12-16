#!/usr/bin/env python3
"""Tests for mkfont.py: tile layout (pair-major), ink/background indices, the header, and the limits."""
import os
import subprocess
import sys
import tempfile

from PIL import Image

HERE = os.path.dirname(os.path.abspath(__file__))
MKFONT = os.path.join(HERE, "mkfont.py")
failures = 0


def check(ok, what):
    global failures
    print("  %s: %s" % ("ok  " if ok else "FAIL", what))
    if not ok:
        failures += 1


def run(*args):
    return subprocess.run([sys.executable, MKFONT] + list(args), capture_output=True, text=True)


with tempfile.TemporaryDirectory() as d:
    # a 3-glyph sheet (two rows: 16 glyphs a row would be 128 wide; a narrow sheet works too): glyph 0 blank, glyph 1 a left column, glyph 2 a diagonal
    im = Image.new("RGB", (24, 8), (10, 20, 30))
    for y in range(8):
        im.putpixel((8, y), (250, 250, 250))
        im.putpixel((16 + y, y), (250, 250, 250))
    sheet = os.path.join(d, "s.png")
    im.save(sheet)
    out = os.path.join(d, "o")
    r = run(sheet, "--pairs", "5:1,9:2", "-o", out)
    check(r.returncode == 0, "builds (%s)" % r.stderr.strip()[:80])
    data = open(os.path.join(out, "font.bin"), "rb").read()
    check(len(data) == 3 * 2 * 64, "3 glyphs x 2 pairs = 6 tiles of 64 bytes (got %d bytes)" % len(data))
    t = lambda pair, g: data[(pair * 3 + g) * 64:(pair * 3 + g) * 64 + 64]
    check(set(t(0, 0)) == {1}, "the blank glyph is all background in pair 0")
    check(all(t(0, 1)[y * 8 + 0] == 5 and t(0, 1)[y * 8 + 1] == 1 for y in range(8)), "glyph 1: its left column is the foreground, the rest background")
    check(all(t(1, 2)[y * 8 + y] == 9 and t(1, 2)[y * 8 + (y + 1) % 8] == 2 for y in range(8)), "glyph 2 in pair 1: the diagonal is 9 on 2")
    h = open(os.path.join(out, "font.h")).read()
    check("#define ZPT_FONT_GLYPHS 3" in h and "#define ZPT_FONT_PAIRS 2" in h and "#define ZPT_FONT_TILES 6" in h and "#define ZPT_FONT_BANKS 1" in h, "the header")
    wd = open(os.path.join(out, "widths.bin"), "rb").read()
    check(len(wd) == 256 and wd[0] == 4 and wd[1] == 1 + 1 and wd[2] == 9, "widths.bin: blank = 4, a one column glyph = 2, a full width one = 9 (got %s)" % list(wd[:3]))
    r = run(sheet, "--pairs", "5:1", "--glyphs", "2", "--spacing", "2", "--space", "6", "-o", out)
    wd = open(os.path.join(out, "widths.bin"), "rb").read()
    check(wd[0] == 6 and wd[1] == 3, "--space and --spacing change the table")
    r = run(sheet, "--pairs", "5:1", "--glyphs", "2", "-o", out)
    check(r.returncode == 0 and len(open(os.path.join(out, "font.bin"), "rb").read()) == 128, "--glyphs 2 keeps the first two")
    # too many tiles: 96 glyphs x 11 pairs = 1056 > 1024
    big = Image.new("RGB", (128, 48), (0, 0, 0))
    bp = os.path.join(d, "b.png")
    big.save(bp)
    r = run(bp, "--pairs", ",".join("2:1" for _ in range(11)), "-o", out)
    check(r.returncode != 0 and "1024" in (r.stderr + r.stdout), "more than 1024 tiles is refused")
    r = run(sheet, "--pairs", "5-1", "-o", out)
    check(r.returncode != 0, "a malformed pair is refused")

print("FAILED (%d)" % failures if failures else "all ok")
sys.exit(1 if failures else 0)
