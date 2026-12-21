#!/usr/bin/env python3
"""Two scrolling background layers + sprites as PPU microcode, v2: runs on the PPU's tile-row queue
(ZeroPoint docs/ppu.md "Tile-row queue"; design in docs/ppu/layers.md).

v1 (gen_layers_v1.py) issued every tile itself (33 cycles per cell, issue-bound, and a late band flickered). v2 launches whole
map rows at the queue's port and lets the hardware hold each one until its rows are writable, so the PPU only does ~40 cycles
of work per row command and runs ahead of the beam by however much the 128-cell queue holds.

  gen_layers.py [-o out.bin] [--asm out.asm]

v2 also has one standstill "window" layer above everything (docs/ppu/layers.md "Window layer"): per band one ink span (tile-aligned cells,
opaque = culls the BG under it, or overlay = transparent over what is below) and one glass span (a blended fill).
"""
import argparse
import os
import subprocess
import sys
import types

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "common"))
import ppu_sprites                                                  # the queue launch, the sprite stream walker and the tile mailbox (shared with the Mode 7 prototype)
from ppu_sprites import TILE_MODE_FLAGS, F_CLIP, F_WRAP, F_TRANSPARENT, MAXP, RECORD_BYTES, EXT_FLAG, LIST_RECORD_WORDS, QUEUE_CELLS, TEXT_FLAG, TEXT_MAX, TEXT_REC_BYTES
PPUASM = os.path.join(HERE, "..", "..", "executables", "ppuasm")

# ---- PPU memory layout (mirrored in zp_layers_layout.h). Write-ahead mode makes $C000-$FFFF open bus. -------------
PAL = 0x1E00            # 256 x BBGR16 (512 B), read once, by PALETTE256 at RUN: the CPU may use it for something else from the first frame on (the overlay's map, the palette-bank staging)
CTRL = 0x0370           # control block, words (CTRL_WORDS): $0370 up, in the gap after the live ports ($00E0 / $00F0-$00FF / $0200-$0207 / $0300-$036F; $0000 holds a stub)
STACK = CTRL + 2 * 19   # grows UP, 16 B: the calls nest 4 deep at most (2 B each). 19 = len(CTRL_WORDS), below
CODE_BASE = STACK + 16  # the program starts here, right after the stack (it used to start at $0400, leaving the rest of the page empty)
SPRCELLS = 0x1A00       # sprite tile cells (4 B each) the CPU fills: room for 256 (1 KiB), $1A00-$1DFF
WIN0 = 0x1000           # window tables (header + WIN_BANDS records), double-buffered like the frame blocks: the CPU fills the idle one and flips WINBASE
WIN1 = 0x1190
GLFILL = 0x1320         # the glass fill: one row of 32 identical cells the CPU fills (128 B)
WINCELLS = 0x13A0       # free pool for the cells of window boxes, up to WINCELLS_END (nothing reads it but the boxes' own SRC pointers)
WINCELLS_END = 0x19C0
PALTAB = 0x19C0         # 32 words, one palette bank number per band: the table PALBASE usually points at (any other PPU address works, e.g. to flip between two)
WIN_HDR_BYTES = 4       # table header: word GLMODE (1 average, 2 subtract, 3 add), word reserved (alpha, see docs)
WIN_REC_BYTES = 12      # per band: INKCNT INKCOL INKSRC INKFLG GLCNT GLCOL (words)
WIN_TABLE_BYTES = WIN_HDR_BYTES + 32 * WIN_REC_BYTES
LISTS = 0x2000          # sprite pieces, 32 bands x LIST_STRIDE B, two buffers: the CPU fills the idle one and flips LISTBASE
LISTS2 = 0x3000
MAP = (0x4000, 0x8000)  # 64x64 cells x 4 B = 16 KiB each
BANDS = 32
BAND_BUDGET = 150000      # blitter channel-cycles of sprite work the list builder admits per band (zp_layers_sprites.h). A band is 8 lines x 4343 cycles x 8 channels = ~278k, the layers
                        # use ~20k of it under the worst fine scroll, and ZPL_MAXP pieces of the widest sprites ask for at most ~127k: so the piece cap is what binds, see docs/ppu/layers.md
LIST_STRIDE = 256       # the builder's dense form: per band a header word, then MAXP records of 7 words in port order (2 + 15 x 14 = 212 B), then the two EXT counts
                        # (RECORD_BYTES, EXT_FLAG: what the PPU reads is the packed stream: per band a header word (bits 0-3: the pieces above BG1; EXT_FLAG: this band also has pieces
                        # behind BG0 and between the layers), then the records; an EXT band reads [count][behind records][count][between records] after the header,
                        # the above records last. Bands back to back.)
EXT_OFF = 2 + MAXP * RECORD_BYTES   # in the builder's dense form: the two extra count words (behind, between) of a band, after its record room

CTRL_WORDS = ["NCOLS", "SPREN", "FRAMES", "L1FLAGS", "TILEREQ", "TILEBANK", "TILEID", "RUN", "LISTBASE", "WINBASE", "L0FLAGS", "L0MODE", "L1MODE", "PALBASE", "PALREQ", "PALSRC", "L2BASE", "L2SCX", "L2SCY"]   # the last three drive the overlay (BG2): appended, so every older word keeps its address
assert len(CTRL_WORDS) == 19
FRAME_BLOCK = 4096      # a frame block: the four scroll words, the sprite stream, and at its end the raster tables of the layers that have one
TABX_BYTES = 512        # per-line X scroll (mode 1): one word per scanline, 0..511
TABY_BYTES = 132        # per-column Y displacement (mode 2): 33 words (one per screen cell column) of the tile row 0..63, then 33 words of the fine row 0..7: the world row split in two,
                        # so a band's column needs one add instead of a divide (the C library splits what zpl_raster_set is given)
LF_RASTER_X, LF_RASTER_Y = 0x80, 0x200   # mode bits frame_loop adds to a layer's flags for do_layer to dispatch on (plain flags are <= $40)
SCROLL_OFF = 0          # the four scroll words SCX0 SCY0 SCX1 SCY1 start the frame block, then (STREAM_OFF) the sprite stream: one flip moves scroll and sprites together
STREAM_OFF = 8
OV_COLS, OV_ROWS = 16, 8   # the overlay layer (BG2): a 16 x 8 cell map, 512 B at the PPU address in L2BASE, repeating every 128 x 64 pixels

REGS = dict(
    ORIG=53, L0F=54, C14=55,
    ZERO=4, C2=2, C8=3, ONE=5, C512=7, C256=8, C64=9, C128=10, CMAXP=11, FOUR=12, PENDP=13, PORTB=14, FBASE=15,
    SRC=16, CNT=17, PX=18, PY=19, CL0=20, CL1=21, FLG=22,
    SHX0=23, SHY0=24, SHX1=25, SHY1=26, NCOLS=27, SPREN=28, BAND=29, ROW0=30, KA=31, KB=32, MAPB=33, SCX=34, SCY=35,
    WY=36, TROW=37, O=38, TX=39, FX=40, T=41, T2=42, T3=43, REC=44, NREC=45, PORT=46, CULL=47, L1F=48, LAYERF=49, PFRAME=50, FRAMEP=51, LBASE=52,
    ICOL=6, WINBASE=56, WINR=57, ICNT=58,
    S2Y=0, C16=1, L2B=59, S2X=60,
    SP=61, PC=62, DP=63,
)

lines = []

PAD = 0                 # --pad N: N spin iterations after every launch, to measure how much slack a design has (slack.py in _proto/raster); 0 emits nothing
_pad_n = [0]


def e(s=""):
    lines.append(s)


def r(name):
    return name if name in ("SP", "PC", "DP") else "R%d" % REGS[name]


def li(reg, value):
    """Load a 16-bit constant or label address (8 cycles)."""
    e("    TARREG 2, LSB, %s" % r(reg))
    e("    TARREG 3, MSB, %s" % r(reg))
    if isinstance(value, str):
        e("    SETBYTE 2, %s" % value)
        e("    SETBYTE 3, %s" % value)
    else:
        e("    SETBYTE 2, 0x%02X" % (value & 0xFF))
        e("    SETBYTE 3, 0x%02X" % ((value >> 8) & 0xFF))


def mov(dst, src):
    e("    CLR %s" % r(dst))
    e("    ADD %s, %s" % (r(dst), r(src)))


def ins(op, a, b=None):
    e("    %s %s%s" % (op, r(a), (", " + r(b)) if b else ""))


def ldw(dst, addr):
    li("DP", addr)                   # straight into DP (R63): one instruction less than through T3 + SETDP
    e("    MOV %s" % r(dst))


def ldrun(pairs):
    """Read a run of neighbouring control words: (register, control word name) pairs that sit next to each other in CTRL_WORDS, one address load for all."""
    first = CTRL_WORDS.index(pairs[0][1])
    for i, (reg, name) in enumerate(pairs):
        assert CTRL_WORDS.index(name) == first + i, name
    li("DP", ctrl(pairs[0][1]))
    for i, (reg, name) in enumerate(pairs):
        if i:
            e("    ADD DP, %s" % r("C2"))
        e("    MOV %s" % r(reg))


def stw(addr, src):
    li("DP", addr)
    e("    MOVDP %s" % r(src))


def ldp(dst, base, off):
    """dst = the word at (register `base`) + off. Clobbers DP only."""
    if off == 0:
        e("    SETDP %s" % r(base))
    else:
        e("    CLR DP"); e("    ADD DP, %s" % r(base))
        for _ in range(off // 2):
            e("    ADD DP, %s" % r("C2"))
    e("    MOV %s" % r(dst))


def emit_launch_tight(a, tag, guard=False, poll="cnt"):
    """ppu_sprites.emit_launch with the poll loop folded into one conditional jump back (a label jump is three instructions): wait while CNT more cells do not fit."""
    e, r, label, ins = a.e, a.r, a.label, a.ins
    if guard:
        e("    CMP %s, %s" % (r("CNT"), r("C128")))
        e("    JMG ln_go_%s" % tag)
    if poll != "none":
        label("ln_poll_%s" % tag)
        e("    SETDP %s" % r("PENDP")); e("    MOV %s" % r("T"))
        ins("ADD", "T", "C2" if poll == "two" else "CNT")
        e("    CMP %s, %s" % (r("T"), r("C128")))
        e("    JMG ln_poll_%s" % tag)
    label("ln_go_%s" % tag)
    e("    SETDP %s" % r("PORTB"))
    for name in ppu_sprites.PORT_WORDS:
        e("    MOVDP %s" % r(name)); e("    ADD DP, %s" % r("C2"))
    e("    ADD DP, %s" % r("C2"))                          # past the frame word
    e("    MOVDP %s" % r("ONE"))                           # $0360: the launch
    if a.pad > 0:                                          # WY is dead across every launch site (it is only the row arithmetic's scratch)
        a.pad_n[0] += 1
        a.li("WY", a.pad)
        label("spin%d" % a.pad_n[0])
        e("    DEC %s" % r("WY")); e("    CMP %s, %s" % (r("WY"), r("ZERO")))
        e("    JNZ spin%d" % a.pad_n[0])


ppu_sprites.emit_launch = emit_launch_tight        # do_sprites / do_text launch through the module's name too


def launch(tag, guard=False, poll="cnt"):
    """Queue one row (emit_launch_tight): wait until CNT more cells fit, then SRC CNT PX PY CL0 CL1 FLG -> the port and the launch."""
    ppu_sprites.emit_launch(A, tag, guard, poll)


def ctrl(name):
    return CTRL + 2 * CTRL_WORDS.index(name)


def label(name):
    e("%s:" % name)


A = types.SimpleNamespace(e=e, r=r, label=label, li=li, mov=mov, ins=ins, ldw=ldw, stw=stw, pad=0, pad_n=_pad_n)   # what ppu_sprites.py emits through


def emit_program():
    e("; generated by gen_layers.py (v2, tile-row queue) - do not edit")
    e("    .fastjumps               ; targets 0/1 stay pointed at R62 after the first jump: the later jumps skip their TARREGs (this program touches only targets 2/3, uses no interrupts)")
    e("    JMR main")
    for _ in range((CODE_BASE - 10) // 2):
        e("    DEFCALL R0, R0")      # a zero word, never executed: the loader copies this image through the PPU window, where a NOP ($1000) would write $10 to the live ports below $0400

    # ---- init ------------------------------------------------------------------------------------------------------
    label("main")
    li("SP", STACK)
    assert (MAXP, RECORD_BYTES, OV_COLS) == (15, 14, 16)
    e("    CLR %s" % r("ZERO")); e("    CLR %s" % r("ONE")); e("    INC %s" % r("ONE"))
    e("    CLR %s" % r("C2")); e("    INC %s" % r("C2")); e("    INC %s" % r("C2"))
    for name, a_, b_ in (("FOUR", "C2", "C2"), ("C8", "FOUR", "FOUR"), ("C16", "C8", "C8"), ("C128", "C64", "C64"), ("C256", "C128", "C128"), ("C512", "C256", "C256")):
        if name == "C128":                                                   # C64 = C16 x 4, before the doublings
            e("    CLR %s" % r("C64")); e("    ADD %s, %s" % (r("C64"), r("C16"))); e("    MUL %s, %s" % (r("C64"), r("FOUR")))
        e("    CLR %s" % r(name)); e("    ADD %s, %s" % (r(name), r(a_))); e("    ADD %s, %s" % (r(name), r(b_)))
    e("    CLR %s" % r("CMAXP")); e("    ADD %s, %s" % (r("CMAXP"), r("C16"))); e("    DEC %s" % r("CMAXP"))        # 15
    e("    CLR %s" % r("C14")); e("    ADD %s, %s" % (r("C14"), r("CMAXP"))); e("    DEC %s" % r("C14"))          # 14
    for name, val in (("PENDP", 0x0360), ("PORTB", 0x0350), ("FBASE", TILE_MODE_FLAGS | F_WRAP), ("FRAMEP", 0x0366)):
        li(name, val)
    li("T", 0x0362)                  # write-ahead mode ($C000-$FFFF are open bus from here on) + the rev 17 ports (palette banks: PALR is written once a band)
    e("    SETDP %s" % r("T"))
    li("T2", 9)
    e("    MOVDP %s" % r("T2"))

    # ---- idle until the CPU says RUN: serve its tile uploads (ppu_sprites.emit_tile_mailbox) -----------------------------
    ppu_sprites.emit_tile_mailbox(A, ctrl)
    e("    CMP %s, %s" % (r("T"), r("ONE")))                                  # T = RUN: 1 = the first start, 3 = a resume after a pause (below)
    e("    JNZ idle_resume")
    li("T", PAL)                     # the CPU has put the palette in place by now
    e("    SETDP %s" % r("T"))
    e("    PALETTE256")
    label("idle_resume")
    # The frame counter starts level with the hardware's *now*, when the CPU says RUN (not at power-on: a cartridge can spend many
    # frames uploading first); the first frame_loop makes it the next frame.
    e("    SETDP %s" % r("FRAMEP")); e("    MOV %s" % r("PFRAME"))

    # ---- one frame: snapshot the CPU-visible registers, then produce its 32 bands -----------------------------------------
    label("frame_loop")
    ldw("T", ctrl("RUN"))                                                     # RUN = 0: the CPU wants to upload tiles; idle_loop serves them until it sets RUN again (3)
    e("    CMP %s, %s" % (r("T"), r("ZERO")))
    e("    JMZ idle_loop")
    # The CPU's palette mailbox (docs/ppu/layers.md "Palette banks"): PALREQ = bank + 1 asks for the 512 bytes at PALSRC to be loaded into that bank; PALREQ = 0 is the ack. Served between frames,
    # so a request waits at most one frame; blits already launched keep the palette they were launched with.
    ldw("T", ctrl("PALREQ"))
    e("    CMP %s, %s" % (r("T"), r("ZERO")))
    e("    JMZ fl_pal_done")
    e("    DEC %s" % r("T"))
    li("DP", 0x0250); e("    MOVDP %s" % r("T"))                                                   # PALW = the bank PALETTE256 loads into
    ldw("T2", ctrl("PALSRC")); e("    SETDP %s" % r("T2")); e("    PALETTE256")
    li("DP", 0x0250); e("    MOVDP %s" % r("ZERO"))                                                # and back to bank 0
    li("T", ctrl("PALREQ")); e("    SETDP %s" % r("T")); e("    MOVDP %s" % r("ZERO"))
    label("fl_pal_done")
    ldrun((("NCOLS", "NCOLS"), ("SPREN", "SPREN")))
    ldw("L1F", ctrl("L1FLAGS"))
    ldrun((("LBASE", "LISTBASE"), ("WINBASE", "WINBASE"), ("L0F", "L0FLAGS")))
    ldrun((("L2B", "L2BASE"), ("S2X", "L2SCX"), ("S2Y", "L2SCY")))            # the overlay: base and scroll are control words, read once a frame like the flags
    li("T2", SCROLL_OFF); mov("T", "LBASE"); ins("ADD", "T", "T2")           # scroll comes from the same block as the sprite lists
    for name in ("SHX0", "SHY0", "SHX1", "SHY1"):
        e("    SETDP %s" % r("T")); e("    MOV %s" % r(name)); ins("ADD", "T", "C2")
    for name in ("SHY0", "SHY1"):                                             # the producer relies on a scroll Y in 0..511 (do_layer)
        mov("T", name); ins("INTDIV", "T", "C512"); ins("MUL", "T", "C512"); ins("SUB", name, "T")
    mov("T", "S2X"); ins("INTDIV", "T", "C128"); ins("MUL", "T", "C128"); ins("SUB", "S2X", "T")   # the overlay's X in 0..127 (do_overlay takes any Y)
    # Raster layers (docs/ppu/layers.md "Raster layers"). A layer's mode word (L0MODE / L1MODE: 0 plain, 1 per-line X scroll, 2 per-column Y displacement)
    # puts its table at the end of the frame block, BG1's topmost. The table pointer replaces the scroll word of the axis the mode does not use (the
    # CPU's word is ignored there), and the layer's flags get the mode bit do_layer dispatches on. A plain layer is untouched.
    mov("T2", "LBASE"); li("T3", FRAME_BLOCK); ins("ADD", "T2", "T3")           # T2 = where the next table ends: it walks down from the end of the block
    for n, mode, flags, shx, shy in ((1, "L1MODE", "L1F", "SHX1", "SHY1"), (0, "L0MODE", "L0F", "SHX0", "SHY0")):
        ldw("T", ctrl(mode))
        e("    CMP %s, %s" % (r("T"), r("ZERO")))
        e("    JMZ fl_m%d_done" % n)
        e("    CMP %s, %s" % (r("T"), r("ONE")))
        e("    JNZ fl_m%d_y" % n)
        li("T3", TABX_BYTES); ins("SUB", "T2", "T3"); mov(shx, "T2"); li("T3", LF_RASTER_X); ins("ADD", flags, "T3")
        e("    JMR fl_m%d_done" % n)
        label("fl_m%d_y" % n)
        li("T3", TABY_BYTES); ins("SUB", "T2", "T3"); mov(shy, "T2"); li("T3", LF_RASTER_Y); ins("ADD", flags, "T3")
        label("fl_m%d_done" % n)
    mov("REC", "LBASE"); ins("ADD", "REC", "C8")                              # REC walks the sprite stream across the bands: it starts after the scroll words
    e("    CMP %s, %s" % (r("SPREN"), r("ZERO")))                                   # the band header is multiplied by SPREN (no branch per band): make it 0 or 1
    e("    JMZ fl_spren_ok")
    e("    CLR %s" % r("SPREN")); e("    INC %s" % r("SPREN"))
    label("fl_spren_ok")
    li("DP", ctrl("FRAMES")); e("    MOV %s" % r("T")); e("    INC %s" % r("T")); e("    MOVDP %s" % r("T"))
    e("    INC %s" % r("PFRAME"))
    li("T", 0x035E); e("    SETDP %s" % r("T")); e("    MOVDP %s" % r("PFRAME"))     # every row of this frame names it (the port keeps the word)
    e("    CLR %s" % r("BAND"))

    label("band_loop")
    mov("ROW0", "BAND"); ins("MUL", "ROW0", "C8")
    # This band's palette bank (PALBASE = 0: bank 0 everywhere). Every launch of the band reads the bank PALR names when it is launched.
    ldw("T2", ctrl("PALBASE")); e("    CLR %s" % r("T"))
    e("    CMP %s, %s" % (r("T2"), r("ZERO")))
    e("    JMZ band_pal_set")
    mov("T", "BAND"); ins("ADD", "T", "BAND"); ins("ADD", "T2", "T")                        # T2 = the table + 2 x band
    ldp("T", "T2", 0)
    label("band_pal_set")
    li("T2", 0x0252); e("    SETDP %s" % r("T2")); e("    MOVDP %s" % r("T"))
    # Rows are frame-local; every launch names the frame (PFRAME) it belongs to, so the hardware places it - nothing here
    # depends on where the beam is, and a launch that waits for queue space cannot land a frame off.

    # This band's window record (WINBASE = 0: no window). An opaque ink span (INKFLG = 0) hides the BG under it, so CULL tells do_layer to leave
    # those columns out; an overlay span (INKFLG = T) shows what is below, so it never culls.
    e("    CLR %s" % r("ICNT")); e("    CLR %s" % r("CULL"))
    e("    CMP %s, %s" % (r("WINBASE"), r("ZERO")))
    e("    JMZ win_read_done")
    mov("WINR", "WINBASE"); ins("ADD", "WINR", "ROW0"); ins("ADD", "WINR", "FOUR")      # + 8 per band + the 4-byte header
    mov("T", "BAND"); ins("MUL", "T", "FOUR"); ins("ADD", "WINR", "T")                  # + 4 per band: 12 bytes a record
    ldp("ICNT", "WINR", 0)
    e("    CMP %s, %s" % (r("ICNT"), r("ZERO")))
    e("    JMZ win_read_done")
    ldp("ICOL", "WINR", 2)
    ldp("T", "WINR", 6)
    e("    CMP %s, %s" % (r("T"), r("ZERO")))
    e("    JNZ win_read_done")
    e("    INC %s" % r("CULL"))
    label("win_read_done")

    # The band's sprite header (docs/ppu/layers.md "Sprite priority"): ORIG = the pieces above BG1, plus EXT_FLAG when the band has groups behind BG0 and
    # between the layers (their count words follow in the stream, each read where its group is drawn). SPREN = 0 zeroes it. A label jump costs ~10
    # cycles here (ppuasm sets up the target first), so the plain band below, the usual one, has only the one test and no jump back.
    e("    SETDP %s" % r("REC")); e("    MOV %s" % r("ORIG")); ins("ADD", "REC", "C2"); ins("MUL", "ORIG", "SPREN")
    e("    CMP %s, %s" % (r("ORIG"), r("CMAXP")))
    e("    JMG band_ext")
    e("    JSR do_bg0")                                                                     # BG0 is opaque unless the CPU says T
    e("    JSR do_bg1")
    e("    CMP %s, %s" % (r("ORIG"), r("ZERO")))
    e("    JMZ band_ov")
    mov("NREC", "ORIG")
    e("    JSR do_sprites")
    label("band_ov")
    e("    JSR do_overlay")                                 # BG2: over every sprite, under the window
    label("band_win")
    e("    CMP %s, %s" % (r("WINBASE"), r("ZERO")))
    e("    JMZ band_next")
    e("    JSR do_window")                                  # above everything, so last
    label("band_next")

    e("    INC %s" % r("BAND"))
    li("T", BANDS)
    e("    CMP %s, %s" % (r("BAND"), r("T")))
    e("    JNZ band_loop")
    e("    JMR frame_loop")

    # ---- band_ext: a band with sprites behind BG0 and/or between the layers (out of line: the plain band falls straight through to its window and
    # the loop end). Queue order is z-order: behind BG0, BG0, between, BG1, above both. The two count words follow the header in the stream. -------
    label("band_ext")
    e("    SETDP %s" % r("REC")); e("    MOV %s" % r("NREC")); ins("ADD", "REC", "C2")
    e("    CMP %s, %s" % (r("NREC"), r("ZERO")))
    e("    JMZ ext_back_done")
    e("    JSR do_sprites")
    label("ext_back_done")
    e("    JSR do_bg0")
    e("    SETDP %s" % r("REC")); e("    MOV %s" % r("NREC")); ins("ADD", "REC", "C2")
    e("    CMP %s, %s" % (r("NREC"), r("ZERO")))
    e("    JMZ ext_mid_done")
    e("    JSR do_sprites")
    label("ext_mid_done")
    e("    JSR do_bg1")
    li("T2", EXT_FLAG); mov("NREC", "ORIG"); ins("SUB", "NREC", "T2")                  # the above count, without the flags
    e("    CMP %s, %s" % (r("ORIG"), r("C64")))                                                 # TEXT_FLAG = 64: ORIG > 64 means the band has a text group (a header with it is >= 80)
    e("    JNG ext_above")
    ins("SUB", "NREC", "C64")
    label("ext_above")
    e("    CMP %s, %s" % (r("NREC"), r("ZERO")))
    e("    JMZ ext_text")
    e("    JSR do_sprites")
    label("ext_text")
    e("    JSR do_overlay")                                                                    # BG2 over the sprites above both layers, under the text
    e("    CMP %s, %s" % (r("ORIG"), r("C64")))
    e("    JNG band_win")
    e("    JSR do_text")                                                                       # after the sprites, before the window
    e("    JMR band_win")

    # ---- do_bg0 / do_bg1: do_layer with each background's own arguments ------------------------------------------------------------------------------------------
    label("do_bg0")
    mov("SCX", "SHX0"); mov("SCY", "SHY0"); li("MAPB", MAP[0]); mov("LAYERF", "L0F")
    e("    JMR do_layer")
    label("do_bg1")
    mov("SCX", "SHX1"); mov("SCY", "SHY1"); li("MAPB", MAP[1]); mov("LAYERF", "L1F")
    e("    JMR do_layer")

    # ---- do_layer: one layer's pieces for the band: SCX SCY MAPB LAYERF ROW0 NCOLS in. Works out the layer's row state, then draws
    # the screen cells [KA, KB) of it (do_range); under an opaque window span only the cells the span does not hide. -----------------------
    label("do_layer")
    e("    CMP %s, %s" % (r("LAYERF"), r("C64")))                                                         # plain flags are 0 or $40; a raster layer has a mode bit on top
    e("    JMG dl_raster")
    mov("WY", "ROW0"); ins("ADD", "WY", "SCY")
    e("    INC %s" % r("WY")); e("    CMP %s, %s" % (r("WY"), r("C512")))                              # world row mod 512: SCY was reduced to 0..511 once per frame
    e("    JNG dl_wy_ok")                                                                              # (so ROW0 + SCY < 760), WY + 1 > 512 is WY >= 512
    ins("SUB", "WY", "C512")
    label("dl_wy_ok")
    e("    DEC %s" % r("WY"))
    mov("TROW", "WY"); ins("INTDIV", "TROW", "C8")
    mov("O", "TROW"); ins("MUL", "O", "C8"); mov("T", "WY"); ins("SUB", "T", "O"); mov("O", "T")   # fine Y 0..7
    mov("TX", "SCX"); ins("INTDIV", "TX", "C8")
    mov("FX", "TX"); ins("MUL", "FX", "C8"); mov("T", "SCX"); ins("SUB", "T", "FX"); mov("FX", "T")
    e("    CMP %s, %s" % (r("CULL"), r("ZERO")))
    e("    JNZ dl_culled")
    e("    CLR %s" % r("KA")); mov("KB", "NCOLS")
    e("    JSR do_range")
    e("    RET")
    # Screen cell k covers x = 8k - FX .. 8k - FX + 7; the span hides x = 8 ICOL .. 8 (ICOL + ICNT) - 1. With a fine X the cell at ICOL still shows its
    # left FX pixels and the cell at ICOL + ICNT its right ones, so the left piece is [0, ICOL + (FX != 0)) and the right one [ICOL + ICNT, NCOLS).
    label("dl_culled")
    e("    CLR %s" % r("KA")); mov("KB", "ICOL")
    e("    CMP %s, %s" % (r("FX"), r("ZERO")))
    e("    JMZ dl_fx0")
    e("    INC %s" % r("KB"))
    label("dl_fx0")
    e("    CMP %s, %s" % (r("KB"), r("NCOLS")))
    e("    JNG dl_left")
    mov("KB", "NCOLS")
    label("dl_left")
    e("    JSR do_range")
    mov("KA", "ICOL"); ins("ADD", "KA", "ICNT"); mov("KB", "NCOLS")
    e("    JSR do_range")
    e("    RET")

    # ---- raster layers (docs/ppu/layers.md "Raster layers"). Tail-jumped to from do_layer, so their RET goes back to its caller. ---------------------
    label("dl_raster")
    e("    CMP %s, %s" % (r("LAYERF"), r("C256")))
    e("    JMG dl_ry")
    ins("SUB", "LAYERF", "C128")
    e("    JMR do_layer_x")
    label("dl_ry")
    ins("SUB", "LAYERF", "C512")
    e("    JMR do_layer_y")

    # Per-line X: SCX = the table (a word per scanline: that line's X scroll, 0..511), SCY = the world Y offset. One launch per scanline of the band, clipped to
    # that line, so every line has its own X. A one-line cell costs the blitter ~40 channel-cycles instead of ~264. KB walks the table, KA counts the 8 lines
    # down, T2 is the line (it survives a launch, which only clobbers T and DP). The window cull is not applied here: the opaque ink is drawn after and covers.
    label("do_layer_x")
    mov("KB", "SCX"); mov("T", "ROW0"); ins("MUL", "T", "C2"); ins("ADD", "KB", "T")
    mov("T2", "ROW0"); mov("KA", "C8")
    mov("CNT", "NCOLS")
    label("dx_line")
    e("    SETDP %s" % r("KB")); e("    MOV %s" % r("SCX")); ins("ADD", "KB", "C2")             # this line's X scroll
    mov("WY", "T2"); ins("ADD", "WY", "SCY")                                                       # world row mod 512 (SCY < 512, y < 256)
    e("    INC %s" % r("WY")); e("    CMP %s, %s" % (r("WY"), r("C512")))
    e("    JNG dx_wy_ok")
    ins("SUB", "WY", "C512")
    label("dx_wy_ok")
    e("    DEC %s" % r("WY"))
    mov("TROW", "WY"); ins("INTDIV", "TROW", "C8")
    mov("O", "TROW"); ins("MUL", "O", "C8"); mov("T", "WY"); ins("SUB", "T", "O"); mov("O", "T")   # fine Y 0..7
    mov("TX", "SCX"); ins("INTDIV", "TX", "C8")
    mov("FX", "TX"); ins("MUL", "FX", "C8"); mov("T", "SCX"); ins("SUB", "T", "FX"); mov("FX", "T")   # fine X 0..7
    e("    CLR %s" % r("PX")); ins("SUB", "PX", "FX")
    mov("SRC", "TROW"); ins("MUL", "SRC", "C256"); ins("ADD", "SRC", "MAPB"); mov("T3", "TX"); ins("MUL", "T3", "FOUR"); ins("ADD", "SRC", "T3")
    mov("PY", "T2"); ins("SUB", "PY", "O")                                                         # the tile's top; the clip keeps only the line
    mov("CL0", "T2"); mov("CL1", "T2"); e("    INC %s" % r("CL1"))
    mov("FLG", "FBASE"); ins("ADD", "FLG", "LAYERF"); e("    INC %s" % r("FLG"))                  # + F_CLIP
    launch("x")
    e("    INC %s" % r("T2"))
    e("    DEC %s" % r("KA")); e("    CMP %s, %s" % (r("KA"), r("ZERO")))
    e("    JNZ dx_line")
    e("    RET")

    # Per-column Y: SCX = the world X scroll, SCY = the table: 33 words of the tile row (0..63) the column shows at screen row 0, then 33 words of its fine row (0..7),
    # i.e. the world row B split in two (B = 8 R + O). A band is 8 lines, so its first line shows tile row R + band in every column at the same fine row O: one add, no
    # divide. One or two single-cell launches per column (the tile row clipped to the part that is in the band, like the two halves of a plain layer).
    # The columns run in up to two segments, before and after the 64-cell row wraps, so a segment only walks forward. KB walks the tile rows, T2 the fine rows, KA counts
    # the segment's columns down, SCX holds the columns of the second segment, PX is the running x and T3 the running x4 offset of the world column; all survive a launch.
    label("do_layer_y")
    mov("TX", "SCX"); ins("INTDIV", "TX", "C8")
    mov("FX", "TX"); ins("MUL", "FX", "C8"); mov("T", "SCX"); ins("SUB", "T", "FX"); mov("FX", "T")
    mov("KA", "C64"); ins("SUB", "KA", "TX")                                                       # the columns up to the end of the 64-cell row...
    e("    CMP %s, %s" % (r("KA"), r("NCOLS")))
    e("    JNG dy_seg_ok")
    mov("KA", "NCOLS")                                                                             # ...or all of them
    label("dy_seg_ok")
    mov("SCX", "NCOLS"); ins("SUB", "SCX", "KA")                                                   # the rest, after the wrap (nothing for most scrolls)
    mov("T3", "TX"); ins("MUL", "T3", "FOUR")
    e("    CLR %s" % r("PX")); ins("SUB", "PX", "FX")
    mov("KB", "SCY"); mov("T2", "SCY"); li("T", TABY_BYTES // 2); ins("ADD", "T2", "T")
    mov("CNT", "ONE")
    label("dy_col")
    e("    SETDP %s" % r("KB")); e("    MOV %s" % r("TROW")); ins("ADD", "KB", "C2")
    e("    SETDP %s" % r("T2")); e("    MOV %s" % r("O")); ins("ADD", "T2", "C2")
    ins("ADD", "TROW", "BAND")                                                                     # this band's tile row in the column, before the 64-row wrap
    e("    INC %s" % r("TROW")); e("    CMP %s, %s" % (r("TROW"), r("C64")))
    e("    JNG dy_t_ok")
    ins("SUB", "TROW", "C64")
    label("dy_t_ok")
    e("    DEC %s" % r("TROW"))
    mov("SRC", "TROW"); ins("MUL", "SRC", "C256"); ins("ADD", "SRC", "MAPB"); ins("ADD", "SRC", "T3")
    mov("PY", "ROW0"); ins("SUB", "PY", "O")
    mov("FLG", "FBASE"); ins("ADD", "FLG", "LAYERF"); e("    CLR %s" % r("CL0")); e("    CLR %s" % r("CL1"))
    e("    CMP %s, %s" % (r("O"), r("ZERO")))
    e("    JMZ dy_go1")
    e("    INC %s" % r("FLG"))                                                                    # F_CLIP: rows [ROW0, ROW0 + 8 - O)
    mov("CL0", "ROW0"); mov("CL1", "CL0"); ins("ADD", "CL1", "C8"); ins("SUB", "CL1", "O")
    label("dy_go1")
    launch("ya", poll="two")
    e("    CMP %s, %s" % (r("O"), r("ZERO")))
    e("    JMZ dy_next")
    mov("T", "TROW"); e("    INC %s" % r("T"))                                                       # half 2: the next tile row (mod 64), rows [ROW0 + 8 - O, ROW0 + 8)
    e("    CMP %s, %s" % (r("T"), r("C64")))
    e("    JNZ dy_t2_ok")
    e("    CLR %s" % r("T"))
    label("dy_t2_ok")
    mov("SRC", "T"); ins("MUL", "SRC", "C256"); ins("ADD", "SRC", "MAPB"); ins("ADD", "SRC", "T3")
    mov("PY", "ROW0"); ins("ADD", "PY", "C8"); ins("SUB", "PY", "O")
    mov("CL0", "PY"); mov("CL1", "ROW0"); ins("ADD", "CL1", "C8")
    launch("yb", poll="none")
    label("dy_next")
    ins("ADD", "PX", "C8"); ins("ADD", "T3", "FOUR")
    e("    DEC %s" % r("KA")); e("    CMP %s, %s" % (r("KA"), r("ZERO")))
    e("    JNZ dy_col")
    e("    CMP %s, %s" % (r("SCX"), r("ZERO")))                                                    # a second segment: the world columns from 0 again
    e("    JMZ dy_done")
    mov("KA", "SCX"); e("    CLR %s" % r("SCX")); e("    CLR %s" % r("T3"))
    e("    JMR dy_col")
    label("dy_done")
    e("    RET")

    # ---- do_range: the layer's screen cells [KA, KB) of this band (nothing if empty): one queue row per half of the tile row ------------
    label("do_range")
    e("    CMP %s, %s" % (r("KB"), r("KA")))
    e("    JMG dr_go")
    e("    RET")
    label("dr_go")
    mov("CNT", "KB"); ins("SUB", "CNT", "KA")
    mov("PX", "KA"); ins("MUL", "PX", "C8"); ins("SUB", "PX", "FX")
    mov("T3", "TX")                                                            # first world column (< 64 already when KA = 0), wrapped to the 64-cell row
    e("    CMP %s, %s" % (r("KA"), r("ZERO")))
    e("    JMZ dr_col")
    ins("ADD", "T3", "KA")
    mov("T2", "T3"); ins("INTDIV", "T2", "C64"); ins("MUL", "T2", "C64"); ins("SUB", "T3", "T2")
    label("dr_col")
    ins("MUL", "T3", "FOUR")
    # half 1: tile row TROW, top at ROW0 - O, clipped to [ROW0, ROW0 + 8 - O) when O != 0
    mov("PY", "ROW0"); ins("SUB", "PY", "O")
    mov("SRC", "TROW"); ins("MUL", "SRC", "C256"); ins("ADD", "SRC", "MAPB"); ins("ADD", "SRC", "T3")
    mov("FLG", "FBASE"); ins("ADD", "FLG", "LAYERF")
    e("    CLR %s" % r("CL0")); e("    CLR %s" % r("CL1"))
    e("    CMP %s, %s" % (r("O"), r("ZERO")))
    e("    JMZ dr_go1")
    e("    INC %s" % r("FLG"))                       # F_CLIP
    mov("CL0", "ROW0")
    mov("CL1", "CL0"); ins("ADD", "CL1", "C8"); ins("SUB", "CL1", "O")
    label("dr_go1")
    launch("r1")
    e("    CMP %s, %s" % (r("O"), r("ZERO")))
    e("    JMZ dr_done")
    # half 2: tile row TROW + 1 (mod 64), top at ROW0 + 8 - O, clipped to [that, ROW0 + 8)
    mov("T", "TROW"); e("    INC %s" % r("T"))
    mov("T2", "T"); ins("INTDIV", "T2", "C64"); ins("MUL", "T2", "C64"); ins("SUB", "T", "T2")
    mov("SRC", "T"); ins("MUL", "SRC", "C256"); ins("ADD", "SRC", "MAPB"); ins("ADD", "SRC", "T3")
    mov("PY", "ROW0"); ins("ADD", "PY", "C8"); ins("SUB", "PY", "O")
    mov("CL0", "PY")
    mov("CL1", "ROW0"); ins("ADD", "CL1", "C8")
    launch("r2")
    label("dr_done")
    e("    RET")


    # ---- do_overlay: BG2, a 16 x 8 cell map (L2B = its PPU address, 0 = off) that repeats every 128 x 64 pixels, always transparent, no raster modes, no cull (the window is drawn
    # after it). The hardware wraps a cell row only at 64 cells, so a row of the map is launched in segments of at most 16 cells (ov_row). S2X (0..127) and S2Y are the scroll.
    # Out: nothing; it keeps every register the callers need (REC ORIG NREC BAND ROW0 ICOL ICNT WINR CULL SHX/SHY LBASE). -----------------------------------------------------
    label("do_overlay")
    e("    CMP %s, %s" % (r("L2B"), r("ZERO")))
    e("    JNZ ov_go")
    e("    RET")
    label("ov_go")
    mov("WY", "ROW0"); ins("ADD", "WY", "S2Y"); mov("T", "WY"); ins("INTDIV", "T", "C64"); ins("MUL", "T", "C64"); ins("SUB", "WY", "T")     # world row mod 64
    mov("TROW", "WY"); ins("INTDIV", "TROW", "C8")
    mov("O", "TROW"); ins("MUL", "O", "C8"); mov("T", "WY"); ins("SUB", "T", "O"); mov("O", "T")                                              # fine Y 0..7
    mov("TX", "S2X"); ins("INTDIV", "TX", "C8")
    mov("FX", "TX"); ins("MUL", "FX", "C8"); mov("T", "S2X"); ins("SUB", "T", "FX"); mov("FX", "T")                                           # fine X 0..7
    # half 1: tile row TROW, top at ROW0 - O, clipped to [ROW0, ROW0 + 8 - O) when O != 0
    mov("PY", "ROW0"); ins("SUB", "PY", "O")
    mov("FLG", "FBASE"); ins("ADD", "FLG", "C64")                                                 # + F_TRANSPARENT ($40 = 64)
    e("    CLR %s" % r("CL0")); e("    CLR %s" % r("CL1"))
    e("    CMP %s, %s" % (r("O"), r("ZERO")))
    e("    JMZ ov_h1")
    e("    INC %s" % r("FLG"))                                                                     # F_CLIP
    mov("CL0", "ROW0"); mov("CL1", "CL0"); ins("ADD", "CL1", "C8"); ins("SUB", "CL1", "O")
    label("ov_h1")
    mov("SCX", "TROW"); ins("MUL", "SCX", "C64"); ins("ADD", "SCX", "L2B")                         # the row's address (16 cells x 4 B = 64 B a row)
    e("    JSR ov_row")
    e("    CMP %s, %s" % (r("O"), r("ZERO")))
    e("    JMZ ov_done")
    # half 2: tile row TROW + 1 (mod 8), top at ROW0 + 8 - O, clipped to [that, ROW0 + 8)
    mov("T", "TROW"); e("    INC %s" % r("T"))
    mov("T2", "T"); ins("INTDIV", "T2", "C8"); ins("MUL", "T2", "C8"); ins("SUB", "T", "T2")
    mov("SCX", "T"); ins("MUL", "SCX", "C64"); ins("ADD", "SCX", "L2B")
    mov("PY", "ROW0"); ins("ADD", "PY", "C8"); ins("SUB", "PY", "O")
    mov("CL0", "PY")
    mov("CL1", "ROW0"); ins("ADD", "CL1", "C8")
    e("    JSR ov_row")
    label("ov_done")
    e("    RET")
    # ov_row: the screen cells [0, NCOLS) of one map row (SCX = its address) from world column TX: segments up to the map's right edge, then from column 0 again. PX runs from -FX.
    label("ov_row")
    e("    CLR %s" % r("KA"))                                                                     # cells placed so far
    mov("KB", "TX")                                                                             # the map column the segment starts at
    e("    CLR %s" % r("PX")); ins("SUB", "PX", "FX")
    label("ov_seg")
    mov("CNT", "C16"); ins("SUB", "CNT", "KB")                                                  # up to the right edge of the map...
    mov("T2", "NCOLS"); ins("SUB", "T2", "KA")                                                  # ...or what the screen still needs
    e("    CMP %s, %s" % (r("CNT"), r("T2")))
    e("    JNG ov_n_ok")
    mov("CNT", "T2")
    label("ov_n_ok")
    mov("SRC", "KB"); ins("MUL", "SRC", "FOUR"); ins("ADD", "SRC", "SCX")
    e("    JSR do_launch")
    ins("ADD", "KA", "CNT"); mov("T2", "CNT"); ins("MUL", "T2", "C8"); ins("ADD", "PX", "T2")
    e("    CLR %s" % r("KB"))
    e("    CMP %s, %s" % (r("NCOLS"), r("KA")))
    e("    JMG ov_seg")
    e("    RET")

    # ---- do_launch: the cold launch sites share this one (the window's glass and ink, the overlay's rows); the hot ones (layers, sprites, text) stay inline. -----------
    label("do_launch")
    launch("c")
    e("    RET")

    # ---- do_window: the band's window pass, after everything else. The glass span first (a fill row, blended), then the ink span over it. The
    # queue snapshots the blend settings at launch, so they are pushed just before the glass launch and put back right after it: nothing else
    # is ever blended. Alpha stays 15 (every slot): the blit applies the *live* translucency to its colour when it retires, so a lower
    # alpha would leak into whatever retires between the push and the restore (docs/ppu/layers.md "Window layer"). ---------------------------
    label("do_window")
    ldp("CNT", "WINR", 8)
    e("    CMP %s, %s" % (r("CNT"), r("ZERO")))
    e("    JMZ dw_ink")
    li("T3", 0xFFFF); li("DP", 0x00FE); e("    MOVDP %s" % r("T3"))                           # translucency values all 15
    ldp("T2", "WINBASE", 0); li("T", 0x0800); ins("ADD", "T2", "T"); li("DP", 0x00FC); e("    MOVDP %s" % r("T2"))   # mode | push the blend
    ldp("PX", "WINR", 10); ins("MUL", "PX", "C8")
    li("SRC", GLFILL); mov("PY", "ROW0"); e("    CLR %s" % r("CL0")); e("    CLR %s" % r("CL1"))
    li("FLG", TILE_MODE_FLAGS)
    e("    JSR do_launch")
    li("DP", 0x00FE); e("    MOVDP %s" % r("T3"))
    li("T2", 0x0800); li("DP", 0x00FC); e("    MOVDP %s" % r("T2"))                           # blend mode 0 again
    label("dw_ink")
    e("    CMP %s, %s" % (r("ICNT"), r("ZERO")))
    e("    JMZ dw_done")
    ldp("SRC", "WINR", 4); mov("CNT", "ICNT"); mov("PX", "ICOL"); ins("MUL", "PX", "C8")
    mov("PY", "ROW0"); e("    CLR %s" % r("CL0")); e("    CLR %s" % r("CL1"))
    ldp("FLG", "WINR", 6); li("T", TILE_MODE_FLAGS); ins("ADD", "FLG", "T")
    e("    JSR do_launch")
    label("dw_done")
    e("    RET")

    # ---- do_sprites: one priority group of the band's pieces from the packed stream (NREC = its count), see ppu_sprites.emit_do_sprites ---
    ppu_sprites.emit_do_sprites(A)
    ppu_sprites.emit_do_text(A)


def write_layout_header(path):
    with open(path, "w") as f:
        f.write("/* generated by gen_layers.py - PPU layout of the two-layer + sprite microcode (docs/ppu/layers.md) */\n")
        f.write("#pragma once\n")
        for n, v in (("CODE_BASE", CODE_BASE), ("PAL", PAL), ("CTRL", CTRL), ("STACK", STACK), ("SPRCELLS", SPRCELLS), ("LISTS", LISTS), ("LISTS2", LISTS2),
                     ("MAP0", MAP[0]), ("MAP1", MAP[1]), ("WIN0", WIN0), ("WIN1", WIN1), ("GLFILL", GLFILL), ("WINCELLS", WINCELLS), ("WINCELLS_END", WINCELLS_END), ("PALTAB", PALTAB)):
            f.write("#define ZPL_%s 0x%04X\n" % (n, v))
        for n, v in (("BANDS", BANDS), ("SCROLL_OFF", SCROLL_OFF), ("STREAM_OFF", STREAM_OFF), ("MAXP", MAXP), ("BAND_BUDGET", BAND_BUDGET), ("LIST_STRIDE", LIST_STRIDE), ("LIST_RECORD_WORDS", LIST_RECORD_WORDS),
                     ("OV_COLS", OV_COLS), ("OV_ROWS", OV_ROWS), ("QUEUE_CELLS", QUEUE_CELLS), ("EXT_FLAG", EXT_FLAG), ("TEXT_FLAG", TEXT_FLAG), ("TEXT_MAX", TEXT_MAX), ("TEXT_REC_BYTES", TEXT_REC_BYTES), ("EXT_OFF", EXT_OFF), ("TILE_MODE_FLAGS", TILE_MODE_FLAGS), ("WIN_HDR_BYTES", WIN_HDR_BYTES), ("WIN_REC_BYTES", WIN_REC_BYTES),
                     ("WIN_TABLE_BYTES", WIN_TABLE_BYTES)):
            f.write("#define ZPL_%s %d\n" % (n, v))
        f.write("#define ZPL_TABX_BYTES %d\n#define ZPL_TABY_BYTES %d\n#define ZPL_TABY_COLS 33\n#define ZPL_FRAME_BLOCK %d\n" % (TABX_BYTES, TABY_BYTES, FRAME_BLOCK))
        f.write("#define ZPL_RASTER_NONE 0\n#define ZPL_RASTER_X 1\n#define ZPL_RASTER_Y 2\n")
        f.write("/* where the raster tables are and what they leave the sprite stream: mode = ZPL_RASTER_*, layer 0 / 1, base = the frame block (ZPL_LISTS or ZPL_LISTS2). BG1's table is topmost. */\n")
        f.write("#define ZPL_TAB_BYTES(mode) ((mode) == 1 ? ZPL_TABX_BYTES : ((mode) == 2 ? ZPL_TABY_BYTES : 0))\n")
        f.write("#define ZPL_TAB_ADDR(base, mode0, mode1, layer) ((base) + ZPL_FRAME_BLOCK - ZPL_TAB_BYTES(mode1) - ((layer) ? 0 : ZPL_TAB_BYTES(mode0)))\n")
        f.write("#define ZPL_STREAM_CAP(mode0, mode1) (ZPL_FRAME_BLOCK - ZPL_STREAM_OFF - ZPL_TAB_BYTES(mode0) - ZPL_TAB_BYTES(mode1))\n")
        f.write("#define ZPL_F_CLIP 0x%02X\n#define ZPL_F_WRAP 0x%02X\n#define ZPL_F_TRANSPARENT 0x%02X\n" % (F_CLIP, F_WRAP, F_TRANSPARENT))
        for i, n in enumerate(CTRL_WORDS):
            f.write("#define ZPL_CTRL_%s 0x%04X\n" % (n, CTRL + 2 * i))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("-o", "--out", default=os.path.join(HERE, "build", "layers.bin"))
    ap.add_argument("--asm", default=None)
    ap.add_argument("--pad", type=int, default=0, help="spin-loop iterations after every launch (slack measurement); 0 = the shipped program")
    args = ap.parse_args()
    global PAD
    PAD = args.pad
    A.pad = args.pad
    os.makedirs(os.path.dirname(args.out), exist_ok=True)
    emit_program()
    asm = args.asm or os.path.splitext(args.out)[0] + ".asm"
    with open(asm, "w") as f:
        f.write("\n".join(lines) + "\n")
    write_layout_header(os.path.join(HERE, "zp_layers_layout.h"))
    write_layout_header(os.path.join(HERE, "..", "..", "include", "zeropoint", "zp_layers_layout.h"))   # the C library (zp_layers.h) includes it from the SDK headers
    res = subprocess.run([PPUASM, asm, "-o", args.out], capture_output=True, text=True)
    sys.stdout.write(res.stdout)
    sys.stderr.write(res.stderr)
    if res.returncode != 0:
        sys.exit(res.returncode)
    size = os.path.getsize(args.out)
    print("%s: %d bytes of code (must stay below $%04X)" % (args.out, size, WIN0))
    if size > WIN0:
        sys.exit("code overruns the window tables")


if __name__ == "__main__":
    main()
