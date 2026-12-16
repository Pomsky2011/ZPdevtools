/* zp_text.h - a text terminal on the layers window layer (C89, header only, zpcc and def88186cc).
 *
 * A grid of up to 32 x 12 character cells drawn by the window layer of the layers microcode, with a ring of scrollback lines, a cursor that
 * blinks, per-cell colour (a foreground and a background at once) and an ANSI-style escape code parser. The microcode is not touched: the CPU
 * writes the window cells, which are the tile ids the PPU draws.
 *
 *   zpl_init(...); (palette, tiles loaded, see below)
 *   zpt_setup(32, 12, 64);            // grid 32 x 12, 64 lines of history in all
 *   zpt_font(' ', 96, 0, 3);          // glyphs ' '..'~', the font's first tile is linear tile 0 of bank 3
 *   zpt_pair(0, 7, 0); zpt_pair(1, 0, 7); ...   // colour pair p = ANSI fg, bg (for ESC [ 3x ; 4x m); pair 0 is the default
 *   zpt_open(2, 18, 0);               // the box at column 2, row 18 of the 32 x 32 window grid (0 = solid, 1 = overlay: bg index 0 is see-through)
 *   zpt_puts("hello\n");  zpt_putc(...)   // zpt_write() takes a RAM buffer
 *   per frame:  zpt_tick(); zpt_present(); zpl_frame();
 *
 * COLOUR. A tile has fixed pixels and the PPU's palette is global, so a cell's colours are not a property of the cell: they are WHICH TILE it
 * uses. The font is baked once per colour pair (scripts/mkfont.py makes the tiles: glyph g of pair p is tile pair * glyphs + g, from a base
 * tile), so the cost of colour is tiles: glyphs x pairs <= the tiles you give the font (256 a bank, tiles of a font may run over banks
 * bank .. bank+3). With 96 glyphs that is 2 pairs in a bank, with 64 glyphs 4. A pair stands for two palette INDICES, so the actual RGB of
 * "red on black" is whatever the cart puts in the palette.
 *
 * FRAMES. The PPU reads the cells of a box when it draws them. The terminal has two copies of its cells in the window cell pool and flips between
 * them with the library's window table, so an update never tears (the box must fit twice in the pool: w * h <= 204 cells; with 0 as the
 * `single` argument of zpt_open). `single` = 1 uses one copy (up to the pool's 408 cells) and writes it in place: use it only for a screen that
 * you change while nothing is drawn.
 *
 * ESCAPE CODES (a subset of ANSI): ESC [ n A B C D (cursor up/down/right/left), n G (column), r ; c H or f (position, 1 based), 0/1/2 J (erase
 * display), 0/1/2 K (erase line), s / u (save / restore cursor), and m: 0 reset, 1 bold (bright foreground), 7 reverse, 30-37 / 90-97 foreground,
 * 39 default foreground, 40-47 background, 49 default background. \n moves down (scrolling at the bottom), \r column 0, \b left, \t to the next
 * multiple of 8. The pair table (zpt_pair) maps the requested colours to a font pair: the pair with exactly that foreground and background if
 * there is one, else the pair with that foreground, else pair 0.
 *
 * PROPORTIONAL TEXT. zpt_label / zpt_label_set draw a string of glyph records of the layers microcode at proportional x (glyph advances from mkfont's widths.bin,
 * zpt_vwf_widths): up to 48 glyphs on an 8-pixel row, above the sprites and below the window layer (the terminal box): docs/sdk/text.md.
 *
 * The terminal logic is plain C over Work RAM (ZPT_RAM, ZPT_RAM_SIZE bytes: define ZPT_RAM before including to move it), and builds the cell
 * image in RAM (zpt_cells); only zpt_open / zpt_present touch the PPU. ZPT_NO_HW builds just the logic (no layers library, no PPU): that is what the regression test runs on the console, ZPT_HOST also backs the state with a host array. */
#ifndef ZEROPOINT_ZP_TEXT_H
#define ZEROPOINT_ZP_TEXT_H

#ifdef ZPT_HOST
#define ZPT_NO_HW 1
#endif
#ifndef ZPT_NO_HW
#ifndef ZPL_TEXT
#define ZPL_TEXT 1   /* the labels draw through the layers library's glyph records (opt-in there) */
#endif
#include "zp_layers.h"
#ifndef ZPL_TEXT_API
#error "include zp_text.h before zp_layers.h, or define ZPL_TEXT first: proportional text needs the layers library built with it"
#endif
#elif !defined(ZPT_HOST)
#include "zp_types.h"
#endif
#ifndef ZPT_FN
#define ZPT_FN static
#define ZP_VOID void
#endif

/* The terminal's functions are real calls, not `static inline` like the rest of the SDK: zpcc would copy the small helpers into every caller and the
 * program would not fit in a bank. (def88186cc never inlines: ZP_INLINE is empty there, and so is this.) */
#ifdef ZP_CC_DOS
#define ZPT_FN
#define ZPT_NOINL
#else
#define ZPT_FN static
#define ZPT_NOINL __attribute__((noinline))   /* the wrap helpers keep their own frames: zpcc gives a function 255 bytes, inlined or not */
#endif

#ifndef ZPT_RAM
#define ZPT_RAM 0x6400            /* offset in bank $80 of the terminal's state, cells and text */
#endif
#define ZPT_MAX_PAIRS 16
#define ZPT_MAX_W 32
#define ZPT_MAX_H 12
#define ZPT_MAX_LABELS 4
#define ZPT_O_WID 0x0100          /* the advance width in pixels of each glyph, a byte a glyph, 256 bytes (zpt_vwf_widths) */
#define ZPT_O_CELLS 0x0200        /* the cell image, 4 bytes a cell: ZPT_MAX_W * ZPT_MAX_H * 4 = 1536 */
#define ZPT_O_STG 0x0800          /* 256 bytes: a chunk of ROM text staged for zpt_print */
#define ZPT_O_BUF 0x0900          /* the text ring: lines * w * 2 bytes (glyph, pair), up to ZPT_MAX_LINES lines of ZPT_MAX_W */
#define ZPT_MAX_LINES 192
#define ZPT_RAM_SIZE 0x3900
#define ZPT_ATTR(bank, t) (0x1000 | ((bank) & 3) | ((t) ? 0x04 : 0))

/* def88186cc takes one declarator per struct member */
struct zpt_ctx {
    unsigned short w;             /* grid size in cells */
    unsigned short h;
    unsigned short lines;         /* ring size: lines of history in all (>= h) */
    unsigned short top;           /* ring index of screen row 0 */
    unsigned short used;          /* lines in the ring that hold text, counted from the oldest to the bottom screen row (>= h once it has scrolled) */
    unsigned short cx;            /* cursor */
    unsigned short cy;
    unsigned short wrapnext;      /* the last column was written: the next character wraps first */
    unsigned short pair;          /* the pair new characters are written with */
    unsigned short fg;            /* ANSI colour state: foreground 0-15, background 0-7, reverse */
    unsigned short bg;
    unsigned short rev;
    unsigned short first;         /* ASCII of the font's first glyph, how many glyphs, the font's first (linear) tile and its first bank */
    unsigned short glyphs;
    unsigned short tile0;
    unsigned short bank0;
    unsigned short npairs;
    unsigned short pfg[ZPT_MAX_PAIRS];
    unsigned short pbg[ZPT_MAX_PAIRS];
    unsigned short overlay;       /* the cells use the T attribute (the font's background index is see-through) */
    unsigned short view;          /* scrollback: lines the view is back from the bottom */
    unsigned short esc;           /* parser: 0 text, 1 after ESC, 2 inside ESC [ */
    unsigned short np;            /* parameters seen, and the one being read */
    unsigned short par[4];
    unsigned short curval;
    unsigned short have;          /* a digit has been read for the current parameter */
    unsigned short savex;
    unsigned short savey;
    unsigned short cur_on;        /* the cursor is shown */
    unsigned short cur_pair;      /* the pair of the cell under it */
    unsigned short blink;         /* frames per half period, 0 = steady */
    unsigned short phase;         /* 1 = drawn */
    unsigned short count;
    unsigned short dirty;         /* the cell image is stale */
    unsigned short box;           /* window box index, region addresses and which is on show */
    unsigned short reg0;
    unsigned short reg1;
    unsigned short front;
    unsigned short single;
    unsigned short label[ZPT_MAX_LABELS * 5];    /* proportional text labels (zpt_label): ZPT_LB_* words each */
    unsigned short nlabels;
    unsigned short wx;               /* the wrap in progress (zpt_label_set): line start x */
    unsigned short wmaxx;            /* right limit */
    unsigned short wcx;              /* cursor x */
    unsigned short wrow;             /* band row */
    unsigned short wlines;           /* lines so far */
    unsigned short wmaxw;            /* widest line */
    unsigned short wk;               /* glyphs written */
};
#define ZPT_LB_STRIDE 5
#define ZPT_LB_S0 0       /* first glyph slot */
#define ZPT_LB_N 1        /* characters it can hold (glyph slots) */
#define ZPT_LB_USED 2     /* glyph slots in use now */
#define ZPT_LB_WIDTH 3    /* pixels wide of the widest line, as last set */
#define ZPT_LB_W 4        /* wrap width in pixels (0 = to the right edge of the screen) */

#ifdef ZPT_HOST
extern unsigned char zpt_host_mem[];
ZPT_FN unsigned char* zpt_mem(int off) { return zpt_host_mem + off; }
#else
ZPT_FN unsigned char* zpt_mem(int off) { return (unsigned char*)(ZPT_RAM + off); }
#endif
#define ZPT_MEM(off) zpt_mem(off)

ZPT_FN struct zpt_ctx* zpt_ctxp(ZP_VOID)
{
    unsigned char* b;
    b = ZPT_MEM(0);
    return (struct zpt_ctx*)b;
}

/* the (glyph, pair) bytes of ring line `ln`, column x */
ZPT_FN unsigned char* zpt_line(int ln)
{
    struct zpt_ctx* c;
    c = zpt_ctxp();
    return ZPT_MEM(ZPT_O_BUF) + (unsigned)ln * (unsigned)c->w * 2u;
}

ZPT_FN void zpt_fill_line(int ln, int from, int to)       /* blank columns [from, to) of a ring line */
{
    int x;
    unsigned char* p;
    struct zpt_ctx* c;
    c = zpt_ctxp();
    p = zpt_line(ln);
    for (x = from; x < to; x = x + 1) { p[2 * x] = 0; p[2 * x + 1] = (unsigned char)c->pair; }
}

/* Screen row r as a ring line */
ZPT_FN int zpt_row_line(int r)
{
    struct zpt_ctx* c;
    int ln;
    c = zpt_ctxp();
    ln = (int)c->top + r;
    if (ln >= (int)c->lines) ln = ln - (int)c->lines;
    return ln;
}

ZPT_FN void zpt_clear(ZP_VOID)
{
    struct zpt_ctx* c;
    int r;
    c = zpt_ctxp();
    for (r = 0; r < (int)c->h; r = r + 1) zpt_fill_line(zpt_row_line(r), 0, (int)c->w);
    c->cx = 0; c->cy = 0; c->wrapnext = 0; c->view = 0; c->dirty = 1;
}

/* Sets the grid size and the number of lines of history (`lines` >= h, at most ZPT_MAX_LINES). Resets everything. */
ZPT_FN void zpt_setup(int w, int h, int lines)
{
    struct zpt_ctx* c;
    int i;
    unsigned char* p;
    p = ZPT_MEM(0);
    for (i = 0; i < ZPT_O_WID; i = i + 1) p[i] = 0;      /* just the state: the widths table (zpt_vwf_widths) survives a setup */
    c = zpt_ctxp();
    if (w > ZPT_MAX_W) w = ZPT_MAX_W;
    if (h > ZPT_MAX_H) h = ZPT_MAX_H;
    if (lines < h) lines = h;
    if (lines > ZPT_MAX_LINES) lines = ZPT_MAX_LINES;
    c->w = (unsigned short)w; c->h = (unsigned short)h; c->lines = (unsigned short)lines;
    c->first = 32; c->glyphs = 96; c->fg = 7; c->bg = 0;
    c->npairs = 1; c->pfg[0] = 7; c->pbg[0] = 0;
    c->used = (unsigned short)h;
    p = ZPT_MEM(ZPT_O_BUF);
    for (i = 0; i < lines * w * 2; i = i + 1) p[i] = 0;
    zpt_clear();
}

/* The font: ASCII `first` is glyph 0, `glyphs` of them; the font's tiles start at linear tile `tile0` of bank `bank0` (tile = tile0 + pair * glyphs + glyph;
 * the bank advances every 256 tiles). */
ZPT_FN void zpt_font(int first, int glyphs, int tile0, int bank0)
{
    struct zpt_ctx* c;
    c = zpt_ctxp();
    c->first = (unsigned short)first; c->glyphs = (unsigned short)glyphs; c->tile0 = (unsigned short)tile0; c->bank0 = (unsigned short)bank0;
    c->dirty = 1;
}

/* Pair `p` (0 .. ZPT_MAX_PAIRS - 1) is the font baked in ANSI foreground `fg` (0-15) on background `bg` (0-7). Pair 0 is the default colours. */
ZPT_FN void zpt_pair(int p, int fg, int bg)
{
    struct zpt_ctx* c;
    c = zpt_ctxp();
    if (p < 0 || p >= ZPT_MAX_PAIRS) return;
    c->pfg[p] = (unsigned short)fg; c->pbg[p] = (unsigned short)bg;
    if (p >= (int)c->npairs) c->npairs = (unsigned short)(p + 1);
    if (p == 0) { c->fg = (unsigned short)fg; c->bg = (unsigned short)bg; }
}

ZPT_FN void zpt_overlay(int on) { struct zpt_ctx* c; c = zpt_ctxp(); c->overlay = (unsigned short)(on ? 1 : 0); c->dirty = 1; }

/* The pair to draw the cursor cell with (an inverse pair of the default usually), whether it shows, and the blink half period in frames (0 = steady). */
ZPT_FN void zpt_cursor(int on, int pair, int blink)
{
    struct zpt_ctx* c;
    c = zpt_ctxp();
    c->cur_on = (unsigned short)(on ? 1 : 0); c->cur_pair = (unsigned short)pair; c->blink = (unsigned short)blink;
    c->phase = 1; c->count = 0; c->dirty = 1;
}

ZPT_FN void zpt_attr(int pair) { struct zpt_ctx* c; c = zpt_ctxp(); c->pair = (unsigned short)pair; }

/* the pair for the colour state: exact, else the foreground, else 0 */
ZPT_FN void zpt_resolve(ZP_VOID)
{
    struct zpt_ctx* c;
    int p, f, b, best;
    c = zpt_ctxp();
    f = (int)c->fg; b = (int)c->bg;
    if (c->rev) { int t; t = f & 7; f = b; b = t; }
    best = -1;
    for (p = 0; p < (int)c->npairs; p = p + 1) {
        if ((int)c->pfg[p] == f && (int)c->pbg[p] == b) { best = p; break; }
        if (best < 0 && (int)c->pfg[p] == f) best = p;
    }
    if (best < 0) best = 0;
    c->pair = (unsigned short)best;
}

ZPT_FN void zpt_scroll_up(ZP_VOID)          /* the screen moves up one line: the top line goes into the history */
{
    struct zpt_ctx* c;
    c = zpt_ctxp();
    c->top = (unsigned short)((int)c->top + 1 >= (int)c->lines ? 0 : (int)c->top + 1);
    zpt_fill_line(zpt_row_line((int)c->h - 1), 0, (int)c->w);
    if ((int)c->used < (int)c->lines) c->used = (unsigned short)((int)c->used + 1);
    if (c->view != 0 && (int)c->view < (int)c->used - (int)c->h) c->view = (unsigned short)((int)c->view + 1);   /* a view back in time stays on the same text */
    c->dirty = 1;
}

ZPT_FN void zpt_newline(ZP_VOID)
{
    struct zpt_ctx* c;
    c = zpt_ctxp();
    c->wrapnext = 0;
    if ((int)c->cy + 1 >= (int)c->h) zpt_scroll_up(); else c->cy = (unsigned short)((int)c->cy + 1);
}

ZPT_FN void zpt_putraw(int ch)
{
    struct zpt_ctx* c;
    unsigned char* p;
    int g;
    c = zpt_ctxp();
    if (c->wrapnext) { c->cx = 0; zpt_newline(); }
    g = ch - (int)c->first;
    if (g < 0 || g >= (int)c->glyphs) g = 0;
    p = zpt_line(zpt_row_line((int)c->cy));
    p[2 * (int)c->cx] = (unsigned char)g;
    p[2 * (int)c->cx + 1] = (unsigned char)c->pair;
    if ((int)c->cx + 1 >= (int)c->w) c->wrapnext = 1; else c->cx = (unsigned short)((int)c->cx + 1);
    c->view = 0; c->dirty = 1;
}

ZPT_FN void zpt_erase(int mode, int line)        /* ESC [ n J (line = 0) or K (line = 1) */
{
    struct zpt_ctx* c;
    int r;
    c = zpt_ctxp();
    if (line) {
        if (mode == 0) zpt_fill_line(zpt_row_line((int)c->cy), (int)c->cx, (int)c->w);
        else if (mode == 1) zpt_fill_line(zpt_row_line((int)c->cy), 0, (int)c->cx + 1);
        else zpt_fill_line(zpt_row_line((int)c->cy), 0, (int)c->w);
    } else if (mode == 0) {
        zpt_fill_line(zpt_row_line((int)c->cy), (int)c->cx, (int)c->w);
        for (r = (int)c->cy + 1; r < (int)c->h; r = r + 1) zpt_fill_line(zpt_row_line(r), 0, (int)c->w);
    } else if (mode == 1) {
        for (r = 0; r < (int)c->cy; r = r + 1) zpt_fill_line(zpt_row_line(r), 0, (int)c->w);
        zpt_fill_line(zpt_row_line((int)c->cy), 0, (int)c->cx + 1);
    } else {
        for (r = 0; r < (int)c->h; r = r + 1) zpt_fill_line(zpt_row_line(r), 0, (int)c->w);
    }
    c->dirty = 1;
}

ZPT_FN int zpt_arg(int i, int dflt)           /* parameter i of the sequence, or dflt if it was not given or is 0 */
{
    struct zpt_ctx* c;
    c = zpt_ctxp();
    if (i >= (int)c->np || c->par[i] == 0) return dflt;
    return (int)c->par[i];
}

ZPT_FN void zpt_sgr(int v)
{
    struct zpt_ctx* c;
    c = zpt_ctxp();
    if (v == 0) { c->fg = c->pfg[0]; c->bg = c->pbg[0]; c->rev = 0; }
    else if (v == 1) { if ((int)c->fg < 8) c->fg = (unsigned short)((int)c->fg + 8); }
    else if (v == 7) c->rev = 1;
    else if (v == 27) c->rev = 0;
    else if (v >= 30 && v <= 37) c->fg = (unsigned short)(v - 30);
    else if (v >= 90 && v <= 97) c->fg = (unsigned short)(v - 90 + 8);
    else if (v == 39) c->fg = c->pfg[0];
    else if (v >= 40 && v <= 47) c->bg = (unsigned short)(v - 40);
    else if (v == 49) c->bg = c->pbg[0];
}

ZPT_FN void zpt_setcx(int n)              /* the cursor column, clamped to the grid */
{
    struct zpt_ctx* c;
    c = zpt_ctxp();
    if (n < 0) n = 0;
    if (n >= (int)c->w) n = (int)c->w - 1;
    c->cx = (unsigned short)n;
}

ZPT_FN void zpt_setcy(int n)
{
    struct zpt_ctx* c;
    c = zpt_ctxp();
    if (n < 0) n = 0;
    if (n >= (int)c->h) n = (int)c->h - 1;
    c->cy = (unsigned short)n;
}

ZPT_FN void zpt_csi_move(int fin)         /* the cursor movements and positions */
{
    struct zpt_ctx* c;
    int n;
    c = zpt_ctxp();
    n = zpt_arg(0, 1);
    if (fin == 'A') zpt_setcy((int)c->cy - n);
    else if (fin == 'B') zpt_setcy((int)c->cy + n);
    else if (fin == 'C') zpt_setcx((int)c->cx + n);
    else if (fin == 'D') zpt_setcx((int)c->cx - n);
    else if (fin == 'G') zpt_setcx(n - 1);
    else { zpt_setcy(n - 1); zpt_setcx(zpt_arg(1, 1) - 1); }
}

ZPT_FN int zpt_is_move(int fin)
{
    return fin == 'A' || fin == 'B' || fin == 'C' || fin == 'D' || fin == 'G' || fin == 'H' || fin == 'f';
}

ZPT_FN void zpt_csi_sgr(ZP_VOID)
{
    struct zpt_ctx* c;
    int i;
    c = zpt_ctxp();
    if (c->np == 0) zpt_sgr(0);
    for (i = 0; i < (int)c->np; i = i + 1) zpt_sgr((int)c->par[i]);
    zpt_resolve();
}

ZPT_FN void zpt_csi(int fin)
{
    struct zpt_ctx* c;
    c = zpt_ctxp();
    if (c->have && (int)c->np < 4) { c->par[c->np] = c->curval; c->np = (unsigned short)((int)c->np + 1); }
    if (zpt_is_move(fin) || fin == 'u') c->wrapnext = 0;      /* moving the cursor ends a pending wrap; colours and erases do not */
    if (zpt_is_move(fin)) zpt_csi_move(fin);
    else if (fin == 'J') zpt_erase(c->np ? (int)c->par[0] : 0, 0);
    else if (fin == 'K') zpt_erase(c->np ? (int)c->par[0] : 0, 1);
    else if (fin == 's') { c->savex = c->cx; c->savey = c->cy; }
    else if (fin == 'u') { c->cx = c->savex; c->cy = c->savey; }
    else if (fin == 'm') zpt_csi_sgr();
    c->esc = 0; c->dirty = 1;
}

/* One character: text, a control character or part of an escape sequence. */
ZPT_FN void zpt_putc(int ch)
{
    struct zpt_ctx* c;
    c = zpt_ctxp();
    ch = ch & 255;
    if (c->esc == 1) {
        if (ch == '[') { c->esc = 2; c->np = 0; c->curval = 0; c->have = 0; } else c->esc = 0;
        return;
    }
    if (c->esc == 2) {
        if (ch >= '0' && ch <= '9') { c->curval = (unsigned short)((int)c->curval * 10 + (ch - '0')); c->have = 1; }
        else if (ch == ';') { if ((int)c->np < 4) { c->par[c->np] = c->curval; c->np = (unsigned short)((int)c->np + 1); } c->curval = 0; c->have = 0; }
        else if (ch >= 64 && ch <= 126) zpt_csi(ch);
        else c->esc = 0;
        return;
    }
    if (ch == 27) { c->esc = 1; return; }
    if (ch == 10) { zpt_newline(); c->cx = 0; c->dirty = 1; c->view = 0; return; }
    if (ch == 13) { c->cx = 0; c->wrapnext = 0; return; }
    if (ch == 8) { if (c->cx > 0) c->cx = (unsigned short)((int)c->cx - 1); c->wrapnext = 0; c->dirty = 1; return; }
    if (ch == 9) { do zpt_putraw(' '); while (((int)c->cx & 7) != 0 && !c->wrapnext); return; }
    if (ch < 32) return;
    zpt_putraw(ch);
}

ZPT_FN void zpt_write(unsigned char* p, int n)
{
    int i;
    for (i = 0; i < n; i = i + 1) zpt_putc((int)p[i]);
}

/* ---- proportional text (VWF) ------------------------------------------------------------------------------------------------------------------
 * A tile cell cannot hold half of one glyph and half of the next, and tiles cannot be made after start, so a proportional string is a row of 1 tile
 * SPRITES: character i sits at the pixel x where the characters before it end, and the empty right edge of its tile lets the next one overlap it.
 * The advance of each glyph in pixels is a table in the font data (scripts/mkfont.py writes it). */
ZPT_FN void zpt_vwf_set_width(int glyph, int w)
{
    unsigned char* t;
    t = ZPT_MEM(ZPT_O_WID);
    if (glyph >= 0 && glyph < 256) t[glyph] = (unsigned char)w;
}

/* The advance in pixels of ASCII character ch (0 if the font has no table). */
ZPT_FN int zpt_vwf_adv(int ch)
{
    struct zpt_ctx* c;
    unsigned char* t;
    int g;
    c = zpt_ctxp();
    g = (ch & 255) - (int)c->first;
    if (g < 0 || g >= (int)c->glyphs) g = 0;
    t = ZPT_MEM(ZPT_O_WID);
    return (int)t[g];
}

/* The width in pixels of n characters of s: where the string ends. */
ZPT_FN int zpt_vwf_measure(unsigned char* s, int n)
{
    int i, w;
    w = 0;
    for (i = 0; i < n; i = i + 1) w = w + zpt_vwf_adv((int)s[i]);
    return w;
}

#ifndef ZPT_NO_HW
/* Loads the glyph widths (one byte a glyph, `256` bytes in ROM or RAM at src, the font's widths.bin padded to 256) for zpt_vwf_*. */
ZPT_FN void zpt_vwf_widths(zpaddr src)
{
    zp_dma_load(src, ZP_RAM_BASE + (zpaddr)(ZPT_RAM + ZPT_O_WID), 256UL, ZPL_DMA_CHAN);
}

/* A label: `n` glyph slots of the layers library from `glyph0` (zpl_glyph_set: proportional text records, docs/ppu/layers.md "Text"). The stream is built at zpl_present, so a changed
 * string appears whole in one frame with nothing to double-buffer. Text is drawn above the sprites and below the window layer (the terminal's box). Returns the label id, or -1. */
ZPT_FN int zpt_label(int glyph0, int n)
{
    struct zpt_ctx* c;
    unsigned short* lb;
    int id;
    c = zpt_ctxp();
    if ((int)c->nlabels >= ZPT_MAX_LABELS) return -1;
    id = (int)c->nlabels;
    lb = c->label + id * ZPT_LB_STRIDE;
    lb[ZPT_LB_S0] = (unsigned short)glyph0; lb[ZPT_LB_N] = (unsigned short)n; lb[ZPT_LB_USED] = 0; lb[ZPT_LB_WIDTH] = 0; lb[ZPT_LB_W] = 0;
    c->nlabels = (unsigned short)(id + 1);
    return id;
}

ZPT_FN void zpt_label_hide(int id)
{
    struct zpt_ctx* c;
    unsigned short* lb;
    int k;
    c = zpt_ctxp();
    if (id < 0 || id >= (int)c->nlabels) return;
    lb = c->label + id * ZPT_LB_STRIDE;
    for (k = 0; k < (int)lb[ZPT_LB_USED]; k = k + 1) zpl_glyph_hide((int)lb[ZPT_LB_S0] + k);
    lb[ZPT_LB_USED] = 0; lb[ZPT_LB_WIDTH] = 0;
}

/* One character of a label: glyph slot k shows glyph g in `pair` at pixel x on band `row`. */
ZPT_FN void zpt_label_char(int id, int k, int g, int pair, int x, int row)
{
    struct zpt_ctx* c;
    int lin, bank;
    c = zpt_ctxp();
    lin = (int)c->tile0 + pair * (int)c->glyphs + g;
    bank = (int)c->bank0 + (lin >> 8);
    zpl_glyph_set((int)c->label[id * ZPT_LB_STRIDE + ZPT_LB_S0] + k, x, row, lin & 255, ZPT_ATTR(bank, 1));
}

/* the end of a label update: glyph slots k.. are hidden */
ZPT_FN void zpt_label_done(int id, int k, int width)
{
    struct zpt_ctx* c;
    unsigned short* lb;
    int i;
    c = zpt_ctxp();
    lb = c->label + id * ZPT_LB_STRIDE;
    for (i = k; i < (int)lb[ZPT_LB_USED]; i = i + 1) zpl_glyph_hide((int)lb[ZPT_LB_S0] + i);
    lb[ZPT_LB_USED] = (unsigned short)k; lb[ZPT_LB_WIDTH] = (unsigned short)width;
}

/* The glyph of ASCII ch for this font (0 = blank / not in the font) */
ZPT_FN int zpt_glyph(int ch)
{
    struct zpt_ctx* c;
    int g;
    c = zpt_ctxp();
    g = (ch & 255) - (int)c->first;
    if (g < 0 || g >= (int)c->glyphs) g = 0;
    return g;
}

/* The wrap width of a label in pixels from its x (0 = to the right edge of the screen, the default). */
ZPT_FN void zpt_label_width(int id, int w)
{
    struct zpt_ctx* c;
    c = zpt_ctxp();
    if (id < 0 || id >= (int)c->nlabels) return;
    c->label[id * ZPT_LB_STRIDE + ZPT_LB_W] = (unsigned short)w;
}

/* the pixel width of the run of characters from s[i] up to the next blank, newline or the end (a word) */
ZPT_NOINL ZPT_FN int zpt_word_width(unsigned char* s, int i, int n)
{
    int w;
    w = 0;
    while (i < n && s[i] != 32 && s[i] != 10) { w = w + zpt_vwf_adv((int)s[i]); i = i + 1; }
    return w;
}

/* ends the line being laid out: the next starts at the left again, 8 pixels down */
ZPT_NOINL ZPT_FN void zpt_line_break(struct zpt_ctx* c)
{
    if ((int)c->wcx - (int)c->wx > (int)c->wmaxw) c->wmaxw = (unsigned short)((int)c->wcx - (int)c->wx);
    c->wcx = c->wx; c->wrow = (unsigned short)(c->wrow + 1); c->wlines = (unsigned short)(c->wlines + 1);
}

/* lays out the word at s[i] (to the next blank or newline), breaking it where it overflows the width; returns the index after it */
ZPT_NOINL ZPT_FN int zpt_wrap_word(int id, int pair, unsigned char* s, int i, int n)
{
    struct zpt_ctx* c;
    int a, g;
    c = zpt_ctxp();
    while (i < n && s[i] != 32 && s[i] != 10) {
        a = zpt_vwf_adv((int)s[i]);
        if ((int)c->wcx > (int)c->wx && (int)c->wcx + a > (int)c->wmaxx) zpt_line_break(c);
        g = zpt_glyph((int)s[i]);
        if (g != 0 && (int)c->wk < (int)c->label[id * ZPT_LB_STRIDE + ZPT_LB_N]) { zpt_label_char(id, (int)c->wk, g, pair, (int)c->wcx, (int)c->wrow); c->wk = (unsigned short)(c->wk + 1); }
        c->wcx = (unsigned short)((int)c->wcx + a); i = i + 1;
    }
    return i;
}

/* one step of the layout from s[i]: a newline, a blank, or a whole word; returns the index after it */
ZPT_NOINL ZPT_FN int zpt_wrap_step(int id, int pair, unsigned char* s, int i, int n)
{
    struct zpt_ctx* c;
    c = zpt_ctxp();
    if (s[i] == 10) { zpt_line_break(c); return i + 1; }
    if (s[i] == 32) { c->wcx = (unsigned short)((int)c->wcx + zpt_vwf_adv(32)); return i + 1; }
    if ((int)c->wcx > (int)c->wx && (int)c->wcx + zpt_word_width(s, i, n) > (int)c->wmaxx) zpt_line_break(c);
    return zpt_wrap_word(id, pair, s, i, n);
}

/* Sets the label's text and wraps it: `n` characters of RAM at s, the first at pixel x on the 8-pixel row y / 8 (text sits on the band grid: y is cut down to a multiple
 * of 8), colour pair `pair` (a font pair with a see-through background: an index that is a multiple of 16). The text wraps inside the label's width (zpt_label_width; by
 * default the right edge of the screen): a word that does not fit on the rest of the line starts the next one, 8 pixels down, and the blanks before it are dropped; a word
 * wider than the whole width is broken where it overflows; a newline (10) ends the line. Blanks take room but no glyph. Characters past the label's capacity are left off,
 * and a band holds at most ZPL_TEXT_MAX (48) glyphs. Returns the number of lines. */
ZPT_FN int zpt_label_set(int id, int x, int y, int pair, unsigned char* s, int n)
{
    struct zpt_ctx* c;
    int i;
    c = zpt_ctxp();
    if (id < 0 || id >= (int)c->nlabels) return 0;
    c->wx = (unsigned short)x; c->wcx = (unsigned short)x; c->wrow = (unsigned short)(y >> 3); c->wlines = 1; c->wmaxw = 0; c->wk = 0;
    c->wmaxx = (unsigned short)(x + (int)c->label[id * ZPT_LB_STRIDE + ZPT_LB_W]);
    if (c->label[id * ZPT_LB_STRIDE + ZPT_LB_W] == 0) c->wmaxx = 256;
    i = 0;
    while (i < n) i = zpt_wrap_step(id, pair, s, i, n);
    if ((int)c->wcx - (int)c->wx > (int)c->wmaxw) c->wmaxw = (unsigned short)((int)c->wcx - (int)c->wx);
    zpt_label_done(id, (int)c->wk, (int)c->wmaxw);
    return (int)c->wlines;
}

/* The same from `n` bytes of ROM at src (up to 256). */
ZPT_FN int zpt_label_rom(int id, int x, int y, int pair, zpaddr src, int n)
{
    if (n > 256) n = 256;
    zp_dma_load(src, ZP_RAM_BASE + (zpaddr)(ZPT_RAM + ZPT_O_STG), 256UL, ZPL_DMA_CHAN);
    return zpt_label_set(id, x, y, pair, ZPT_MEM(ZPT_O_STG), n);
}

/* Prints `n` bytes of ROM or RAM at bus address `src` (a text asset, escape codes and all): zpcc cannot point at string literals, so text lives in ROM. */
ZPT_FN void zpt_print(zpaddr src, int n)
{
    int i, k;
    unsigned char* stg;
    stg = ZPT_MEM(ZPT_O_STG);
    while (n > 0) {
        k = n > 256 ? 256 : n;
        zp_dma_load(src, ZP_RAM_BASE + (zpaddr)(ZPT_RAM + ZPT_O_STG), 256UL, ZPL_DMA_CHAN);
        for (i = 0; i < k; i = i + 1) zpt_putc((int)stg[i]);
        src = src + (zpaddr)k;
        n = n - k;
    }
}
#endif

ZPT_FN void zpt_gotoxy(int x, int y)
{
    struct zpt_ctx* c;
    c = zpt_ctxp();
    c->cx = (unsigned short)(x < 0 ? 0 : (x >= (int)c->w ? (int)c->w - 1 : x));
    c->cy = (unsigned short)(y < 0 ? 0 : (y >= (int)c->h ? (int)c->h - 1 : y));
    c->wrapnext = 0; c->dirty = 1;
}

/* Scrollback: shows the text `n` lines further back (negative = forward); clamped to what the ring holds. Any output snaps back to the bottom. */
ZPT_FN void zpt_scrollback(int n)
{
    struct zpt_ctx* c;
    int v, mx;
    c = zpt_ctxp();
    mx = (int)c->used - (int)c->h;
    v = (int)c->view + n;
    if (v < 0) v = 0;
    if (v > mx) v = mx;
    c->view = (unsigned short)v; c->dirty = 1;
}

/* Lines the view is back from the bottom (0 = showing the live screen). */
ZPT_FN int zpt_view(ZP_VOID)
{
    struct zpt_ctx* c;
    c = zpt_ctxp();
    return (int)c->view;
}

/* Once a frame: runs the cursor's blink. */
ZPT_FN void zpt_tick(ZP_VOID)
{
    struct zpt_ctx* c;
    c = zpt_ctxp();
    if (!c->cur_on || c->blink == 0) return;
    c->count = (unsigned short)((int)c->count + 1);
    if ((int)c->count >= (int)c->blink) { c->count = 0; c->phase = (unsigned short)(c->phase ? 0 : 1); c->dirty = 1; }
}

/* One cell of the image: cell k (a byte offset into the image) shows glyph g in colour pair `pair`. */
ZPT_FN void zpt_cell(int k, int g, int pair)
{
    struct zpt_ctx* c;
    unsigned char* out;
    int lin, bank, at;
    c = zpt_ctxp();
    out = ZPT_MEM(ZPT_O_CELLS);
    lin = (int)c->tile0 + pair * (int)c->glyphs + g;
    bank = (int)c->bank0 + (lin >> 8);
    at = ZPT_ATTR(bank, c->overlay);
    out[k] = (unsigned char)(lin & 255); out[k + 1] = 0;
    out[k + 2] = (unsigned char)(at & 255); out[k + 3] = (unsigned char)(at >> 8);
}

ZPT_FN void zpt_cell_row(int r, int k)          /* screen row r into the image from byte offset k */
{
    struct zpt_ctx* c;
    unsigned char* line;
    int x, ln, pair;
    c = zpt_ctxp();
    ln = zpt_row_line(r) - (int)c->view;
    if (ln < 0) ln = ln + (int)c->lines;
    line = zpt_line(ln);
    for (x = 0; x < (int)c->w; x = x + 1) {
        pair = line[2 * x + 1];
        if (c->cur_on && c->phase && c->view == 0 && r == (int)c->cy && x == (int)c->cx) pair = (int)c->cur_pair;
        zpt_cell(k + 4 * x, line[2 * x], pair);
    }
}

/* The cell image of the screen as it is now: w * h cells of 4 bytes (a tile id word, then the attribute word) at ZPT_O_CELLS, row-major, the form
 * the window layer reads. Returns a pointer to it. */
ZPT_FN unsigned char* zpt_cells(ZP_VOID)
{
    struct zpt_ctx* c;
    int r;
    c = zpt_ctxp();
    for (r = 0; r < (int)c->h; r = r + 1) zpt_cell_row(r, 4 * r * (int)c->w);
    c->dirty = 0;
    return ZPT_MEM(ZPT_O_CELLS);
}

#ifndef ZPT_NO_HW
/* Creates the terminal's window box at (col, row) of the 32 x 32 window grid: kind 0 = solid ink (the BG under it is not drawn: the font's
 * background must be an opaque palette index), 1 = overlay (see-through where the palette entry is alpha 0). `single` 1 = one copy of the cells.
 * Returns the box index, or -1 if the cell pool has no room (two copies of w * h cells, or one when single). */
ZPT_FN int zpt_open(int col, int row, int kind, int single)
{
    struct zpt_ctx* c;
    int n, a, b;
    c = zpt_ctxp();
    n = (int)c->w * (int)c->h;
    c->overlay = (unsigned short)(kind == 1 ? 1 : 0);
    c->single = (unsigned short)(single ? 1 : 0);
    zpt_cells();
    a = zpl_window_cells_load(ZP_RAM_BASE + (zpaddr)(ZPT_RAM + ZPT_O_CELLS), n);
    if (a < 0) return -1;
    b = a;
    if (!single) { b = zpl_window_cells_load(ZP_RAM_BASE + (zpaddr)(ZPT_RAM + ZPT_O_CELLS), n); if (b < 0) return -1; }
    c->reg0 = (unsigned short)a; c->reg1 = (unsigned short)b; c->front = 0;
    c->box = (unsigned short)zpl_window_box(kind == 1 ? ZPL_BOX_OVERLAY : ZPL_BOX_SOLID, col, row, (int)c->w, (int)c->h, a);
    return (int)c->box;
}

/* Sends what changed to the PPU: call once a frame, before zpl_frame(). Builds the cell image, writes it to the copy not on show and flips. */
ZPT_FN void zpt_present(ZP_VOID)
{
    struct zpt_ctx* c;
    int to, n;
    c = zpt_ctxp();
    if (!c->dirty) return;
    n = (int)c->w * (int)c->h;
    zpt_cells();
    if (c->single) {
        zpl_copy_to_ppu(ZP_RAM_BASE + (zpaddr)(ZPT_RAM + ZPT_O_CELLS), (unsigned int)c->reg0, 4 * n);
        return;
    }
    to = c->front ? (int)c->reg0 : (int)c->reg1;
    zpl_copy_to_ppu(ZP_RAM_BASE + (zpaddr)(ZPT_RAM + ZPT_O_CELLS), (unsigned int)to, 4 * n);
    zpl_window_box_cells((int)c->box, to);
    c->front = (unsigned short)(c->front ? 0 : 1);
}
#endif

#endif
