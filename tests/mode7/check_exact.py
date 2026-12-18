#!/usr/bin/env python3
"""Checks a pinned floor frame of examples/mode7 bit for bit against a model of the floor's integer arithmetic.

  check_exact.py ppu|cpu  <frame.rgba>  <ppu-dump.txt>  <main.c>  [NAME=VALUE ...]

check_mode7.py asks whether the picture is the geometry; this asks whether the arithmetic is what it is meant to be, with no tolerance: a carry that is lost, a borrow, a shift or a sign
correction that is wrong moves a row by a texel and passes a one-texel bound. The dump is `ZP_DUMP_PPU=0370:4432` of the run (the microcode's control words, the stats, the camera
blocks and the floor table: the inputs the floor used). From a group's distance d and the heading (c, s) this does what the PPU microcode (gen_floor.py) and the CPU's floor_group()
do, on 16-bit halves, then samples the 32 x 32 coded texture the way the affine blit does: column = (u + x dudx) >> 16 and row = (v + x dvdx) >> 16, wrapped. The microcode gets
its dudx from a product with -sin, the CPU negates the product with +sin: they differ by one in the last place, so there are two models. Prints the first mismatches."""
import re
import sys

import check_mode7 as C

CTRL, STATS, CAM0, CAM1, GROUPS = 0x0370, 0x0390, 0x1000, 0x1010, 0x1100


def u16(x):
    return x & 0xFFFF


def s16(x):
    x &= 0xFFFF
    return x - 65536 if x & 0x8000 else x


def sh6(lo, hi):                       # a 32-bit value (hi:lo) >> 6, the high word an unsigned shift (only its low bits matter: the blit wraps)
    return u16(lo // 64 + u16(hi * 1024)), hi // 64


def sh13(lo, hi):                      # >> 13, the high word sign-corrected (a small signed number, not a wrapped one)
    h = hi // 8192
    if hi > 0x7FFF:
        h = u16(h - 8)
    return u16(lo // 8192 + u16(hi * 8)), h


def words(dump, base):
    off = lambda a: a - CTRL
    return lambda a: dump[off(a)] | (dump[off(a) + 1] << 8)


def group_words(kind, d, c, s, cx, cy):
    """-> (U0, V0, DUDX, DVDX) as 32-bit numbers for a group at distance d (Q8.7) and heading (c, s)."""
    pc, ps = s16(d) * s16(c), s16(d) * s16(s)
    pcl, pch, psl, psh = pc & 0xFFFF, (pc >> 16) & 0xFFFF, ps & 0xFFFF, (ps >> 16) & 0xFFFF
    vcl, vch = sh6(pcl, pch)
    vsl, vsh = sh6(psl, psh)
    ul = u16(cx[0] + vcl)
    uh = u16(cx[1] + vch + (1 if vcl > ul else 0))
    t = ul
    ul = u16(ul + vsl)
    uh = u16(uh + vsh + (1 if t > ul else 0))
    vl = u16(cy[0] + vsl)
    vh = u16(cy[1] + vsh + (1 if vsl > vl else 0))
    t = vl
    vl = u16(vl - vcl)
    vh = u16(vh - vch - (1 if vcl > t else 0))
    dvl, dvh = sh13(pcl, pch)
    if kind == "ppu":                  # from the product with -sin
        pn = s16(d) * s16(-s16(s))
        dxl, dxh = sh13(pn & 0xFFFF, (pn >> 16) & 0xFFFF)
    else:                              # the CPU negates the product with +sin: lo = -(ps >> 13), hi = ~hi (or -hi if lo was 0)
        lo, hi = sh13(psl, psh)
        dxl = u16(0 - lo)
        dxh = u16(0 - hi) if lo == 0 else u16(~hi)
    return (uh << 16) | ul, (vh << 16) | vl, (dxh << 16) | dxl, (dvh << 16) | dvl


def main():
    kind, frame, dumpf, src = sys.argv[1:5]
    d = C.defines(src, sys.argv[5:])
    text = open(dumpf).read()
    m = re.search(r"PPU\[[0-9A-F]+\.\.\]:((?: [0-9A-F]{2})+)", text)
    dump = bytes(int(x, 16) for x in m.group(1).split())
    w = words(dump, CTRL)
    if kind == "ppu":
        cam = CAM1 if w(CTRL + 4) else CAM0
        c, s = s16(w(cam)), s16(w(cam + 2))
        assert u16(-s) == w(cam + 4), "the camera block's -sin is not -sin"
        cx, cy = (w(cam + 6), w(cam + 8)), (w(cam + 10), w(cam + 12))
    else:
        c, s = s16(w(STATS + 18)), s16(w(STATS + 20))
        cx, cy = (d["START_XF"], d["START_X"]), (d["START_YF"], d["START_Y"])
    img = C.load(frame)
    groups, at = [], GROUPS
    while w(at):
        groups.append((w(at), w(at + 2), w(at + 4)))
        at += 6
    bad, checked = [], 0
    for (y, h, dist) in groups:
        u0, v0, dx, dv = group_words(kind, dist, c, s, cx, cy)
        for row in range(y, y + h):
            for x in range(256):
                u = ((u0 + x * dx) & 0xFFFFFFFF) >> 16
                v = ((v0 + x * dv) & 0xFFFFFFFF) >> 16
                want = (u & 31, v & 31)
                got = C.texel_of(img[row][x])
                checked += 1
                if got != want:
                    bad.append((row, x, got, want))
    print("  exact: %d floor pixels checked against the integer model (%d launches), %d differ" % (checked, len(groups), len(bad)))
    if bad:
        print("  FAIL: first (row, x, got, expected): %s" % bad[:4])
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
