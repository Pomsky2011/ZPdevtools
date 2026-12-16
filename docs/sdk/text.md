# Text terminal — `zp_text.h`

A grid of character cells drawn by the layers microcode's window layer, with a cursor, a ring of scrollback, colour per cell and ANSI-style
escape codes. Header only (C89, zpcc and def88186cc). The microcode is not changed: the CPU writes the window cells, which are tile ids.
Example: `examples/terminal/` (`make run`); font tool: `scripts/mkfont.py`; tests: `tests/cc/t20_text.c` (logic against the host, both compilers),
`tests/terminal/run.sh` (a whole screen on the emulator, pixel for pixel), `scripts/test_mkfont.py`.

```c
zpl_init(...);  palette, font tiles (zpl_tiles_load)               // before zpl_start()
zpt_setup(24, 8, 100);          // 24 x 8 cells, 100 lines of history in all
zpt_font(32, 96, 0, 0);         // ASCII 32.. (96 glyphs); the font's first tile is tile 0 of bank 0
zpt_pair(0, 7, 0); zpt_pair(1, 1, 0); ...       // colour pair p = ANSI foreground, background (pair 0 is the default)
zpt_cursor(1, 5, 20);           // cursor on, drawn with pair 5, blinking every 20 frames
zpt_open(4, 12, 0, 0);          // window box at column 4, row 12: kind 0 solid / 1 overlay, last arg 1 = single buffer
zpt_print(ROM_ADDR, n);  zpt_putc(c);  zpt_write(ram, n);
zpl_start();
each frame:  zpt_tick(); zpt_present(); zpl_frame();
```

## Colour costs tiles

A tile's pixels are fixed and the palette is global, so a cell's colours are *which tile it uses*. `mkfont.py` bakes the font once per colour pair:

    python3 scripts/mkfont.py font.png --pairs 8:1,2:1,3:1,1:8 -o build      # palette index fg:bg per pair

Glyph g of pair p is tile `p * glyphs + g`. The cost is glyphs x pairs tiles: 256 a bank, 1024 in the PPU. With 96 glyphs that is 2 pairs a bank (8 pairs =
3 banks); with a 64 glyph font 4 a bank. A pair is two palette *indices*, so what "red" is comes from the cart's palette. A palette index that is a multiple of
16 is see-through by convention, so a pair with background 0 gives a transparent font for an `overlay` box; a solid box needs opaque indices on both sides.
`zpt_pair(p, fg, bg)` tells the terminal which ANSI colours pair p stands for, so `ESC [ 31 m` picks the pair with foreground 1: the exact (fg, bg) match if
there is one, else the pair with that foreground, else pair 0. Use it in the same order as the `--pairs` you baked.

**Per-cell background and foreground, any combination, any colour** would need the font in every combination; that is what the planned glyph blit (a text
mode for the scaled blit) is for, see "What this cannot do".

## Frames and the cell pool

The PPU reads a box's cells when it draws them. The terminal keeps two copies of its cells in the window cell pool (408 cells) and flips between them with
the window table, so an update never tears: **w x h <= 204** (24 x 8, 32 x 6, 16 x 12...). `single` = 1 keeps one copy (up to 32 x 12 = 384) and writes it in
place: for a screen you change only while nothing is drawing. `zpt_open` returns -1 when the pool is too small. The pool is shared with the other
window boxes of the program.

`zpt_present()` writes only when something changed and costs one copy of `4 * w * h` bytes (a 24 x 8 screen is 768 bytes).

## Escape codes

`ESC [ n A B C D` move the cursor; `n G` column; `r ; c H` / `f` position (1 based); `0/1/2 J` erase display; `0/1/2 K` erase line; `s` / `u` save /
restore; `m`: 0 reset, 1 bold (bright foreground), 7 reverse (27 off), 30-37 / 90-97 foreground, 39 default, 40-47 background, 49 default. Control
characters: `\n` (down, scrolling at the bottom, column 0), `\r`, `\b`, `\t` (next multiple of 8). Writing in the last column does not wrap until the next
character (a cursor move cancels the pending wrap; a colour change or an erase does not). Anything unknown is ignored.

## Scrollback

`zpt_setup(w, h, lines)`: `lines` (up to 192, at least h) is the whole ring. Output pushes the top line into the history; `zpt_scrollback(n)` shows the text n lines
further back (negative = forward), clamped to what exists; new output snaps the view back to the bottom. Scrolling is a pointer move, the cells are rebuilt
from the ring only when the view or the text changed.

## Memory

Work RAM: `ZPT_RAM` (default `$6000`, `ZPT_RAM_SIZE` `$3800`: state, the cell image, a 256-byte staging area and the ring, `lines * w * 2` bytes). The library
is about 10 KB of code with zpcc and uses real calls (not `static inline`) because zpcc would otherwise copy its helpers into every
caller and not fit a bank. The font's tiles load through the PPU's tile mailbox, one tile at a time (~3 ms each): a 768 tile font is on screen after about 2.5 seconds, measured on the emulator. Fewer glyphs or pairs load faster.

## What this cannot do

* **Tiles cannot be made at run time**: the layers program serves the tile mailbox only before `RUN`. So the font and all its colour variants are fixed at start;
  there is no variable-width font on this path (a cell is an 8 x 8 tile), no glyph compositing and no runtime recolouring.
* **A box is fixed to the 8 x 8 grid.** The window layer never scrolls and has no pixel offsets.
