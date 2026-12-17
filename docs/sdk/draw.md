# `zp_draw.h`: the PPU's draw engines from the CPU

The rev 17 PPU has an affine blit, a fill (solid or gradient), a line and a triangle rasteriser, a divider and eight palette banks (the emulator's `docs/ppu.md` has the exact
semantics). `zp_draw.h` is the thin C layer over their ports. It is **not** part of `zeropoint.h` (a def88186cc image is tight): `#include <zeropoint/zp_draw.h>` where you use it.

```c
#include <zeropoint/zeropoint.h>
#include <zeropoint/zp_draw.h>

zp_poke8(ZP_PPU(0), 0xF7); zp_poke8(ZP_PPU(1), 0x00); zp_ppu_start();   // the PPU needs a program, even a one-instruction loop: the engines run on its clock
zpd_enable();                                   // the rev 17 ports (and the math port) on, no clip
for (;;) {
    while (zpd_hwframe() == last) { }           // wait for the next frame...
    last = zpd_hwframe();
    zpd_frame(1);                               // ...and draw the one after it
    zpd_fill(0, 0, 256, 8, top, bottom, ZPD_GRAD_V, ZPD_QUEUED);
    zpd_tri(40, 120, 52, 120, 40, 127, 0xFF0000FFUL, 0, ZPD_QUEUED);
}
```

## Queue, do not race

The framebuffer is a rolling window of 16 rows (8 in RGBA32) around the beam. A launch with `ZPD_NOW` writes only the rows that are in the window at that instant, which a CPU cannot
arrange; the rest are dropped. With `ZPD_QUEUED` the launch goes into the tile-row queue: it is **held until its last row is writable**, then runs, so the CPU draws a frame at its
own pace ahead of the beam. The rules (docs/ppu.md "Queued launches"):

- **Submit in row order.** The queue runs in program order and the head waits for its rows, so an entry for rows 100-107 submitted before one for rows 20-27 is dispatched first and
  the second is late. Sort a scene by the last row it writes (bands, top to bottom: the example does one 8-row band at a time and puts each shape in the band it ends in).
- **A queued draw must fit the window**: at most 16 rows tall in RGBA16, 8 in RGBA32. Cut taller things with `zpd_clip(c0, c1)`; a rectangle cut into bands lands where the whole one
  would. Keep a few rows of margin (a 12-row shape in a 16-row window): the rows leave the window while the draw runs.
- `zpd_frame(ahead)` says which frame the launch belongs to (the hardware's own plus `ahead`): rows are local to that frame. Queue the next frame (`ahead = 1`) right after the frame
  changes and everything is in place before its first row.
- 128 entries pending (tile cells included). `zpd_late()` is set when a row had already left the window, `zpd_overflow()` when a launch did not fit; `zpd_clear_status()` clears both.

## The calls

| Call | |
|------|-|
| `zpd_enable()` | the rev 17 ports and the math port on, the clips open |
| `zpd_clip(c0, c1)` | only rows `[c0, c1)` of the frame, for the fill, affine blit, line and triangle |
| `zpd_fill(x, y, w, h, c0, c1, flags, go)` | solid or gradient (`ZPD_GRAD_V/H/DIAG`), `ZPD_BLEND_FILL`, `ZPD_C16`, `ZPD_WRITE_ALPHA0`; colours `0xRRGGBBAA` |
| `zpd_line(x0, y0, x1, y1, color, flags, go)` | Bresenham, both ends drawn |
| `zpd_tri(x0, y0, x1, y1, x2, y2, color, flags, go)` | filled, either winding, top-left rule |
| `struct zpd_affine` + `zpd_affine(&a, go)` | a texture (4bpp, 8bpp, 16-bit or 32-bit colour: `ZPD_FMT_*`, wrap or `ZPD_CLAMP`) into a rectangle through a 2x2 step in 16.16 |
| `zpd_affine_copy(&a, tx, ty)` | the steps of a 1:1 copy |
| `zpd_affine_xform(&a, angle, scale, tcx, tcy, dcx, dcy)` | a rotation (1/65536 turn) and scale (Q8.8) about texel (tcx, tcy) landing on destination pixel (dcx, dcy) |
| `zpd_palette_write(bank)`, `zpd_palette_read(bank)` | the bank the PPU's palette loads go into / every launch from now on reads |
| `zpd_udiv(n, d)`, `zpd_sdiv(n, d)`, `zpd_urem()`, `zpd_srem()` | the PPU divider |
| `zpd_sin(a)`, `zpd_cos(a)`, `zpd_mulhi(a, b)`, `zpd_mul(a, b)` | the math port (`zpd_mul` the whole signed 32-bit product; a `long` is software on the CPU, so a loop that has to be fast reads the two halves itself: [mode7.md](mode7.md)) |
| `zpd_wait()`, `zpd_busy()`, `zpd_pending()`, `zpd_dropped()` | status |

## Speed

Each port word is one `zp_ppu_poke16` (a word store through the bank `$B0` window, `lib/zp_mmio.asm`), about 30 CPU cycles with the call; a launch is 12 to 25 of them and a 32-bit
value takes a shift. Two plain `zp_poke16`s per word (a bank compare chain and 32-bit address arithmetic each) were measured at more than twice a frame for the example's 35 launches;
with `zp_ppu_poke16` the same scene is done well inside one. A scene with hundreds of launches a frame wants a PPU microcode to replay a display list instead (the CPU builds it in RAM,
one DMA moves it).

Example: `examples/draw` (`make EXTRA=-DSTATIC_TEST` for the fixed scene, `make run` for a turning texture). Test: `tests/draw/run.sh`, five consecutive frames compared pixel for
pixel with an independent reconstruction, under both compilers.
