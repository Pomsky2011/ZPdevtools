/* The C layers library's raster layers against the host reference (docs/ppu/layers.md "Raster layers").
 *
 * Four scenes: the layer modes (BG0, BG1) are plain/plain, X/X, Y/Y and X/Y. For each, both sides record what the mode leaves the frame
 * block: the sprite stream's room (ZPL_STREAM_CAP), the pieces a frame may hold, where each table sits (ZPL_TAB_ADDR), and then the console
 * side (the library: zpl_layer_raster, zpl_raster_set, zpl_build_block) must make byte for byte the stream the reference builder does
 * (zpl_build_lists + zpl_pack_stream, within that room) for the same sprites, and keep the table words (masked to 0..511) it was given.
 * Each scene records: the room, the piece cap, the two table addresses in block 0, pieces dropped, the stream length, the four scroll words,
 * every word of the stream, and the first, middle and last word of each table (a per-column Y table is two parts: the tile row and the fine row). */
#include "tcc.h"

#ifdef HOST
#include "../../ucode/layers/zp_layers_sprites.h"
#else
#define ZPL_RAM 0x6000          /* the test image sits low in Work RAM, the recorder at $8000: keep the library's state clear of both */
#include <zeropoint/zp_layers.h>
#endif

#define NSCENES 4

int m0_of(int scene) { return scene == 1 ? 1 : (scene == 2 ? 2 : (scene == 3 ? 1 : 0)); }
int m1_of(int scene) { return scene == 1 ? 1 : (scene == 2 ? 2 : (scene == 3 ? 2 : 0)); }

int rnd(int scene, int i, int k)
{
    U16 s;
    int j;
    s = 1 + scene * 7919 + i * 131;
    for (j = 0; j <= k; j = j + 1) s = (s * 25173 + 13849) & 0xFFFF;
    return (int)(s >> 4);
}

int spr_x(int scene, int i) { return rnd(scene, i, 0) % 300 - 30; }
int spr_y(int scene, int i) { return rnd(scene, i, 1) % 290 - 30; }
int spr_w(int scene, int i) { return 1 + rnd(scene, i, 2) % 4; }
int spr_h(int scene, int i) { return 1 + rnd(scene, i, 3) % 3; }
int spr_c(int scene, int i) { return rnd(scene, i, 4) % 100; }
int spr_f(int scene, int i) { return rnd(scene, i, 5) & 3; }
/* the word given to table entry k of layer l: anything, masked to 0..511 by the library */
int tab_v(int scene, int l, int k) { return (k * 37 + (k << 3) + l * 211 + scene * 101) * 3 + 7; }   /* closed form: rnd() walks k steps, a 256-word table would be quadratic */

int tab_len(int mode) { return mode == 1 ? 256 : 33; }

#ifdef HOST
/* the table words of one layer as the PPU wants them: X as given; Y split into the tile row (words 0..32) and the fine row (33..65). Records the first, middle and last of each part. */
void rec_table_host(int scene, int l, int mode)
{
    int len, v;
    len = tab_len(mode);
    if (mode == 2) {
        rec((tab_v(scene, l, 0) & 511) >> 3); rec((tab_v(scene, l, len / 2) & 511) >> 3); rec((tab_v(scene, l, len - 1) & 511) >> 3);
        rec(tab_v(scene, l, 0) & 7); rec(tab_v(scene, l, len / 2) & 7); rec(tab_v(scene, l, len - 1) & 7);
    } else {
        v = 0;
        rec(tab_v(scene, l, 0) & 511); rec(tab_v(scene, l, len / 2) & 511); rec(tab_v(scene, l, len - 1) & 511);
    }
}

/* what the reference says one scene should record */
void scene_host(int scene, int m0, int m1, int n)
{
    static unsigned char lists[ZPL_BANDS][ZPL_LIST_STRIDE];
    static unsigned char block[4096];
    ZPL_Sprite spr[64];
    int sc[4];
    int i, k, dropped, bytes, len;
    for (i = 0; i < n; i = i + 1) {
        spr[i].x = (short)spr_x(scene, i); spr[i].y = (short)spr_y(scene, i);
        spr[i].w = (unsigned short)spr_w(scene, i); spr[i].h = (unsigned short)spr_h(scene, i);
        spr[i].cells = (unsigned short)(ZPL_SPRCELLS + 4 * spr_c(scene, i)); spr[i].flags = (unsigned short)spr_f(scene, i);
    }
    sc[0] = scene * 11; sc[1] = scene * 5 + 1; sc[2] = 400 + scene; sc[3] = 3 * scene;
    dropped = (int)zpl_build_lists(spr, (unsigned)n, lists);
    bytes = (int)zpl_pack_stream(lists, block + ZPL_STREAM_OFF, (unsigned)ZPL_STREAM_CAP(m0, m1));
    for (k = 0; k < 4; k = k + 1) { block[2 * k] = (unsigned char)(sc[k] & 255); block[2 * k + 1] = (unsigned char)((sc[k] >> 8) & 255); }
    rec(ZPL_STREAM_CAP(m0, m1)); rec((ZPL_STREAM_CAP(m0, m1) - ZPL_BANDS * 6) / 14);
    rec(ZPL_TAB_ADDR(0, m0, m1, 0)); rec(ZPL_TAB_ADDR(0, m0, m1, 1));
    rec(dropped); rec(bytes);
    for (k = 0; k < 4 + bytes / 2; k = k + 1) rec((S16)(block[2 * k] | (block[2 * k + 1] << 8)));
    rec_table_host(scene, 0, m0);
    rec_table_host(scene, 1, m1);
}
#else
/* the library fills the table of one layer with the scene's words */
void fill_table(int scene, int l, int mode)
{
    int k, len;
    len = tab_len(mode);
    for (k = 0; k < len; k = k + 1) zpl_raster_set(l, k, tab_v(scene, l, k));
}

void rec_table(int l, int mode)
{
    unsigned short* t;
    int len;
    len = tab_len(mode);
    t = zpl_raster_table(l);
    rec((S16)t[0]); rec((S16)t[len / 2]); rec((S16)t[len - 1]);
    if (mode == 2) { rec((S16)t[ZPL_TABY_COLS]); rec((S16)t[ZPL_TABY_COLS + len / 2]); rec((S16)t[ZPL_TABY_COLS + len - 1]); }
}

/* what the library records for one scene */
void scene_console(int scene, int m0, int m1, int n)
{
    unsigned short* w;
    struct zpl_ctx* c;
    int i, k, dropped, bytes;
    zpl_zero(ZPL_MEM(0), ZPL_RAM_SIZE);
    zpl_layer_raster(0, m0);
    zpl_layer_raster(1, m1);
    for (i = 0; i < n; i = i + 1)
        zpl_sprite_set(i, spr_x(scene, i), spr_y(scene, i), spr_w(scene, i), spr_h(scene, i), spr_c(scene, i), spr_f(scene, i));
    zpl_scroll(0, scene * 11, scene * 5 + 1);
    zpl_scroll(1, 400 + scene, 3 * scene);
    fill_table(scene, 0, m0);
    fill_table(scene, 1, m1);
    dropped = zpl_build_block();
    c = zpl_ctxp();
    bytes = (int)c->stream_bytes;
    w = (unsigned short*)ZPL_MEM(ZPL_O_BUF);
    rec(ZPL_STREAM_CAP(m0, m1)); rec(zpl_max_pieces());
    rec(ZPL_TAB_ADDR(0, m0, m1, 0)); rec(ZPL_TAB_ADDR(0, m0, m1, 1));
    rec(dropped); rec(bytes);
    for (k = 0; k < 4 + bytes / 2; k = k + 1) rec((S16)w[k]);
    rec_table(0, m0);
    rec_table(1, m1);
}
#endif

int main()
{
    int scene;
    for (scene = 0; scene < NSCENES; scene = scene + 1) {
#ifdef HOST
        scene_host(scene, m0_of(scene), m1_of(scene), 36);
#else
        scene_console(scene, m0_of(scene), m1_of(scene), 36);
#endif
    }
    return 0;
}
