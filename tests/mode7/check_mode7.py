#!/usr/bin/env python3
"""Checks a frame of the Mode 7 example (examples/mode7 built with -DSTATIC_TEST, its ground a *coded* texture) against ideal geometry.

  check_mode7.py floor|plane  <frame.rgba>  <main.c>  [NAME=VALUE ...]

The numbers come from main.c's #defines (HORIZON, FLOOR0, HF, START_*); a NAME=VALUE after them overrides one, for what a build flag changes (MAXH).

The coded texture is 32 x 32 and the colour of texel (u, v) is red = u, green = v (5 bits each, which is all RGBA16 keeps), so every pixel of the frame says which
texel the hardware sampled. The expected texel comes from the scene's own geometry in floating point, worked out here from nothing but the numbers in main.c's
#defines, not from its fixed-point code:

  plane   texel = (16 + c (x - 128) - s (y - 128),  16 + s (x - 128) + c (y - 128))                       (c, s: cos and sin of the angle, zoom 1:1)
  floor   row y is the ground k = y + 1/2 - HORIZON rows below the horizon, d = HF / k texels from the camera, with a step of d / 128 texels a pixel along the
          camera's right:  texel = C + d (c, s) + (x - 128) (d / 128) (-s, c)

A floor launch covers h rows and uses the distance of its middle row, so a row j of it is off by (j - (h - 1) / 2) rows x d / k texels along the view: that, plus
a texel and a half for the fixed point, is the error allowed. The error is measured on the wrapped texture (so up to 16 either way). Prints what it found.
Exit 0 only if every pixel is within its bound, the sky rows are sky, and nothing is black."""
import math
import re
import sys


def defines(src, overrides=()):
    out = {}
    for m in re.finditer(r"^#define\s+(\w+)\s+([0-9A-Fa-fxU]+)(?:UL)?\b", open(src).read(), re.M):
        try:
            out[m.group(1)] = int(m.group(2).rstrip("U"), 0)
        except ValueError:
            pass
    for o in overrides:
        k, v = o.split("=")
        out[k] = int(v, 0)
    return out


def load(path):
    data = open(path, "rb").read()
    assert len(data) == 256 * 256 * 4, "%s is not a 256x256 RGBA frame" % path
    return [[tuple(data[(y * 256 + x) * 4:(y * 256 + x) * 4 + 4]) for x in range(256)] for y in range(256)]


def texel_of(px):
    return px[0] >> 3, px[1] >> 3


def wrapped(a, b, n=32):
    d = abs(a - b) % n
    return min(d, n - d)


def check_plane(img, d):
    ang = d["START_ANGLE"] / 65536.0 * 2 * math.pi
    c, s = math.cos(ang), math.sin(ang)
    zoom = d["START_ZOOM"] / 256.0
    worst, exact, total, bad = 0.0, 0, 0, []
    for y in range(256):
        for x in range(256):
            u = 16 + zoom * (c * (x - 128) - s * (y - 128))
            v = 16 + zoom * (s * (x - 128) + c * (y - 128))
            got = texel_of(img[y][x])
            err = max(wrapped(got[0], math.floor(u)), wrapped(got[1], math.floor(v)))
            worst = max(worst, err)
            exact += err == 0
            total += 1
            if err > 1:
                bad.append((x, y, got, (u, v)))
    print("  plane: %d of %d pixels exactly the texel the geometry names, worst %d texel(s) off" % (exact, total, worst))
    return not bad or print("  FAIL: %d pixels more than 1 texel off, first %s" % (len(bad), bad[:3])) or False


def groups(d):
    y, out = d["FLOOR0"], []
    while y < 256:
        h = min(max((y - d["HORIZON"]) // 16, 1), d["MAXH"])
        h = min(h, 256 - y)
        out.append((y, h))
        y += h
    return out


def check_floor(img, d):
    ang = d["START_ANGLE"] / 65536.0 * 2 * math.pi
    c, s = math.cos(ang), math.sin(ang)
    cx, cy = d["START_X"] + d["START_XF"] / 65536.0, d["START_Y"] + d["START_YF"] / 65536.0
    hf = float(d["HF"])
    ok = True
    worst, rows_over = 0.0, []
    for (y0, h) in groups(d):
        for y in range(y0, y0 + h):
            k = y + 0.5 - d["HORIZON"]
            dist = hf / k
            allowed = 1.5 + abs((y - y0) - (h - 1) / 2.0) * dist / k
            step = dist / 128.0
            row_worst = 0.0
            for x in range(256):
                u = cx + dist * c + (x - 128) * step * -s
                v = cy + dist * s + (x - 128) * step * c
                got = texel_of(img[y][x])
                err = max(wrapped(got[0], math.floor(u)), wrapped(got[1], math.floor(v)))
                row_worst = max(row_worst, err)
            worst = max(worst, row_worst / max(allowed, 1.0))
            if row_worst > allowed:
                rows_over.append((y, row_worst, round(allowed, 2)))
    print("  floor: %d launches (%d rows); worst row error is %.0f%% of what its launch height allows" % (len(groups(d)), 256 - d["FLOOR0"], 100 * worst))
    if rows_over:
        print("  FAIL: %d rows over their bound, first (row, error, allowed): %s" % (len(rows_over), rows_over[:4]))
        ok = False
    # the sky: above the floor, blue, the same all the way across, never black
    for y in range(d["FLOOR0"] - 7):
        row = img[y]
        if row[0][2] <= row[0][0] or any(p != row[0] for p in row):
            print("  FAIL: sky row %d is not a plain blue (%s, %s)" % (y, row[0], row[255]))
            ok = False
            break
    return ok


def main():
    what, frame, src = sys.argv[1:4]
    d = defines(src, sys.argv[4:])
    img = load(frame)
    for row in img:
        for p in row:
            if p[:3] == (0, 0, 0):
                print("  FAIL: a black pixel (a row that was never drawn)")
                return 1
    ok = check_plane(img, d) if what == "plane" else check_floor(img, d)
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
