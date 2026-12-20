# zpcc — clang/LLVM C compiler for the DEF88186

`zpcc` is the modern companion to `def88186cc`. Where `def88186cc` is a small,
self-contained, DOS-portable compiler, `zpcc` leans on a full **clang/LLVM**
front end for fast, standards-accurate parsing, then lowers the resulting LLVM
IR to DEF88186 assembly that `cpuasm` accepts.

```
input.c ──clang(--target=msp430 -emit-llvm -O0)──▶ input.ll
input.ll ──zpcc backend──▶ input.asm ──cpuasm──▶ input.bin
```

## Why MSP430?

DEF88186 is not a real LLVM target, so `zpcc` never uses LLVM's code generator.
It only uses clang's **front end** and the **MSP430 data layout**, which happens
to be an exact model of the DEF88186 programming model:

- 16-bit `int`
- 16-bit pointers
- little-endian

`zpcc` walks the IR itself and emits DEF88186 mnemonics.

## Building

Requires an LLVM/clang development install (`llvm-config` on `PATH`). Tested with
LLVM 22.

```bash
make            # produces ./zpcc
```

## Usage

```bash
./zpcc program.c -o program.asm      # C  → DEF88186 assembly
./zpcc program.ll -o program.asm     # LLVM IR → assembly (skips clang)
./zpcc program.c --emit-llvm --keep-ll   # inspect the intermediate IR
../executables/cpuasm program.asm program.bin
```

| Option | Meaning |
|--------|---------|
| `-o <file>` | Output assembly file (default `<input>.asm`) |
| `-O<n>` | clang front-end optimization level (default `0`) |
| `--emit-llvm` | Emit the intermediate `.ll` and stop |
| `--keep-ll` | Keep the intermediate `.ll` |
| `--no-icall-slot` | Do not define the shared `icall_target` slot (see "Several C files") |
| `--bank N` | Every function this file defines is a far function in cartridge bank N, 0-127 (see "Code in other banks") |

### Several C files

`zpcc` takes **one** `.c` file per run and writes one `.asm`; you
put a program together by `.include`-ing the `.asm` files in one image. Labels are global, so each module must define each label once, and
every `zpcc` module defines `icall_target`, the slot indirect (function pointer) calls go through. Compile **all but one** module with
`--no-icall-slot`:

```sh
zpcc lib.c  -o lib.asm            # defines icall_target
zpcc main.c -o main.asm --no-icall-slot
```

A module compiled with the flag still uses `icall_target`, so linking it without a module that defines it is an assembler error (undefined
label), never a silent miscompile. Alternatively `#include` the other `.c` files from one main file and compile that. Test:
`tests/cc/multifile_check.sh`. (`def88186cc` handles this its own way: see `c_compiler/README.md`.) Giving `zpcc` more than one input file is an error.

> `-O1` and `-O2` work: the whole regression suite passes at `-O2` at every level, and the
> optimised code is smaller and 1.7-2.3x faster in the layers tests (counted in emulator run time). The backend still
> keeps every value in a frame slot, so what you gain is the optimiser deleting and merging work (constant folding,
> inlining, dead code, min/max/abs), not register allocation. The default stays `-O0`: add `-O2` to try it.
> What the optimised IR needed, all in `zpcc.cpp`: the `llvm.smin/smax/umin/umax/abs/usub.sat/uadd.sat` intrinsics
> (16-bit; min/max also 32-bit); constant integer-to-pointer arithmetic folded to numbers; frame slots shared between
> values that are never live together (a liveness pass, so a long function no longer overflows the 255-byte frame);
> parallel copies for PHIs that read each other; narrow integers (i1..i15) kept canonical (masked after add/sub/mul/shl,
> sign-extended for signed compares, shifts and division); and a 64-bit constant store as four words.
> Levels: `-O0` (default), `-O1`, `-O2`, `-O3`, `-Os`, `-Oz`; anything else is an error (it used to become `-O0` silently).
> clang's hoisted copy of a local initialiser (`char s[] = "hi"`, a private `__const.*` global) is copied into the frame on
> function entry, and a ROM table handed to a read-only, non-capturing callee parameter is copied at the call site.
> Test: `tests/cc/opt_check.sh`.

## Supported IR subset

`alloca`, `load`, `store`, `getelementptr`, `add`/`sub`/`mul`/`[us]div`/`[us]rem`,
`and`/`or`/`xor`, `shl`/`lshr`/`ashr`, `icmp`, `br`, `switch`, `ret`, `call` (including `llvm.memcpy` and
`llvm.memset`), `zext`/`sext`/`trunc`/`bitcast`/`ptrtoint`/`inttoptr`, `select`, and read-only
integer/array/struct globals. Anything else is reported with a clear diagnostic, the exit status is non-zero and no
output file is left behind.

## Memory model

A pointer is a 16-bit offset into **bank $80**, the bank that holds the stack and all data. Every load and store through
one is `LDA`/`STA $800000,X` (bytes in 8-bit mode, a `long` as two words), which does not depend on the data bank
register. Locals, arrays and structs live in the stack frame; `def88186cc` uses the same model and the same struct layout
(clang's 16-bit data layout), so the two toolchains agree on both.

Globals are **ROM** (bank $00 in a cartridge, wherever the code was assembled):

- a global can be **read by name**: indexed in place (`table[i]`), through struct members, or copied into a local array
  (`memcpy` from a constant initialiser is how `int a[4] = {1,2,3,4}` works);
- its **address cannot be used as a pointer value** (passing it, storing it, comparing it, `"text"` as a `char *`): it
  would be mistaken for a bank-$80 address. That is an error, not wrong code;
- it **cannot be written**: there is no writable data segment yet. A store is an error.

## Known limitations

- **Not machine-optimized.** Every SSA value gets its own stack slot, so `-O0` IR produces verbose (but correct) code.
  A function whose frame, with its temporaries, passes **255 bytes** is an error (`n,S` has a one-byte operand; the
  assembler now rejects what it cannot encode instead of truncating it): split it up or use smaller arrays.
- No `memmove`, no integers wider than 32 bits, no floating point, no varargs, no struct values (by-value copy, passing
  or returning); an indirect call through a function pointer carries at most one argument.
- Plain `char` follows clang's MSP430 default; use `signed char` / `unsigned char` when it matters.

## Testing

`tests/cc/run.sh zpcc` compares it with gcc in the emulator, `FUZZ_CC=zpcc python3 tests/cc/fuzz_ops.py N SEED` and
`FUZZ_CC=zpcc FUZZ_SMALL=1 python3 tests/cc/fuzz_mem.py N SEED` fuzz it against reference models, and
`python3 tests/cc/zpcc_reject_tests.py` checks every refusal above.

## Examples

See `examples/`:

- `factorial.c` — recursion, `if`, `for` loop
- `boolean.c` — `bool`, pointers, array indexing (`arr[i]`)

```bash
./zpcc examples/factorial.c && ../executables/cpuasm examples/factorial.asm factorial.bin
```
