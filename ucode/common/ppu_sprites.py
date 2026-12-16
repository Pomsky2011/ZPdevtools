"""Sprite and queue pieces shared by the PPU microcode generators (layers, and the Mode 7 prototype).

A generator hands these functions a context `a` that carries its own emitters, so the same code lands in a program with a different register map:

  a.e(text)               append one line of ppuasm
  a.r(name)               the register a name stands for ("R17"; the PPU's own SP, PC, DP stay bare)
  a.label(name)           a label line
  a.li(reg, value)        a 16 bit constant into a register (uses targets 2 and 3)
  a.mov(dst, src)         dst = src
  a.ins(op, a, b)         one instruction on registers
  a.ldw(dst, addr)        dst = the PPU word at a constant address
  a.stw(addr, src)        the PPU word at a constant address = src
  a.pad                   spin iterations after every launch (slack measurement), 0 = none
  a.pad_n                 a one-element list: a counter that makes the spin labels unique

The register NAMES these functions use (the generator maps each one to a free register, aliasing temporaries that are dead at the call):

  launch / do_sprites     SRC CNT PX PY CL0 CL1 FLG (the tile-row queue's port words, in port order), REC (the stream pointer), NREC, KB, T, WY (only with a.pad),
                          ONE ZERO C2 C14 C128 CMAXP, PENDP = $0360 and PORTB = $0350
  tile_mailbox            T T2, and the generator's ldw / stw / ctrl for the words TILEREQ TILEBANK TILEID RUN

The sprite stream (docs/ppu/layers.md "Sprite priority"): per band a header word, then 14 byte records, one per piece (SRC CNT PX PY CL0 CL1 FLG, the port's words in order).
A header up to MAXP is the number of pieces; above that (EXT_FLAG set) the band also has groups behind BG0 and between the layers, which the layers program draws.
"""

# ---- the queue and the stream (mirrored in zp_layers_layout.h by gen_layers.py) ------------------------------------------------------------------
TILE_MODE_FLAGS = 0x20  # queue flag bits 4-5 = tile mode 2 (16BBGR 8bpp: the 256-entry palette)
F_CLIP, F_WRAP, F_TRANSPARENT = 0x01, 0x08, 0x40
MAXP = 15               # sprite pieces per priority group the PPU will launch (a count above this is clamped). 15 is the most the header's count field takes
                        # below EXT_FLAG (16): a plain band's header is its count, and `header > MAXP` is what says "extended"
RECORD_BYTES = 14
EXT_FLAG = 16
LIST_RECORD_WORDS = 7   # src, count, x, y, clip0, clip1, flags
QUEUE_CELLS = 128
PORT_WORDS = ("SRC", "CNT", "PX", "PY", "CL0", "CL1", "FLG")
TEXT_FLAG = 64          # band header bit: after the band's above-sprites comes a text group [count][records]. It rides on EXT_FLAG (a text band is an extended one: two zero counts
                        # for the groups behind BG0 and between the layers). 64 = the C64 register: `ORIG > 64` says "text" (a header with it is at least 80)
TEXT_MAX = 48           # glyphs per band the PPU will launch (a larger count is clamped)
TEXT_REC_BYTES = 6      # a glyph: X (signed pixel x of its tile), TILE (the tile id word of a cell), ATTR (the cell's attribute word): the record IS the cell, so no cell table is needed
TEXT_FLAGS = 0x20 | 0x40    # tile mode 2 (the 256 colour palette) | T: alpha-0 pixels show what is below


def emit_launch(a, tag, guard=False, poll="cnt"):
    """Queue one row: wait until CNT more cells fit, then SRC CNT PX PY CL0 CL1 FLG -> the port and the launch. Inline: a JSR + RET is ~26 PPU
    cycles and the producer, not the blitter, is the bottleneck on a band of many launches. The frame word ($035E) is not written here, once
    per frame is enough (the port keeps its words), see frame_loop. `guard`: a count the queue could never hold (a corrupt sprite list) skips the
    wait, since room that cannot exist would block forever; the hardware drops that launch and flags it."""
    e, r, label, ins = a.e, a.r, a.label, a.ins
    if guard:
        e("    CMP %s, %s" % (r("CNT"), r("C128")))
        e("    JMG ln_go_%s" % tag)
    if poll != "none":                                     # "two": room for two single-cell launches (the second one then needs no poll: the queue only drains)
        label("ln_poll_%s" % tag)
        e("    SETDP %s" % r("PENDP")); e("    MOV %s" % r("T"))
        ins("ADD", "T", "C2" if poll == "two" else "CNT")
        e("    CMP %s, %s" % (r("T"), r("C128")))
        e("    JNG ln_go_%s" % tag)
        e("    JMR ln_poll_%s" % tag)
    label("ln_go_%s" % tag)
    e("    SETDP %s" % r("PORTB"))
    for name in PORT_WORDS:
        e("    MOVDP %s" % r(name)); e("    ADD DP, %s" % r("C2"))
    e("    ADD DP, %s" % r("C2"))                          # past the frame word
    e("    MOVDP %s" % r("ONE"))                           # $0360: the launch
    if a.pad > 0:                                          # WY is dead across every launch site (it is only the row arithmetic's scratch)
        a.pad_n[0] += 1
        a.li("WY", a.pad)
        label("spin%d" % a.pad_n[0])
        e("    DEC %s" % r("WY")); e("    CMP %s, %s" % (r("WY"), r("ZERO")))
        e("    JNZ spin%d" % a.pad_n[0])


def emit_do_sprites(a):
    """do_sprites (a subroutine, ends in RET): one priority group of the band's pieces from the packed stream (NREC = its count): the records are the next 14 B
    each at REC, a running pointer, so an empty band costs two bytes of ROM. A count above MAXP is clamped and the surplus (in KB) skipped (the builder never
    makes one)."""
    e, r, label, ins, mov = a.e, a.r, a.label, a.ins, a.mov
    label("do_sprites")
    e("    CLR %s" % r("KB"))
    e("    CMP %s, %s" % (r("NREC"), r("CMAXP")))
    e("    JNG sp_loop")
    mov("KB", "NREC"); ins("SUB", "KB", "CMAXP")
    mov("NREC", "CMAXP")                              # admission: at most MAXP pieces per group
    label("sp_loop")
    e("    CMP %s, %s" % (r("NREC"), r("ZERO")))
    e("    JMZ sp_done")
    e("    SETDP %s" % r("REC"))
    for name in PORT_WORDS:                           # the record is the port's words in order
        e("    MOV %s" % r(name)); e("    ADD DP, %s" % r("C2"))
    mov("REC", "DP")
    emit_launch(a, "s", guard=True)
    e("    DEC %s" % r("NREC"))
    e("    JMR sp_loop")
    label("sp_done")
    ins("MUL", "KB", "C14"); ins("ADD", "REC", "KB")                    # skip what was clamped away (nothing: KB = 0)
    e("    RET")


def emit_tile_mailbox(a, ctrl):
def emit_do_text(a):
    """do_text (a subroutine, ends in RET): the band's proportional text, after its sprites and before the window. REC points at [count][records], a record being the
    three words X TILE ATTR of one glyph (TEXT_REC_BYTES): one 1-cell launch per glyph at (X, ROW0), the record's own TILE/ATTR pair serving as the cell the queue reads.
    A count above TEXT_MAX is clamped and the surplus skipped. In: REC, ROW0, the launch's constants. Clobbers NREC KB T SRC CNT PX PY CL0 CL1 FLG."""
    e, r, label, ins, mov, li = a.e, a.r, a.label, a.ins, a.mov, a.li
    label("do_text")
    e("    SETDP %s" % r("REC")); e("    MOV %s" % r("NREC")); ins("ADD", "REC", "C2")        # the count
    e("    CLR %s" % r("KB"))
    li("T", TEXT_MAX)
    e("    CMP %s, %s" % (r("NREC"), r("T")))
    e("    JNG tx_setup")
    mov("KB", "NREC"); ins("SUB", "KB", "T")                                                     # the surplus, skipped at the end
    mov("NREC", "T")
    label("tx_setup")
    mov("CNT", "ONE"); mov("PY", "ROW0"); e("    CLR %s" % r("CL0")); e("    CLR %s" % r("CL1")); li("FLG", TEXT_FLAGS)    # the same for every glyph: a launch clobbers only T and DP
    label("tx_loop")
    e("    CMP %s, %s" % (r("NREC"), r("ZERO")))
    e("    JMZ tx_done")
    e("    SETDP %s" % r("REC")); e("    MOV %s" % r("PX")); ins("ADD", "REC", "C2")
    mov("SRC", "REC"); ins("ADD", "REC", "C2"); ins("ADD", "REC", "C2")                          # SRC = the record's TILE word; REC on to the next record
    emit_launch(a, "t")
    e("    DEC %s" % r("NREC"))
    e("    JMR tx_loop")
    label("tx_done")
    li("T", TEXT_REC_BYTES); ins("MUL", "KB", "T"); ins("ADD", "REC", "KB")
    e("    RET")


    """The idle loop before the CPU says RUN: serve its tile uploads (the tile window at $0300 is keyed on the PPU's live bank/ID, so the
    PPU selects the tile, the CPU writes its 64 bytes, then tells us it is done). TILEREQ: 1 = CPU asks, 2 = selected, 3 = CPU done.
    Falls out at `idle_run`'s end once RUN is non-zero. `ctrl(name)` = the PPU address of a control word."""
    e, r, label, li = a.e, a.r, a.label, a.li
    label("idle_loop")
    a.ldw("T", ctrl("TILEREQ"))
    e("    CMP %s, %s" % (r("T"), r("ONE")))
    e("    JNZ idle_run")
    a.ldw("T2", ctrl("TILEBANK")); e("    SETTILEBANK %s" % r("T2"))
    a.ldw("T2", ctrl("TILEID")); e("    SETTILE %s, %d" % (r("T2"), 2))
    li("T2", 2); a.stw(ctrl("TILEREQ"), "T2")
    label("idle_wait_done")
    a.ldw("T", ctrl("TILEREQ")); li("T2", 3)
    e("    CMP %s, %s" % (r("T"), r("T2")))
    e("    JNZ idle_wait_done")
    a.stw(ctrl("TILEREQ"), "ZERO")
    e("    JMR idle_loop")
    label("idle_run")
    a.ldw("T", ctrl("RUN"))
    e("    CMP %s, %s" % (r("T"), r("ZERO")))
    e("    JMZ idle_loop")
