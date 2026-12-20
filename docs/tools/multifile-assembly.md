# Multi-file assembly

All three assemblers support `.include`, which assembles another file at that point. All labels are global, so a project is
one flat namespace: prefix names (`gfx_draw`, `math_add`) to avoid clashes.

## cpuasm

```asm
.org $8000
.include "math_lib.asm"
.include "hardware.asm"

main:
    REP #$30
    LDA #$0042
    LDX #$0008
    JSR add_func
```

`examples/cpu/main_multifile.asm` is a working project (`math_lib.asm`, `hardware.asm`, `main_multifile.asm`). Build it from
its own directory:

```sh
cd examples/cpu
../../executables/cpuasm main_multifile.asm main.bin
```

What to know:

- **Includes are looked up next to the file that contains the `.include`**, then in the working directory. So
  `cpuasm examples/cpu/main_multifile.asm` works from the repository root. A missing file is `Cannot open input file: name`,
  followed by an `Undefined label` for everything it would have defined.
- **Includes nest** (16 deep at most; a file that includes itself is an error), with the same lookup for each path.
- **Labels are global and forward references work** (two passes).
- **A duplicate label is an error**, so including a file twice fails (`Duplicate label: name`): include each file once. There
  are no include guards.
- **`.org` is one origin shared by everything.** An `.org` inside an included file moves the position for the rest of the
  output, and padding goes in when it moves forward.
- **`.BANKSEG n` writes code into bank n's own image.** `.BANKSEG 1` switches the output to a second 64 KiB image (starting at
  `$0000` unless `.org` says otherwise inside it), `.BANKSEG 0` returns to the main one, and labels defined meanwhile carry
  that bank (so `CALL label` and `JMP >label` get the right 24-bit address). Each bank that has code is written next to the
  output, `game.bin` -> `game.bank01.bin` (`game.bank01.bin` for any output name ending in `.bin`, `name.bankNN.bin` otherwise), and
  `game.bin.segs` holds the matching `zplink` arguments on one line (`--cpu game.bank01.bin@0x018000 ...`; removed when no bank but 0
  has code). `.BANK n` (no SEG) keeps its old meaning: label bank only, one flat output.
- **`JSRF label` calls a near routine in another bank.** It assembles as `CALL __far_label` + `NOP`, and a 4-byte stub `JSR label` /
  `RTL` is put at the end of the bank `label` is in. `zpcc` uses it for far functions calling bank-0 code and the runtime.
- **`.equ NAME value`** defines a constant (it must come before its first use).
- No macros, no conditional assembly, no search path (`-I`).

## apuasm

`.include "f.uas"` takes a path **relative to the including file**, so it works from any directory:

```text
.include "lib/a.uas"        ; found relative to this file
```

and an included file's own includes are relative to it. `.org` pads with zero words up to the address (never backward),
and `.rp` declares the page the next jumps are in ([../apu/programming-guide.md](../apu/programming-guide.md)).

## ppuasm

No `.include` and no other directives. A larger PPU program is generated, as the layers microcode is by
`ucode/layers/gen_layers.py`.
