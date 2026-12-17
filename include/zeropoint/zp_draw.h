/*
 * zp_draw.h - the PPU's rev 17 accelerators from the CPU: palette banks, divide, the affine blit, fill, line and triangle.
 *
 * Each engine is a port of words in PPU memory (reached through the bank $B0 window) that a write to its GO word launches; docs/ppu.md of the emulator has the
 * exact semantics ("Palette banks", "Divide", "Draw engines", "Queued launches"). This header is not part of zeropoint.h: a def88186cc image is tight, include it
 * where you use it.
 *
 * LAUNCHING. Every launch function takes a `go` argument:
 *   ZPD_NOW     the launch runs at once, drawing only the rows that are in the PPU's rolling 16-row window right now (use it from a PPU-synchronous
 *               place; everything off the window is silently dropped).
 *   ZPD_QUEUED  the launch goes into the tile-row queue: it is held until its rows are writable, so the CPU can draw a whole frame ahead of the beam.
 *               Rows are local to the frame set by zpd_frame(); a queued draw must fit the window (16 rows in RGBA16, 8 in RGBA32: cut taller things with
 *               zpd_clip). zpd_late() / zpd_overflow() read the sticky status bits.
 *
 * Colours are 32-bit RGBA in the colour words: R in the top byte (0xRRGGBBAA). ZPD_C16 makes a colour a 16-bit BBGR word instead.
 *
 * Needs the PPU running (zp_ppu_start / a microcode that is parked): the engines advance with the PPU's clock.
 *
 * Under zpcc these are plain `static` functions (not `static inline`: a program that inlines every one of them does not fit a bank); under def88186cc they are
 * ordinary functions.
 */
#ifndef ZEROPOINT_ZP_DRAW_H
#define ZEROPOINT_ZP_DRAW_H

#include "zp_types.h"
#include "zp_mmio.h"
#include "zp_ppu.h"

#ifdef ZP_CC_DOS
#define ZPD_FN
#else
#define ZPD_FN static
#endif

/* ---- ports (PPU memory offsets) ---------------------------------------------------------------------------------------------------------------------------- */
#define ZPD_MODE        0x0362   /* the mode word: bit 0 write-ahead, 1 math port, 2 scaled blit, 3 the rev 17 ports */
#define ZPD_FRAMEWORD   0x035E   /* the frame a queued launch belongs to */
#define ZPD_HWFRAME     0x0366   /* the hardware's own frame number */
#define ZPD_STATUS      0x0364   /* the tile queue's sticky bits: 1 late, 2 overflow */
#define ZPD_PENDING     0x0360   /* queued launches and tile cells not yet dispatched */
#define ZPD_PALW        0x0250
#define ZPD_PALR        0x0252
#define ZPD_DIV         0x0254
#define ZPD_AFFINE      0x0270
#define ZPD_FILL        0x02A0
#define ZPD_TRI         0x02C0
#define ZPD_AFF_STATUS  0x029C

#define ZPD_NOW         1
#define ZPD_QUEUED      2

/* flags */
#define ZPD_GRAD_NONE   0     /* fill: solid */
#define ZPD_GRAD_V      1     /* fill: C0 on the top row to C1 on the last */
#define ZPD_GRAD_H      2     /* fill: C0 on the left column to C1 on the last */
#define ZPD_GRAD_DIAG   3     /* fill: C0 at the top left to C1 at the bottom right */
#define ZPD_BLEND_FILL  4     /* fill / line / triangle: blend with what is there (RGBA16 only) */
#define ZPD_C16         8     /* the colour words are 16-bit BBGR in their low word */
#define ZPD_WRITE_ALPHA0 16   /* a colour with alpha 0 is written too (it clears the pixel) */
#define ZPD_LINE        0     /* the line / triangle port: a line */
#define ZPD_TRIANGLE    1     /* ... a filled triangle */
#define ZPD_FMT_4BPP    0x0000   /* affine texture formats (flags bits 9-10), CLAMP bit 8, BLEND bit 11 */
#define ZPD_FMT_8BPP    0x0200
#define ZPD_FMT_RGB16   0x0400
#define ZPD_FMT_RGBA32  0x0600
#define ZPD_CLAMP       0x0100
#define ZPD_BLEND_AFF   0x0800

ZPD_FN void zpd_w(unsigned int off, int v) { zp_ppu_poke16(off, (unsigned int)v); }
ZPD_FN int zpd_r(unsigned int off) { return (int)zp_ppu_peek16(off); }
ZPD_FN void zpd_w32(unsigned int off, zpu32 v) { zp_ppu_poke16(off, (unsigned int)(v & 0xFFFFUL)); zp_ppu_poke16(off + 2, (unsigned int)((v >> 16) & 0xFFFFUL)); }
ZPD_FN zpu32 zpd_r32(unsigned int off) { return (zpu32)zp_ppu_peek16(off) | ((zpu32)zp_ppu_peek16(off + 2) << 16); }

/* ---- setup and status -------------------------------------------------------------------------------------------------------------------------------------- */

/* turns on the rev 17 ports (and the math port with them), keeping the other mode bits, and clears every engine's clip to "nothing clipped" */
ZPD_FN void zpd_enable(ZP_VOID)
{
    zpd_w(ZPD_MODE, zpd_r(ZPD_MODE) | 0x0A);
    zpd_w(0x0296, -32768); zpd_w(0x0298, 32767);   /* affine clip */
    zpd_w(0x02B2, -32768); zpd_w(0x02B4, 32767);   /* fill */
    zpd_w(0x02D2, -32768); zpd_w(0x02D4, 32767);   /* line / triangle */
}

/* only the rows [c0, c1) (relative to the frame) are written by the fill, affine blit, line and triangle launches from now on */
ZPD_FN void zpd_clip(int c0, int c1)
{
    zpd_w(0x0296, c0); zpd_w(0x0298, c1);
    zpd_w(0x02B2, c0); zpd_w(0x02B4, c1);
    zpd_w(0x02D2, c0); zpd_w(0x02D4, c1);
}

/* the frame queued launches belong to: the hardware's own plus `ahead` (0 = the frame the beam is drawing, 1 = the next) */
ZPD_FN void zpd_frame(int ahead) { zpd_w(ZPD_FRAMEWORD, zpd_r(ZPD_HWFRAME) + ahead); }
ZPD_FN int zpd_hwframe(ZP_VOID) { return zpd_r(ZPD_HWFRAME); }
ZPD_FN int zpd_pending(ZP_VOID) { return zpd_r(ZPD_PENDING) & 255; }
ZPD_FN int zpd_late(ZP_VOID) { return zpd_r(ZPD_STATUS) & 1; }
ZPD_FN int zpd_overflow(ZP_VOID) { return (zpd_r(ZPD_STATUS) >> 1) & 1; }
ZPD_FN void zpd_clear_status(ZP_VOID) { zpd_w(ZPD_STATUS, 0); }
ZPD_FN int zpd_busy(ZP_VOID) { return zpd_r(ZPD_AFF_STATUS) & 15; }          /* channels running (bit mask) */
ZPD_FN int zpd_dropped(ZP_VOID) { return (zpd_r(ZPD_AFF_STATUS) >> 7) & 1; }  /* a launch found every channel busy (sticky) */
ZPD_FN void zpd_clear_dropped(ZP_VOID) { zpd_w(ZPD_AFF_STATUS, 0); }
ZPD_FN void zpd_wait(ZP_VOID) { while (zpd_busy() != 0 || zpd_pending() != 0) { } }

/* ---- palette banks ------------------------------------------------------------------------------------------------------------------------------------------ */
ZPD_FN void zpd_palette_write(int bank) { zpd_w(ZPD_PALW, bank); }   /* the bank PALETTE16 / PALETTE256 load into */
ZPD_FN void zpd_palette_read(int bank) { zpd_w(ZPD_PALR, bank); }    /* the bank every launch from now on reads (kept by the launch, not looked at again) */

/* ---- divide and the math port ------------------------------------------------------------------------------------------------------------------------------- */
ZPD_FN zpu32 zpd_udiv(zpu32 n, zpu16 d)   /* unsigned n / d; d = 0 gives 0xFFFFFFFF */
{
    zpd_w32(ZPD_DIV, n); zpd_w(ZPD_DIV + 4, (int)d);
    return zpd_r32(0x025A);
}
ZPD_FN int zpd_urem(ZP_VOID) { return zpd_r(0x025E); }   /* the remainder of the last zpd_udiv */
ZPD_FN long zpd_sdiv(long n, int d)       /* signed n / d (truncated toward zero) */
{
    zpd_w32(ZPD_DIV, (zpu32)n); zpd_w(ZPD_DIV + 4, d);
    return (long)zpd_r32(0x0260);
}
ZPD_FN int zpd_srem(ZP_VOID) { return zpd_r(0x0264); }   /* the remainder of the last zpd_sdiv */
ZPD_FN int zpd_sin(int angle) { zpd_w(0x022A, angle); return zpd_r(0x022C); }   /* Q1.15, angle in 1/65536 turns */
ZPD_FN int zpd_cos(int angle) { zpd_w(0x022A, angle); return zpd_r(0x022E); }
ZPD_FN long zpd_mul(int a, int b) { zpd_w(0x0220, a); zpd_w(0x0222, b); return (long)zpd_r32(0x0224); }   /* the whole signed 32-bit product */
ZPD_FN int zpd_mulhi(int a, int b) { zpd_w(0x0220, a); zpd_w(0x0222, b); return zpd_r(0x0226); }   /* the high 16 bits of the signed product */

/* ---- fill ---------------------------------------------------------------------------------------------------------------------------------------------------- */
ZPD_FN void zpd_fill(int x, int y, int w, int h, zpu32 c0, zpu32 c1, int flags, int go)
{
    zpd_w(ZPD_FILL, x); zpd_w(ZPD_FILL + 2, y); zpd_w(ZPD_FILL + 4, w); zpd_w(ZPD_FILL + 6, h);
    zpd_w32(ZPD_FILL + 8, c0); zpd_w32(ZPD_FILL + 12, c1);
    zpd_w(ZPD_FILL + 16, flags);
    zpd_w(0x02B6, go);
}

/* ---- line and triangle --------------------------------------------------------------------------------------------------------------------------------------- */
ZPD_FN void zpd_lt_points(int x0, int y0, int x1, int y1, int x2, int y2)
{
    zpd_w(ZPD_TRI + 2, x0); zpd_w(ZPD_TRI + 4, y0); zpd_w(ZPD_TRI + 6, x1); zpd_w(ZPD_TRI + 8, y1); zpd_w(ZPD_TRI + 10, x2); zpd_w(ZPD_TRI + 12, y2);
}
ZPD_FN void zpd_line(int x0, int y0, int x1, int y1, zpu32 color, int flags, int go)
{
    zpd_lt_points(x0, y0, x1, y1, 0, 0);
    zpd_w32(ZPD_TRI + 14, color);
    zpd_w(ZPD_TRI, ZPD_LINE | flags);
    zpd_w(0x02D6, go);
}
ZPD_FN void zpd_tri(int x0, int y0, int x1, int y1, int x2, int y2, zpu32 color, int flags, int go)
{
    zpd_lt_points(x0, y0, x1, y1, x2, y2);
    zpd_w32(ZPD_TRI + 14, color);
    zpd_w(ZPD_TRI, ZPD_TRIANGLE | flags);
    zpd_w(0x02D6, go);
}

/* ---- affine blit --------------------------------------------------------------------------------------------------------------------------------------------- */
struct zpd_affine {
    zpu16 src;       /* PPU address of texel (0, 0) */
    zpu16 stride;    /* bytes per texture row */
    long u0;         /* the texture position of the rectangle's top left, 16.16 */
    long v0;
    long dudx;       /* the step per destination pixel across and down, 16.16 */
    long dvdx;
    long dudy;
    long dvdy;
    int x;           /* the destination rectangle */
    int y;
    int w;
    int h;
    int flags;       /* log2 width | log2 height << 4 | ZPD_CLAMP | ZPD_FMT_* | ZPD_BLEND_AFF */
};

ZPD_FN void zpd_affine(struct zpd_affine* a, int go)
{
    zpd_w(ZPD_AFFINE, (int)a->src); zpd_w(ZPD_AFFINE + 2, (int)a->stride);
    zpd_w32(ZPD_AFFINE + 4, (zpu32)a->u0); zpd_w32(ZPD_AFFINE + 8, (zpu32)a->v0);
    zpd_w32(ZPD_AFFINE + 12, (zpu32)a->dudx); zpd_w32(ZPD_AFFINE + 16, (zpu32)a->dvdx);
    zpd_w32(ZPD_AFFINE + 20, (zpu32)a->dudy); zpd_w32(ZPD_AFFINE + 24, (zpu32)a->dvdy);
    zpd_w(ZPD_AFFINE + 28, a->x); zpd_w(ZPD_AFFINE + 30, a->y); zpd_w(ZPD_AFFINE + 32, a->w); zpd_w(ZPD_AFFINE + 34, a->h);
    zpd_w(ZPD_AFFINE + 36, a->flags);
    zpd_w(0x029A, go);
}

/* The steps of an unrotated copy at 1:1 (one texel a pixel), starting at texel (tx, ty). */
ZPD_FN void zpd_affine_copy(struct zpd_affine* a, int tx, int ty)
{
    a->u0 = (long)tx * 65536L; a->v0 = (long)ty * 65536L;
    a->dudx = 65536L; a->dvdx = 0L; a->dudy = 0L; a->dvdy = 65536L;
}

/* A rotation by `angle` (1/65536 turns) and a scale (Q8.8: 256 = 1:1, 128 = twice as big) about a centre: texel (tcx, tcy) lands on destination pixel (dcx, dcy) of the
 * rectangle (counted from its top left). Uses the PPU's sine and cosine. */
ZPD_FN void zpd_affine_xform(struct zpd_affine* a, int angle, int scale, int tcx, int tcy, int dcx, int dcy)
{
    long s, c;
    s = ((long)zpd_sin(angle) * (long)scale) >> 7;    /* Q1.15 x Q8.8 = Q9.23; >> 7 = 16.16 */
    c = ((long)zpd_cos(angle) * (long)scale) >> 7;
    a->dudx = c; a->dvdx = s;
    a->dudy = 0L - s; a->dvdy = c;
    a->u0 = (long)tcx * 65536L - c * (long)dcx + s * (long)dcy;
    a->v0 = (long)tcy * 65536L - s * (long)dcx - c * (long)dcy;
}

#endif /* ZEROPOINT_ZP_DRAW_H */
