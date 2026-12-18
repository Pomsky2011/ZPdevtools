#!/usr/bin/env python3
"""Checks that the floor's camera moves one step a frame: that every frame is drawn from the camera the CPU gave it, not a stale one.

  check_spin.py <main.c> <frame.rgba> [<frame.rgba> ...] [NAME=VALUE ...]

examples/mode7 built with a fast turn (-DANGLE_STEP=2000, 11 degrees a frame, which does not divide a turn: the path never closes on itself) and no pinned scene, over the coded texture of run.sh, and dumped on consecutive frames. The camera the
j-th pass of the demo's loop gives is known (a turn of ANGLE_STEP and a step of START_SPEED along the new heading from where it was), so this finds, for each frame, which j its
pixels fit best (on a sample of them, against check_mode7.py's geometry), and requires the j of consecutive frames to differ by exactly 1. The CPU hands the microcode its camera
through two blocks and a selector; a selector that is ignored, or a block that is read half written, shows here as a frame that repeats a camera, skips one or fits none."""
import math
import sys

import check_mode7 as C


def cameras(d, n):
    ang0 = d["START_ANGLE"] / 65536.0
    speed = d["START_SPEED"] / 256.0
    out, x, y = [], d["START_X"] + d["START_XF"] / 65536.0, d["START_Y"] + d["START_YF"] / 65536.0
    for j in range(n):
        if j:
            t = (d["START_ANGLE"] + j * d["ANGLE_STEP"]) / 65536.0 * 2 * math.pi
            x, y = x + math.cos(t) * speed, y + math.sin(t) * speed
        out.append((x, y, (d["START_ANGLE"] + j * d["ANGLE_STEP"]) / 65536.0 * 2 * math.pi))
    return out


def score(img, d, cam, rows):
    cx, cy, ang = cam
    c, s = math.cos(ang), math.sin(ang)
    hit = total = 0
    for y in rows:
        k = y + 0.5 - d["HORIZON"]
        dist = float(d["HF"]) / k
        step = dist / 128.0
        for x in range(0, 256, 8):
            u = cx + dist * c + (x - 128) * step * -s
            v = cy + dist * s + (x - 128) * step * c
            got = C.texel_of(img[y][x])
            hit += max(C.wrapped(got[0], math.floor(u)), C.wrapped(got[1], math.floor(v))) <= 1
            total += 1
    return hit / total


def main():
    src = sys.argv[1]
    args = sys.argv[2:]
    frames = [a for a in args if not "=" in a]
    d = C.defines(src, [a for a in args if "=" in a])
    cams = cameras(d, 120)
    rows = list(range(d["FLOOR0"] + 40, 256, 6))              # the near ground, where a turn of 11 degrees moves the texture a lot
    js = []
    for f in frames:
        img = C.load(f)
        scores = [score(img, d, cam, rows) for cam in cams]
        j = max(range(len(cams)), key=lambda i: scores[i])
        second = max(sc for i, sc in enumerate(scores) if abs(i - j) > 0)
        js.append(j)
        print("  %s: fits camera %d (%.0f%% of the sampled pixels; the next best %.0f%%)" % (f.rsplit("/", 1)[-1], j, 100 * scores[j], 100 * second))
        if scores[j] < 0.9 or scores[j] - second < 0.2:
            print("  FAIL: that frame is not clearly from one camera (a camera written half way, or none)")
            return 1
    steps = [b - a for a, b in zip(js, js[1:])]
    if steps != [1] * len(steps):
        print("  FAIL: consecutive frames should be consecutive cameras, but the steps are %s (a camera repeated or skipped)" % steps)
        return 1
    print("  ok   : %d consecutive frames, one camera step each" % len(frames))
    return 0


if __name__ == "__main__":
    sys.exit(main())
