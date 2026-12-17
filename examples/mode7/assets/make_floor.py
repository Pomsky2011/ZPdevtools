#!/usr/bin/env python3
"""Draws assets/floor.png: a 128 x 128 ground of 16-pixel tiles. The tint of a tile follows its position, and there is a start line and an arrow, so that turning,
moving and mirroring are all easy to see. Run it again to get the same file. (python3 make_floor.py [out.png])"""
import sys
from PIL import Image

W = H = 128
TILE = 16
im = Image.new("RGB", (W, H))
px = im.load()
for y in range(H):
    for x in range(W):
        tx, ty = x // TILE, y // TILE
        light = (tx + ty) & 1
        # a green that drifts toward blue along u and toward yellow along v
        r = 40 + ty * 9 + light * 30
        g = 120 + light * 50 - tx * 4
        b = 50 + tx * 12 + light * 20
        if x % TILE == 0 or y % TILE == 0:                 # the grid
            r, g, b = r + 40, g + 40, b + 40
        px[x, y] = (min(r, 255), min(g, 255), min(b, 255))
for x in range(W):                                         # the start line across tile row 4
    for y in range(4 * TILE + 5, 4 * TILE + 11):
        px[x, y] = (230, 230, 230) if (x // 4) & 1 else (30, 30, 30)
for y in range(1 * TILE + 3, 1 * TILE + 13):               # an arrow in tile (5, 1), pointing at +u
    half = min(y - (1 * TILE + 3), 1 * TILE + 12 - y)
    for x in range(5 * TILE + 3, 5 * TILE + 3 + 4 + half * 2):
        px[x, y] = (240, 60, 40)
im.save(sys.argv[1] if len(sys.argv) > 1 else "floor.png")
