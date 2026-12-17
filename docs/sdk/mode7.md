# Mode 7 on the draw engines (`examples/mode7`)

A rotating, zooming plane and an F-Zero style perspective floor, both drawn by the **CPU** through the PPU's affine blit ([draw.md](draw.md)), queued a frame ahead. The PPU runs
no program of its own (a one-instruction loop): the engines draw. The ground is a PNG through [png2zp](../tools/png2zp.md) ("textures", below).

```sh
cd examples/mode7 && make run      # face button 1 = plane / floor; d-pad: left/right turn, up/down go (floor) or zoom (plane); with no input it drives itself
tests/mode7/run.sh                 # geometry, capacity and a probe, headless
```

## The two scenes

**Plane.** 16 launches, one per band of 16 rows. The matrix (`zpd_affine_xform`) is worked out once for the top band; each band after it starts 16 x (DUDY, DVDY) further along the
texture. 52% of the CPU at 60 fps.

**Floor.** Row *k* below the horizon is the ground at distance `d = HF / k` texels, and a row of it is a straight line on the ground, so **one affine launch is one stretch of floor**:
its start (U0, V0) and its step along the row (DUDX, DVDX). With a focal length of 128 pixels the camera's direction (c, s) enters through two products a row (`d x cos`, `d x sin`):

```
u0 = Cx + d (cos + sin)        dudx = -d sin / 128
v0 = Cy + d (sin - cos)        dvdx =  d cos / 128
```

Those two products come from the math port (`$0220-$0228`, one write each, two reads), `d` from a table built once with the divide port. Rows near the horizon change scale quickly (a row
is 18 texels of ground at the farthest) and rows near the camera hardly at all, so a launch covers **`k / 16` rows, from 1 to 4**: the scale changes by about 1/16 over a launch wherever
it is. That is 58 launches for the 153 rows of floor. 94% of the CPU at 60 fps, nothing late.

## What it measured

| | |
|---|---|
| floor, 58 launches (rows grouped by scale) | 60 fps, never late; the CPU 94% busy |
| floor, **every scanline its own launch** (`-DMAXH=1`, 153 launches) | **25 fps**: the queue is late every frame. The CPU cannot launch that fast |
| plane, 16 launches | 60 fps, 52% busy |
| geometry against ideal floating-point geometry | the plane exact on 99.6% of pixels and never more than 1 texel off; the floor within 1 texel on one-row launches and 2 on taller ones |

A frame is 283,380 CPU cycles (17 MHz / 60). What a CPU launch costs, measured in the emulator: **a port read or write ~190 cycles, a 32-bit `zpd_w32` ~1,130, `zpd_mul` ~1,230,
`zpd_udiv` ~2,270, a `long` add ~280, `long >> 7` ~470.** A floor launch is about 18 port accesses (the products, the six words that change, Y and GO) plus arithmetic: ~4,000
cycles. So a full scanline-per-launch floor needs the work moved off the CPU: a PPU microcode that makes the launches (it runs at 68 MHz and has the same ports), or a per-line parameter
table for the affine blit. The example shows where that line is.

## Rules this example ran into

- **Submit in row order.** The queue runs in submission order: a launch waits for every earlier one. Queue a sky down to row 111 and *then* the plane's top band, and that band waits
  behind a fill for row 111, which cannot run until the beam is near row 111: by then row 0 has left the window and the band is dropped (the late bit). The plane draws no sky for this reason.
- **Do not use `long` in a loop that has to be fast.** zpcc's 32-bit arithmetic is software (above). The floor works in 16-bit halves (the ports are 16-bit words anyway) and adds
  with the carry by hand; only the *integer* part's low bits matter, since the blit wraps at the texture's size.
- The affine port's words are plain memory that a launch copies: write the ones that do not change (source, stride, DUDY, DVDY, X, W, flags, and H when it is the same) once, and only
  the six that change per launch.
- zpcc: a function's frame is at most 255 bytes (every temporary has its own slot), so the floor's launch is three small functions; a pointer can be made from a variable but not a
  literal (`unsigned int base = 0x3000; p = (struct s*)base;`); globals are read-only ROM, so state lives in Work RAM.

## Textures through png2zp

```json
{ "textures": [{"name": "floor", "image": "floor.png"}] }
```

`png2zp` writes the PNG as **direct 16-bit colour** (BBGR words, alpha = bit 0, a see-through pixel is word 0, which the blit skips), row after row, 256-aligned in `assets.bin`, and
`assets.h` says where (`ASSET_TEX_FLOOR`) and how big (`_W`, `_H`, `_BYTES`, and `_FLAGS`: the affine blit's log2 width | log2 height << 4). Both sides must be powers of two (the
blit wraps at them) and the whole texture has to fit PPU memory (`$0400-$DFFF`). The cart copies it in with `zp_dma_load` and gives the blit `ZPD_FMT_RGB16 | ASSET_TEX_FLOOR_FLAGS`.
No palette is involved, so the 240-colour limit of the tile art does not apply.

## The test (`tests/mode7/run.sh`)

The scenes are built pinned (`-DSTATIC_TEST`) over a *coded* texture, whose texels are coloured with their own (u, v), so a pixel says which texel the hardware sampled. `check_mode7.py`
works out which texel each of the 65,536 pixels should show from the geometry in floating point, using only the `#define`s of `main.c`, and compares: that tests the fixed-point code
against the real geometry, not against itself. The real demo then runs with the cart counting its spare time each frame (it keeps eight words of counters in PPU memory at `$0400`).
