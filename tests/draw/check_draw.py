#!/usr/bin/env python3
"""Checks a frame of the draw example (examples/draw built with -DSTATIC_TEST) pixel for pixel.

  check_draw.py <frame.rgba>

The scene is known (examples/draw/src/main.c): a sky of 8-row fills each shading from the colour of its first row to the colour of its last, a red triangle, a yellow line and an
unrotated 8 x 8 texture of grays. This draws it from the definitions in docs/ppu.md of the emulator (the fill's gradient arithmetic, Bresenham, the top-left rule, the affine
sampler) written out again here, and compares all 65,536 pixels. RGBA16 keeps 5 bits a channel, so every colour is cut to that and expanded back before comparing."""
import sys


def q5(v):
    v >>= 3
    return (v << 3) | (v >> 2)


def sky(y):
    return (10 + (y * 3) // 4, 20 + y // 2, 200 - y // 2)


def lerp(a, b, k, n):
    # a + (b - a) k / n, truncating toward zero like the C it describes
    d = (b - a) * k
    return a + (d // n if d >= 0 else -((-d) // n))


def tri_pixels(p0, p1, p2):
    area2 = (p1[0] - p0[0]) * (p2[1] - p0[1]) - (p1[1] - p0[1]) * (p2[0] - p0[0])
    if area2 == 0:
        return set()
    if area2 < 0:
        p1, p2 = p2, p1
    pts = [p0, p1, p2]
    out = set()
    for y in range(min(p[1] for p in pts), max(p[1] for p in pts) + 1):
        for x in range(min(p[0] for p in pts), max(p[0] for p in pts) + 1):
            ok = True
            for e in range(3):
                (px, py), (qx, qy) = pts[e], pts[(e + 1) % 3]
                dx, dy = qx - px, qy - py
                e2 = dx * (2 * y + 1 - 2 * py) - dy * (2 * x + 1 - 2 * px)
                top_left = dy < 0 or (dy == 0 and dx > 0)
                if e2 < 0 or (e2 == 0 and not top_left):
                    ok = False
            if ok:
                out.add((x, y))
    return out


def line_pixels(x0, y0, x1, y1):
    dx, dy = abs(x1 - x0), -abs(y1 - y0)
    sx, sy = (1 if x0 < x1 else -1), (1 if y0 < y1 else -1)
    err = dx + dy
    out = []
    while True:
        out.append((x0, y0))
        if (x0, y0) == (x1, y1):
            return out
        e2 = 2 * err
        if e2 >= dy:
            err += dy
            x0 += sx
        if e2 <= dx:
            err += dx
            y0 += sy


def main():
    data = open(sys.argv[1], "rb").read()
    if len(data) != 256 * 256 * 4:
        print("  FAIL: %s is not a 256 x 256 RGBA frame" % sys.argv[1])
        return 1
    want = {}
    for band in range(32):
        y0 = 8 * band
        a, b = sky(y0), sky(y0 + 7)
        for k in range(8):
            c = tuple(q5(lerp(a[i], b[i], k, 7)) for i in range(3))
            for x in range(256):
                want[(x, y0 + k)] = c
    for p in tri_pixels((40, 120), (52, 120), (40, 127)):
        want[p] = (q5(255), q5(0), q5(0))
    for p in line_pixels(100, 121, 130, 126):
        want[p] = (q5(255), q5(255), q5(0))
    for j in range(8):
        for i in range(8):
            g = q5(32 + i + 8 * j)
            want[(180 + i, 128 + j)] = (g, g, g)
    bad = 0
    first = None
    for y in range(256):
        for x in range(256):
            o = 4 * (y * 256 + x)
            got = tuple(data[o:o + 3])
            if got != want[(x, y)] or data[o + 3] != 255:
                bad += 1
                if first is None:
                    first = (x, y, got, want[(x, y)])
    if bad:
        print("  FAIL: %d pixels differ; first at (%d, %d): got %s want %s" % ((bad,) + first))
        return 1
    print("  ok   : all 65536 pixels match (sky of 32 gradient fills, triangle, line, affine texture)")
    return 0


sys.exit(main())
