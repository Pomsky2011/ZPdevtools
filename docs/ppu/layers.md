# Two background layers + an overlay layer + sprites + window layer microcode

Status: built and tested (2026-11-16; window layer added the same day). Two scrolling 64x64 background layers with pixel scroll on both
axes, sprites of any size in 8x8 tiles, and one standstill window layer above everything (textboxes, HUD), running on the PPU's tile-row
queue (ZeroPoint `docs/ppu.md` "Tile-Row Queue"). A third, small layer drawn over the sprites (the overlay, "Overlay layer" below) was added 2026-12-20.
Generator `ZPdevtools/ucode/layers/gen_layers.py` (ppuasm has no data directives and a 16-bit immediate costs 8 cycles, so
the code is generated), CPU-side sprite list builder `zp_layers_sprites.h` and window table builder `zp_layers_window.h` (C89), layout
constants `zp_layers_layout.h` (generated), test `ZeroPoint/bin/test_layers <layers.bin> [seed]`. `gen_layers_v1.py` is the first version, which issued
every tile itself; it is kept because its measurements are why the hardware queue exists (see History).

## What the user asked for, and how it landed

| Asked | Result |
|-------|--------|
| 2 background layers, 64x64 maps, pixel scroll X and Y | Done. BG0 behind BG1, each layer scrolls independently, wrapping at 512 px |
| Sprites of configurable size | Done: any w x h in 8x8 tiles, hflip/vflip, array order within a priority |
| Sprite priority | Done, see "Sprite priority": behind BG0, between the layers, or above both (the default) |
| The PPU must never lag (a late band flickers the frame) | Guaranteed by construction and tested, see "Never lag" |
| Hardware: write-ahead queue, 128 tiles, framebuffer access given up | Done as a tile-**row** queue (a map row is one launch), 128 cells, `$E000-$FFFF` and `$C000-$DFFF` open bus in write-ahead mode |
| Late entries dropped with a sticky flag | Done (`$0364` bit 0); the tests assert it stays clear |
| RGBA16 only | Yes |
| 1 standstill layer above all the others, for textboxes | Done, see "Window layer": per band one ink span and one glass span, opaque ink hides the BG under it |
| Raster effects (per-line scroll, per-column displacement) | Done, see "Raster layers": per layer, X per scanline or Y per screen cell column, from a table in the frame block |
| A translucent box | Done as a blended fill (`glass`): any width (a full 32-cell row is ~12.5k of the band's ~278k channel-cycles) |
| A third background layer, for mist over the world, with text on top | Done as the overlay (BG2): over every sprite, under the text and the window, see "Overlay layer" |

## CPU interface

PPU memory (write-ahead mode makes `$C000-$FFFF` open bus, so everything lives below it; the PPU has its own 64 KiB, the
CPU's 128 KB of WRAM is unaffected):

| Range | Use |
|-------|-----|
| `$0370-$0395` | control block, words: `NCOLS SPREN FRAMES L1FLAGS TILEREQ TILEBANK TILEID RUN LISTBASE WINBASE L0FLAGS L0MODE L1MODE PALBASE PALREQ PALSRC L2BASE L2SCX L2SCY` (the last three are the overlay's, appended so every older word keeps its address) |
| `$0396-$03A5` | stack (grows up, 16 bytes: the calls nest 4 deep at most) |
| `$03A6-$0FFF` | code (4088 of the 4096 bytes below `$1000` are used, counting from address 0; the generator refuses to run past `$1000`) |
| `$1000-$1183`, `$1190-$1313` | window tables, two buffers (`WIN0`, `WIN1`): 4-byte header + 32 bands x 12 B |
| `$1320-$139F` | window glass fill: one row of 32 identical cells (`GLFILL`) |
| `$13A0-$19BF` | window cell pool, 392 cells: where the cells of window boxes live (nothing else reads it) |
| `$19C0-$19FF` | palette bank table (`PALTAB`): 32 words, one bank number per band (see "Palette banks") |
| `$1A00-$1DFF` | sprite tile cells, 4 bytes each, room for 256 |
| `$1E00-$1FFF` | palette, 256 x BBGR16, read once, by `PALETTE256` when `RUN` is set. **Free after that**: the overlay's map goes here, and the palette bank mailbox stages its palettes here (see "Overlay layer") |
| `$2000-$3FFF` | two frame blocks of 4 KiB (`$2000`, `$3000`): the four scroll words (`+0`), then the packed sprite stream from `+8` (a header word per band, then its 14-byte pieces; see "Sprite priority"; ~290 pieces fit) |
| `$4000-$7FFF` | BG0 map, 64x64 cells x 4 B |
| `$8000-$BFFF` | BG1 map |

- **Cells** (both maps and sprites): word0 = tile ID in the low byte, word1 = `bank | attrs | $1000` (bank bits 0-1, T = `$04`,
  H = `$08`, V = `$10`). Tile data is 8bpp (the 256-entry palette), so each layer can own an index range. A cell with T is
  see-through where its palette entry has alpha 0.
- **Frame block** (double-buffered): the sprite lists *and* the four scroll words `SCX0 SCY0 SCX1 SCY1` (0-511) live in one 4 KiB
  block at `LISTBASE`; the scroll words are at `+0` and the sprite stream starts at `+8`. The PPU snapshots `LISTBASE` (and `NCOLS`, `SPREN`, `L1FLAGS`) once per
  frame (and `WINBASE`), so the CPU fills the *idle* block (`$2000` or `$3000`) at its leisure, then writes `LISTBASE` to flip: scroll and sprites
  change together and nothing tears. Because `FRAMES` increments when the PPU takes the snapshot, the CPU can zero it, wait for
  it to turn non-zero, and then know the other block is free. `L1FLAGS` is OR'd into BG1's queue flags (`$40` makes the whole
  layer transparent where its tiles are alpha 0); `L0FLAGS` does the same for BG0 and is 0 (opaque) unless the CPU sets it, which is what
  lets a sprite *behind* BG0 show (see "Sprite priority"). Both are snapshotted once per frame.
- **Maps are read when drawn**: a queued row's cells are read at dispatch, not at launch. Update a map (or the sprite cells)
  only where the PPU is not about to draw, or double buffer it.
- **Sprites**: fill `ZPL_Sprite {x, y, w, h, cells, flags}` entries and call `zpl_build_lists()`, then `zpl_pack_stream()` to
  squeeze its dense rows into the frame block at `ZPL_STREAM_OFF` (after the scroll words). Each tile row of a sprite becomes one *piece* per 8-row band its rows touch, clipped to that band,
  so a sprite always sits in the same band as the BG rows it must go over. Later sprites are on top. All sprite pieces are
  transparent (alpha-0 pixels skipped). Set `SPREN` non-zero to enable sprites. `flags` also picks the sprite's priority.
  A piece launches only the cells that touch the screen (at most 33, whatever the sprite's width; mirrored sprites are clipped from the matching end), so a sprite may
  be any width up to the 256-cell store and hang off any edge: a 200-tile boss with a corner showing costs the blitter a corner.
- **Starting up and tiles**: the PPU idles until `RUN` is non-zero, serving tile uploads (tile pixels can only be written through the
  `$0300` window, which is keyed on the PPU's live bank/ID). To upload a tile the CPU writes `TILEBANK`, `TILEID`, then
  `TILEREQ = 1`; the PPU selects the tile and sets `TILEREQ = 2`; the CPU writes the tile's 64 bytes to `$0300-$033F` and sets
  `TILEREQ = 3`; the PPU clears it to 0. Upload the palette (`$1C00`), maps and sprite cells first, then set `RUN`: the PPU loads
  the palette and starts its frame counter level with the hardware's *then* (not at power-on: a cart can spend many frames
  uploading, and a counter initialised at power-on starts far behind the hardware's and every row is in the past).
  `RUN = 1` is the first start; to run again after a pause use `RUN = 3` (next paragraph).
- **Pause and resume**: the CPU writes `RUN = 0`. The PPU looks at `RUN` at the top of every frame; when it is 0 it goes back to the idle loop above, so tile uploads work again with the maps,
  sprite cells, palette banks and control words left exactly as they were. The CPU sees the pause take hold by the same handshake as any upload: `TILEREQ = 1` is answered with 2 once the PPU
  is idle (at most the frame in hand later). Writing `RUN = 3` resumes **without loading the palette again** (the palette copy's memory is the overlay's by then, and any word there would be
  loaded as colours): the `PALETTE256` only follows a `RUN` of exactly 1. The frame counter and the layout of the frame blocks are untouched, so a resumed frame builds on the one before the pause.
  Nothing is drawn while paused: the display keeps what it last showed, so a game fades or blanks first if that matters. This is what the C library's `zpl_pause()` / `zpl_resume()` do; the
  cost is a load and a compare a frame, and 14 bytes of microcode net (small savings elsewhere paid for the rest). Tested by `test_layers` ("pause and resume": six pauses with 1 to 16 tiles changed in random banks,
  the palette copy's memory filled with junk to show it is not reloaded, then rendered against the reference).

## Window layer

One layer above BG0, BG1 *and* sprites that never scrolls: a 32 x 32 grid of 8x8 cells, described to the PPU as **spans** per 8-row band. The
CPU states it as a list of boxes (`zp_layers_window.h`, `ZPL_Box {col, row, w, h, cells, kind}`) and `zpl_build_window()` turns that into the
table. `WINBASE` (control word, snapshotted per frame like `LISTBASE`) points at the table; **0 = no window**, which costs nothing and is what
every cart that does not know about the layer has. Tables are double-buffered like the frame blocks: fill the idle one (`ZPL_WIN0` /
`ZPL_WIN1`), then write `WINBASE`.

| Kind | What it is | Effect on the layers below |
|------|------------|----------------------------|
| `ZPL_BOX_SOLID` | ink: your cells (4 B, same format as a map's), opaque | the BG under it is **not drawn** (the producer launches only the columns it does not hide) |
| `ZPL_BOX_OVERLAY` | ink drawn with T: alpha-0 pixels show what is below (text on glass, a border) | none: costs its full blit time |
| `ZPL_BOX_GLASS` | a blended fill from the fill row `ZPL_GLFILL` (you fill its 32 cells), drawn under the ink of the same band | none |

- **Spans.** A band holds at most one ink span and one glass span, each a run of cells in one row: of boxes that share a band, the first in array
  order wins there. Table: header `GLMODE` (1 average, 2 subtract, 3 add; the second header word is reserved for the alpha, see below), then per
  band six words `INKCNT INKCOL INKSRC INKFLG GLCNT GLCOL` (`INKFLG` 0 = solid, `ZPL_F_TRANSPARENT` = overlay).
- **Cells.** A box's cells live anywhere in PPU RAM (the pool at `ZPL_WINCELLS`, 392 cells, is what is free); they are read when drawn, like a
  map's. Cells of a SOLID box must be opaque: no T attribute and no alpha-0 colours, because the BG under them is not there to show through.
  This is a pool of boxes and not a flat 32 x 32 map (4 KiB) because PPU RAM has no 4 KiB left once the maps, the frame blocks, the code and
  the sprite cells are in; a 28 x 12 textbox is 336 cells.
- **Culling.** Under a solid span the producer skips every BG cell the span hides. With a fine X scroll the cells at the span's two ends still
  show part of themselves, so it draws `[0, ICOL + (FX != 0))` and `[ICOL + ICNT, 33)` of each layer, two launches per half instead of one.
  `test_layers` checks it pixel for pixel at the screen edges, 1-cell and full-width spans, every scroll phase.
- **Glass.** The blit snapshots the blend settings when the row is launched, so the producer pushes the blend mode just before the glass launch
  and puts blend mode 0 back right after it; nothing else is ever blended. **Alpha is fixed at 15**, so the strength is the mode's: average is
  50% of the box colour, subtract darkens by it, add lightens by it. Why not a variable alpha: `applyTranslucency` reads the *live*
  translucency when a blit retires, not the blit's snapshot, so a lower alpha would leak into every blit that retires between the push and the
  restore (it changes a pixel's alpha bit, and the glass test would need timing-dependent expectations). Using the snapshot there is a core
  change (`CORE_REVISION`), not done. A blended pixel over a destination that is exactly `$0000` is written unblended (the blit skips the blend
  when the destination is all zero).
- **Budget.** Per band, in the unit of `ZPL_BAND_BUDGET` (the sprite time over the worst background): a solid span *saves* time (the BG it
  hides costs 2 x 264 per column, it costs 264), an overlay costs 264 per cell, glass 392. `zpl_build_window(boxes, n, mode, budget, table,
  spriteBudget)` admits ink first, then glass, while the net cost stays within `budget`, drops what does not fit (returns the count) and fills
  `spriteBudget[b]`, what is left of the band for sprites: pass it to `zpl_build_lists_bands()`. At the shipped 150000 every box fits (a full
  row of glass is ~12.5k, of overlay ~8.4k) with ~125k left for sprites, which is about what `ZPL_MAXP` full-height 33-cell pieces ask for. (On
  the old 340-cycle line the budget was 1300 and only ~3 cells of glass fitted per band.)
- **Order.** Sprites behind BG0, BG0, sprites between, BG1, sprites above both, then the window per band (glass, then ink): queue order is z-order, and the hardware retires a blit only
  after the older ones it overlaps, so the glass reads a finished background and a sprite never shows through a box.
- **Producer.** A window band costs the PPU more than a plain one (the BG launches double under a culling span, plus the window's own), so
  the producer had to get cheaper first, see "History: producer cost".

## Overlay layer

A third scrolling layer (BG2) drawn **after** the sprites above both layers and **before** the text and the window: mist, fog, rain or a vignette over the world and everything in it, with text still readable on top. Queue
order is z-order, so no sprite priority changed: the three sprite priorities are as before, and the overlay simply covers them all. It is always see-through (the queue's T flag, so a cell's alpha-0 palette
entries leave holes), has no raster modes and takes no part in the window cull (the window is drawn after it, so the picture is right).

- **The map** is 16 x 8 cells, 512 bytes, cells as in the other maps (tile id word, then `bank | attrs | $1000`), and repeats every 128 x 64 pixels. It lives at the PPU address in the control word `L2BASE`
  (`0` = overlay off, the default). A cart puts it at `ZPL_PAL`, `$1E00`: the PPU reads the palette copy once, when `RUN` is set, so from the first frame on that memory is free. (There is no room for a
  larger map: the PPU's 64 KiB are spoken for, which is why the map is small. A mist drifting at its own speed hides the repeat.) The tiles come from any bank; `png2zp` puts them in bank 2 beside BG1's.
- **Scroll.** `L2SCX` / `L2SCY`, control words read once a frame with `L2BASE` (not in the frame block: that keeps the block's layout, and every other program that shares it, as it was). X is reduced
  modulo 128 by the microcode, Y modulo 64 per band, so any value is fine. They are not double-buffered with the sprites: the overlay may lag the world by a frame, which does not show in a layer that drifts on its own.
- **Drawing.** The hardware wraps a cell row only at 64 cells, so a row of the 16-cell map is launched in segments of at most 16 cells (`ov_row`): up to three per half-row, two halves per band under a fine Y
  scroll, six launches at the most (~10k channel-cycles of the band's ~278k). A band with the overlay off pays a `JSR`, a compare and a `RET` (~35 PPU cycles a band, which the producer has to spare: the tests below show it). The launches go through one shared `do_launch` (a JSR is ~26 PPU cycles, and a
  band with six of them can afford it).
- **Palette banks** stage their 512 bytes in the same place as the overlay's map. The C library does the sharing: `zpl_palette_bank_load()` takes the overlay off, waits two PPU frames, stages, waits for the
  ack, and puts the map back (a few frames of no mist while a bank loads).
- **C library**: `zpl_overlay_load(src)` (after `zpl_start()`: it waits a PPU frame so the palette copy has been read), `zpl_overlay_on(1)` / `(0)`, `zpl_scroll(2, x, y)`. The scroll goes out with every
  `zpl_frame()` while the overlay is on; with it off the library writes none of the three control words. `png2zp`: `bg2.png` (up to 128 x 64 pixels, repeated over the 16 x 8 cells), `ASSET_MAP2`.
- **Test.** `LAYERS_OVERLAY=1 test_layers <layers.bin> [seed]` puts a random overlay in every scene of the whole suite (all scroll phases, sprites of every priority, text, windows, raster layers, saturated
  bands) against the per-pixel reference, which draws it after the sprites above both layers.
- **Code space.** The overlay needed ~250 bytes in a program that had 116 left. What bought it back: the program starts right after the 16-byte stack instead of at `$0400` (~90 bytes), the poll loop of
  every launch folded into one conditional jump (a label jump is three instructions and a `JSR` nine), the cold launches shared, `BG0` / `BG1`'s call setup shared, neighbouring control words read with one
  address load, `li DP` instead of `li T3` + `SETDP`, and the startup constants derived from each other.

## Palette banks

The rev 17 PPU keeps eight palettes (`docs/ppu.md` "Palette banks and launch-time snapshots") and every blit uses the bank that was selected when it was *launched*. The microcode turns
that into a per-band palette: before the launches of band `b` it writes the bank number `PALTAB[b]` to the PPU's `$0252`, so the sprites, both layers, the text and the window of the band
are all drawn with it. A sky that fades down the screen, water below a horizon, a lightning flash or a day/night change one band at a time need no extra drawing.

- **The table.** `PALBASE` (control word) = the PPU address of a table of 32 words, one bank number (0-7) per band; `0` = off, bank 0 everywhere (the default). `PALTAB` (`$19C0`) is a
  free 64 bytes reserved for it, but any address works, so a cart that wants no tearing keeps two tables anywhere in free PPU memory and flips `PALBASE`. `PALBASE` is read at the top of each
  band: a change is seen from the band the PPU is producing next (the PPU runs a frame ahead of the beam, so it is the next frame in practice).
- **Loading banks 1-7** (bank 0 is the palette loaded at start, as before): the CPU puts the 256 colours (512 bytes) anywhere in PPU memory, writes their address to `PALSRC` and
  `bank + 1` to `PALREQ`; the microcode loads them with `PALETTE256` between frames and clears `PALREQ` to say so. A request waits at most one frame, and blits already launched keep the
  palette they were launched with (copy on write), so a bank can be reloaded while the previous frame is still being drawn. Only after `RUN`: before it the microcode is serving tile uploads.
- **Cost.** About 20 PPU instructions a band for the select (not measured on its own: the never-lag saturation tests all still pass with it); the microcode grew by 132 bytes (3980 of the 4096). It turns on `$0362` bit 3 (the rev 17 ports), which also makes `$0250-$02FF`
  live ports (`zp_draw.h`, `docs/ppu.md`): the layers microcode does not touch them otherwise.
- **C library.** `zpl_palette_bank_load(bank, src)`, `zpl_band_bank(band, bank)`, `zpl_band_banks_use()`, `zpl_band_banks_at(addr)`, `zpl_band_banks_off()` (`zp_layers.h`).

Test: `bin/test_layers` "palette banks" (a random bank per band with BG, sprites of every priority, window boxes of all three kinds and proportional text, a table of the CPU's own, one bank
everywhere, and off again) against a per-bank reference; mutation-checked (band index, bank select, mailbox target, ack, off path). `LAYERS_BANKSONLY=1` runs only these.

## Sprite priority

A sprite's `flags` bits 2-3 pick where it sits in the band's launch order (`ZPL_SPR_PRIO_MASK`):

| Flags | Constant | Sits |
|-------|----------|------|
| `$00` | (none) | above BG0 and BG1 (the default, and the only choice before this existed) |
| `$04` | `ZPL_SPR_PRIO_MID` | between BG0 and BG1: BG1's opaque pixels cover it |
| `$08` | `ZPL_SPR_PRIO_BACK` | behind BG0 |

- **Behind BG0 needs a transparent BG0.** BG0 is opaque by default, so a sprite behind it is completely covered and never shows. Write
  `ZPL_F_TRANSPARENT` (`$40`) to `L0FLAGS` and BG0's alpha-0 pixels let it through; what is behind everything is black.
- **Within one priority** later sprites are on top, as before; the builder keeps array order and the admission budget (`ZPL_BAND_BUDGET`,
  `ZPL_MAXP`) is shared by all three priorities of a band, so a band never holds more than `ZPL_MAXP` pieces in total.
- **Stream format.** Per band the PPU reads a header word: bits 0-3 are the number of pieces above both layers, and `ZPL_EXT_FLAG` (`$10`)
  says the band also has pieces behind BG0 or between the layers. A plain band is the header and its pieces (14 B each), exactly the
  old format, so a stream built for the old microcode still runs. An extended band reads, after the header, `[count][behind pieces]
  [count][between pieces]` and then the above pieces, so it costs 4 B more. `zpl_build_lists_bands()` and `zpl_pack_stream()` do all of
  this; in the dense form the two extra counts sit at `ZPL_EXT_OFF`.
- **Cost.** The plain band is the old straight line (BG0, BG1, sprites, window) with one compare of overhead, and the saturation tests
  have the same edge as before (see "Never lag"). An extended band takes a separate path that costs about 40 PPU cycles more. A mixed-priority saturation
  case is in `test_layers`.
- **Demo:** the ship flies between the layers, so the clouds (BG1) pass in front of it.

## Text

Proportional text: a **glyph** is one 8x8 tile cell at any pixel x on one 8-pixel band. Each is a 6-byte record `[X][TILE][ATTR]` in the band's stream, launched as a one-cell
transparent blit (the same queue flag as a sprite piece), so a band takes up to `ZPL_TEXT_MAX` = **48** of them. Text is drawn after the sprites above both layers and before the
window layer, and `SPREN = 0` hides it with the sprites. The tile and attribute words are a sprite cell's (any bank, flips, palette half).

- **Stream format.** `ZPL_TEXT_FLAG` (`$40`) in the band's header word says a text group follows, and needs `ZPL_EXT_FLAG`: after the above pieces comes `[count][count x 6 B]`. A
  band with text and no behind/between pieces is an extended band with two zero counts (4 B). A count above 48 is cut to 48 and the rest skipped, so the stream stays in step. A plain
  band (header 15 or less) takes the old straight line and costs nothing; an extended one costs ~40 cycles, plus ~60 a glyph.
- **Host builder** (`zp_layers_sprites.h`): `zpl_build_text(glyphs, n, text)` makes the dense form (glyphs wholly off the screen are left out, at most 48 a band) and
  `zpl_pack_stream_text(lists, text, out, cap)` packs it with the sprites.
- **Console library** (`zp_layers.h`, opt-in: `#define ZPL_TEXT 1` first): `zpl_glyph_set(slot, x, row, tile, attr)`, `zpl_glyph_hide(slot)`, `zpl_text_clear()`; 192 slots, later slots over earlier. They take part in the same
  rebuild as the sprites, share the frame block's 4 KiB with them (6 B a glyph, 2 more for a band's first) and are admitted in slot order; what does not fit is counted in the state (`tdropped`).
  The terminal's `zpt_label_*` (`docs/sdk/text.md`) draws proportional strings through them.
- **Never lag.** The step-4 count of "Why it cannot lag" becomes 691 + 48 = 739 cells in a band: ~26.3k cycles to drain plus ~6k for the producer is ~7.4 L, still under the 8 L between
  bands, with less margin than before. This is argued, not proved: the builder's per-band sprite budget (`ZPL_BAND_BUDGET`) does not count glyph cells, so a band's text is on top of whatever the budget admits. It is exercised by `test_layers`, with no late row so far: text alone, among sprites of every priority, under a window, off both edges, a count
  past the clamp, nine consecutive bands of 48 glyphs, and runs of full 15-piece sprite bands with a 48-glyph row on each (as many as the 4 KiB block holds), plain and with both layers per-column Y.
- **Text sits on the band grid** (8-pixel rows); x is free. Colour per glyph comes from its cell (which palette half the font pair uses), so a font baked per colour pair gives per-glyph colour.

## Raster layers

A layer can be bent per scanline by a table, the way HDMA bends a console's scroll registers: water ripples, heat shimmer, a curved road, a waving
banner. Each layer has its own mode (`L0MODE`, `L1MODE`; `zpl_layer_raster(layer, mode)` in the C library):

| Mode | Constant | The table | The layer's own scroll |
|------|----------|-----------|------------------------|
| 0 | `ZPL_RASTER_NONE` | none: a plain layer, byte for byte what it was | both axes |
| 1 | `ZPL_RASTER_X` | per **scanline**: 256 words, the X scroll of line y (0..511) | X is ignored, Y applies |
| 2 | `ZPL_RASTER_Y` | per **screen cell column**: 33 words, the world row shown at screen row 0 by column k (0..511) | Y is ignored, X applies (it picks the world column and the fine X) |

Never both on one layer: an X shift moves the column grid that the Y effect hangs on. The two layers are independent, so BG0 may ripple while BG1 waves. Sprites
and the window layer are screen-space and unaffected.

- **Where the table lives.** At the *end* of the frame block, BG1's topmost, so it is atomic with the flip like the scroll words and sprites. A per-line X table is
  512 B; a per-column Y table is 132 B because the PPU wants the world row split in two (33 words of the tile row 0..63, then 33 words of the fine row 0..7: a band is 8
  lines, so it needs one add per column instead of a divide). The C library does the split in `zpl_raster_set()`; code that writes the block by hand
  (`test_layers`) does it itself. `ZPL_TAB_ADDR(base, mode0, mode1, layer)` says where a table goes and `ZPL_STREAM_CAP(mode0, mode1)` how much room the sprite stream has left.
- **Fewer pieces per frame.** The tables take room from the sprite stream: a frame holds 278 pieces with no table, 205 with two X tables, 268 with two Y tables
  (`zpl_max_pieces()`). The per-band cap of 15 is unchanged. A table is read as the band is produced: write it into the idle block, like everything else.
- **Changing a mode** takes effect on the next frame the PPU starts, but the mode word is read a little apart from the frame block it goes with, so change it when a one-frame
  glitch of that layer is acceptable (like rewriting a map).
- **How it works.** `frame_loop` reads the two mode words, puts each table pointer in the scroll word of the axis the mode does not use and adds a mode bit to the layer's flags
  (`$80` X, `$200` Y: plain flags are `$00`/`$40`); `do_layer` jumps to a raster path when a layer's flags are above `$40`, which costs a plain layer one compare and a not-taken jump (~10 PPU cycles a band). *Per-line X* launches the
  map row once per scanline, clipped to that line (a one-line cell is ~40 channel-cycles instead of ~264, so the band costs the blitter about 20% more than a plain one).
  *Per-column Y* launches one or two single-cell rows per column (the tile row clipped to the part in the band, like a plain layer's two halves): the same blitter time as plain, but
  ~66 launches per layer per band, so here the PPU's own program is the thing to watch.
- **The window cull is not applied** to a raster layer: the opaque ink is drawn after and covers it, so the picture is right, it only costs blitter time the cull would have saved.
- **Tests.** `test_layers` checks every combination of the two layers' modes against the per-pixel reference (random tables, with sprites of every priority and with a window), and the saturation
  tests run with raster layers; `t19_layers_raster` checks the C library's stream and tables against the host builder under both compilers.

## Never lag

The requirement was that the PPU can never lag, because one late band flickers the frame. Four things make that hold:

1. **Rows name their frame.** Every launch carries the frame number it belongs to (`$035E`) and the hardware places it. An
   earlier version computed a frame offset once per band and then blocked on queue space; by the time it launched, the
   hardware had crossed scanline 257 and the piece landed a whole frame late. The queue is in order, so that one held entry
   blocked everything behind it for a frame: exactly the cascade to avoid. With the frame in the launch there is no race.
2. **Late work cannot block.** A frame the beam has passed is dispatched at once and flagged late instead of waiting.
3. **Admission control is by blitter time and by count** (and a window takes its share out of the band, see above). The hardware has a fixed amount of blit time per band (8 channels,
   8 lines x 4343 cycles = 34,744 cycles each, ~278k channel-cycles; it was 2720 cycles each on the old 340-cycle line), the two layers take ~20k of it under a
   fine scroll, and what is left is what sprites may use. The list builder admits sprite pieces per band up to `ZPL_BAND_BUDGET` channel-cycles
   (a tile costs `8 + 32 x rows written`), and at most `ZPL_MAXP` = 15 pieces in total (the most the header's count field takes); anything
   beyond that is dropped deterministically (the builder returns the count). Since the raster was stretched the count is what binds: a piece launches only the cells on the
   screen (at most 33), so the widest possible band, 15 full-height pieces of 33 cells, is 495 cells, ~131k channel-cycles, under half of the band's capacity. On the old line it was the other
   way round (a 4-tile piece cost four times a 1-tile one, so the blitter time was the limit, and `ZPL_MAXP` was 8).
   The frame blocks bound a frame too: a block is 4 KiB, so ~290 pieces per frame whatever their bands.
4. **A worst-case test.** `test_layers` saturates bands with far more sprites than the budget admits (up to 16
   four-tile sprites per band, and 15 sprites of 16, 32, 64, 128 and 200 tiles, the giants with only their middle cells on the screen, sharing one cell array so nothing but the budget and the piece cap limit them), under fine scroll on both
   layers, and asserts the late and overflow bits stay clear. A frame block holds 278 pieces, so a frame cannot have all 32 bands full: the test fills the most
   consecutive bands a block takes (18 bands of 15 pieces), once at the top of the screen and once at the bottom, right before the frame wraps. It prints
   what it loaded (most pieces in a band, in a frame, widest piece) so a pass shows the bands were full, and the loader refuses a piece of over 33 cells. With `LAYERS_ALLPHASES=1` it does so for all 64 combinations of
   the two layers' fine-Y phase, the only thing the background's cost depends on.

Measured limit: there is none below what the builder can ask for. With all 64 fine-Y phase pairs (`LAYERS_ALLPHASES=1`) and saturated
sprites, up to 15 full-height pieces of 33 cells per band (the exact worst case, 495 cells, 130,680 channel-cycles, so the budget never binds before the piece cap does), in runs of
18 consecutive full bands at the top and at the bottom of the screen (the most a 4 KiB frame block holds: 270 pieces), including sprites up to 200 tiles wide with only
their middle on the screen, with and without a window (7 shapes x 5 scrolls x
every sprite load, from a 1-wide full-height box to a 28 x 12 textbox, overlay and glass), and with the pieces spread over the three priorities: no band goes late at the shipped `ZPL_BAND_BUDGET` of
**150000**. (Until this was fixed the saturation loops left each sprite's `y` unset, so they did not fill the bands they claimed to; and they tried to fill all 32, which a frame block cannot hold.) On the old 340-cycle line the same test had an edge: clean through 1800 and first late at 2100 (2400 and up with a window),
so the shipped budget was 1300, about 40% under it. The producer is a similar story: it used to be ~90% busy at 8 one-cell pieces
under a window and now has 12.8x the time (see "History: producer cost" for what it took then).

**With raster layers** the same saturation runs (every combination of the two layers' modes, random tables, the worst sprite loads, also under a window) never go late either, but the
margin is not the same for every mode, because the PPU's own program, not the blitter, is what a raster layer loads. `gen_layers.py --pad N` (and `ucode/layers/slack.sh`) builds the
program with N spin iterations after every queue launch (each costs ~13 PPU cycles, plus 8 to set up) and the saturation tests find the first N that goes late. Measured:

| Layers | Spare PPU cycles per launch (the load is the heaviest: 15 pieces of 32+ tiles over 17 bands) |
|--------|------|
| plain, per-line X, one layer X and the other Y | at least 112 (no configuration late at N = 8) |
| both layers per-column Y | 73 clean, 86 late (N = 5, 6). The first version of the Y path, before it split the table and kept running counters, was clean at 47 and late at 60 |

Both Y is the heaviest because each layer makes ~66 single-cell launches a band and the sprites' blitter work comes after them in the queue. It is still the combination with the least margin; if a
game needs both layers in per-column Y *and* every band full of the widest sprites, that is the number to watch (`zpl_present()` returns the pieces dropped, and a lower sprite budget buys margin).

Also verified: per-frame production keeps pace with the beam (the frame counter advances once per beam frame), and every
case is compared against an independent per-pixel reference over the whole frame (BG0, BG1, sprites), on several seeds.

### Why it cannot lag (the argument)

Informal, in cycles of the 4343-cycle line L, for RGBA16 (a 16-row window) with this microcode the only thing feeding the queue (a `TILEDRAW` mixed in
counts as overlapping everything and voids step 2). Band b is rows 8b..8b+7, and every cell is clipped to one band.

1. **Every cell has at least 9 L.** A cell can be dispatched once its last row is clear (`Display::rowIsClear`), and every cell of band b is clear from
   scanline 8b-7 on. It is late if it completes after the start of scanline 8b+2, when its first row leaves the window. That is 9 L = 39,087 cycles for
   the band (the vblank only adds slack: the window stops moving there).
2. **A cell holds its channel at most 271 cycles.** It completes at `max(dispatch + cost, done_j + 1)` for the latest-finishing older blit j that overlaps
   it. That chain stays among the blits still in flight (at most 7 others) and ends in one that simply finishes at its own cost (at most 264), so
   264 + 7. A blended glass cell is 399, and glass is launched last in its band.
3. **So the queue drains 8 cells per 272 cycles**, at least one per 34 (the 9-cycle dispatch gap is smaller).
4. **A band holds at most 691 cells**: 132 background (33 columns x 2 clipped halves x 2 layers), 495 sprite (15 pieces x 33 cells: why the builder clips to
   the screen), 64 window. That is ~24.6k cycles to drain plus ~3k for the producer's ~25 launches (an estimate, ~50-100 cycles each): 6.4 L.
5. **Bands arrive 8 L apart.** Band b is released by (8b-7) L and takes at most 6.4 L, so it is done before band b+1 is released: every band starts on
   an idle machine and finishes with at least 2.6 L (~11k cycles) to spare. No backlog carries.

What this leans on: the producer's per-band cost (estimated, not measured), the cost constants (`test_queue_timing` pins them), the builder's 33-cell clip
(`test_layers` refuses a piece over 33 cells), and the 15-piece cap. The saturation tests are the check that the arithmetic is not fooling itself.

## How it works

- A **producer loop** on the PPU walks 32 bands per frame. For each band and layer it computes the world row and column, then
  launches one queue row per half of the tile row (a fine Y scroll splits every tile row across two bands, clipped to the
  band, so z-order between layers stays exact), with the hardware wrapping the 64-cell map row. The band's sprite pieces behind BG0,
  BG0, the pieces between, BG1, then the pieces above both, because queue order is z-order. The hardware holds each row until its screen rows are safe to write.
- The producer runs ahead of the beam by however much the 128-cell queue holds, and blocks (`wait_space`) when it is full.
- The first frame after start is a transient (the producer starts a frame ahead); the tests judge frames after it.
- One band costs about 50 PPU cycles per launch, so the PPU is mostly idle: the blitter is the bottleneck, as designed. The frame number is written once per frame
  (`$035E` keeps its word), and `launch` is inlined at its call sites.
- A band with a window reads its record first (`ICNT`, `ICOL`), draws each BG layer's visible columns (`do_range`), then the sprites, then
  `do_window` (glass pass, ink pass).

## Demo cartridge

`demo/build_demo.py` builds `demo/build/demo.zpb` (dev-signed): sky bands, parallax clouds and a foreground strip on BG1, a
stone-and-dirt ground on BG0, and a ball, a 2x2 box and a 4x2 ship moving over them, looping every 256 frames; above it all a static window: a
30 x 5 textbox (solid, so the BG under it is not drawn) with its own 5x7 font, and a 3 x 3 frosted-glass lens over the ground. Run it with
`zeropoint_sdl demo/build/demo.zpb`, or capture frames headlessly with `dump_splash none demo/build/demo.zpb <prefix> <frames...>`
(`none` boots through the native HLE boot ROM). The CPU program is generated DEF88186 assembly: `COP #$F7` loads the PPU program,
DMA copies the palette, maps, sprite cells and the window (table, glass fill row, textbox cells), the tile mailbox uploads the 57 tiles, then each frame it DMAs the next
precomputed 256-byte frame block (scroll words + packed sprite stream, `demo/gen_frames.c`, built with the same
`zp_layers_sprites.h`) into the idle buffer and flips `LISTBASE`, then waits for the V-blank timer (`$D80050` bit 7) so the loop
steps once per 1/60 s of console time (256 steps, 4.3 s) instead of once per PPU frame (~766/s). The ROM carries 64 KiB of frame blocks in its PPU segment
(bank `$10` up), which `zplink` accepts as one blob.

The cart is signed v3 (`--codesize`, only the CPU program is hashed at boot) and the CPU asks the Boot ROM to verify each 16 KiB
chunk (`COP #$FF`) before reading it. It used to be v1: the real Boot ROM hashes a v1 payload in software and `sha256_hash` is
single-bank, so a 2 MB v1 demo ran the hash for minutes and then halted on a failed verify. Through the real Boot ROM the demo
now reaches the cartridge in about 12 s of console time (`dump_splash <bootrom.bin> demo.zpb ...`, `PB=$00` by frame 9000).

Traps hit while building it, so the next cart does not repeat them: `zp_dma_load` rounds every length up to 256 bytes and spills zero padding past the end,
so a small asset right below another one in PPU RAM zeroes its start (the window's three DMAs are ordered so the cells, which sit after the fill row, go last); `cpuasm` only recognises `,X` in upper case (`,x` silently
assembles a plain long address, so a copy loop reads and writes one byte); immediates are always one byte; there is no `CPX #`
or `CMP` with a long operand (compare through A, or zero a counter and test `BEQ`); a PPU image copied by `COP #$F7` goes
through the PPU window, so its padding must be zero bytes (a `NOP` word writes `$10` into the live ports below `$0400`).

## Limits and what is not done

- Sprite priority is per sprite and has three levels; the overlay and the window are always above them. There is no per-tile BG priority (a BG tile over a
  sprite): BG rows are launched whole.
- No per-sprite blend. The queue snapshots the global blend settings at launch, so a blended sprite is a launch with different
  settings pushed first; not wired up.
- **An unloaded map is not empty.** PPU memory starts as zeros, and a zero cell is tile 0 of bank 0, whose pixels are opaque: a BG1 whose map was never loaded (it is see-through only where a tile's palette entry
  has alpha 0) covers BG0 with a screen full of tile 0, and BG0's scroll seems to do nothing. Load both maps even if a game has no use for BG1: a map of one fully transparent tile (`png2zp` makes it from a
  transparent `bg1.png`). The overlay has no such trap: it is off until `L2BASE` is set.
- Sprite cell storage is 256 cells; sprites may share cell arrays (the saturation test does).
- A band whose sprites exceed the budget silently loses its overflow pieces (the builder reports how many).
- The C library for the console side is `include/zeropoint/zp_layers.h` (docs/sdk/README.md, example: the game template `game-template/`, via `examples/layers-game/`). Its frame builder is an
  unoptimised C port of the host builder in `zp_layers_sprites.h` and costs ~10-12k CPU cycles per sprite, so a game with many moving sprites still
  wants the host to precompute them (as the demo does) or hand-written assembly for `zpl_pass`/`zpl_layout`.
- `NCOLS` is fixed at 33 (full width at any fine X).
- Window: one ink span and one glass span per band (two boxes side by side in the same rows do not both fit; the later is dropped there), a
  392-cell pool and no flat 32 x 32 map, boxes are cell-aligned (no pixel offset), glass alpha is fixed at 15 (see "Glass"), and glass over a
  fine-scrolled background is a few cells wide because the blitter is nearly full with the two layers.
- A box's cells are read when drawn, so rewrite them (a typewriter text) in place only where the PPU is not about to draw, like a map.

## History: producer cost

(Written for the old 340-cycle line, core revision 12 and before. With revision 13's 4343-cycle line the producer has 12.8x the time per band and none of
these margins binds any more; the rule about label jumps below still holds, they cost ~10 cycles.)

Adding the window made the saturated tests fail at the shipped budget. Measured with a throwaway harness that samples the PPU's execution pointer:
the producer's wait-for-queue-space loop was idle only 9.9% of the time at 8 one-cell sprite pieces per band, and a window band (BG launches
doubled by culling, plus the window's two) pushed it past 100%. What it spent: every launch was a `JSR launch` that did a `JSR wait_space` (a
call and return are ~26 cycles each), a 16-bit immediate for `DP` (8) and nine word stores. Now `launch` is inline, `DP` is set from a register
that already holds the port address, the frame word is written once per frame, the guard against an impossible count is only in the sprite path,
and a sprite piece is read straight into the launch registers (one `MOV` + `ADD DP` per word) instead of copied word by word through a
temporary. Idle at 8 one-cell pieces rose from 9.9% to 38.5% without a window, and the worst windowed band (a full-height 1-wide box, which
saves almost nothing but still splits every BG row) is 10.7% idle at 8 pieces. Those are the numbers to watch if the producer grows again.

Sprite priority hit the same wall. **A label jump is ~10 cycles, taken or not**: `ppuasm` expands `JMZ label` (and `JMG`, `JNG`, `JNZ`, `JMR`) into
four `TARREG`/`SETBYTE` instructions that load the target into `R62` (8 cycles) and then the jump, so the one-line `CMP` + `JMG` that
looked like 2 cycles cost ~10. The first version (header decode and two more tests on every band) failed the windowed saturation test at
a budget of 1700, where the old microcode held to 2400-2500: the same instruction count as a few "free" compares, ~35 cycles per band. The
fix was to count jumps, not instructions: the plain band has one test and no jump back (the extended band is out of line, it falls straight
through to the window), the header read is unconditional (`MUL` by a 0/1 `SPREN` instead of a compare and a jump), and `do_layer`'s "world
row mod 512" no longer divides (scroll Y is reduced once per frame, then one conditional subtract: ~9 cycles saved per layer per band). The
edge is the same as before the change (fine at 2400-2500, as measured by `LAYERS_BUDGET=...`). A delay-injection experiment (extra
`INC`s at the top of every band) is a good probe: the old microcode tolerated ~24 cycles per band there.

## History: why the hardware changed

The first version (`gen_layers_v1.py`) issued every tile with `SETTILE`/`SETPOS`/`TILEDRAW`. Measured with `test_layers` v1:
33 cycles per cell, which is both its issue cost and the blitter's capacity, with 829 (tile-aligned) to 1232 (fine scroll)
cycles of fixed overhead per band, and 5546 cycles per band for two fine-scrolled layers against an 8-scanline (2720 cycle)
band. Two full layers did not fit even tile-aligned. A late row left stale pixels from earlier frames, which is the flicker.
The write-ahead tile-row queue, the signed/absolute rows, the overlap-only retire order and `Display::rowIsClear` came out of
that. Display behaviour the work established (from `src/display.cpp`): at scanline S the window is `[S-1, S+15)` and row y is
latched at the end of scanline y+1; in RGBA16 slots clear in pairs, so a row is only safe once the slot's previous
occupant is cleared (`rowIsClear`), which for an even row is a scanline later than "inside the window".
