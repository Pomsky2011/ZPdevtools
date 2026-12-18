# Mode 7 on the draw engines (`examples/mode7`)

A rotating, zooming plane and an F-Zero style perspective floor drawn through the PPU's affine blit ([draw.md](draw.md)), queued a frame ahead. The ground is a PNG through
[png2zp](../tools/png2zp.md) ("textures", below). Two ways to launch the floor, so that they can be compared:

- **the PPU does it** (the default): a microcode, `ucode/floor/gen_floor.py`, makes **one launch per scanline**, 153 a frame, and the CPU only steers;
- **the CPU does it** (`make EXTRA=-DCPU_FLOOR`): the CPU launches rows grouped by scale, the most it can keep up with.

```sh
cd examples/mode7 && make run      # face button 1 = plane / floor; d-pad: left/right turn, up/down go (floor) or zoom (plane); with no input it drives itself
tests/mode7/run.sh                 # geometry, arithmetic, camera and capacity, headless
```

## What it measured

| | |
|---|---|
| floor, **PPU microcode**, a launch per scanline (153 + 7 sky fills) | 60 fps, never late; the **CPU about 4% busy**; the PPU makes a launch in ~300 cycles, about 7% of a scanline's 4,343, and waits for the queue the rest |
| floor, CPU, 58 launches (rows grouped by scale) | 60 fps, never late; the CPU 91% busy |
| floor, **CPU, every scanline its own launch** (`-DCPU_FLOOR -DMAXH=1`) | **25 fps**: late every frame. The CPU cannot launch that fast |
| plane, 16 launches (CPU) | 60 fps, 52% busy |
| the floor against ideal floating-point geometry | within 1 texel on every scanline of the microcode's floor; 2 on a taller CPU launch |
| the floor's arithmetic against a model of it | bit for bit, 39,168 pixels each, for both implementations, in three headings |
| the plane | exact on 99.6% of pixels, never more than a texel off |

A frame is 283,380 CPU cycles (17 MHz / 60) or 1,133,523 PPU cycles (68 MHz). What a CPU launch costs, measured in the emulator: **a port read or write ~190 CPU cycles, a 32-bit
`zpd_w32` ~1,130, `zpd_mul` ~1,230, `zpd_udiv` ~2,270, a `long` add ~280, `long >> 7` ~470.** A floor launch from the CPU is about 18 port accesses plus arithmetic, ~4,000 cycles,
which is why 153 of them do not fit in a frame. The PPU has the same ports, 4x the clock and no software `long`: ~300 cycles.

## The floor

Row *k* below the horizon is the ground at distance `d = HF / k` texels, and a row of it is a straight line on the ground, so **one affine launch is one stretch of floor**: its start
(U0, V0) and its step along the row (DUDX, DVDX). With a focal length of 128 pixels the camera's heading (c, s) enters through products with `d`:

```
u0 = Cx + d (cos + sin)        dudx = -d sin / 128
v0 = Cy + d (sin - cos)        dvdx =  d cos / 128
```

`d` comes from a table made once with the divide port, as **Q8.7** (a signed word: the math port's *signed* high word is then right without a correction), c and s as Q1.15, so a
product is a Q9.22 number in two words and Q16.16, what the blit wants, is that shifted right by 6 (the positions) or 13 (the steps, which carry the /128). Both implementations work
in 16-bit halves, with the carries by hand: only the integer part's low bits matter (the blit wraps at the texture's size), except that the steps' high words are small signed numbers
and are sign-corrected.

**Grouping rows.** Rows near the horizon change scale quickly (a row is 18 texels of ground at the farthest) and rows near the camera hardly at all, so the CPU's floor launches `k / 16`
rows at a time (1 to 4): the scale then changes by about 1/16 over a launch wherever it is. 58 launches for the 153 rows. The microcode does not need to.

### The microcode

`ucode/floor/gen_floor.py` writes `floor.bin` (2.3 KB) and `floor_layout.h`; the Makefile links the image at `$10:0000` and the cart loads it with `zp_boot_ppu_load`. The PPU has no
shifts and no OR: `x >> n` is `INTDIV` by `2^n`, `x << n` is `MUL` by `2^n`, and the two halves of a shifted value occupy different bits, so an `ADD` joins them. The interface:

| | |
|---|---|
| control words (`$0370`) | `RUN` (the CPU writes 1 when the tables and the texture are in), `MODE` (1 = the PPU draws the floor, 0 = it idles and the CPU draws), `SELECT`, the texture's `TEXSRC` / `STRIDE` / `FLAGS`; the PPU counts `FRAMES`, `LAUNCHES` and its waits for the queue |
| camera (`$1000`, `$1010`) | two blocks of `C S -S CXL CXH CYL CYH` (words); the PPU reads the one `SELECT` names, so **the CPU writes the other, then flips `SELECT`**: a camera is never read half written |
| sky (`$1020`) | 7 records of (y, colour at the top, colour at the bottom), 16-bit BBGR: queued as gradient fills |
| floor (`$1100`) | records of (y, h, d), ended by y = 0 |

Each frame the microcode reads the camera, queues the sky, then for each record does three products (`d c`, `d s`, `-d s`), the shifts and the 32-bit adds, writes the eight words of the
launch and queues it. It waits while more than 100 launches are pending (the queue holds 128), as the layers microcode does. The CPU's whole part is `put_camera()` and writing `MODE`.

## Rules this example ran into

- **Submit in row order.** The queue runs in submission order: a launch waits for every earlier one. Queue a sky down to row 111 and *then* the plane's top band, and that band waits
  behind a fill for row 111, which cannot run until the beam is near row 111: by then row 0 has left the window and the band is dropped (the late bit). The plane draws no sky for this reason.
- **Do not use `long` in a loop that has to be fast.** zpcc's 32-bit arithmetic is software (above); work in 16-bit halves. The affine port's words are plain memory that a launch copies,
  so write the ones that do not change once and only the eight that do per launch.
- **`ppuasm` takes `-o out.bin`.** A second positional argument is ignored (its docs say otherwise) and the output goes to the input's name with `.bin`.
- zpcc: a function's frame is at most 255 bytes (every temporary has its own slot), so the CPU floor's launch is three small functions; a pointer can be made from a variable but not a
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

The scenes are built pinned (`-DSTATIC_TEST`) over a *coded* texture, whose texels are coloured with their own (u, v), so a pixel says which texel the hardware sampled. Three checks:

- `check_mode7.py`: which texel each of the 65,536 pixels should show from the geometry in floating point, using only the `#define`s of `main.c`. This tests the code against the real
  geometry, not against itself.
- `check_exact.py`: the floor's arithmetic against a model of it with **no tolerance**, fed the camera block and distance table the run actually used (dumped from PPU memory). A lost
  carry or borrow, a wrong shift or sign correction moves a row by one texel and passes a one-texel bound; this catches it. It runs for both implementations, in three headings
  (one with sin = 0, which makes a step exactly zero).
- `check_spin.py`: with the camera turning fast, every frame fits exactly one camera and consecutive frames fit consecutive cameras, so a selector that is ignored shows as a camera
  repeated and skipped (`[2, 0, 2, 0]`).

Then the real demo runs with the cart counting its spare time each frame (it keeps its counters in PPU memory at `$0390`), and it must not be late, overflow the queue, miss a frame or
find every blitter channel busy.
