# Compiler regression tests

`run.sh` compiles every `t*.c` three ways and compares what each records:

* with the host **gcc** (`-DHOST`) - the reference, so the expected values are real C semantics;
* with **zpcc** and with **def88186cc** (`-DZP_CC_DOS`), run in the emulator through ZeroPoint's `zp_run_c`.

```sh
make -C llvm_compiler && make -C c_compiler          # build the compilers
(cd ../ZeroPoint/build && make zp_run_c)             # the emulator half
tests/cc/run.sh                  # all tests, both compilers
tests/cc/run.sh dos -- tests/cc/t04_long.c           # one compiler, one test
BOOT=../ZPbootROM/build/bootrom.bin tests/cc/run.sh  # also the tests that need the real boot ROM (COP services)
```

Tests call `rec(v)` / `rec32(v)` (`rec.asm`) to record results. Keep them inside 16-bit `int` /
32-bit `long` range with no overflow so the host's wider `int` agrees. SDK tests that can't run on
the host carry `/* EXPECT: ... */`; tests that need the boot ROM carry `/* NEEDS: boot */`.

| Test | Covers |
|------|--------|
| `t01_calls` | calls, nesting, recursion, up to 8 arguments, locals, modified parameters |
| `t02_ops` | operators, loops, conditionals, short-circuit logic |
| `t03_runtime_ops` | every 16-bit operator behind a call (so nothing folds), signed/unsigned compares, signed divide |
| `t04_long` | 32-bit arithmetic, compares, shifts, widening/narrowing, register-pair arguments and returns |
| `t05_sdk` | the C SDK driving real peek/poke and DMA |
| `t06_cop` | every COP signature through `zp_cop.h` |
| `t07_loops` | counted/nested/zero-trip loops, `continue`, `break`, calls in loops |
| `t08_narrow` | `char`/`short` stores, casts, parameters, returns |
| `t09_arrays` | local arrays: indexing, initialisers, 2-D, char/long elements, array parameters |
| `t10_pointers` | `&`, `*`, `p[i]`, pointer arithmetic/comparison, pointers to pointers, pointer parameters and results |
| `t11_structs` | structs and unions: members, nesting, member arrays, arrays of structs, `->`, initialisers |
| `t12_scope_promo` | block scoping and the integer promotions |
| `t13_u16_semantics` | 16-bit unsigned semantics (expected values listed in the file, a 32-bit host would disagree) |

`multifile_check.sh` (sources in `multifile/`) checks that a program of several modules assembles and runs under both compilers: zpcc with all but one
module compiled `--no-icall-slot`, def88186cc with `--no-temp-slot` (or several files in one run); that the default output still defines the slot
once; and that zpcc refuses two input files in one run.

`ZPCC_FLAGS=-O2 tests/cc/run.sh zpcc` runs every test with zpcc at that optimisation level (also accepted by `fuzz_ops.py` and `fuzz_mem.py`
with `FUZZ_CC=zpcc`); `opt_check.sh` does it for -O2 and -O1. `t21_optimised` holds what only an optimiser produces: min/max/abs and
saturating patterns, i8 arithmetic and signed compares, PHI swaps, a constant array initialiser and a function with more temporaries than a
255-byte frame holds without slot sharing (it fails at -O0 on a zpcc without slot sharing).

`farbank_check.sh` (sources in `farbank/`) checks zpcc's far functions (code in other cartridge banks): `RTL`/`CALL`+`NOP`/`JSRF`, the stack-argument
offset (one more than near), `--bank N`, that a program with banks 0-3 assembles into per-bank images, and the refusals (far `main`, a far function
calling a near one with stack arguments, function pointers, a bad section). It reads the generated assembly: the emulator's `zp_run_c` runs one flat
image, so the run itself (a banked physics program on a rendered frame) was checked by hand with the layers template.

`ZP_TRACE=1` / `ZP_STOP=<pc>` on `zp_run_c` print the last instructions of a hung or wild test.
