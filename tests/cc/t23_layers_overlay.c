/* EXPECT: 2 6 127 63 88 88 127 1 0 0 */
/* The overlay layer's scroll in the C layers library: zpl_scroll(2, x, y) wraps at the overlay map's 128 x 64 pixels (any value, negative too) and leaves the
 * other two layers' scroll words alone, and the state block (with the overlay's five new words) still fits before the sprite table at ZPL_O_SPR.
 * Records: the overlay's x and y after zpl_scroll(2, 130, 70), after zpl_scroll(2, -1, -1), BG0's x and y after zpl_scroll(0, 600, 600),
 * the overlay's x again (untouched by that), whether the state struct fits (1), and that zpl_pause() / zpl_resume() before zpl_start() do nothing (paused stays 0, twice). */
#include "tcc.h"
#define ZPL_RAM 0xA400          /* above the image and the recorder ($8000-) */
#include <zeropoint/zp_layers.h>

int main()
{
    struct zpl_ctx* c;

    zpl_zero(ZPL_MEM(0), ZPL_RAM_SIZE);
    c = zpl_ctxp();
    zpl_scroll(2, 130, 70);
    rec(c->ov_x); rec(c->ov_y);                    /* 2 6 */
    zpl_scroll(2, -1, -1);
    rec(c->ov_x); rec(c->ov_y);                    /* 127 63 */
    zpl_scroll(0, 600, 600);
    rec(c->scroll[0]); rec(c->scroll[1]);          /* 88 88 */
    rec(c->ov_x);                                  /* 127 */
    rec(sizeof(struct zpl_ctx) <= ZPL_O_SPR);      /* 1 */
    zpl_pause();
    rec(c->paused);                                /* 0: not started, nothing to pause */
    zpl_resume();
    rec(c->paused);                                /* 0 */
    return 0;
}
