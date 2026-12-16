/*
 * A text terminal on the layers window layer (include/zeropoint/zp_text.h): 24 x 8 character cells (two copies in the window cell pool: 32 x 12 only fits one) with a foreground and a background colour
 * per cell, a blinking cursor, ANSI-style escape codes and 100 lines of scrollback, in a solid box over an empty layers screen.
 *
 * The text is in ROM (build/text.bin, from demo_text.py) because zpcc cannot take the address of a string literal; the font is baked by
 * scripts/mkfont.py into one copy of the glyphs per colour pair (build/font.bin). Up/down on the pad scroll back through the history.
 * -DSTATIC_TEST prints a fixed screen and then stops touching the terminal (tests/terminal/run.sh checks every pixel of it).
 */
#include <zeropoint/zeropoint.h>
#define ZPL_TEXT 1                /* the layers library with its proportional-text glyph records (opt-in: it is code a game may not have room for) */
#include <zeropoint/zp_layers.h>
#include <zeropoint/zp_text.h>
#include "font.h"
#include "text.h"                /* TEXT_SIZE: the length of the screen script in build/text.bin */

#define FONT_ROM   0x110000UL        /* where the Makefile puts the baked font, the text and the palette in ROM */
#define WIDTHS_ROM 0x120000UL
#define TEXT_ROM   0x130000UL

/* ANSI colour n (0-15) lives at palette index n + 1 for 0-7 and n + 9 for 8-15 (skips index 16, which is see-through by convention) */
int pal_index(int n) { return n < 8 ? n + 1 : n + 9; }

void set_colour(int n, int r, int g, int b)
{
    zpl_palette_set(pal_index(n), (b << 11) | (g << 6) | (r << 1) | 1);
}

void palette_init()
{
    set_colour(0, 1, 1, 3);        /* black (a little blue) */
    set_colour(1, 28, 5, 5);       /* red */
    set_colour(2, 6, 26, 8);       /* green */
    set_colour(3, 27, 24, 6);      /* yellow */
    set_colour(4, 8, 12, 28);      /* blue */
    set_colour(5, 24, 9, 24);      /* magenta */
    set_colour(6, 7, 24, 26);      /* cyan */
    set_colour(7, 26, 26, 26);     /* white */
    set_colour(8, 12, 12, 14);     /* bright black (grey) */
    set_colour(9, 31, 12, 12);
    set_colour(10, 14, 31, 14);
    set_colour(11, 31, 30, 12);
    set_colour(12, 16, 20, 31);
    set_colour(13, 31, 16, 31);
    set_colour(14, 14, 31, 31);
    set_colour(15, 31, 31, 31);    /* bright white */
}

/* the pairs the font was baked with (the Makefile's PAIRS, in the same order): ANSI foreground, background */
void pairs_init()
{
    zpt_pair(0, 7, 0);
    zpt_pair(1, 1, 0);
    zpt_pair(2, 2, 0);
    zpt_pair(3, 3, 0);
    zpt_pair(4, 6, 0);
    zpt_pair(5, 0, 7);      /* black on white: also the cursor */
    zpt_pair(6, 15, 1);
    zpt_pair(7, 0, 2);
    zpt_pair(8, 7, 15);     /* white and yellow on see-through (palette index 0), for sprite text: background 15 is never asked for by an escape code */
    zpt_pair(9, 3, 15);
}

void load_font()
{
    int b;
    for (b = 0; b < ZPT_FONT_BANKS; b = b + 1)
        zpl_tiles_load(b, 0, FONT_ROM + (zpaddr)b * 16384UL, (b == ZPT_FONT_BANKS - 1) ? ZPT_FONT_TILES - 256 * b : 256);
}

#ifndef STATIC_TEST
/* a second label that changes every second: "t = N" (the text stream is rebuilt at present: it appears whole in a frame) */
void show_time(int secs)
{
    unsigned char b[12];
    int k;
    b[0] = 't'; b[1] = ' '; b[2] = '='; b[3] = ' ';
    k = 4;
    if (secs >= 100) { b[k] = (unsigned char)('0' + (secs / 100) % 10); k = k + 1; }
    if (secs >= 10) { b[k] = (unsigned char)('0' + (secs / 10) % 10); k = k + 1; }
    b[k] = (unsigned char)('0' + secs % 10); k = k + 1;
    zpt_label_set(2, 16, 64, 9, b, k);
}

void put_dec(int n)
{
    if (n >= 10) put_dec(n / 10);
    zpt_putc('0' + n % 10);
}

/* some history to scroll back through: numbered lines, which the demo screen then pushes up */
void fill_history()
{
    int i;
    for (i = 1; i <= 40; i = i + 1) {
        zpt_putc('h'); zpt_putc('i'); zpt_putc('s'); zpt_putc('t'); zpt_putc('o'); zpt_putc('r'); zpt_putc('y'); zpt_putc(' ');
        put_dec(i);
        zpt_putc(10);
    }
}

/* up on the pad shows older text, down newer, one line every 6 frames while held */
void scroll_pad(int t)
{
    int dy;
    dy = zp_pad_dy(0);
    if (dy != 0 && t % 6 == 0) zpt_scrollback(-dy);
}
#endif

int main()
{
    int t;

    zpl_init(0x10, 0x0000, LAYERS_PAGES);
    palette_init();
    load_font();

    zpt_setup(24, 8, 100);
    zpt_font(ZPT_FONT_FIRST, ZPT_FONT_GLYPHS, 0, 0);
    zpt_vwf_widths(WIDTHS_ROM);
    pairs_init();
#ifdef STATIC_TEST
    zpt_cursor(0, 5, 0);               /* no cursor: the checker compares the text alone */
#else
    zpt_cursor(1, 5, 20);
#endif
    if (zpt_open(4, 12, 0, 0) < 0) for (;;) { }      /* two copies of 24 x 8 cells fit the 408-cell pool */

#ifndef STATIC_TEST
    fill_history();
#endif
    zpt_print(TEXT_ROM, TEXT_SIZE);
    zpt_present();

    /* proportional text: labels of layers-microcode glyph records (a row of 8 pixels takes 48), wrapped. Glyph slots 0-95 / 96-111 / 112-123 for the three labels */
    zpt_label(0, 96);
    zpt_label(96, 16);
    zpt_label_width(0, 200);
    zpt_label_rom(0, 16, 8, 8, TEXT_ROM + (zpaddr)TEXT_LABEL_ROM_OFFSET, TEXT_LABEL0_SIZE);
    zpt_label_rom(1, 16, 48, 9, TEXT_ROM + (zpaddr)TEXT_LABEL_ROM_OFFSET + (zpaddr)TEXT_LABEL0_SIZE, TEXT_LABEL1_SIZE);
#ifndef STATIC_TEST
    zpt_label(112, 12);
#endif
    zpl_start();

    t = 0;
    for (;;) {
#ifndef STATIC_TEST
        if (t % 120 == 119 && zpt_view() == 0) zpt_print(TEXT_ROM + (zpaddr)TEXT_MORE_ROM_OFFSET, TEXT_MORE_SIZE);   /* a line now and then, but not while you are reading back */
        scroll_pad(t);
        if (t % 60 == 0) show_time(t / 60);
        zpt_tick();
#endif
        zpt_present();
        zpl_frame();
        t = t + 1;
    }
}
