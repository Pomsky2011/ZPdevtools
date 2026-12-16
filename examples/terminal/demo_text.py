#!/usr/bin/env python3
"""demo_text.py - the terminal example's screen script.  Writes OUT/text.bin (the bytes the cart prints: escape codes and text), OUT/text.h
(TEXT_SIZE) and OUT/expected.json (what the 32 x 12 screen must show afterwards: [char, pair] per cell, for tests/terminal/check_terminal.py).

The script only positions the cursor and sets colours, so a tiny model of the terminal is enough to know the result."""
import json
import os
import sys

# the pairs the font is baked with, (ANSI foreground, background): keep in step with the Makefile's PAIRS and main.c's pairs_init
PAIRS = [(7, 0), (1, 0), (2, 0), (3, 0), (6, 0), (0, 7), (15, 1), (0, 2), (7, 15), (3, 15)]      # the last two have a see-through background (palette index 0): proportional text
W, H = 24, 8
ESC = "\x1b"

# proportional labels (zpt_label_*): glyph records of the layers microcode, a row of 8 pixels takes up to 48; drawn above sprites and below the terminal box
LABELS = [{"x": 16, "y": 8, "w": 200, "pair": 8, "text": "Proportional text wraps at a word boundary, at a width you choose, and at a newline."},
          {"x": 16, "y": 48, "w": 0, "pair": 9, "text": "WWWW iiii\njazz"}]
lines = []                           # (row, col, sgr list, text)


def put(row, col, text, *sgr):
    lines.append((row, col, [0] + [v for v in sgr if v != 0], text))      # every run starts from the default colours


put(1, 1, "ZEROPOINT TERMINAL")
put(2, 1, "colour: ")
put(2, 9, "red ", 31)
put(2, 13, "green ", 32)
put(2, 19, "gold", 33)
put(3, 1, " inverse ", 7)
put(3, 11, " cyan ", 36)
put(4, 1, " white on red ", 97, 41)
put(5, 1, "0123456789ABCDEFGHIJKLMN")
put(6, 1, "wraps at the right edge: the 24-cell screen")
put(8, 1, "bottom row")


def build():
    out = ESC + "[0m" + ESC + "[2J" + ESC + "[H"
    for row, col, sgr, text in lines:
        out += ESC + "[%d;%dH" % (row, col) + ESC + "[" + ";".join(str(v) for v in sgr) + "m" + text
    return out.encode("latin-1")


def resolve(fg, bg, rev):
    f, b = (bg, fg & 7) if rev else (fg, bg)
    best = -1
    for p, (pf, pb) in enumerate(PAIRS):
        if (pf, pb) == (f, b):
            return p
        if best < 0 and pf == f:
            best = p
    return max(best, 0)


def model():
    """Replays the script on a model of zp_text.h (only what the script uses)."""
    grid = [[(" ", 0)] * W for _ in range(H)]
    cx = cy = 0
    for row, col, sgr, text in lines:
        cy, cx = row - 1, col - 1
        fg, bg, rev = PAIRS[0][0], PAIRS[0][1], False
        for v in sgr:
            if v == 0:
                fg, bg, rev = PAIRS[0][0], PAIRS[0][1], False
            elif v == 1:
                fg = fg + 8 if fg < 8 else fg
            elif v == 7:
                rev = True
            elif 30 <= v <= 37:
                fg = v - 30
            elif 90 <= v <= 97:
                fg = v - 90 + 8
            elif 40 <= v <= 47:
                bg = v - 40
        pair = resolve(fg, bg, rev)
        wrap = False
        for ch in text:
            if wrap:
                cx = 0
                cy = cy + 1                  # no scrolling in this script: it stays above the last row
                wrap = False
            grid[cy][cx] = (ch, pair)
            if cx + 1 >= W:
                wrap = True
            else:
                cx += 1
    return grid


def main():
    out = sys.argv[1] if len(sys.argv) > 1 else "."
    os.makedirs(out, exist_ok=True)
    data = build()
    pad = (-len(data)) % 256 or 0
    # the screen script, NUL padded to 256 bytes (a NUL is ignored by the terminal), then the line the demo prints now and then
    more = b"\n\x1b[32mnew line \x1b[0mscrolls the screen\n"
    labels = b"".join(l["text"].encode("latin-1") for l in LABELS)
    blob = data + bytes(pad) + more + bytes(64) + labels
    open(os.path.join(out, "text.bin"), "wb").write(blob)
    open(os.path.join(out, "text.h"), "w").write("#define TEXT_SIZE %d\n#define TEXT_MORE_ROM_OFFSET %d\n#define TEXT_MORE_SIZE %d\n#define TEXT_LABEL_ROM_OFFSET %d\n#define TEXT_LABEL0_SIZE %d\n#define TEXT_LABEL1_SIZE %d\n" % (len(data), len(data) + pad, len(more), len(data) + pad + len(more) + 64, len(LABELS[0]["text"]), len(LABELS[1]["text"])))
    json.dump({"w": W, "h": H, "pairs": PAIRS, "labels": LABELS, "cells": [[[c, p] for c, p in row] for row in model()]}, open(os.path.join(out, "expected.json"), "w"))
    print("%d bytes of script" % len(data))


if __name__ == "__main__":
    main()
