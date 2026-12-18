/* Mode 7 on the rev 17 draw engines: a spinning, zooming plane and an F-Zero style perspective floor, drawn through the affine blit, queued a frame ahead
 * (include/zeropoint/zp_draw.h, docs/sdk/mode7.md).
 *
 *   plane   the CPU: 16 launches a frame, each a band of 16 rows, the whole texture turned by one matrix.
 *   floor   row k below the horizon is the ground at distance d = HF / k, and one launch steps along it with that row's own scale. Who makes the launches:
 *             the PPU (the default): ucode/floor/gen_floor.py, a microcode that makes one launch per scanline, 153 a frame, and the CPU only steers (a camera block a frame);
 *             the CPU (-DCPU_FLOOR): the PPU is parked on a one-instruction loop and the CPU launches rows grouped by scale, the most it can keep up with.
 *           The camera's direction (c, s) enters through two math-port products a row, d x cos and d x sin, since the focal length is 128 pixels:
 *               u0 = Cx + d (cos + sin)      dudx = -d sin / 128
 *               v0 = Cy + d (sin - cos)      dvdx =  d cos / 128
 *
 * The arithmetic is done in 16-bit halves on purpose: zpcc's `long` is software (a 32-bit shift costs ~500 CPU cycles, a zpd_w32 ~1100, a port write
 * under 200), and the floor has ~1,000 cycles per scanline to work in. So nothing in the floor's loop touches a long.
 *
 * Pad:  face button 1 = plane / floor,  d-pad = turn (left, right) and go or zoom (up, down).  With no pad input it drives itself.
 *
 * -DSTATIC_TEST pins the scene (-DSCENE=0 plane, 1 floor), the angle and the camera, so tests/mode7/run.sh can check the pixels.
 * The cart keeps counters in PPU memory for that test (STATS below): how many polls of the frame counter it had left over each frame.
 */
#include <zeropoint/zeropoint.h>
#include <zeropoint/zp_draw.h>
#include <zeropoint/zp_pad.h>
#include "assets.h"
#include "floor_layout.h"    /* the floor microcode's memory map, written by gen_floor.py */

#define TEX      FLOOR_TEX   /* the texture in PPU memory (up to 48 KiB from here) */
#define STATS    0x0390      /* the words the test reads (below), next to the microcode's control words */
#define GROUPS   FLOOR_GROUPS
#define HORIZON  90          /* the screen row the ground ends at */
#define FLOOR0   103         /* the first floor row: the ground there is HF / 13 = 236 texels away, the most a Q8.7 distance holds */
#define HF       3072        /* camera height 24 texels x focal length 128 pixels */
#ifdef CPU_FLOOR
#ifndef MAXH
#define MAXH     4           /* the tallest launch: the floor's scale changes by 1/16 over a launch of k/16 rows (k = rows below the horizon), never more than MAXH rows */
#endif
#else
#ifndef MAXH
#define MAXH     1           /* the microcode launches every scanline */
#endif
#endif
#ifndef SCENE
#define SCENE 1
#endif
#ifndef START_ANGLE
#define START_ANGLE 0x1400   /* the camera's start: a binary angle (65536 = a turn), a position in texels and the plane's zoom (Q8.8) */
#endif
#define START_X     64
#define START_Y     64
#define START_XF    0x9A3C   /* ... and the fractions of those, so that the pinned pose has carries and borrows in its arithmetic */
#define START_YF    0xC5E1
#define START_ZOOM  256
#define START_SPEED 0x60     /* texels a frame, Q8.8 */
#ifndef ANGLE_STEP
#define ANGLE_STEP 24        /* how far the camera turns by itself each frame (the test turns it fast) */
#endif

#define FLAGS  (ASSET_TEX_FLOOR_FLAGS | ZPD_FMT_RGB16)
#define STRIDE (ASSET_TEX_FLOOR_W * 2)
#define POKE(off, v) zp_ppu_poke16((off), (v))
#define PEEK(off) zp_ppu_peek16(off)

/* the words of the stats block */
#define ST_FRAMES  0     /* frames the loop has been through */
#define ST_SPARE   2     /* polls of the frame counter left over in the last frame */
#define ST_MIN     4     /* the least spare of any frame since the scene started */
#define ST_IDLE    6     /* polls in a whole frame with nothing to do: 100% */
#define ST_LATE    8     /* the queue's sticky late bit */
#define ST_OVER    10    /* ... and overflow bit */
#define ST_MISSED  12    /* frames that began before the last one's scene was in */
#define ST_DROPPED 14    /* launches that found every blitter channel busy */
#define ST_GROUPS  16    /* launches the floor makes a frame */
#define ST_COS     18    /* the CPU floor's heading of the last frame, Q1.15 (the PPU's is in its camera block): what the test checks the arithmetic with */
#define ST_SIN     20

/* the demo's state lives in Work RAM (zpcc keeps no writable globals) */
struct demo {
    unsigned int cxl;    /* the camera, 16.16 in halves */
    int cxh;
    unsigned int cyl;
    int cyh;
    int angle;
    int zoom;
    int speed;
    int scene;
    int held;
    int min;
    int frames;
    int missed;
    int groups;
    int sel;             /* the camera block the microcode reads */
};

/* zpcc takes a pointer from a variable but not from a literal */
struct demo* demo(void)
{
    unsigned int base;
    base = 0x3000;
    return (struct demo*)base;
}

/* the sky colour of row y as a 16-bit BBGR word */
unsigned int sky(int y)
{
    int r, g, b;
    r = 40 + (y * 3) / 4;
    g = 80 + (y * 2) / 3;
    b = 190 + y / 8;
    return ((unsigned int)(b >> 3) << 11) | ((unsigned int)(g >> 3) << 6) | ((unsigned int)(r >> 3) << 1) | 1U;
}

/* the sky as the microcode reads it: bands of 16 rows down to the floor, each (y, colour at the top, colour at the bottom) */
void make_sky(void)
{
    int y;
    unsigned int at;
    at = FLOOR_SKY;
    for (y = 0; y < FLOOR_SKY_BANDS * 16; y = y + 16) {
        POKE(at, y);
        POKE(at + 2, sky(y));
        POKE(at + 4, sky(y + 15));
        at = at + 6;
    }
}

/* Builds the floor's launches once: a group of h rows starting at y, h = rows below the horizon / 16 (at least 1, at most MAXH), and the ground distance at its middle row,
 * Q8.7 (a signed word: the math port's signed high word is then right as it stands). Records of (y, h, d), ended by y = 0. Returns how many. */
int make_groups(void)
{
    int y, h, n;
    unsigned int at, two_k;
    y = FLOOR0;
    n = 0;
    at = GROUPS;
    while (y < 256) {
        h = (y - HORIZON) / 16;
        if (h < 1) h = 1;
        if (h > MAXH) h = MAXH;
        if (y + h > 256) h = 256 - y;
        two_k = (unsigned int)(2 * (y - HORIZON) + h);
        POKE(at, y);
        POKE(at + 2, h);
        POKE(at + 4, (unsigned int)zpd_udiv(HF * 256UL, two_k));
        at = at + 6;
        y = y + h;
        n = n + 1;
    }
    POKE(at, 0);
    return n;
}

#ifdef CPU_FLOOR
/* ---- the floor launched by the CPU ------------------------------------------------------------------------------------------------------------------------------- */

/* the fill's words that stay the same for every band of sky */
void sky_setup(void)
{
    POKE(ZPD_FILL, 0);
    POKE(ZPD_FILL + 4, 256);
    POKE(ZPD_FILL + 6, 16);
    POKE(ZPD_FILL + 10, 0);
    POKE(ZPD_FILL + 14, 0);
    POKE(ZPD_FILL + 16, ZPD_GRAD_V | ZPD_C16);
}

void sky_bands(void)
{
    int y;
    sky_setup();
    for (y = 0; y < FLOOR_SKY_BANDS * 16; y = y + 16) {
        POKE(ZPD_FILL + 2, y);
        POKE(ZPD_FILL + 8, sky(y));
        POKE(ZPD_FILL + 12, sky(y + 15));
        POKE(0x02B6, ZPD_QUEUED);
    }
}

/* the affine words that stay the same for every launch of the floor */
void floor_setup(void)
{
    POKE(ZPD_AFFINE, TEX);
    POKE(ZPD_AFFINE + 2, STRIDE);
    POKE(ZPD_AFFINE + 20, 0);   /* DUDY, DVDY: a launch of several rows repeats its first (the scale is chosen for its middle) */
    POKE(ZPD_AFFINE + 22, 0);
    POKE(ZPD_AFFINE + 24, 0);
    POKE(ZPD_AFFINE + 26, 0);
    POKE(ZPD_AFFINE + 28, 0);
    POKE(ZPD_AFFINE + 32, 256);
    POKE(ZPD_AFFINE + 36, FLAGS);
}

/* a 16.16 value from a 32-bit product's halves, shifted right by 6 (the Q9.22 product of a Q8.7 and a Q1.15) or by 13 (that over 128) */
unsigned int lo6(unsigned int lo, int hi) { return (lo >> 6) | ((unsigned int)hi << 10); }
unsigned int lo13(unsigned int lo, int hi) { return (lo >> 13) | ((unsigned int)hi << 3); }

/* The words of one launch of the floor, from the products d x cos (pc) and d x sin (ps), each a 32-bit Q9.22 value in halves. Two functions, so that no frame
 * outgrows what zpcc allows. */
void floor_start(struct demo* m, unsigned int pcl, int pch, unsigned int psl, int psh)
{
    unsigned int vcl, vsl, lo, t;
    int vch, vsh, hi;
    vcl = lo6(pcl, pch); vch = pch >> 6;
    vsl = lo6(psl, psh); vsh = psh >> 6;
    /* u0 = cx + vc + vs */
    lo = m->cxl + vcl;
    hi = m->cxh + vch + (lo < vcl);
    t = lo + vsl;
    hi = hi + vsh + (t < lo);
    POKE(ZPD_AFFINE + 4, t);
    POKE(ZPD_AFFINE + 6, hi);
    /* v0 = cy + vs - vc */
    lo = m->cyl + vsl;
    hi = m->cyh + vsh + (lo < vsl);
    t = lo - vcl;
    hi = hi - vch - (vcl > lo);
    POKE(ZPD_AFFINE + 8, t);
    POKE(ZPD_AFFINE + 10, hi);
}

void floor_steps(unsigned int pcl, int pch, unsigned int psl, int psh)
{
    unsigned int lo;
    int hi;
    /* dudx = -(ps >> 13), dvdx = pc >> 13 */
    lo = lo13(psl, psh);
    hi = psh >> 13;
    POKE(ZPD_AFFINE + 12, 0U - lo);
    POKE(ZPD_AFFINE + 14, (lo == 0) ? 0 - hi : ~hi);
    POKE(ZPD_AFFINE + 16, lo13(pcl, pch));
    POKE(ZPD_AFFINE + 18, pch >> 13);
}

/* One launch of the floor: rows y .. y + h - 1, seen from the camera facing the angle whose cosine and sine (Q1.15) are c and s, with distance d (Q8.7). */
void floor_group(int y, int h, unsigned int d, struct demo* m, int c, int s, int lasth)
{
    unsigned int pcl, psl;
    int pch, psh;
    POKE(0x0220, d);
    POKE(0x0222, c);
    pcl = PEEK(0x0224);
    pch = (int)PEEK(0x0226);
    POKE(0x0222, s);
    psl = PEEK(0x0224);
    psh = (int)PEEK(0x0226);
    floor_start(m, pcl, pch, psl, psh);
    floor_steps(pcl, pch, psl, psh);
    POKE(ZPD_AFFINE + 30, y);
    if (h != lasth) POKE(ZPD_AFFINE + 34, h);
    POKE(0x029A, ZPD_QUEUED);
}

void floor_scene(struct demo* m)
{
    unsigned int at, d, y;
    int c, s, lasth, n, h;
    c = zpd_cos(m->angle);
    s = zpd_sin(m->angle);
    POKE(STATS + ST_COS, c);
    POKE(STATS + ST_SIN, s);
    sky_bands();
    floor_setup();
    lasth = 0;
    n = 0;
    for (at = GROUPS; ; at = at + 6) {
        y = PEEK(at);
        if (y == 0) break;
        h = (int)PEEK(at + 2);
        d = PEEK(at + 4);
        if ((n & 7) == 0) { while (zpd_pending() > 100) { } }
        floor_group((int)y, h, d, m, c, s, lasth);
        lasth = h;
        n = n + 1;
    }
}
#else
/* ---- the floor launched by the PPU ------------------------------------------------------------------------------------------------------------------------------- */

/* the camera block the microcode reads: C S -S CXL CXH CYL CYH. It reads the one SELECT names, so the CPU fills the other and flips. */
void put_camera(struct demo* m)
{
    unsigned int base;
    int s;
    m->sel = 1 - m->sel;
    base = m->sel ? FLOOR_CAM1 : FLOOR_CAM0;
    s = zpd_sin(m->angle);
    POKE(base, zpd_cos(m->angle));
    POKE(base + 2, s);
    POKE(base + 4, 0 - s);
    POKE(base + 6, m->cxl);
    POKE(base + 8, m->cxh);
    POKE(base + 10, m->cyl);
    POKE(base + 12, m->cyh);
    POKE(FLOOR_SELECT, m->sel);
}

/* the microcode goes in first (the load resets the PPU and starts it: it waits for RUN), then its tables and the texture, then RUN */
void floor_ppu_start(struct demo* m)
{
    zp_boot_ppu_load(0x10, 0x0000, FLOOR_PAGES);
    zpd_enable();
    zp_dma_load(ASSET_TEX_FLOOR, ZP_PPU(TEX), ASSET_TEX_FLOOR_BYTES, 0);
    m->groups = make_groups();
    make_sky();
    POKE(FLOOR_TEXSRC, TEX);
    POKE(FLOOR_STRIDE, STRIDE);
    POKE(FLOOR_FLAGS, FLAGS);
    m->sel = 1;
}
#endif

/* ---- the plane: always the CPU ----------------------------------------------------------------------------------------------------------------------------------- */

/* The whole plane in 16 bands of 16 rows. The matrix is worked out once, for the band at the top; each band after it starts 16 rows further down the
 * destination, which is 16 x (DUDY, DVDY) further along the texture. (Submitted top to bottom: the queue runs in order, and a band that waits behind one lower
 * down would arrive after its own rows had left the window.) */
void plane_scene(int angle, int zoom)
{
    int band;
    long du, dv;
    struct zpd_affine a;
    a.src = TEX; a.stride = STRIDE;
    a.x = 0; a.y = 0; a.w = 256; a.h = 16;
    a.flags = FLAGS;
    zpd_affine_xform(&a, angle, zoom, ASSET_TEX_FLOOR_W / 2, ASSET_TEX_FLOOR_H / 2, 128, 128);
    du = a.dudy << 4;
    dv = a.dvdy << 4;
    for (band = 0; band < 16; band = band + 1) {
        if ((band & 7) == 0) { while (zpd_pending() > 100) { } }
        zpd_affine(&a, ZPD_QUEUED);
        a.y = a.y + 16;
        a.u0 = a.u0 + du;
        a.v0 = a.v0 + dv;
    }
}

/* the camera moves forward by speed (Q8.8 texels a frame) along the heading: pos += (c * speed) >> 7 */
void advance(unsigned int* lo, int* hi, int c, int speed)
{
    unsigned int pl, vl, t;
    int ph;
    POKE(0x0220, c);
    POKE(0x0222, speed);
    pl = PEEK(0x0224);
    ph = (int)PEEK(0x0226);
    vl = (pl >> 7) | ((unsigned int)ph << 9);
    t = *lo + vl;
    *hi = *hi + (ph >> 7) + (t < vl);
    *lo = t;
}

void drive(void)
{
    struct demo* d;
    int dx, dy;
    d = demo();
    if ((zp_pad_btn(0) & ZP_BTN_1) != 0) {
        if (d->held == 0) d->scene = 1 - d->scene;
        d->held = 1;
    } else d->held = 0;
    dx = zp_pad_dx(0);
    dy = zp_pad_dy(0);
    d->angle = d->angle + dx * 256 + ANGLE_STEP;
    if (d->scene == 1) {
        d->speed = d->speed - dy * 4;
        advance(&d->cxl, &d->cxh, zpd_cos(d->angle), d->speed);
        advance(&d->cyl, &d->cyh, zpd_sin(d->angle), d->speed);
    } else {
        d->zoom = d->zoom - dy * 4;
        if (d->zoom < 96) d->zoom = 96;
        if (d->zoom > 1024) d->zoom = 1024;
    }
}

/* the CPU's part of a frame: the plane, or (with the PPU making the floor) the camera and which of them the microcode is to draw */
void draw(void)
{
    struct demo* d;
    d = demo();
#ifdef CPU_FLOOR
    zpd_frame(1);
    if (d->scene == 1) floor_scene(d);
    else plane_scene(d->angle, d->zoom);
#else
    POKE(FLOOR_MODE, d->scene);
    if (d->scene == 1) {
#ifndef STATIC_TEST
        put_camera(d);
#endif
    } else {
        zpd_frame(1);
        plane_scene(d->angle, d->zoom);
    }
#endif
}

/* waits for the next frame and counts what was left over, into the stats block the test reads */
void finish_frame(int last)
{
    struct demo* d;
    int spare, now;
    d = demo();
    spare = 0;
    while (zpd_hwframe() == last) spare = spare + 1;
    now = zpd_hwframe();
    if (now != last + 1) d->missed = d->missed + 1;
    d->frames = d->frames + 1;
    if (spare < d->min && d->frames > 2) d->min = spare;
    POKE(STATS + ST_FRAMES, d->frames);
    POKE(STATS + ST_SPARE, spare);
    POKE(STATS + ST_MIN, d->min);
    POKE(STATS + ST_LATE, zpd_late());
    POKE(STATS + ST_OVER, zpd_overflow());
    POKE(STATS + ST_MISSED, d->missed);
    POKE(STATS + ST_DROPPED, zpd_dropped());
}

/* a whole frame of nothing, to know what 100% spare is */
int calibrate(void)
{
    int last, idle;
    last = zpd_hwframe();
    while (zpd_hwframe() == last) { }
    last = zpd_hwframe();
    idle = 0;
    while (zpd_hwframe() == last) idle = idle + 1;
    POKE(STATS + ST_IDLE, idle);
    return zpd_hwframe();
}

int main()
{
    struct demo* d;
    int i, last;
    d = demo();
#ifdef CPU_FLOOR
    zp_poke8(ZP_PPU(0), 0xF7);        /* the PPU runs a one-instruction loop (JMR to R62 = 0) and nothing else */
    zp_poke8(ZP_PPU(1), 0x00);
    zp_ppu_start();
    zp_dma_load(ASSET_TEX_FLOOR, ZP_PPU(TEX), ASSET_TEX_FLOOR_BYTES, 0);
    zpd_enable();
    d->groups = make_groups();
#else
    floor_ppu_start(d);
#endif
    for (i = 0; i < 16; i = i + 1) POKE(STATS + 2 * i, 0);
    POKE(STATS + ST_GROUPS, d->groups);
    last = calibrate();
    zpd_clear_status();
    zpd_clear_dropped();
    d->scene = SCENE;
    d->angle = START_ANGLE; d->zoom = START_ZOOM; d->speed = START_SPEED;
    d->cxl = START_XF; d->cxh = START_X; d->cyl = START_YF; d->cyh = START_Y;
    d->min = 32767; d->frames = 0; d->missed = 0; d->held = 0;
#ifndef CPU_FLOOR
    d->sel = 1;
    put_camera(d);                    /* the start camera, now that it is set */
    POKE(FLOOR_RUN, 1);
#endif
    for (;;) {
#ifndef STATIC_TEST
        drive();
#endif
        draw();
        finish_frame(last);
        last = zpd_hwframe();
    }
    return 0;
}
