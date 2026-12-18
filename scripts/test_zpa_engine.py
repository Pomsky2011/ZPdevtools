#!/usr/bin/env python3
"""Tests for the APU BIOS sequencer engines: the assembly BIOS (ZPbootROM
apu/internalBIOS/engine.uas, "LLE") and the emulator's built-in C++ BIOS ("HLE").

Every case builds a ZPA pack, runs it through the zpsnd reference interpreter
(the golden behaviour, docs/apu/zpa.txt) and through both BIOSes on the real APU
core (ZeroPoint's test_zpa_engine harness), and requires the MMP register
writes to be identical, tick for tick. Scores are hand-encoded here so they can
exercise what the baker never emits (clamping, deep REP nesting, odd ops).

    python3 scripts/test_zpa_engine.py

Needs a built ZeroPoint (build/bin/test_zpa_engine, or set TEST_ZPA_ENGINE) and
the ZPbootROM checkout next to ZPdevtools (or set ZPBOOTROM).
"""

import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import zpsnd  # noqa: E402

ROOT = os.path.abspath(os.path.join(HERE, "..", ".."))
HARNESS = os.environ.get("TEST_ZPA_ENGINE") or os.path.join(ROOT, "ZeroPoint", "build", "bin", "test_zpa_engine")
BOOTROM = os.environ.get("ZPBOOTROM") or os.path.join(ROOT, "ZPbootROM")
APUASM_SRC = os.path.join(HERE, "..", "src", "apuasm.c")

OPS = zpsnd.OP_ARGS


def enc(events):
    """events: list of (delta, op, *args) -> score bytes."""
    out = bytearray()
    for ev in events:
        delta, op, args = ev[0], ev[1], ev[2:]
        if delta < 128:
            out.append(delta)
        else:
            out += bytes([0x80 | (delta >> 8), delta & 0xFF])
        out.append(op)
        assert len(args) == len(OPS[op]), (op, args)
        for kind, a in zip(OPS[op], args):
            if kind == "b":
                out.append(a)
            elif kind == "w":
                out += struct.pack(">H", a)
            else:
                out += struct.pack(">h", a)
    return bytes(out)


def offsets(events):
    """Byte offset of each event in the encoded score (for JUMP/JZ targets)."""
    pos, offs = 0, []
    for ev in events:
        offs.append(pos)
        pos += len(enc([ev]))
    return offs


class EngineTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        if not os.path.exists(HARNESS):
            raise unittest.SkipTest("build ZeroPoint's test_zpa_engine (or set TEST_ZPA_ENGINE)")
        cls.tmp = tempfile.mkdtemp()
        asm = os.path.join(cls.tmp, "apuasm")
        subprocess.run(["gcc", "-O1", "-o", asm, APUASM_SRC], check=True)
        cls.bios = os.path.join(cls.tmp, "bios.bin")
        r = subprocess.run([asm, os.path.join(BOOTROM, "apu", "internalBIOS", "launch.uas"), cls.bios],
                           capture_output=True, text=True)
        if r.returncode != 0:
            raise AssertionError("BIOS does not assemble:\n" + r.stderr)

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.tmp, ignore_errors=True)

    def check(self, score, ticks, mailbox=None, arom=b""):
        """Run both engines on `score` and require identical traces. `arom` = the cartridge's audio ROM windows (12 KiB each), for NOTEB."""
        pack_bytes = zpsnd.build_container(b"", b"", score, arom)
        pack = zpsnd.parse_container(pack_bytes)
        want = zpsnd.trace_score(pack, ticks, mailbox)
        path = os.path.join(self.tmp, "t.zpa")
        with open(path, "wb") as f:
            f.write(pack_bytes)
        mail = ["%d=%d" % kv for kv in sorted((mailbox or {}).items())]
        for name, bios in (("LLE (assembly BIOS)", self.bios), ("HLE (built-in BIOS)", "--hle")):
            r = subprocess.run([HARNESS, bios, path, str(ticks)] + mail, capture_output=True, text=True, timeout=120)
            self.assertEqual(r.returncode, 0, r.stderr)
            got = r.stdout.splitlines()
            self.assertEqual(want, got, "%s trace differs from the reference (%d vs %d writes)" %
                             (name, len(want), len(got)))
        return got

    # -- ops ------------------------------------------------------------

    def test_note_set_off_post(self):
        N, S, O, P = zpsnd.OP_NOTE, zpsnd.OP_SET, zpsnd.OP_OFF, zpsnd.OP_POST
        ev = [
            (0, N, 0, 0, 0x1000, 200, 100),
            (3, N, 0, 1, 0x1000, 200, 100),    # retrigger: stl 0 first, then the new address
            (2, S, 0, 0x2345, 7, 250),
            (2, S, 0, 0x2345, 7, 250),          # same values: no writes at all
            (1, P, 42),
            (1, N, 15, 255, 0x0800, 1, 2),      # channel 15, sample 255 ($7000 + 255*4 = $73fc)
            (4, O, 0),
            (1, O, 0),                          # already off: nothing to stop
            (2, O, 15),
            (2, zpsnd.OP_END),
        ]
        self.check(enc(ev), 40)

    def test_slides_and_clamping(self):
        N, PI, VO, PA = zpsnd.OP_NOTE, zpsnd.OP_PITCH, zpsnd.OP_VOL, zpsnd.OP_PAN
        ev = [
            (0, N, 1, 0, 0xFFF0, 250, 5),
            (0, PI, 1, 0x0020, 3),               # up past $FFFF: clamps
            (0, VO, 1, 0x0300, 3),               # 8.8 volume past 255: clamps
            (0, PA, 1, -0x0200, 4),              # pan below 0: clamps
            (8, N, 2, 3, 0x0010, 0, 255),
            (0, PI, 2, -0x0030, 2),              # pitch below 0
            (0, VO, 2, 0x00A5, 5),
            (0, PA, 2, 0x0101, 3),
            (6, zpsnd.OP_END),
        ]
        self.check(enc(ev), 30)

    def test_slide_replaced_mid_flight_and_cancelled_by_set(self):
        N, PI, S = zpsnd.OP_NOTE, zpsnd.OP_PITCH, zpsnd.OP_SET
        ev = [
            (0, N, 0, 0, 0x1000, 128, 128),
            (0, PI, 0, 0x0010, 20),
            (5, PI, 0, -0x0008, 10),              # replaces the running slide
            (4, S, 0, 0x1800, 128, 128),          # SET cancels slides
            (4, zpsnd.OP_END),
        ]
        self.check(enc(ev), 30)

    def test_rep_nesting_and_zero_count(self):
        N, M, R, PI = zpsnd.OP_NOTE, zpsnd.OP_MARK, zpsnd.OP_REP, zpsnd.OP_PITCH
        ev = [
            (0, N, 0, 0, 0x1000, 100, 100),
            (0, M),
            (1, PI, 0, 5, 1),
            (0, M),
            (1, PI, 0, 1, 1),
            (1, R, 2),                            # inner: 3 passes
            (1, R, 3),                            # outer: 4 passes
            (0, M),
            (1, R, 0),                            # REP 0: falls through at once
            (2, zpsnd.OP_END),
        ]
        self.check(enc(ev), 120)

    def test_rep_four_deep(self):
        N, M, R, PI = zpsnd.OP_NOTE, zpsnd.OP_MARK, zpsnd.OP_REP, zpsnd.OP_PITCH
        ev = [(0, N, 0, 0, 0x1000, 100, 100)] + [(0, M)] * 4 + [(1, PI, 0, 1, 1)] + \
             [(0, R, 1)] * 4 + [(1, zpsnd.OP_END)]
        self.check(enc(ev), 80)

    def test_jump_loop_and_mailbox_jumps(self):
        N, J, JZ, JEQ, PI, E = zpsnd.OP_NOTE, zpsnd.OP_JUMP, zpsnd.OP_JZ, zpsnd.OP_JEQ, zpsnd.OP_PITCH, zpsnd.OP_END
        head = [(0, N, 0, 0, 0x1000, 100, 100), (2, PI, 0, 1, 1)]
        # loop: pitch tick, JZ back while the mailbox is 0, then JEQ 5 to an alternate ending
        base = len(enc(head))
        body = [(1, PI, 0, 2, 1), (1, JZ, 0), (1, JEQ, 5, 0), (1, E)]
        offs = offsets(head + body)
        body[1] = (1, JZ, offs[2])               # to the first body event (PITCH)
        body[2] = (1, JEQ, 5, offs[len(head) + 3])   # on 5: jump to END
        self.assertEqual(base, offs[2])
        ev = head + body
        self.check(enc(ev), 60, {20: 3})          # 3: JEQ 5 not taken, falls to END
        self.check(enc(ev), 60, {20: 5})

    def test_wait_holds_until_the_mailbox(self):
        N, W, PI = zpsnd.OP_NOTE, zpsnd.OP_WAIT, zpsnd.OP_PITCH
        ev = [(0, N, 0, 0, 0x1000, 100, 100), (3, W), (2, PI, 0, 9, 2), (2, zpsnd.OP_END)]
        self.check(enc(ev), 80, {25: 1})
        self.check(enc(ev), 80, {0: 1})           # already non-zero: WAIT passes straight through

    def test_long_deltas(self):
        N, PI, P = zpsnd.OP_NOTE, zpsnd.OP_PITCH, zpsnd.OP_POST
        ev = [(0, N, 0, 0, 0x1000, 1, 1), (127, P, 1), (128, P, 2), (300, PI, 0, 1, 3), (1000, P, 3),
              (2000, zpsnd.OP_END)]
        self.check(enc(ev), 3500)

    def test_zero_delta_burst_on_all_channels(self):
        N, VO = zpsnd.OP_NOTE, zpsnd.OP_VOL
        ev = [(0, N, c, c, 0x1000 + c, 16 * c, 255 - c) for c in range(16)]
        ev += [(0, VO, c, 0x0010 * c - 0x40, 6) for c in range(16)]
        ev += [(7, zpsnd.OP_END)]
        self.check(enc(ev), 16)

    def test_noteb_selects_the_bank_right_before_its_stl_write(self):
        N, NB, O, S = zpsnd.OP_NOTE, zpsnd.OP_NOTEB, zpsnd.OP_OFF, zpsnd.OP_SET
        ev = [
            (0, NB, 0, 0, 0x1000, 200, 100, 3),    # bank 3 ...
            (0, NB, 1, 1, 0x1000, 200, 100, 7),    # ... and bank 7 in the same tick: each must be written before its own STL
            (0, NB, 2, 2, 0x1000, 200, 100, 3),
            (4, N, 0, 0, 0x1000, 200, 100),        # a plain NOTE retriggers channel 0: no bank write at all
            (2, NB, 0, 3, 0x0800, 9, 9, 0),         # bank 0 is a bank like any other
            (0, O, 2),                             # a NOTEB stopped in the tick it was queued writes nothing (not even its bank)
            (0, NB, 3, 4, 0x1000, 1, 1, 17),
            (0, O, 3),
            (3, NB, 3, 5, 0x1000, 1, 1, 17),
            (2, S, 3, 0x2000, 5, 5),               # a SET does not start anything: no bank
            (1, NB, 5, 0, 0x1000, 1, 1, 9),        # a NOTEB replaced by a plain NOTE in the same tick: the plain one starts, with no bank write
            (0, N, 5, 1, 0x1000, 1, 1),
            (3, zpsnd.OP_END),
        ]
        got = self.check(enc(ev), 30, arom=bytes(18 * 12288))
        self.assertEqual(sum(1 for l in got if " bank " in l), 5, "one bank write per NOTEB that really starts (seven are queued: one is stopped first, one is replaced by a plain NOTE first): " + "\n".join(got))

    # -- the tick clock ---------------------------------------------------

    def tick_period(self, score, ticks, arom=b""):
        """(min, mean, max) APU cycles of a tick, as the assembly BIOS ran it (the harness's --timing)."""
        path = os.path.join(self.tmp, "t.zpa")
        with open(path, "wb") as f:
            f.write(zpsnd.build_container(b"", b"", score, arom))
        r = subprocess.run([HARNESS, self.bios, path, str(ticks), "--timing"], capture_output=True, text=True, timeout=300)
        self.assertEqual(r.returncode, 0, r.stderr)
        m = re.search(r"tick period \(APU cycles\): n=\d+ min=(\d+) max=(\d+) avg=([\d.]+)", r.stderr)
        self.assertTrue(m, r.stderr)
        return int(m.group(1)), float(m.group(3)), int(m.group(2))

    IDEAL_TICK = 4250710 / 120    # APU cycles: 400 mixer samples

    def test_an_idle_tick_is_exactly_the_tick_period(self):
        """The ticks are kept by the mixer (the stream port's read pointer), not by counting cycles: a quiet score runs at 120 Hz to within a few cycles."""
        _, mean, _ = self.tick_period(enc([(0, zpsnd.OP_NOTE, 0, 0, 0x1000, 200, 100), (900, zpsnd.OP_POST, 1), (1, zpsnd.OP_END)]), 800)
        self.assertAlmostEqual(mean, self.IDEAL_TICK, delta=5, msg="mean tick of an idle score")

    def test_a_busy_score_keeps_the_same_average(self):
        """A note and three slides every tick make the work vary a lot, and the average tick stays 1/120 s (a fixed stall ran it 1-2% slow)."""
        N, PI, VO, PA = zpsnd.OP_NOTE, zpsnd.OP_PITCH, zpsnd.OP_VOL, zpsnd.OP_PAN
        ev = []
        for i in range(400):
            ch = i % 12
            ev += [(1, N, ch, i % 7, 0x1000 + 16 * i, 200, 100), (0, PI, ch, 0x0010, 3), (0, VO, ch, -0x0100, 4), (0, PA, ch, 0x0200, 2)]
        ev.append((1, zpsnd.OP_END))
        lo, mean, hi = self.tick_period(enc(ev), 410)
        self.assertGreater(hi - lo, 500, "the score really makes the ticks cost different amounts (else this tests nothing)")
        self.assertAlmostEqual(mean, self.IDEAL_TICK, delta=self.IDEAL_TICK * 0.0005, msg="mean tick of a busy score")

    def test_the_stream_port_is_given_back_reset(self):
        """The engine runs the stream port for its clock. After END it must be as a reset leaves it: off, full volume, no ring."""
        path = os.path.join(self.tmp, "end.zpa")
        with open(path, "wb") as f:
            f.write(zpsnd.build_container(b"", b"", enc([(0, zpsnd.OP_NOTE, 0, 0, 0x1000, 200, 100), (5, zpsnd.OP_END)])))
        r = subprocess.run([HARNESS, self.bios, path, "20", "--peek", "70:13"], capture_output=True, text=True, timeout=120)
        self.assertEqual(r.returncode, 0, r.stderr)
        m = re.search(r"peek \$0070: ([0-9a-f ]+)", r.stderr)
        self.assertTrue(m, r.stderr)
        regs = [int(x, 16) for x in m.group(1).split()]
        # CTRL STATUS BASE(2) SIZE(2) RDPTR(2) WRPTR(2) PITCH(2) VOL
        self.assertEqual(regs[0], 0, "CTRL: not enabled")
        self.assertEqual(regs[2:6], [0, 0, 0, 0], "BASE and SIZE cleared")
        self.assertEqual(regs[10:13], [0x00, 0x10, 0xFF], "PITCH $1000, VOL 255")

    def test_the_bank_is_selected_only_when_it_changes(self):
        NB = zpsnd.OP_NOTEB
        ev = [
            (0, NB, 0, 0, 0x1000, 9, 9, 4),
            (0, NB, 1, 1, 0x1000, 9, 9, 4),        # the same bank: already selected, no write
            (3, NB, 2, 2, 0x1000, 9, 9, 4),        # still the same, a tick later
            (0, NB, 3, 3, 0x1000, 9, 9, 6),
            (2, NB, 4, 4, 0x1000, 9, 9, 4),        # back to 4: written again
            (3, zpsnd.OP_END),
        ]
        got = self.check(enc(ev), 12, arom=bytes(18 * 12288))
        self.assertEqual([l.split()[-1] for l in got if " bank " in l], ["4", "6", "4"], "\n".join(got))

    def test_hle_without_an_audio_rom_treats_noteb_as_end(self):
        """$0A was an unknown op (= END) on revision 17, and a cartridge without an audio ROM must run exactly as it did there."""
        score = enc([(0, zpsnd.OP_NOTEB, 0, 0, 0x1000, 200, 100, 3), (5, zpsnd.OP_POST, 42), (1, zpsnd.OP_END)])
        path = os.path.join(self.tmp, "t.zpa")
        with open(path, "wb") as f:
            f.write(zpsnd.build_container(b"", b"", score))
        r = subprocess.run([HARNESS, "--hle", path, "20"], capture_output=True, text=True, timeout=120)
        self.assertEqual(r.stdout.splitlines(), ["t0000 END"], r.stderr)

    # -- scores streamed from the audio ROM -----------------------------

    @staticmethod
    def pad_to(score, length):
        """Extend `score` with zero-delta NOPs (2 bytes, or 3 with a long delta) to exactly `length` bytes."""
        need = length - len(score)
        out = bytearray(score)
        if need % 2:
            out += bytes([0x80, 0x00, zpsnd.OP_NOP])
            need -= 3
        assert need >= 0
        return bytes(out + bytes([0x00, zpsnd.OP_NOP]) * (need // 2))

    def check_audio(self, score, ticks, mailbox=None):
        arom = score + bytes(18 * zpsnd.AROM_WINDOW - len(score))
        pack_bytes = zpsnd.build_container(b"", b"", b"", arom, audio_score=True)
        want = zpsnd.trace_score(zpsnd.parse_container(pack_bytes), ticks, mailbox)
        path = os.path.join(self.tmp, "a.zpa")
        with open(path, "wb") as f:
            f.write(pack_bytes)
        mail = ["%d=%d" % kv for kv in sorted((mailbox or {}).items())]
        for name, bios in (("LLE (assembly BIOS)", self.bios), ("HLE (built-in BIOS)", "--hle")):
            r = subprocess.run([HARNESS, bios, path, str(ticks)] + mail, capture_output=True, text=True, timeout=120)
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertEqual(want, r.stdout.splitlines(), "%s trace differs from the reference" % name)
        return want

    @staticmethod
    def banks(trace):
        return [int(l.split()[-1]) for l in trace if " bank " in l]

    def test_audio_score_inside_one_window(self):
        score = enc([(0, zpsnd.OP_NOTEB, 0, 0, 0x1000, 200, 100, 5), (4, zpsnd.OP_POST, 7), (2, zpsnd.OP_END)])
        got = self.check_audio(score, 30)
        self.assertEqual(self.banks(got), [0, 5, 0], "score window, the note's bank, back to the score window")
        self.assertIn("t0004 POST  7", got)

    def test_audio_score_window_edge_at_every_byte_of_an_event(self):
        event = enc([(130, zpsnd.OP_NOTEB, 0, 0, 0x1234, 200, 100, 5)])
        self.assertEqual(len(event), 10)
        tail = enc([(3, zpsnd.OP_POST, 7), (2, zpsnd.OP_END)])
        for k in range(len(event) + 1):
            with self.subTest(bytes_before_the_edge=k):
                score = self.pad_to(b"", zpsnd.AROM_WINDOW - k) + event + tail
                got = self.check_audio(score, 160)
                self.assertEqual(self.banks(got), [0, 1, 5, 1])
                self.assertIn("t0133 POST  7", got)
                self.assertEqual(got[-1], "t0135 END")

    def test_audio_score_over_three_windows_with_a_wait(self):
        W = zpsnd.AROM_WINDOW
        score = enc([(0, zpsnd.OP_NOTEB, 0, 0, 0x1000, 9, 9, 10)])
        score = self.pad_to(score, W + 101)
        score += enc([(3, zpsnd.OP_NOTEB, 1, 1, 0x1000, 9, 9, 11), (2, zpsnd.OP_WAIT), (0, zpsnd.OP_POST, 3)])
        score = self.pad_to(score, 2 * W + 57)
        score += enc([(1, zpsnd.OP_NOTEB, 2, 2, 0x1000, 9, 9, 10), (2, zpsnd.OP_END)])
        got = self.check_audio(score, 80, {20: 1})
        self.assertIn(2, self.banks(got))
        self.assertTrue(got[-1].endswith(" END"))

    def test_loop_inside_one_window(self):
        score = enc([(0, zpsnd.OP_NOP), (3, zpsnd.OP_POST, 1), (2, zpsnd.OP_LOOP, 0, 0xD002)])
        got = self.check_audio(score, 28)
        self.assertEqual([l for l in got if "POST" in l], ["t%04d POST  1" % t for t in (3, 8, 13, 18, 23)])

    def test_loop_back_across_windows(self):
        W = zpsnd.AROM_WINDOW
        wait = enc([(1, zpsnd.OP_NOP)])             # splits the padding over ticks: one tick may not hold two windows of events
        score = enc([(0, zpsnd.OP_NOP)]) * 40
        target = len(score)
        score += enc([(2, zpsnd.OP_NOTEB, 0, 0, 0x1000, 9, 9, 9)]) + wait
        score = self.pad_to(score, W + 101) + wait
        score = self.pad_to(score, 2 * W + 33)
        score += enc([(4, zpsnd.OP_POST, 2), (3, zpsnd.OP_LOOP, 0, 0xD000 + target)])
        got = self.check_audio(score, 11 * 3 + 2)
        self.assertEqual([l for l in got if "POST" in l], ["t%04d POST  2" % t for t in (8, 19, 30)])
        self.assertEqual(self.banks(got), [0] + [9, 0, 1, 2, 0] * 3)

    def test_loop_window_edge_at_every_byte_of_the_loop(self):
        event = enc([(130, zpsnd.OP_LOOP, 0, 0xD002)])
        for k in range(len(event) + 1):
            with self.subTest(bytes_before_the_edge=k):
                head = enc([(0, zpsnd.OP_NOP), (0, zpsnd.OP_POST, 4)])
                score = self.pad_to(head, zpsnd.AROM_WINDOW - k) + event
                got = self.check_audio(score, 140)
                self.assertEqual([l for l in got if "POST" in l], ["t0000 POST  4", "t0130 POST  4"])

    def test_loop_is_end_outside_an_audio_score(self):
        score = enc([(2, zpsnd.OP_LOOP, 0, 0xD000), (1, zpsnd.OP_POST, 9), (1, zpsnd.OP_END)])
        self.assertEqual(self.check(score, 20), ["t0002 END"])
        self.assertEqual(self.check(score, 20, arom=bytes(12288)), ["t0002 END"])

    # -- the real thing -------------------------------------------------

    def test_the_jingle(self):
        score = os.path.join(BOOTROM, "apu", "jingle", "jingle.zps")
        if not os.path.exists(score):
            self.skipTest("no jingle.zps")
        samples, comp = zpsnd.parse_zps(open(score).read(), os.path.dirname(score))
        stl, sst, arom = zpsnd.bake_banks(samples)
        sc, _ = comp.encode()
        for mb in ({700: 1}, {431: 2}, {}):
            ticks = (max(mb) + 60) if mb else 500
            self.check(sc, ticks, mb)


if __name__ == "__main__":
    unittest.main()
