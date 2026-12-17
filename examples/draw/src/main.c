/* A scene drawn by the CPU through the PPU's rev 17 engines (include/zeropoint/zp_draw.h): a sky gradient of fills, a triangle, a line and an affine blit, all QUEUED a frame
 * ahead and in row order (the queue runs in program order, so a scene is submitted band by band, top to bottom). Nothing else draws: no layers microcode, the PPU is parked
 * on a one-instruction loop and the engines do the work.
 *
 *   -DSTATIC_TEST  the affine blit is unrotated, so tests/draw/run.sh can compare every pixel against its reference (check_draw.py);
 *   otherwise      the 8 x 8 texture turns.
 */
#include <zeropoint/zeropoint.h>
#include <zeropoint/zp_draw.h>

#define TEX 0x4000

/* the sky colour of row y: 0xRRGGBBAA */
zpu32 sky(int y)
{
    int r, g, b;
    r = 10 + (y * 3) / 4;
    g = 20 + y / 2;
    b = 200 - y / 2;
    return ((zpu32)r << 24) | ((zpu32)g << 16) | ((zpu32)b << 8) | 0xFFUL;
}

void scene(int angle)
{
    int band, y;
    struct zpd_affine a;
    for (band = 0; band < 32; band = band + 1) {
        y = band * 8;
        zpd_fill(0, y, 256, 8, sky(y), sky(y + 7), ZPD_GRAD_V, ZPD_QUEUED);
        if (band == 15) {
            zpd_tri(40, 120, 52, 120, 40, 127, 0xFF0000FFUL, 0, ZPD_QUEUED);
            zpd_line(100, 121, 130, 126, 0xFFFF00FFUL, 0, ZPD_QUEUED);
        }
        if (band == 16) {
            a.src = TEX; a.stride = 8;
            a.x = 180; a.y = 128; a.w = 8; a.h = 8;
            a.flags = 3 | (3 << 4) | ZPD_FMT_8BPP | ZPD_CLAMP;
            if (angle == 0) zpd_affine_copy(&a, 0, 0);
            else zpd_affine_xform(&a, angle, 256, 4, 4, 4, 4);
            zpd_affine(&a, ZPD_QUEUED);
        }
    }
}

int main()
{
    int i, last, angle;
    /* the PPU runs a one-instruction loop (JMR to R62 = 0) and nothing else */
    zp_poke8(ZP_PPU(0), 0xF7);
    zp_poke8(ZP_PPU(1), 0x00);
    zp_ppu_start();
    for (i = 0; i < 64; i = i + 1) zp_poke8(ZP_PPU(TEX + i), (zpu8)(32 + i));
    zpd_enable();
    last = zpd_hwframe();
    angle = 0;
    for (;;) {
        while (zpd_hwframe() == last) { }
        last = zpd_hwframe();
        zpd_frame(1);
        scene(angle);
#ifndef STATIC_TEST
        angle = angle + 1024;
#endif
    }
    return 0;
}
