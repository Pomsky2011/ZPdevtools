/* The text terminal (include/zeropoint/zp_text.h) on the host and under both compilers: the same pseudo-random byte streams (printable text, control
 * characters, escape sequences with random parameters) are fed to the terminal, and every cell it would draw (the tile id and attribute words of the
 * cell image), the cursor and the scrollback state are recorded, scene after scene, with a scrolled-back view and a hidden cursor phase mixed in.
 * Run by tests/cc/run.sh: the host's answer is the reference, so the console must agree word for word (colour pair choice, wrapping, scrolling,
 * erasing, clamping of cursor moves, ring wrap-around of the history). */
#include "tcc.h"

#ifdef HOST
#define ZPT_HOST 1
unsigned char zpt_host_mem[0x3800];
#include "../../include/zeropoint/zp_text.h"
#else
#define ZPT_NO_HW 1             /* the logic only: no layers library in the image (the def88186cc image must stay clear of the state, which is kept above it) */
#define ZPT_RAM 0x6800
#include <zeropoint/zp_text.h>
#endif

#define NSCENES 5

/* a 16-bit LCG stepped in place (the same arithmetic on the host and the console: every step is masked to 16 bits) */
int nextr(U16* s)
{
    *s = (U16)((*s * 25173 + 13849) & 0xFFFF);
    return (int)(*s >> 4);
}

int stream_end(U16* s)                                    /* the final byte of an escape sequence */
{
    int k;
    k = nextr(s) % 12;
    if (k == 0) return 'A';
    if (k == 1) return 'B';
    if (k == 2) return 'C';
    if (k == 3) return 'D';
    if (k == 4) return 'G';
    if (k == 5) return 'H';
    if (k == 6) return 'f';
    if (k == 7) return 'J';
    if (k == 8) return 'K';
    if (k == 9) return 'm';
    if (k == 10) return 's';
    return 'u';
}

/* the next byte of a scene's stream: mostly text, some control characters and a good share of ESC [ n ; n X sequences */
int stream(U16* s)
{
    int k;
    k = nextr(s) % 40;
    if (k < 22) return 32 + nextr(s) % 95;
    if (k < 25) return 10;
    if (k == 25) return 13;
    if (k == 26) return 8;
    if (k == 27) return 9;
    if (k < 31) return 27;
    if (k < 34) return '[';
    if (k < 37) return '0' + nextr(s) % 10;
    if (k == 37) return ';';
    return stream_end(s);
}

/* proportional text: random glyph widths (1..9, as mkfont makes them), then random strings: the width of the whole string and where each character starts
 * (the sums that place a label's sprites), and a character outside the font takes glyph 0's width */
void vwf()
{
    int scene, i, len, x;
    U16 seed;
    unsigned char str[24];
    zpt_setup(8, 3, 3);
    zpt_font(32, 96, 0, 0);
    seed = 4242;
    for (i = 0; i < 96; i = i + 1) zpt_vwf_set_width(i, 1 + nextr(&seed) % 9);
    for (scene = 0; scene < 6; scene = scene + 1) {
        len = 1 + nextr(&seed) % 20;
        for (i = 0; i < len; i = i + 1) str[i] = (unsigned char)(nextr(&seed) % 110 + 20);    /* some below 32 and above 126: not in the font */
        rec(zpt_vwf_measure(str, len));
        x = 0;
        for (i = 0; i < len; i = i + 1) { rec(x); x = x + zpt_vwf_adv((int)str[i]); }
    }
}

int main()
{
    int scene, i, k, n, w, h;
    U16 seed;
    unsigned char* cells;
    struct zpt_ctx* c;

    for (scene = 0; scene < NSCENES; scene = scene + 1) {
        seed = 11 + scene * 4001;
        w = 6 + scene * 3;
        h = 3 + scene;
        zpt_setup(w, h, h + 5 + scene);
        zpt_font(32, 96, 40, 1);
        zpt_pair(0, 7, 0); zpt_pair(1, 1, 0); zpt_pair(2, 2, 0); zpt_pair(3, 0, 7); zpt_pair(4, 4, 4); zpt_pair(5, 15, 0);
        zpt_overlay(scene & 1);
        zpt_cursor(1, 3, 0);
        for (i = 0; i < 400; i = i + 1) {
            zpt_putc(stream(&seed));
            if (i % 97 == 96) zpt_scrollback(1 + i % 3);
            if (i % 131 == 130) zpt_scrollback(-4);
            if (i % 71 == 70) { zpt_cursor(1, 3, 1); zpt_tick(); }
        }
        c = zpt_ctxp();
        rec((int)c->cx); rec((int)c->cy); rec((int)c->top); rec((int)c->used); rec((int)c->view); rec((int)c->pair); rec((int)c->wrapnext);
        cells = zpt_cells();
        n = w * h * 4;
        for (k = 0; k < n; k = k + 2) rec((int)(cells[k] | (cells[k + 1] << 8)));
        zpt_scrollback(-100);                       /* back to the bottom */
        cells = zpt_cells();
        for (k = 0; k < n; k = k + 2) rec((int)(cells[k] | (cells[k + 1] << 8)));
    }

    vwf();
    return 0;
}
