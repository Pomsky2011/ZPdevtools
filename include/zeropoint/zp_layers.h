/*
 * zp_layers.h - C library for the layers microcode (ucode/layers, docs/ppu/layers.md): two scrolling 64x64 tile
 * layers, sprites with three priorities, and a standstill window layer (textbox / HUD / glass), driven from the CPU.
 *
 * It does what the layers demo CPU program does, as a library: boots the microcode, loads palette, tiles, maps
 * and sprite cells, and then once a frame builds the sprite stream, sends it to the PPU and flips the frame block.
 * Header only, like the rest of the SDK (ZP_INLINE), and it compiles with both zpcc and def88186cc (-DZP_CC_DOS).
 *
 *     #include <zeropoint/zp_layers.h>
 *
 *     int main()
 *     {
 *         zpl_init(0x10, 0x0000, 4);                        // microcode: 4 pages of ROM at $10:0000
 *         zpl_palette_load(0x110000UL);                     // 512 bytes
 *         zpl_tiles_load(0, 0, 0x110200UL, 3);              // bank 0, tile ids 0.., 64 bytes each
 *         zpl_cells_load(0, 0x110400UL, 4);                 // the four cells of a 2x2 sprite
 *         zpl_map_load(0, 0x120000UL);                      // BG0, 16 KiB
 *         zpl_start();
 *         zpl_sprite_set(0, 100, 60, 2, 2, 0, 0);           // slot, x, y, w, h (in 8x8 tiles), first cell, flags
 *         for (;;) {
 *             zpl_scroll(0, 1, 0);
 *             zpl_frame();                                  // wait for the 60 Hz tick, send the frame
 *         }
 *     }
 *
 * What it keeps in RAM. The C compilers have no writable globals, so the state of the library is one block of Work RAM
 * at ZPL_RAM (default $80:4000, ZPL_RAM_SIZE bytes: define ZPL_RAM before including this to move it). Keep it clear of your own data.
 *
 * Order matters. Everything that goes into PPU memory (palette, tiles, maps, cells) must be loaded before
 * zpl_start(): the PPU serves tile uploads only until it is told to run, and the first frame uses whatever is there.
 * Maps and sprite cells are read as they are drawn, so change them only through zpl_map_set()/zpl_cell_set() when you accept a
 * glitch for a frame, or double buffer them yourself.
 *
 * Counts. Pieces: a sprite is cut into one piece per tile row per 8-line band it touches; at most ZPL_MAXP (15) pieces
 * fit in a band, and ZPL_MAX_PIECES (278) in a frame (the frame block is 4 KiB). What does not fit is dropped (the
 * pieces of the later sprites, last band first) and counted: zpl_dropped(). Up to ZPL_MAX_SPRITES sprites and ZPL_MAX_BOXES
 * window boxes. The library does not account for blitter time: at the shipped budget the piece cap is what binds
 * (docs/ppu/layers.md, "Never lag").
 */
#ifndef ZEROPOINT_ZP_LAYERS_H
#define ZEROPOINT_ZP_LAYERS_H

#include "zp_types.h"
#include "zp_layers_layout.h"
#ifndef ZPL_HOST_TEST           /* the host test builds only the stream builder: no console hardware */
#include "zp_mmio.h"
#include "zp_dma.h"
#include "zp_ppu.h"
#include "zp_timer.h"
#include "zp_cop.h"
#endif

/* ---- sizes and addresses ----------------------------------------------------------------------------------------- */
#ifndef ZPL_RAM
#define ZPL_RAM 0x4000          /* offset in bank $80 of the state of the library */
#endif
#ifndef ZPL_MAX_SPRITES
#define ZPL_MAX_SPRITES 64
#endif
#define ZPL_MAX_BOXES 8
#define ZPL_MAX_PIECES 278      /* (4096 - 8 - 32 x (2 + 4)) / 14: what a 4 KiB frame block holds, with every band extended */
#define ZPL_O_GLYPHS 0x1D00     /* the glyph store of proportional text (only with ZPL_TEXT): ZPL_MAX_GLYPHS slots of 8 bytes */
#define ZPL_MAX_GLYPHS 192
#ifdef ZPL_TEXT
#define ZPL_RAM_SIZE (ZPL_O_GLYPHS + 8 * ZPL_MAX_GLYPHS)
#else
#define ZPL_RAM_SIZE 0x1D00
#endif

#ifndef ZPL_DMA_CHAN
#define ZPL_DMA_CHAN 0
#endif

/* sprite flags (low bits as in zp_layers_sprites.h) */
#ifndef ZPL_SPR_HFLIP
#define ZPL_SPR_HFLIP 0x01
#define ZPL_SPR_VFLIP 0x02
#define ZPL_SPR_PRIO_MASK 0x0C
#define ZPL_SPR_PRIO_MID  0x04   /* between BG0 and BG1 */
#define ZPL_SPR_PRIO_BACK 0x08   /* behind BG0 (shows only where BG0 is transparent: zpl_layer_transparent) */
#endif
#define ZPL_FLIP_X_FLAG 0x02     /* the flag bits of the queue port */
#define ZPL_FLIP_Y_FLAG 0x04

/* map / sprite cell attribute word: ZPL_ATTR(bank, hflip, vflip, transparent) */
#define ZPL_ATTR(bank, h, v, t)  (0x1000 | ((bank) & 3) | ((t) ? 0x04 : 0) | ((h) ? 0x08 : 0) | ((v) ? 0x10 : 0))

/* window boxes (docs/ppu/layers.md "Window layer") */
#ifndef ZPL_BOX_SOLID
#define ZPL_BOX_SOLID 1      /* opaque ink: the BG under it is not drawn */
#define ZPL_BOX_OVERLAY 2    /* ink with transparency: shows what is below */
#define ZPL_BOX_GLASS 3      /* a blended fill */
#define ZPL_GLASS_AVERAGE 1
#define ZPL_GLASS_SUBTRACT 2
#define ZPL_GLASS_ADD 3
#define ZPL_WIN_COLS 32
#endif

/* ---- library state (all in Work RAM at ZPL_RAM) --------------------------------------------------------------------- */
/* def88186cc takes one declarator per struct member, so no "short x, y;" below. */
struct zpl_spr { short x; short y; unsigned short w; unsigned short h; unsigned short cells; unsigned short flags; };   /* 12 bytes */
struct zpl_box { unsigned short kind; unsigned short col; unsigned short row; unsigned short w; unsigned short h; unsigned short cells; };   /* 12 bytes */
struct zpl_ctx {
    unsigned short scroll[4];        /* SCX0 SCY0 SCX1 SCY1 */
    unsigned short l0flags;          /* queue flag bits ORed into BG0 (ZPL_F_TRANSPARENT = $40) */
    unsigned short l1flags;          /* ... and into BG1 */
    unsigned short spren;
    unsigned short active;           /* PPU address of the frame block the PPU reads (or is about to) */
    unsigned short winactive;        /* PPU address of the window table in use, 0 = no window */
    unsigned short pending;          /* a flip is written and the PPU has not taken it yet */
    unsigned short started;
    unsigned short spr_hi;           /* one past the highest sprite slot ever set */
    unsigned short dropped;          /* pieces left out of the last frame */
    unsigned short pieces;           /* pieces admitted so far in this pass */
    unsigned short sdirty;           /* a sprite changed since the stream was built */
    unsigned short built;            /* the stream in RAM is valid */
    unsigned short stream_bytes;     /* length of the last stream, without the 8 scroll bytes */
    unsigned short glass_mode;
    unsigned short nbox;
    unsigned short wdirty;
    unsigned short pool_next;
    unsigned short mode[2];          /* raster mode of each layer: ZPL_RASTER_NONE / _X / _Y */
    unsigned short cut;              /* pieces the raster tables take from a frame (0 with no raster layer: the zero state is the plain library) */
    unsigned short nglyphs;          /* proportional text: glyph store slots in use (one past the highest slot ever set), see zpl_glyph_set */
    unsigned short tdropped;         /* glyphs the last build left out (off the screen is not counted: those are not text) */
    unsigned short ov_on;            /* the overlay layer (BG2) is on: its scroll goes to the PPU with every frame */
    unsigned short ov_x;             /* its scroll, 0..127 and 0..63 */
    unsigned short ov_y;
    unsigned short ov_src_lo;        /* where its map came from (a zpaddr), to put it back after a palette bank load */
    unsigned short ov_src_hi;
    unsigned short paused;           /* zpl_pause() was called and zpl_resume() has not: the PPU is (or is about to be) idle, serving tile uploads */
    struct zpl_box box[ZPL_MAX_BOXES];
};

#define ZPL_O_SPR   0x0100       /* sprites: ZPL_MAX_SPRITES x 12 */
#define ZPL_O_CNT   0x0400       /* per band and group: pieces counted (32 x 3 words) */
#define ZPL_O_WPTR  0x04C0       /* per band and group: where the next piece goes (32 x 3 words) */
#define ZPL_O_TOTAL 0x0580       /* per band: pieces admitted (32 words) */
#define ZPL_O_WTAB  0x0600       /* the window table being built (ZPL_WIN_TABLE_BYTES) */
#define ZPL_O_BUF   0x0800       /* the frame block being built: 8 scroll bytes, then the stream (up to $1000 bytes) */
#define ZPL_O_SCR   0x1800       /* 256 bytes: a ROM chunk staged for a byte copy (zp_peek8 cannot read ROM above bank 0) */
#define ZPL_O_TAB   0x1900       /* the raster tables, 512 bytes per layer: ZPL_O_TAB + 512 x layer */
#define ZPL_O_TCNT  0x05C0       /* per band: text glyphs admitted (32 words) */
#define ZPL_O_TPTR  0x07C0       /* per band: where the next glyph record goes (32 words) */


/* A pointer into the state block. It is a function because zpcc cannot turn an integer CONSTANT into a pointer (it can from a
 * variable), and so that the host test can point it at an array. */
#ifdef ZPL_HOST_TEST
ZP_INLINE unsigned char* zpl_mem(int off) { return zpl_host_mem + off; }
#else
ZP_INLINE unsigned char* zpl_mem(int off) { return (unsigned char*)(ZPL_RAM + off); }
#endif
#define ZPL_MEM(off) zpl_mem(off)

/* The state and the sprite table as struct pointers. These are functions that cast a local VARIABLE: def88186cc crashes when a call
 * result or a constant is cast straight to a struct pointer, and refuses "f()->member", so callers do  c = zpl_ctxp(); c->member. */
ZP_INLINE struct zpl_ctx* zpl_ctxp(ZP_VOID)
{
    unsigned char* b;
    b = ZPL_MEM(0);
    return (struct zpl_ctx*)b;
}
ZP_INLINE struct zpl_spr* zpl_sprp(int i)
{
    unsigned char* b;
    struct zpl_spr* s;
    b = ZPL_MEM(ZPL_O_SPR);
    s = (struct zpl_spr*)b;
    return s + i;                       /* not "(struct zpl_spr*)b + i": def88186cc scales that by 2 bytes, not sizeof */
}
#define ZPL_OFS(p) ((unsigned short)((unsigned char*)(p) - ZPL_MEM(0)))     /* a pointer into the state block as an offset (it fits a word) */

ZP_INLINE void zpl_zero(unsigned char* p, int n)
{
    int i;
    for (i = 0; i < n; i = i + 1) p[i] = 0;
}

/* ================================================================================================================= *
 * The frame block builder (pure memory work; the same on the console and on a host, which is how it is tested)
 * ================================================================================================================= */

/* A pass is split into small functions: zpcc gives every temporary its own stack slot and a frame over 255 bytes is an error. */

/* Admits one piece of group g (0 above both layers, 1 between, 2 behind BG0) into `band`, or says no: a band holds at most
 * ZPL_MAXP pieces and a frame zpl_max_pieces() (ZPL_MAX_PIECES less what the raster tables take). Counting (fill = 0) also tallies it. Returns band * 3 + g, or -1. */
ZP_INLINE int zpl_admit(int band, int g, int fill)
{
    struct zpl_ctx* c;
    unsigned short* total;
    unsigned short* cnt;
    c = zpl_ctxp();
    total = (unsigned short*)ZPL_MEM(ZPL_O_TOTAL);
    if ((int)total[band] >= ZPL_MAXP || (int)c->pieces >= ZPL_MAX_PIECES - (int)c->cut) return -1;
    total[band] = total[band] + 1;
    c->pieces = c->pieces + 1;
    if (fill == 0) {
        cnt = (unsigned short*)ZPL_MEM(ZPL_O_CNT);
        cnt[band * 3 + g] = cnt[band * 3 + g] + 1;
    }
    return band * 3 + g;
}

/* Where the next piece of band*3+g goes (and moves on): a pointer to 7 words. */
ZP_INLINE unsigned short* zpl_take(int idx)
{
    unsigned short* wptr;
    unsigned short at;
    wptr = (unsigned short*)ZPL_MEM(ZPL_O_WPTR);
    at = wptr[idx];
    wptr[idx] = (unsigned short)(at + 14);
    return (unsigned short*)(ZPL_MEM(0) + at);
}

/* One piece record, in the order of the queue port: src, count, x, y, clip0, clip1, flags. */
ZP_INLINE void zpl_put_piece(unsigned short* rec, struct zpl_spr* s, int srow, int top, int c0, int c1)
{
    int fl, k0, k1, first;
    fl = ZPL_TILE_MODE_FLAGS | ZPL_F_TRANSPARENT | ZPL_F_CLIP;
    if (s->flags & ZPL_SPR_HFLIP) fl = fl | ZPL_FLIP_X_FLAG;
    if (s->flags & ZPL_SPR_VFLIP) fl = fl | ZPL_FLIP_Y_FLAG;
    /* Only the cells that touch the screen are launched (at most 33 whatever the width): the rest draw nothing and cost the blitter their
     * full time. Screen position k shows cell k, or cell w-1-k when mirrored (the launch walks its cells in reverse then). */
    k0 = 0;
    if (s->x < 0) k0 = (-(int)s->x) >> 3;
    k1 = (int)s->w - 1;
    if ((int)s->x + 8 * k1 >= 256) k1 = (255 - (int)s->x) >> 3;
    first = k0;
    if (s->flags & ZPL_SPR_HFLIP) first = (int)s->w - 1 - k1;
    rec[0] = (unsigned short)(ZPL_SPRCELLS + 4 * (int)s->cells + 4 * ((int)s->w * srow + first));
    rec[1] = (unsigned short)(k1 - k0 + 1);
    rec[2] = (unsigned short)((int)s->x + 8 * k0);
    rec[3] = (unsigned short)top;                    /* the top of the tile row */
    rec[4] = (unsigned short)c0;
    rec[5] = (unsigned short)c1;
    rec[6] = (unsigned short)fl;
}

/* The pieces of tile row ty of sprite s: one per 8-line band the row touches, clipped to the band. Returns how many were dropped. */
ZP_INLINE int zpl_tile_row(struct zpl_spr* s, int g, int ty, int fill)
{
    int top, srow, first, last, band, c0, c1, idx, dropped;
    dropped = 0;
    top = (int)s->y + 8 * ty;
    if (top + 8 <= 0 || top >= 256) return 0;                     /* this tile row is off the top or bottom */
    srow = ty;
    if (s->flags & ZPL_SPR_VFLIP) srow = (int)s->h - 1 - ty;
    first = 0;
    if (top > 0) first = top >> 3;
    last = 0;
    if (top + 7 > 0) last = (top + 7) >> 3;
    if (last > ZPL_BANDS - 1) last = ZPL_BANDS - 1;
    for (band = first; band <= last; band = band + 1) {
        c0 = 8 * band;
        if (top > c0) c0 = top;
        c1 = 8 * band + 8;
        if (top + 8 < c1) c1 = top + 8;
        idx = zpl_admit(band, g, fill);
        if (idx < 0) { dropped = dropped + 1; continue; }
        if (fill) zpl_put_piece(zpl_take(idx), s, srow, top, c0, c1);
    }
    return dropped;
}

/* All the pieces of one sprite. Returns how many were dropped. */
ZP_INLINE int zpl_sprite_pieces(struct zpl_spr* s, int fill)
{
    int g, ty, dropped;
    if (s->w == 0 || s->h == 0) return 0;
    if ((int)s->x + 8 * (int)s->w <= 0 || (int)s->x >= 256) return 0;       /* wholly off to the left or right */
    g = 0;
    if ((s->flags & ZPL_SPR_PRIO_MASK) == ZPL_SPR_PRIO_MID) g = 1;
    if ((s->flags & ZPL_SPR_PRIO_MASK) == ZPL_SPR_PRIO_BACK) g = 2;
    dropped = 0;
    for (ty = 0; ty < (int)s->h; ty = ty + 1) dropped = dropped + zpl_tile_row(s, g, ty, fill);
    return dropped;
}

/* One pass over the sprites in array order. fill = 0 counts pieces per band and group; fill = 1 writes each piece where the
 * layout put it. Both passes admit exactly the same pieces. Returns the pieces dropped. */
ZP_INLINE int zpl_pass(int fill)
{
    struct zpl_spr* sprs;
    struct zpl_ctx* c;
    unsigned short* total;
    int i, hi, dropped;
    total = (unsigned short*)ZPL_MEM(ZPL_O_TOTAL);
    for (i = 0; i < ZPL_BANDS; i = i + 1) total[i] = 0;
    c = zpl_ctxp();
    c->pieces = 0;
    sprs = zpl_sprp(0);
    hi = (int)c->spr_hi;
    dropped = 0;
    for (i = 0; i < hi; i = i + 1) dropped = dropped + zpl_sprite_pieces(sprs + i, fill);
    return dropped;
}

#ifdef ZPL_TEXT
#define ZPL_TEXT_API 1
/* proportional text is opt-in (define ZPL_TEXT before including this header; zp_text.h does): it is ~1 KB of code the def88186cc image of a game may not have room for */
/* ---- proportional text: glyphs are cells at a pixel x on an 8 row band (docs/ppu/layers.md "Text"), drawn above the sprites and below the window. A slot of the glyph store
 * holds one: set it with zpl_glyph_set, hide it with zpl_glyph_hide. The stream is rebuilt when a glyph changes, like for a sprite. ------------------------------------ */
ZP_INLINE unsigned short* zpl_glyphp(int slot)
{
    unsigned char* b;
    b = ZPL_MEM(ZPL_O_GLYPHS + 8 * slot);
    return (unsigned short*)b;
}

/* Slot `slot` (0 .. ZPL_MAX_GLYPHS - 1) shows the cell (tile id word `tile`, attribute word `attr` as ZPL_ATTR makes it) with its left edge at pixel x (signed) on band `row` (0..31: its
 * top is 8 * row). A later slot is drawn over an earlier one. Glyphs wholly off the screen are left out; a band holds at most ZPL_TEXT_MAX and the frame block's room is shared with the sprites. */
ZP_INLINE void zpl_glyph_hide(int slot)
{
    struct zpl_ctx* c;
    unsigned short* g;
    int i;
    if (slot < 0 || slot >= ZPL_MAX_GLYPHS) return;
    c = zpl_ctxp();
    for (i = (int)c->nglyphs; i < slot; i = i + 1) zpl_glyphp(i)[1] = 0xFFFF;      /* slots below that were never set must not show garbage */
    g = zpl_glyphp(slot);
    g[1] = 0xFFFF;
    if (slot >= (int)c->nglyphs) c->nglyphs = (unsigned short)(slot + 1);
    c->sdirty = 1;
}
ZP_INLINE void zpl_glyph_set(int slot, int x, int row, int tile, int attr)
{
    unsigned short* g;
    if (slot < 0 || slot >= ZPL_MAX_GLYPHS) return;
    zpl_glyph_hide(slot);
    if (row < 0 || row >= ZPL_BANDS) return;                  /* not a band: it stays hidden */
    g = zpl_glyphp(slot);
    g[0] = (unsigned short)x; g[1] = (unsigned short)row; g[2] = (unsigned short)tile; g[3] = (unsigned short)attr;
}
ZP_INLINE void zpl_text_clear(ZP_VOID)
{
    struct zpl_ctx* c;
    int i;
    c = zpl_ctxp();
    for (i = 0; i < (int)c->nglyphs; i = i + 1) zpl_glyphp(i)[1] = 0xFFFF;
    c->sdirty = 1;
}

/* Whether a glyph slot shows: a real band and not wholly off the screen. The band is the low byte of the row word (bit 8 is the admitted mark of the last build). */
ZP_INLINE int zpl_glyph_on(unsigned short* g)
{
    int x;
    x = (short)g[0];
    return (int)(g[1] & 255) < ZPL_BANDS && x > -8 && x < 256;
}

/* The bytes the sprite stream takes with the counts made: per band the header, and for an extended band its two count words, and 14 per piece. */
ZP_INLINE int zpl_sprite_bytes(ZP_VOID)
{
    unsigned short* cnt;
    int b, n, ext;
    cnt = (unsigned short*)ZPL_MEM(ZPL_O_CNT);
    n = 0;
    for (b = 0; b < ZPL_BANDS; b = b + 1) {
        ext = (int)cnt[b * 3 + 1] + (int)cnt[b * 3 + 2];
        n = n + 2 + (ext > 0 ? 4 : 0) + 14 * ((int)cnt[b * 3] + ext);
    }
    return n;
}

/* Admits the glyphs, in slot order, into what the frame block has left after the sprites: 6 bytes a glyph, and a band's first glyph also takes the band's count word (and
 * the two zero counts if it had no groups behind or between the layers); at most ZPL_TEXT_MAX a band. Marks each admitted slot (bit 8 of its row word), tallies the bands in
 * ZPL_O_TCNT and returns how many it left out. */
ZP_INLINE int zpl_text_count(ZP_VOID)
{
    struct zpl_ctx* c;
    unsigned short* cnt;
    unsigned short* tcnt;
    unsigned short* g;
    int i, b, budget, need, dropped;
    c = zpl_ctxp();
    cnt = (unsigned short*)ZPL_MEM(ZPL_O_CNT);
    tcnt = (unsigned short*)ZPL_MEM(ZPL_O_TCNT);
    for (b = 0; b < ZPL_BANDS; b = b + 1) tcnt[b] = 0;
    budget = ZPL_FRAME_BLOCK - ZPL_STREAM_OFF - 14 * (int)c->cut - zpl_sprite_bytes();
    dropped = 0;
    for (i = 0; i < (int)c->nglyphs; i = i + 1) {
        g = zpl_glyphp(i);
        g[1] = g[1] & 255;                                     /* clears the mark */
        if (!zpl_glyph_on(g)) continue;
        b = (int)g[1];
        need = 6;
        if (tcnt[b] == 0) need = need + 2 + ((int)cnt[b * 3 + 1] + (int)cnt[b * 3 + 2] > 0 ? 0 : 4);
        if ((int)tcnt[b] >= ZPL_TEXT_MAX || budget < need) { dropped = dropped + 1; continue; }
        budget = budget - need;
        tcnt[b] = tcnt[b] + 1;
        g[1] = (unsigned short)(b | 256);
    }
    c->tdropped = (unsigned short)dropped;
    return dropped;
}

/* Writes the admitted glyphs' records (X TILE ATTR) where the layout put each band's text. */
ZP_INLINE void zpl_text_write(ZP_VOID)
{
    struct zpl_ctx* c;
    unsigned short* tptr;
    unsigned short* g;
    unsigned short* rec;
    int i, b;
    c = zpl_ctxp();
    tptr = (unsigned short*)ZPL_MEM(ZPL_O_TPTR);
    for (i = 0; i < (int)c->nglyphs; i = i + 1) {
        g = zpl_glyphp(i);
        if ((g[1] & 256) == 0) continue;
        b = (int)(g[1] & 255);
        rec = (unsigned short*)(ZPL_MEM(0) + tptr[b]);
        rec[0] = g[0]; rec[1] = g[2]; rec[2] = g[3];
        tptr[b] = (unsigned short)(tptr[b] + ZPL_TEXT_REC_BYTES);
    }
}
#endif /* ZPL_TEXT */

/* One band's part of the stream, laid out at `pos` (returns where the next band starts). */
ZP_INLINE unsigned char* zpl_layout_band(int b, unsigned char* pos)
{
    unsigned short* cnt;
    unsigned short* wptr;
    unsigned short* w;
    unsigned short* tcnt;
    int nb, nm, na, nt;
    cnt = (unsigned short*)ZPL_MEM(ZPL_O_CNT);
    wptr = (unsigned short*)ZPL_MEM(ZPL_O_WPTR);
    tcnt = (unsigned short*)ZPL_MEM(ZPL_O_TCNT);
    na = (int)cnt[b * 3];
    nm = (int)cnt[b * 3 + 1];
    nb = (int)cnt[b * 3 + 2];
    nt = (int)tcnt[b];
    w = (unsigned short*)pos;
    pos = pos + 2;
    if (nb + nm + nt > 0) {
        w[0] = (unsigned short)(na | ZPL_EXT_FLAG | (nt > 0 ? ZPL_TEXT_FLAG : 0));
        *(unsigned short*)pos = (unsigned short)nb;
        pos = pos + 2;
        wptr[b * 3 + 2] = ZPL_OFS(pos);
        pos = pos + 14 * nb;
        *(unsigned short*)pos = (unsigned short)nm;
        pos = pos + 2;
        wptr[b * 3 + 1] = ZPL_OFS(pos);
        pos = pos + 14 * nm;
    } else {
        w[0] = (unsigned short)na;
    }
    wptr[b * 3] = ZPL_OFS(pos);
    pos = pos + 14 * na;
    return pos;
}

/* The text group of band b (its count word, then room for the glyph records), when it has one. */
ZP_INLINE unsigned char* zpl_layout_text(int b, unsigned char* pos)
{
    unsigned short* tcnt;
    unsigned short* tptr;
    tcnt = (unsigned short*)ZPL_MEM(ZPL_O_TCNT);
    tptr = (unsigned short*)ZPL_MEM(ZPL_O_TPTR);
    if (tcnt[b] > 0) {
        *(unsigned short*)pos = tcnt[b];
        pos = pos + 2;
        tptr[b] = ZPL_OFS(pos);
        pos = pos + ZPL_TEXT_REC_BYTES * (int)tcnt[b];
    }
    return pos;
}

/* Lays the stream out from the counts: per band a header word (the pieces above both layers, plus ZPL_EXT_FLAG when there are also pieces behind BG0 or between the layers or
 * glyphs, and ZPL_TEXT_FLAG when there are glyphs), then for an extended band [behind count][behind pieces][between count][between pieces], then the above pieces, then the glyphs'
 * [count][records]; and sets where each group is written. Returns the length of the stream in bytes. */
ZP_INLINE int zpl_layout(void)
{
    unsigned char* start;
    unsigned char* pos;
    int b;
    start = ZPL_MEM(ZPL_O_BUF) + ZPL_STREAM_OFF;
    pos = start;
    for (b = 0; b < ZPL_BANDS; b = b + 1) {
        pos = zpl_layout_band(b, pos);
        pos = zpl_layout_text(b, pos);
    }
    return (int)(pos - start);
}

/* Builds the frame block in RAM: the four scroll words, then the packed sprite stream (docs/ppu/layers.md "Sprite priority").
 * Returns the number of pieces dropped (also in zpl_dropped()); the length of the stream is in the state (stream_bytes). The stream is only
 * rebuilt when a sprite changed since the last call; the scroll words are refreshed every time. */
ZP_INLINE int zpl_build_block(ZP_VOID)
{
    struct zpl_ctx* c;
    unsigned short* w;
    int dropped, k;

    c = zpl_ctxp();
    w = (unsigned short*)ZPL_MEM(ZPL_O_BUF);
    for (k = 0; k < 4; k = k + 1) w[k] = c->scroll[k];
    if (c->built && !c->sdirty) return (int)c->dropped;      /* no sprite changed: the stream in RAM is still right, only the scroll moved */
    zpl_zero(ZPL_MEM(ZPL_O_CNT), ZPL_BANDS * 3 * 2);
    dropped = zpl_pass(0);
#ifdef ZPL_TEXT
    zpl_text_count();
#endif
    c->stream_bytes = (unsigned short)zpl_layout();
    zpl_pass(1);
#ifdef ZPL_TEXT
    zpl_text_write();
#endif
    c->dropped = (unsigned short)dropped;
    c->sdirty = 0;
    c->built = 1;
    return dropped;
}

/* The width a box spans on the 32-cell grid (clipped at the right edge). */
ZP_INLINE int zpl_box_width(struct zpl_box* x)
{
    if ((int)x->col + (int)x->w > ZPL_WIN_COLS) return ZPL_WIN_COLS - (int)x->col;
    return (int)x->w;
}

/* One band's record in the window table: ink count, ink column, ink cells, ink flags, glass count, glass column (12 bytes).
 * The first ink box and the first glass box (array order) that cover the band win. */
ZP_INLINE void zpl_window_band(unsigned char* t, int b)
{
    struct zpl_ctx* c;
    struct zpl_box* x;
    unsigned short* rec;
    int i, ink, glass;

    c = zpl_ctxp();
    rec = (unsigned short*)(t + ZPL_WIN_HDR_BYTES + b * ZPL_WIN_REC_BYTES);
    ink = -1;
    glass = -1;
    for (i = 0; i < (int)c->nbox; i = i + 1) {
        x = c->box + i;
        if (x->w == 0 || x->h == 0 || x->col >= ZPL_WIN_COLS || b < (int)x->row || b >= (int)x->row + (int)x->h) continue;
        if (x->kind == ZPL_BOX_GLASS) { if (glass < 0) glass = i; }
        else { if (ink < 0) ink = i; }
    }
    if (ink >= 0) {
        x = c->box + ink;
        rec[0] = (unsigned short)zpl_box_width(x);
        rec[1] = x->col;
        rec[2] = (unsigned short)((int)x->cells + 4 * (int)x->w * (b - (int)x->row));
        rec[3] = x->kind == ZPL_BOX_OVERLAY ? ZPL_F_TRANSPARENT : 0;
    }
    if (glass >= 0) {
        x = c->box + glass;
        rec[4] = (unsigned short)zpl_box_width(x);
        rec[5] = x->col;
    }
}

/* Builds the window table (a header of the glass mode and a reserved word, then one record per band) at `t`. */
ZP_INLINE void zpl_build_window(unsigned char* t)
{
    struct zpl_ctx* c;
    int b;
    c = zpl_ctxp();
    zpl_zero(t, ZPL_WIN_TABLE_BYTES);
    *(unsigned short*)t = c->glass_mode;
    for (b = 0; b < ZPL_BANDS; b = b + 1) zpl_window_band(t, b);
}

/* ---- state setters that touch only RAM (usable before and after the hardware is up) ---------------------------------- */

/* Sprite slot i (0 .. ZPL_MAX_SPRITES-1): top-left x, y on screen (signed), w x h in 8x8 tiles, the index of its first
 * sprite cell (cells are row-major, w*h of them), flags = ZPL_SPR_HFLIP | ZPL_SPR_VFLIP | one ZPL_SPR_PRIO_*.
 * Later slots draw over earlier ones within a priority. */
ZP_INLINE void zpl_sprite_set(int i, int x, int y, int w, int h, int cells, int flags)
{
    struct zpl_spr* s;
    struct zpl_ctx* c;
    if (i < 0 || i >= ZPL_MAX_SPRITES) return;
    s = zpl_sprp(i);
    s->x = (short)x; s->y = (short)y;
    s->w = (unsigned short)w; s->h = (unsigned short)h;
    s->cells = (unsigned short)cells; s->flags = (unsigned short)flags;
    c = zpl_ctxp();
    c->sdirty = 1;
    if (i >= (int)c->spr_hi) c->spr_hi = (unsigned short)(i + 1);
}
ZP_INLINE void zpl_sprite_move(int i, int x, int y)
{
    struct zpl_spr* s;
    struct zpl_ctx* c;
    if (i < 0 || i >= ZPL_MAX_SPRITES) return;
    s = zpl_sprp(i);
    c = zpl_ctxp();
    c->sdirty = 1;
    s->x = (short)x;
    s->y = (short)y;
}
ZP_INLINE void zpl_sprite_flags(int i, int flags)
{
    struct zpl_spr* s;
    struct zpl_ctx* c;
    if (i < 0 || i >= ZPL_MAX_SPRITES) return;
    s = zpl_sprp(i);
    c = zpl_ctxp();
    c->sdirty = 1;
    s->flags = (unsigned short)flags;
}
ZP_INLINE void zpl_sprite_hide(int i)
{
    struct zpl_spr* s;
    struct zpl_ctx* c;
    if (i < 0 || i >= ZPL_MAX_SPRITES) return;
    s = zpl_sprp(i);
    c = zpl_ctxp();
    c->sdirty = 1;
    s->w = 0;
}
ZP_INLINE void zpl_sprites_clear(ZP_VOID)
{
    struct zpl_ctx* c;
    zpl_zero(ZPL_MEM(ZPL_O_SPR), ZPL_MAX_SPRITES * 12);
    c = zpl_ctxp();
    c->spr_hi = 0;
    c->sdirty = 1;
}

/* Layer scroll (layer 0 = BG0, 1 = BG1, 2 = the overlay), any value, positive or negative: the maps are 64x64 cells = 512x512 pixels and wrap, and the
 * microcode wants 0..511, so it is wrapped here. The overlay's map is 16 x 8 cells, so it wraps at 128 x 64 pixels. */
ZP_INLINE void zpl_scroll(int layer, int x, int y)
{
    struct zpl_ctx* c;
    c = zpl_ctxp();
    if (layer == 2) {
        c->ov_x = (unsigned short)(x & 127);
        c->ov_y = (unsigned short)(y & 63);
        return;
    }
    c->scroll[layer * 2] = (unsigned short)(x & 511);
    c->scroll[layer * 2 + 1] = (unsigned short)(y & 511);
}

/* Whether each BG layer lets what is below show through its alpha-0 pixels (BG0 opaque and BG1 transparent by default).
 * BG0 must be transparent for a ZPL_SPR_PRIO_BACK sprite to be visible. Takes effect at the next frame. */
ZP_INLINE void zpl_layer_transparent(int bg0, int bg1)
{
    struct zpl_ctx* c;
    c = zpl_ctxp();
    c->l0flags = bg0 ? ZPL_F_TRANSPARENT : 0;
    c->l1flags = bg1 ? ZPL_F_TRANSPARENT : 0;
}
ZP_INLINE void zpl_sprites_enable(int on)
{
    struct zpl_ctx* c;
    c = zpl_ctxp();
    c->spren = on ? 1 : 0;
}

/* Window layer boxes. kind = ZPL_BOX_SOLID / ZPL_BOX_OVERLAY / ZPL_BOX_GLASS, col/row/w/h on the 32 x 32 cell grid,
 * `cells` = PPU address of w*h cells (from zpl_window_cells_load(); ignored for glass). One ink and one glass box per band. */
ZP_INLINE int zpl_window_box(int kind, int col, int row, int w, int h, int cells)
{
    struct zpl_ctx* c;
    struct zpl_box* x;
    c = zpl_ctxp();
    if ((int)c->nbox >= ZPL_MAX_BOXES) return -1;
    x = c->box + c->nbox;
    x->kind = (unsigned short)kind; x->col = (unsigned short)col; x->row = (unsigned short)row;
    x->w = (unsigned short)w; x->h = (unsigned short)h; x->cells = (unsigned short)cells;
    c->nbox = c->nbox + 1;
    c->wdirty = 1;
    return (int)c->nbox - 1;
}
/* Points an existing box (zpl_window_box's return value) at other cells (a double-buffered text box flips between two copies this way). The window table
 * is rebuilt and sent by the next zpl_present(). */
ZP_INLINE void zpl_window_box_cells(int box, int cells)
{
    struct zpl_ctx* c;
    c = zpl_ctxp();
    if (box < 0 || box >= (int)c->nbox) return;
    c->box[box].cells = (unsigned short)cells;
    c->wdirty = 1;
}
ZP_INLINE void zpl_window_clear(ZP_VOID)
{
    struct zpl_ctx* c;
    c = zpl_ctxp();
    c->nbox = 0;
    c->wdirty = 1;
}
ZP_INLINE void zpl_window_glass_mode(int mode)    /* ZPL_GLASS_AVERAGE / SUBTRACT / ADD */
{
    struct zpl_ctx* c;
    c = zpl_ctxp();
    c->glass_mode = (unsigned short)mode;
    c->wdirty = 1;
}

/* Frames the library has dropped pieces from: how many pieces the last zpl_frame() left out (0 = everything drawn). */
ZP_INLINE int zpl_dropped(ZP_VOID)
{
    struct zpl_ctx* c;
    c = zpl_ctxp();
    return (int)c->dropped;
}

#ifndef ZPL_HOST_TEST
/* ================================================================================================================= *
 * Hardware: loading the microcode and assets, and the per-frame handshake with the PPU
 * ================================================================================================================= */

/* CPU bus address of a PPU memory offset. The offset goes through unsigned int: an int is 16 bits and signed, so $8000 and up would
 * sign-extend to a bank below $B0 (this is where the second BG map lives). */
#define ZPL_PPU(off) (ZP_PPU_WIN_BASE + (zpaddr)(unsigned int)(off))

ZP_INLINE void zpl_pw(unsigned int off, int v) { zp_poke16(ZPL_PPU(off), (zpu16)v); }
ZP_INLINE int zpl_pr(unsigned int off) { return (int)zp_peek16(ZPL_PPU(off)); }

/* Copies len bytes from ROM or RAM `src` to PPU memory `off`. A multiple of 256 bytes to a 256-aligned offset goes by DMA straight
 * through. Anything else is copied in 256-byte chunks: the chunk is DMAed into RAM first (zp_peek8 can only read ROM bank 0, and DMA moves
 * whole 256-byte units so it cannot be pointed at a smaller PPU target without spilling over what follows), then written byte by byte. */
ZP_INLINE void zpl_copy_to_ppu(zpaddr src, unsigned int off, int len)
{
    int i, n, done;
    zpaddr stage;
    if ((len & 255) == 0 && (off & 255) == 0) {
        zp_dma_load(src, ZPL_PPU(off), (zpu32)len, ZPL_DMA_CHAN);
        return;
    }
    stage = ZP_RAM_BASE + (zpaddr)(ZPL_RAM + ZPL_O_SCR);
    done = 0;
    while (done < len) {
        n = len - done;
        if (n > 256) n = 256;
        zp_dma_load(src + (zpaddr)done, stage, 256UL, ZPL_DMA_CHAN);
        for (i = 0; i < n; i = i + 1) zp_poke8(ZPL_PPU(off + done + i), zp_peek8(stage + (zpaddr)i));
        done = done + n;
    }
}

/* Boots the layers microcode and resets the library. `pages` * 256 bytes of microcode (ucode/layers/build/layers.bin, padded to a
 * multiple of 256) must be in ROM at bank:offset; zplink places it where you say. Needs the PPU loader of the Boot ROM (COP #$F7),
 * which the native boot and the real Boot ROM both have. Defaults: BG0 opaque, BG1 transparent, sprites on, no window. */
ZP_INLINE void zpl_init(int bank, int offset, int pages)
{
    struct zpl_ctx* c;
    zpl_zero(ZPL_MEM(0), ZPL_RAM_SIZE);
    c = zpl_ctxp();
    c->l0flags = 0;
    c->l1flags = ZPL_F_TRANSPARENT;
    c->spren = 1;
    c->active = ZPL_LISTS;
    c->glass_mode = ZPL_GLASS_AVERAGE;
    c->pool_next = ZPL_WINCELLS;
    zp_boot_ppu_load((zpu8)bank, (zpu16)offset, (zpu16)pages);
    zp_dma_fill(ZPL_PPU(ZPL_LISTS), 0, 4096UL, ZPL_DMA_CHAN);     /* both frame blocks empty: every band header 0, scroll 0 */
    zp_dma_fill(ZPL_PPU(ZPL_LISTS2), 0, 4096UL, ZPL_DMA_CHAN);
    zpl_pw(ZPL_CTRL_NCOLS, 33);
    zpl_pw(ZPL_CTRL_SPREN, 1);
    zpl_pw(ZPL_CTRL_L0FLAGS, 0);
    zpl_pw(ZPL_CTRL_L1FLAGS, ZPL_F_TRANSPARENT);
    zpl_pw(ZPL_CTRL_LISTBASE, ZPL_LISTS);
    zpl_pw(ZPL_CTRL_WINBASE, 0);
}

/* 256 colours, 16-bit BBBBBGGGGGRRRRR1 (bit 0 = alpha: palette entries 0, 16, 32.. conventionally clear for see-through). */
ZP_INLINE void zpl_palette_load(zpaddr src) { zpl_copy_to_ppu(src, ZPL_PAL, 512); }
ZP_INLINE void zpl_palette_set(int index, int color16) { zpl_pw(ZPL_PAL + 2 * index, color16); }

/* ---- The overlay layer (BG2, docs/ppu/layers.md "Overlay layer"): a third scrolling layer drawn over every sprite and under the text and the window, always see-through where
 * a cell's palette entry has alpha 0. Its map is 16 x 8 cells (512 bytes, cells as in the maps above, tile bank 2 like BG1) and repeats every 128 x 64 pixels; zpl_scroll(2, x, y)
 * moves it. Mist, fog, rain, a vignette. The map lives in the PPU memory the palette copy used: the PPU reads that once, when zpl_start() runs it, so zpl_overlay_load() works after
 * zpl_start() only. It waits a PPU frame to be sure the palette is gone. zpl_palette_bank_load() stages its palette in the same place, so while the overlay is on it takes the overlay
 * off for a few frames and puts it back. */
ZP_INLINE void zpl_wait_ppu_frame(ZP_VOID)
{
    zpl_pw(ZPL_CTRL_FRAMES, 0);
    while (zpl_pr(ZPL_CTRL_FRAMES) == 0) { }
}
ZP_INLINE void zpl_overlay_load(zpaddr src)
{
    struct zpl_ctx* c;
    c = zpl_ctxp();
    if (!c->started) return;
    c->ov_src_lo = (unsigned short)(src & 0xFFFFUL);
    c->ov_src_hi = (unsigned short)(src >> 16);
    zpl_wait_ppu_frame();
    zpl_copy_to_ppu(src, ZPL_PAL, 4 * ZPL_OV_COLS * ZPL_OV_ROWS);
}
ZP_INLINE void zpl_overlay_on(int on)
{
    struct zpl_ctx* c;
    c = zpl_ctxp();
    c->ov_on = (unsigned short)(on != 0);
    zpl_pw(ZPL_CTRL_L2BASE, on ? ZPL_PAL : 0);
}
ZP_INLINE void zpl_overlay_suspend(ZP_VOID)
{
    zpl_pw(ZPL_CTRL_L2BASE, 0);
    zpl_wait_ppu_frame();                       /* one frame for the PPU to see it, one for the rows it had queued to be drawn */
    zpl_wait_ppu_frame();
}
ZP_INLINE void zpl_overlay_resume(ZP_VOID)
{
    struct zpl_ctx* c;
    c = zpl_ctxp();
    zpl_copy_to_ppu(((zpaddr)c->ov_src_hi << 16) | (zpaddr)c->ov_src_lo, ZPL_PAL, 4 * ZPL_OV_COLS * ZPL_OV_ROWS);
    zpl_pw(ZPL_CTRL_L2BASE, ZPL_PAL);
}
ZP_INLINE void zpl_send_overlay_scroll(ZP_VOID)
{
    struct zpl_ctx* c;
    c = zpl_ctxp();
    if (c->ov_on) {
        zpl_pw(ZPL_CTRL_L2SCX, (int)c->ov_x);
        zpl_pw(ZPL_CTRL_L2SCY, (int)c->ov_y);
    }
}

/* Palette banks (rev 17 PPU, docs/ppu/layers.md "Palette banks"): the PPU has 8 palettes. Bank 0 is the one zpl_palette_load() fills; zpl_palette_bank_load() puts 512 more bytes
 * (256 colours as above) into banks 1-7, and a per-band table says which bank each 8-line band (0-31) is drawn with: the sprites, both layers, the text and the window of a band all
 * use its bank. The classic uses are a sky that fades down the screen, water that shimmers below a horizon line, a day/night change in one band at a time.
 *
 * zpl_palette_bank_load(): after zpl_start() only (the PPU serves it between frames: it waits up to one frame). A band already queued keeps the palette it was queued with.
 * The table is 32 words, one bank number per band. zpl_band_bank() writes the reserved one (ZPL_PALTAB), zpl_band_banks_use() points the PPU at it; for a table you flip
 * between frames, keep two anywhere in free PPU memory and give the address to zpl_band_banks_at(). A new table or word is seen from the band the PPU is producing next.
 * zpl_band_banks_off() = bank 0 everywhere, the default. */
ZP_INLINE void zpl_palette_bank_load(int bank, zpaddr src)
{
    struct zpl_ctx* c;
    c = zpl_ctxp();
    if (!c->started || c->paused || bank < 0 || bank > 7) return;   /* the PPU serves the mailbox between frames: not while paused */
    if (c->ov_on) zpl_overlay_suspend();                /* the overlay's map is in the staging place */
    zpl_copy_to_ppu(src, ZPL_PAL, 512);                 /* staged where bank 0's palette came from: the PPU reads it only here, now */
    zpl_pw(ZPL_CTRL_PALSRC, ZPL_PAL);
    zpl_pw(ZPL_CTRL_PALREQ, bank + 1);
    while (zpl_pr(ZPL_CTRL_PALREQ) != 0) { }
    if (c->ov_on) zpl_overlay_resume();
}
ZP_INLINE void zpl_band_bank(int band, int bank) { zpl_pw(ZPL_PALTAB + 2 * band, bank); }
ZP_INLINE void zpl_band_banks_at(unsigned int table) { zpl_pw(ZPL_CTRL_PALBASE, (int)table); }
ZP_INLINE void zpl_band_banks_use(ZP_VOID) { zpl_band_banks_at(ZPL_PALTAB); }
ZP_INLINE void zpl_band_banks_off(ZP_VOID) { zpl_pw(ZPL_CTRL_PALBASE, 0); }

/* Tile pixels: 8 x 8, one byte per pixel (a palette index), 64 bytes. There are 4 banks of 256 tile ids. Before zpl_start() only. */
ZP_INLINE void zpl_tile_load(int bank, int id, zpaddr src)
{
    int i;
    struct zpl_ctx* c;
    c = zpl_ctxp();
    if (c->started && !c->paused) return;                         /* a running PPU takes no tiles: zpl_pause() first */
    zpl_pw(ZPL_CTRL_TILEBANK, bank);
    zpl_pw(ZPL_CTRL_TILEID, id);
    zp_dma_load(src, ZP_RAM_BASE + (zpaddr)(ZPL_RAM + ZPL_O_SCR), 256UL, ZPL_DMA_CHAN);     /* the 64 bytes, staged in RAM */
    zpl_pw(ZPL_CTRL_TILEREQ, 1);
    while (zpl_pr(ZPL_CTRL_TILEREQ) != 2) { }
    for (i = 0; i < 64; i = i + 1) zp_poke8(ZPL_PPU(0x0300 + i), zp_peek8(ZP_RAM_BASE + (zpaddr)(ZPL_RAM + ZPL_O_SCR + i)));
    zpl_pw(ZPL_CTRL_TILEREQ, 3);
    while (zpl_pr(ZPL_CTRL_TILEREQ) != 0) { }
}
/* `count` tiles, 64 bytes each from src, as ids first_id, first_id+1, ... of one bank. */
ZP_INLINE void zpl_tiles_load(int bank, int first_id, zpaddr src, int count)
{
    int i;
    for (i = 0; i < count; i = i + 1) zpl_tile_load(bank, first_id + i, src + (zpaddr)(64 * i));
}

/* Map layer 0 / 1: 64 x 64 cells of 4 bytes (a tile-id word, then ZPL_ATTR(...)), row-major, 16 KiB from src. */
ZP_INLINE void zpl_map_load(int layer, zpaddr src) { zpl_copy_to_ppu(src, layer ? ZPL_MAP1 : ZPL_MAP0, 16384); }
ZP_INLINE void zpl_map_set(int layer, int x, int y, int tile, int attr)
{
    unsigned int off;
    off = (unsigned int)(layer ? ZPL_MAP1 : ZPL_MAP0) + 4u * (unsigned int)(y * 64 + x);
    zpl_pw(off, tile);
    zpl_pw(off + 2, attr);
}

/* Sprite cells (4 bytes each like the cells of a map, room for 256): `count` cells from src into cell slots first.. */
ZP_INLINE void zpl_cells_load(int first, zpaddr src, int count) { zpl_copy_to_ppu(src, ZPL_SPRCELLS + 4 * first, 4 * count); }
ZP_INLINE void zpl_cell_set(int index, int tile, int attr)
{
    zpl_pw(ZPL_SPRCELLS + 4 * index, tile);
    zpl_pw(ZPL_SPRCELLS + 4 * index + 2, attr);
}

/* Window cells: `count` cells from src into the window cell pool (408 cells in all); returns their PPU address for
 * zpl_window_box(), or -1 if the pool is full. Glass boxes need no cells but a fill: zpl_window_glass_fill(). */
ZP_INLINE int zpl_window_cells_load(zpaddr src, int count)
{
    int at;
    struct zpl_ctx* c;
    c = zpl_ctxp();
    at = (int)c->pool_next;
    if (at + 4 * count > ZPL_WINCELLS_END) return -1;
    zpl_copy_to_ppu(src, at, 4 * count);
    c->pool_next = (unsigned short)(at + 4 * count);
    return at;
}
/* The one cell every glass span is filled with (usually a solid tile in the colour to blend). */
ZP_INLINE void zpl_window_glass_fill(int tile, int attr)
{
    int i;
    for (i = 0; i < ZPL_WIN_COLS; i = i + 1) {
        zpl_pw(ZPL_GLFILL + 4 * i, tile);
        zpl_pw(ZPL_GLFILL + 4 * i + 2, attr);
    }
}

/* Raster layers (docs/ppu/layers.md "Raster layers"). A layer can be plain (ZPL_RASTER_NONE, the default), or have a table that changes it per scanline:
 * ZPL_RASTER_X: table[y] is the X scroll of scanline y (256 words, 0..511; the layer's own X scroll is ignored, its Y scroll still applies);
 * ZPL_RASTER_Y: table[k] is the world row shown at screen row 0 by screen cell column k (33 words, 0..511; the layer's Y scroll is ignored).
 * Set the mode FIRST, then fill the table with zpl_raster_set(layer, index, value): for Y it stores the row split in two (tile row, fine row), which is what the PPU
 * reads (zpl_raster_table() is that raw table: read it back only for X). zpl_present() sends it with the frame. A table takes room from the sprite stream (512 B for
 * X, 132 B for Y: ~36 and ~9 pieces), so a frame holds fewer pieces: zpl_max_pieces(). Switch a layer's mode only when you accept a glitch for a frame:
 * the PPU reads the mode word a little apart from the frame block it goes with. */
ZP_INLINE unsigned short* zpl_raster_table(int layer)
{
    unsigned char* b;
    b = ZPL_MEM(ZPL_O_TAB + 512 * layer);
    return (unsigned short*)b;
}
ZP_INLINE void zpl_raster_set(int layer, int index, int value)
{
    struct zpl_ctx* c;
    unsigned short* t;
    c = zpl_ctxp();
    t = zpl_raster_table(layer);
    value = value & 511;
    if (c->mode[layer] == ZPL_RASTER_Y) {            /* the PPU wants the world row split: the tile row (0..63), then the fine row (0..7) 33 words on */
        t[index] = (unsigned short)(value >> 3);
        t[ZPL_TABY_COLS + index] = (unsigned short)(value & 7);
    } else {
        t[index] = (unsigned short)value;
    }
}
ZP_INLINE int zpl_max_pieces(ZP_VOID)
{
    struct zpl_ctx* c;
    c = zpl_ctxp();
    return ZPL_MAX_PIECES - (int)c->cut;
}
ZP_INLINE void zpl_layer_raster(int layer, int mode)
{
    struct zpl_ctx* c;
    int cap;
    c = zpl_ctxp();
    c->mode[layer] = (unsigned short)mode;
    cap = ZPL_STREAM_CAP((int)c->mode[0], (int)c->mode[1]);
    c->cut = (unsigned short)(ZPL_MAX_PIECES - (cap - ZPL_BANDS * 6) / 14);     /* what is left once every band is extended: the stream's worst case */
    c->sdirty = 1;                                                      /* the stream may have to be cut down to the new room */
}

/* Starts the PPU producing frames, and the 60 Hz timer zpl_frame() paces on. Load everything else first. */
ZP_INLINE void zpl_start(ZP_VOID)
{
    struct zpl_ctx* c;
    c = zpl_ctxp();
    zpl_pw(ZPL_CTRL_RUN, 1);
    c->started = 1;
    zp_timer_enable(ZP_TMR_VBLANK);
}

/* Pause and resume (docs/ppu/layers.md "Pause"): tile pixels can be loaded while the game runs. zpl_pause() asks the PPU to stop producing frames and go back to its upload state when it
 * finishes the frame in hand (at most a frame; the first zpl_tile_load() waits for it); load tiles with zpl_tile_load / zpl_tiles_load as before start; zpl_resume() starts it again without
 * reloading the palette. While paused the screen shows whatever the display had (blank it first if that matters), zpl_present() / zpl_frame() draw nothing and palette banks cannot be
 * loaded. Maps, sprite cells and the palette banks are untouched: only the tiles you load change. */
ZP_INLINE void zpl_pause(ZP_VOID)
{
    struct zpl_ctx* c;
    c = zpl_ctxp();
    if (!c->started || c->paused) return;
    zpl_pw(ZPL_CTRL_RUN, 0);
    c->paused = 1;
}
ZP_INLINE void zpl_resume(ZP_VOID)
{
    struct zpl_ctx* c;
    c = zpl_ctxp();
    if (!c->paused) return;
    zpl_pw(ZPL_CTRL_RUN, 3);                                          /* 3, not 1: not the first start, so the palette is not loaded again */
    c->paused = 0;
}

/* One layer's raster table, from Work RAM to its place at the end of the frame block `idle` (its own function: zpl_present would pass the 255-byte frame zpcc allows). */
ZP_INLINE void zpl_send_table(int idle, int layer)
{
    struct zpl_ctx* c;
    c = zpl_ctxp();
    if (c->mode[layer] != 0) {
        zpl_copy_to_ppu(ZP_RAM_BASE + (zpaddr)(ZPL_RAM + ZPL_O_TAB + 512 * layer), ZPL_TAB_ADDR(idle, (int)c->mode[0], (int)c->mode[1], layer), ZPL_TAB_BYTES((int)c->mode[layer]));
    }
}

/* Builds the sprite stream of this frame, sends it and the scroll words to the idle frame block of the PPU, and flips to it (and the
 * window table, if the boxes changed). Waits first if the PPU has not yet taken the previous flip. Returns the pieces dropped. */
ZP_INLINE int zpl_present(ZP_VOID)
{
    struct zpl_ctx* c;
    int idle, widle, dropped, f, oldw;

    c = zpl_ctxp();
    if (c->paused) return 0;                                      /* nothing is drawn while the PPU is paused */
    if (c->pending) {
        while (zpl_pr(ZPL_CTRL_FRAMES) == 0) { }                  /* the PPU counts a frame when it snapshots LISTBASE */
        c->pending = 0;
    }
    dropped = zpl_build_block();
    idle = c->active == ZPL_LISTS ? ZPL_LISTS2 : ZPL_LISTS;
    zp_dma_load(ZP_RAM_BASE + (zpaddr)(ZPL_RAM + ZPL_O_BUF), ZPL_PPU(idle), (zpu32)(ZPL_STREAM_OFF + c->stream_bytes), ZPL_DMA_CHAN);
    zpl_send_table(idle, 0);                 /* after the stream: its DMA is padded to 256 bytes and can spill over a table */
    zpl_send_table(idle, 1);
    if (c->wdirty) {
        zpl_build_window(ZPL_MEM(ZPL_O_WTAB));
        widle = c->winactive == ZPL_WIN0 ? ZPL_WIN1 : ZPL_WIN0;
        zpl_copy_to_ppu(ZP_RAM_BASE + (zpaddr)(ZPL_RAM + ZPL_O_WTAB), widle, ZPL_WIN_TABLE_BYTES);
        oldw = (int)c->winactive;
        c->winactive = c->nbox ? (unsigned short)widle : 0;
        /* WINBASE is the one control word the PPU can read torn: the two tables sit at $1000 and $1190, so flipping changes BOTH bytes, and a 16-bit store is two byte stores (low byte
         * first). A snapshot between them reads $1090 (or $1100), which is no table: the microcode then waits forever on a garbage cell count and the screen goes black. (LISTBASE flips
         * $2000 <-> $3000, one byte, and every other word fits in a byte; no window <-> $1000 changes the high byte only.) The PPU snapshots once a frame, and a heavy frame's build can
         * take just about that long, so the stores landed on the snapshot again and again. So when both bytes change, write it right after a snapshot, when the next one is a whole frame
         * away: wait for FRAMES to change. This costs up to a frame's wait, only on the presents that flip between the two tables. */
        if (((oldw ^ (int)c->winactive) & 0x00FF) != 0 && ((oldw ^ (int)c->winactive) & 0xFF00) != 0) {
            f = zpl_pr(ZPL_CTRL_FRAMES);
            while (zpl_pr(ZPL_CTRL_FRAMES) == f) { }
        }
        zpl_pw(ZPL_CTRL_WINBASE, c->winactive);
        c->wdirty = 0;
    }
    zpl_pw(ZPL_CTRL_NCOLS, 33);
    zpl_pw(ZPL_CTRL_SPREN, c->spren);
    zpl_pw(ZPL_CTRL_L0FLAGS, c->l0flags);
    zpl_pw(ZPL_CTRL_L1FLAGS, c->l1flags);
    zpl_pw(ZPL_CTRL_L0MODE, c->mode[0]);
    zpl_pw(ZPL_CTRL_L1MODE, c->mode[1]);
    zpl_send_overlay_scroll();
    /* Flip first, then clear the counter. The PPU adds one to FRAMES when it snapshots LISTBASE: cleared before the flip, a
     * snapshot in between would count the OLD block and we would wrongly think the new one taken; cleared after, the worst case
     * is one extra frame of waiting. */
    zpl_pw(ZPL_CTRL_LISTBASE, idle);
    zpl_pw(ZPL_CTRL_FRAMES, 0);
    c->active = (unsigned short)idle;
    c->pending = 1;
    return dropped;
}

/* Waits for the 60 Hz tick (zpl_start() enabled the timer). */
ZP_INLINE void zpl_vsync(ZP_VOID) { zp_timer_wait(ZP_TMR_VBLANK); }

/* The usual end of a game loop: wait for the 60 Hz tick, then present. One call per frame gives a steady 60 fps. */
ZP_INLINE int zpl_frame(ZP_VOID)
{
    zpl_vsync();
    return zpl_present();
}
#endif /* !ZPL_HOST_TEST */

#endif /* ZEROPOINT_ZP_LAYERS_H */
