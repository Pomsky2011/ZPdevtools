# Assembly dialects

`cpuasm` reads four spellings of the same instruction set. The **native** one (SNES-style: `LDA $04`, `LDA !$1234`) is the default and does not change. The other three
are **front ends**: each line is translated to native text before the assembler sees it, so a dialect can only say what the native syntax can say. **The bytes of a program
are the same in every dialect**, and `tests/dialect/check.py` assembles one row of `tests/dialect/forms.txt` in all four and compares them.

| Dialect | Looks like | For |
|---------|------------|-----|
| `native` | `LDA $04` `LDA !$1234` `LDA >$800200,X` | the existing code, the Boot ROM, the SDK's `.asm` |
| `clean` | `lda z:$04` `lda $1234` `lda f:$800200,x` | the same mnemonics with the address size written down |
| `intel` | `mov al, [bp+4]` `mov al, ds:[0x1234]` `mov al, far [0x80:0x0200+si]` | x86 habits (NASM/MASM style) |
| `att` | `movb 4(%bp), %al` `movb %ds:0x1234, %al` `movb far 0x800200(,%si), %al` | GNU `as` habits |

Choose one with `cpuasm --syntax intel file.asm out.bin`, or inside a file with `.syntax intel` (it applies to the rest of that file; an `.include`d file starts in the
command line's dialect, and the including file's dialect comes back when it ends). Labels, `.org`, `.byte`, `.equ`, `.include` and comments (`;`, and `#` in `att`) work
in every dialect. Any **native mnemonic** that has no spelling of its own (`wai`, `rtl`, `pea`, `brl`, `mvn`, `sdb`, `cop`...) still works, with its operand in the dialect's
syntax; **`n.` in front of a mnemonic** (`n.shl x`) passes the line through as native text.

```cpuasm syntax=intel
; one program, two dialects in one file
.org $8000
start:
        sep   0x30
        mov   al, [bp+4]          ; direct page
        mov   ds:[0x1234], al     ; DB-relative absolute
        .syntax native
        LDA   #$05
```

## Registers

| Native | Intel | AT&T | Notes |
|--------|-------|------|-------|
| `A` | `ax` (16-bit) / `al` (8-bit) | `%ax` / `%al` | width is the **M** flag |
| `X` | `si` / `sil` | `%si` / `%sil` | width is the **X** flag |
| `Y` | `di` / `dil` | `%di` / `%dil` | |
| `D` | `bp` | `%bp` | the direct page register |
| `SP` | `sp` | `%sp` | |
| `DB` | `ds` | `%ds` | the data bank |
| `PB` | `cs` | `%cs` | the program bank (only `push cs`) |

There is no `es`, `ss`, `fs` or `gs`: a prefix other than `ds:` is an error.

### Widths are checked

The register name says how wide the register is, so the assembler checks it against what the M and X flags are **at that point in the file**. It follows `rep` and `sep`
(in any dialect), and `.a16` `.a8` `.i16` `.i8` set the belief by hand, for example after a jump the assembler cannot follow. It starts each pass in the reset state, 8-bit.
A mismatch is an error:

```
error: ax is 16-bit but the M flag says 8-bit here (use al, or rep/sep, or .a16, or .autowidth on)
```

`.autowidth on` (or `--autowidth`) makes it insert the `REP`/`SEP` instead. That costs cycles and changes what a branch to the line does, so it is opt-in; `.autowidth off` turns it
off. `mov si, ax` and the other register transfers are not checked (they move what the flags say).

```cpuasm syntax=intel
.org $8000
        rep   0x30                ; A, X and Y are 16-bit now
        mov   ax, 0x1234
        mov   si, 0x5678
        sep   0x20
        mov   al, 5
```

## Memory operands

| Meaning | Native | Intel | AT&T |
|---------|--------|-------|------|
| direct page `$04` (+ `D`) | `LDA $04` | `[bp+4]` | `4(%bp)` |
| direct page indexed | `LDA $04,X` | `[bp+si+4]` | `4(%bp,%si)` |
| DB-relative absolute | `LDA !$1234` | `[0x1234]` or `ds:[0x1234]` | `0x1234` or `%ds:0x1234` |
| absolute indexed | `LDA $1234,X` | `[0x1234+si]` | `0x1234(,%si)` |
| 24-bit address | `LDA >$800200` | `far [0x800200]` or `far [0x80:0x0200]` | `far 0x800200` |
| stack relative | `LDA $04,S` | `[sp+4]` | `4(%sp)` |
| pointer, `(dp)` | `STA ($04)` | `[[bp+4]]` | `*4(%bp)` |
| pointer, `(dp,X)` | `STA ($04,X)` | `[[bp+si+4]]` | `*4(%bp,%si)` |
| pointer, `(dp),Y` | `STA ($04),Y` | `[[bp+4]+di]` | `*4(%bp)(%di)` |
| 24-bit pointer, `[dp]` / `[dp],Y` | `LDA [$04]` | `far [[bp+4]]` / `far [[bp+4]+di]` | `far *4(%bp)` |
| `(n,S),Y` | `LDA ($04,S),Y` | `[[sp+4]+di]` | `*4(%sp)(%di)` |

In `intel` and `att` **a number in a plain address is always absolute** (the `!` trap, where a small address silently became direct page, does not exist): direct page is
the one with `bp`. `clean` says the same with prefixes: **`z:`** direct page (a number 0-255), **`a:`** absolute, **`f:`** 24-bit, and with no prefix a small number is
absolute. A displacement is a number, an `.equ` constant or (for absolute and far) a label; `[0x1000+4]` is two values and is an error, so write `0x1004`.

## Instructions

Operands go destination first in `intel` and `clean`'s native order, and **source first in `att`**; `att` instructions may carry a `b`, `w` or `l` suffix, which is ignored
(the register or the flags decide the width). The constants an instruction writes are immediate (`#`) in `intel` and `att` (`$` there) without a `#`.

| Native | Intel | Notes |
|--------|-------|-------|
| `LDA` `LDX` `LDY` | `mov ax, x` `mov si, x` `mov di, x` | `x` is memory or a constant |
| `STA` `STX` `STY` | `mov x, ax` ... | |
| `STZ` | `mov x, 0` | the only constant that can be stored to memory |
| `TAX` `TAY` `TXA` `TYA` `TXY` `TYX` | `mov si, ax` `mov di, ax` `mov ax, si` `mov ax, di` `mov di, si` `mov si, di` | |
| `TCD` `TDC` `TCS` `TSC` | `mov bp, ax` `mov ax, bp` `mov sp, ax` `mov ax, sp` | move all 16 bits whatever M is |
| `SDB #n` | `mov ds, n` | the only way to change `DB` |
| `ADC` `SBC` | `adc ax, x` `sbb ax, x` | carry in, as on the CPU |
| `CLC`+`ADC`, `SEC`+`SBC` | `add ax, x` `sub ax, x` | **two instructions**: the carry is set up first, and the flags it leaves are the CPU's |
| `AND` `ORA` `XOR` | `and ax, x` `or ax, x` `xor ax, x` | |
| `CMP` `CPX` `CPY` | `cmp ax, x` `cmp si, x` `cmp di, x` | |
| `BIT` | `test ax, x` | the CPU's `BIT`, not x86's `test` |
| `INC A` `INX` `INY` `INC m` | `inc ax` `inc si` `inc di` `inc [m]` | `dec` likewise |
| `ASL` `LSR` `ROL` `ROR` `RCL A` | `shl` `shr` `rol` `ror` `rcl` `ax, 1` | by exactly 1; `shl si, 1` is `SHL X` |
| `PHA` `PHX` `PHY` `PHD` `PHB` `PHK` `PHP` | `push ax` `si` `di` `bp` `ds` `cs`, `pushf` | |
| `PLA` `PLP` | `pop ax`, `popf` | there is no `PLX` `PLY` `PLD` `PLB`: `pop si` is an error that says so |
| `PUSH #n` / `PEI (dp)` | `push 0x1234` / `push [bp+4]` | |
| `BRA label` | `jmp label` | **near**: `PB:addr`, the safe one (native `JMP addr` goes through `DB`) |
| `JML label` | `jmp far label` (AT&T `ljmp`) | |
| `JSR label` | `call label` | `PB:addr` |
| `CALL label` | `call far label` (AT&T `lcall`) | pairs with `RTL`, not `RET`, and returns one byte late (see [instructions.md](instructions.md)) |
| `JMP (addr)` `JMP (addr,X)` `JMP [addr]` | `jmp [[addr]]` `jmp [[addr+si]]` `jmp far [[addr]]` | after a jump or call `[x]` is already the pointer (the way x86 reads it) |
| `BEQ BCS BMI BVS BGE` | `je jz`, `jc jb jnae`, `js`, `jo`, `jge jnl` | `BNE BPL BCC BVC` as `jne jnz`, `jns`, `jnc jae jnb`, `jno` |
| `RTS` `RTL` `RTI` | `ret` `retf` `iret` | **`ret` is `RTS`.** The native `RET` (a different opcode that pulls what `RTI` does) is `n.ret` |
| `CLC` `SEC` `CLD` `SED` | `clc` `stc` `cld` `std` | |
| `SEI` `CLI` | **`cli` `sti`** | x86's names: `cli` *disables* interrupts, so it is `SEI` |
| `NOP` `HLT` | `nop` `hlt` | `hlt` is the CPU's stop (`$FF`), not x86's wait: `wai` is `WAI` |
| `COP #n` `BRK #n` `INT #n` | `int n` (also `cop`, `brk`) | `INT` is already an alias of `COP` |
| `REP #n` `SEP #n` `LOOP #n` | `rep n` `sep n` `loop n` | a bare number is the immediate |
| `MVN` `MVP` | `mvn src, dst` `mvp src, dst` | the banks, in the native order in every dialect |

An instruction the CPU has no mode for is refused by the native assembler as it always was (`Unknown instruction or addressing mode: LDA ($04)`).

## Differences from real x86 and GNU `as`, on purpose

- There are no `eax`, no `[bx]`, no `lea`, no `xchg`, no `loop` with `cx`, and no 8086 segmentation: `ds:` is the one segment, the data bank.
- `cli`/`sti` follow the x86 meaning (`cli` = interrupts off), which is the opposite polarity of the native `CLI`/`SEI` names. When you read a mixed file, that is the trap.
- `add` and `sub` are two instructions and `cmp si, x` is `CPX`: the Intel names stand for the nearest native thing, not for the x86 flags.
- `jmp label` is the near jump. A program that relies on native `JMP addr` (through `DB`) writes `n.jmp addr`.

## `clean`

The clean dialect keeps the native mnemonics and changes only the operand: `z:` / `a:` / `f:` as above, no `!` and `>` needed, and **`jmp` is the near jump** (`BRA`; `jmp (ptr)`
and `jml` are unchanged).

```cpuasm syntax=clean
.org $8000
        lda   z:$04        ; direct page
        lda   $04          ; absolute (DB:$0004), not direct page
        lda   $1234,x
        lda   f:$800200
        jmp   done
done:   rts
```
