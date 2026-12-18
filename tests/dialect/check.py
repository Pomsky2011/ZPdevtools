#!/usr/bin/env python3
"""cpuasm dialects (docs/cpu/dialects.md): every row of forms.txt, written in the native, clean, Intel and AT&T syntax, must assemble to the same bytes.

    python3 tests/dialect/check.py [CPUASM]

forms.txt has "native || clean || intel || att" per row; a row beginning with "!" is a block whose lines are separated by " ; ". The dialect is chosen with
--syntax. The check also asserts the table covers every mnemonic cpuasm registers (or says why not), so a new instruction cannot be forgotten, and that the
dialects refuse what they must (errors.txt cases below, in this file).
"""
import os
import re
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, "..", ".."))
CPUASM = sys.argv[1] if len(sys.argv) > 1 else os.path.join(ROOT, "executables", "cpuasm")
DIALECTS = ["native", "clean", "intel", "att"]

fails = 0
tmp = tempfile.mkdtemp()


def assemble(syntax, lines, extra=()):
    """-> (bytes or None, stderr)"""
    src = os.path.join(tmp, "t.asm")
    out = os.path.join(tmp, "t.bin")
    with open(src, "w") as f:
        f.write(".org $8000\nloop:\n")
        for l in lines:
            f.write(l + "\n")
    if os.path.exists(out):
        os.remove(out)
    r = subprocess.run([CPUASM, "--syntax", syntax] + list(extra) + [src, out], capture_output=True, text=True)
    if r.returncode != 0 or not os.path.exists(out):
        return None, (r.stderr + r.stdout).strip()
    return open(out, "rb").read(), ""


def bad(msg):
    global fails
    fails += 1
    print("  FAIL:", msg)


rows = []
for n, raw in enumerate(open(os.path.join(HERE, "forms.txt")), 1):
    raw = raw.rstrip("\n")
    if not raw.strip() or raw.lstrip().startswith("#"):
        continue
    block = raw.startswith("!")
    if block:
        raw = raw[1:]
    cols = [c.strip() for c in raw.split(" || ")]
    if len(cols) != 4:
        bad("forms.txt:%d: expected 4 columns, got %d" % (n, len(cols)))
        continue
    rows.append((n, [[x.strip() for x in c.split(" ; ")] if block else [c] for c in cols]))

print("== %d rows x 4 dialects" % len(rows))
for n, cols in rows:
    want, err = assemble("native", cols[0])
    if want is None:
        bad("forms.txt:%d native does not assemble: %s  (%s)" % (n, cols[0], err.splitlines()[0] if err else ""))
        continue
    for name, lines in zip(DIALECTS[1:], cols[1:]):
        got, err = assemble(name, lines)
        if got is None:
            bad("forms.txt:%d %s does not assemble: %s  (%s)" % (n, name, " ; ".join(lines), err.splitlines()[-1] if err else ""))
        elif got != want:
            bad("forms.txt:%d %s gives %s, native %s gives %s: %s" % (n, name, got.hex(), " ; ".join(cols[0]), want.hex(), " ; ".join(lines)))

# ---- which native mnemonics the table covers ----
src = open(os.path.join(ROOT, "src", "cpuasm.c")).read()
registered = sorted(set(re.findall(r'INST\("(\w+)"', src)))
used = set()
for n, cols in rows:
    for l in cols[0]:
        used.add(l.split()[0].upper())
# aliases of an opcode that has another name registered, and the ones the dialects do not need a row for
alias = {"STP", "KIL", "INT", "SWI", "EOR", "XOR", "POPF", "BRL", "PER", "PEA", "RET", "DIV", "MUL", "LOOP", "SEI", "BLT", "BNE", "BPL", "BCC", "BVC"}
missing = [m for m in registered if m not in used and m not in alias]
if missing:
    bad("forms.txt has no row for: " + " ".join(missing))
else:
    print("  ok: every mnemonic cpuasm registers is covered by a row, or is an alias or a pass-through (%d of %d in rows)" % (len(used & set(registered)), len(registered)))

# ---- width tracking ----
print("== widths")
def expect_error(name, syntax, lines, needle, extra=()):
    got, err = assemble(syntax, lines, extra)
    if got is not None:
        bad("%s: assembled, expected an error mentioning %r" % (name, needle))
    elif needle not in err:
        bad("%s: error does not mention %r: %s" % (name, needle, err))

def expect_bytes(name, syntax, lines, want, extra=()):
    got, err = assemble(syntax, lines, extra)
    if got is None:
        bad("%s: %s" % (name, err))
    elif got.hex() != want:
        bad("%s: got %s, want %s" % (name, got.hex(), want))

expect_error("ax with M=1", "intel", ["mov ax, 0x1234"], "ax is 16-bit but the M flag says 8-bit")
expect_error("al with M=0", "intel", ["rep 0x20", "mov al, 5"], "al is 8-bit but the M flag says 16-bit")
expect_error("si with X=1", "intel", ["mov si, 0x1234"], "si is 16-bit but the X flag says 8-bit")
expect_error("AT&T ax with M=1", "att", ["movw $0x1234, %ax"], "ax is 16-bit")
expect_bytes("rep then ax", "intel", ["rep 0x30", "mov ax, 0x1234"], assemble("native", ["REP #$30", "LDA #$1234"])[0].hex())
expect_bytes(".a16 says the flags are 16-bit", "intel", [".a16", "mov ax, 0x1234"], assemble("native", ["REP #$30", "LDA #$1234"])[0].hex()[4:])
expect_bytes(".autowidth inserts REP", "intel", [".autowidth on", "mov ax, 0x1234"], assemble("native", ["REP #$20", "LDA #$1234"])[0].hex())
expect_bytes("--autowidth", "intel", ["mov ax, 0x1234"], assemble("native", ["REP #$20", "LDA #$1234"])[0].hex(), ["--autowidth"])
expect_bytes(".autowidth then back to 8 bits", "intel", [".autowidth on", "mov ax, 0x1234", "mov al, 5"], assemble("native", ["REP #$20", "LDA #$1234", "SEP #$20", "LDA #$05"])[0].hex())
expect_bytes("sep/rep from native lines are followed", "intel", ["n.rep #$20", "mov ax, 0x1234"], assemble("native", ["REP #$20", "LDA #$1234"])[0].hex())

# ---- what is refused, and why ----
print("== refusals")
expect_error("es:", "intel", ["mov al, es:[0x10]"], "no es:")
expect_error("store a constant", "intel", ["mov [bp+4], 5"], "only constant that can be stored")
expect_error("pop si", "intel", ["pop sil"], "no PLX")
expect_error("direct page too big", "intel", ["mov al, [bp+300]"], "0-255")
expect_error("shift by 2", "intel", ["shl al, 2"], "exactly 1")
expect_error("bp and sp", "intel", ["mov al, [bp+sp+4]"], "cannot both")
expect_error("two values", "intel", ["mov al, [4+5]"], "two values")
expect_error("clean z: too big", "clean", ["lda z:$1234"], "z:")
expect_error("memory to memory", "intel", ["mov [bp+4], [bp+5]"], "memory to memory")

# ---- the pieces that are not instructions ----
print("== labels, directives, mixing")
expect_bytes("a label on a dialect line", "intel", ["spot: mov al, 5", "jmp spot"], assemble("native", ["spot: LDA #$05", "BRA spot"])[0].hex())
expect_bytes(".byte in a dialect", "att", [".byte 1, 2", "movb $5, %al"], assemble("native", [".byte 1, 2", "LDA #$05"])[0].hex())
expect_bytes("n. escape", "intel", ["n.lda #$05"], assemble("native", ["LDA #$05"])[0].hex())
expect_bytes(".syntax switches the rest of the file", "native", [".syntax intel", "mov al, 5", ".syntax native", "LDA #$06"], assemble("native", ["LDA #$05", "LDA #$06"])[0].hex())
expect_bytes("comments", "intel", ["mov al, 5 ; five", "; nothing"], assemble("native", ["LDA #$05"])[0].hex())
expect_bytes("AT&T comments", "att", ["movb $5, %al # five"], assemble("native", ["LDA #$05"])[0].hex())
expect_bytes("equate as a direct page offset", "intel", [".equ var $10", "mov al, [bp+var]"], assemble("native", ["LDA $10"])[0].hex())

if fails:
    print("FAILED: %d" % fails)
    sys.exit(1)
print("all ok")
