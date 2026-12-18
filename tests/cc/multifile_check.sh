#!/bin/sh
# Programs of several C files. Labels are global in the assembler, so every name a module defines must be unique in the program:
#   zpcc         defines icall_target in every module: all but one are compiled with --no-icall-slot.
#   def88186cc   defines the scratch word "temp" in every module (all but one: --no-temp-slot, automatic for the 2nd and later files of ONE run),
#                and numbers its branch labels per function (.Lmain_3), so two modules never share a label.
# Checks, for each compiler: the default output defines the slot once, the flagged output not at all, and two modules assembled together run
# right in the emulator; a flagged module on its own must NOT assemble (a missing definition is an error, not a silent miscompile).
#   tests/cc/multifile_check.sh     (needs zpcc, def88186cc, cpuasm and, for the runs, the emulator's zp_run_c: ZP_BUILD, default ../../../ZeroPoint/build)
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/../.." && pwd)
ZPCC=${ZPCC:-$ROOT/llvm_compiler/zpcc}
DCC=${DEF88186CC:-$ROOT/c_compiler/def88186cc}
CPUASM=${CPUASM:-$ROOT/executables/cpuasm}
RUN=${ZP_BUILD:-$ROOT/../ZeroPoint/build}/bin/zp_run_c
W=$(mktemp -d)
bad=0
fail() { echo "FAIL: $1"; bad=$((bad+1)); }
count() { grep -c "^$1:" "$2"; }

image() {   # image NAME FILE...: crt0, the given compiled modules, the recorder and the runtime, assembled to $W/NAME.bin
    n=$1; shift
    { echo ".org \$0200"; echo ".bank \$80"; echo ".include \"$ROOT/lib/crt0_entry.asm\""
      for f in "$@"; do echo ".include \"$f\""; done
      echo ".include \"$HERE/rec.asm\""; echo ".include \"$ROOT/lib/zp_mmio.asm\""; echo ".include \"$ROOT/lib/zp_cop.asm\""
      echo ".include \"$ROOT/lib/zp_long.asm\""; } > "$W/$n.asm"
    "$CPUASM" "$W/$n.asm" "$W/$n.bin" >"$W/$n.log" 2>&1
}
runs() {    # runs NAME WANT: the image's recorded values
    if [ -x "$RUN" ]; then
        got=$("$RUN" none "$W/$1.bin" | tail -1)
        [ "$got" = "$2" ] || fail "$1: emulator recorded '$got', wanted '$2'"
    else
        echo "skip emulator run of $1 (no $RUN)"
    fi
}

# ---- zpcc: lib.c + main.c (function pointers: the shared icall_target slot) and the plain pair
"$ZPCC" -I "$ROOT/include" "$HERE/multifile/lib.c" -o "$W/lib.asm" >"$W/l.log" 2>&1 || { cat "$W/l.log"; fail "zpcc: lib.c does not compile"; }
"$ZPCC" -I "$ROOT/include" "$HERE/multifile/main.c" -o "$W/main_plain.asm" >"$W/m.log" 2>&1 || { cat "$W/m.log"; fail "zpcc: main.c does not compile"; }
"$ZPCC" --no-icall-slot -I "$ROOT/include" "$HERE/multifile/main.c" -o "$W/main.asm" >"$W/m.log" 2>&1 || { cat "$W/m.log"; fail "zpcc: main.c --no-icall-slot does not compile"; }
[ "$(count icall_target "$W/main_plain.asm")" = 1 ] || fail "zpcc: the default output must define icall_target exactly once"
[ "$(count icall_target "$W/main.asm")" = 0 ]       || fail "zpcc: --no-icall-slot output must not define icall_target"
grep -q icall_target "$W/main.asm"                  || fail "zpcc: main.c should still use icall_target (nothing is being tested)"
if image zp_both "$W/lib.asm" "$W/main.asm"; then runs zp_both "42 8 10 "; else fail "zpcc: lib + main --no-icall-slot do not assemble: $(grep -m1 -i error "$W/zp_both.log")"; fi
if image zp_alone "$W/main.asm"; then fail "zpcc: main.c --no-icall-slot assembled without any icall_target definition"; fi

"$ZPCC" -I "$ROOT/include" "$HERE/multifile/plain_lib.c" -o "$W/zplib.asm" >/dev/null 2>&1 || fail "zpcc: plain_lib.c does not compile"
"$ZPCC" --no-icall-slot -I "$ROOT/include" "$HERE/multifile/plain_main.c" -o "$W/zpmain.asm" >/dev/null 2>&1 || fail "zpcc: plain_main.c does not compile"
if image zp_plain "$W/zplib.asm" "$W/zpmain.asm"; then runs zp_plain "9 8 200 "; else fail "zpcc: plain pair does not assemble: $(grep -m1 -i error "$W/zp_plain.log")"; fi

# ---- zpcc refuses two inputs in one run (it used to compile only the last, silently)
if "$ZPCC" "$HERE/multifile/plain_lib.c" "$HERE/multifile/plain_main.c" -o "$W/two.asm" >/dev/null 2>&1; then fail "zpcc: two input files in one run must be an error"; fi
[ -f "$W/two.asm" ] && fail "zpcc: two input files left an output file behind"

# ---- def88186cc: the plain pair, in separate runs and in one run
D="$DCC -DZP_CC_DOS -I $ROOT/include"
$D "$HERE/multifile/plain_lib.c" -o "$W/dlib.asm" >/dev/null 2>&1 || fail "def88186cc: plain_lib.c does not compile"
$D "$HERE/multifile/plain_main.c" -o "$W/dmain_plain.asm" >/dev/null 2>&1 || fail "def88186cc: plain_main.c does not compile"
$D --no-temp-slot "$HERE/multifile/plain_main.c" -o "$W/dmain.asm" >/dev/null 2>&1 || fail "def88186cc: plain_main.c --no-temp-slot does not compile"
[ "$(count temp "$W/dmain_plain.asm")" = 1 ] || fail "def88186cc: the default output must define temp exactly once"
[ "$(count temp "$W/dmain.asm")" = 0 ]       || fail "def88186cc: --no-temp-slot output must not define temp"
if image d_both "$W/dlib.asm" "$W/dmain.asm"; then runs d_both "9 8 200 "; else fail "def88186cc: two runs do not assemble together: $(grep -m1 -i error "$W/d_both.log")"; fi
if image d_alone "$W/dmain.asm"; then fail "def88186cc: main --no-temp-slot assembled without any temp definition"; fi

mkdir "$W/one" && cp "$HERE/multifile/plain_lib.c" "$HERE/multifile/plain_main.c" "$W/one/"
( cd "$W/one" && $D plain_lib.c plain_main.c >/dev/null 2>&1 ) || fail "def88186cc: a.c b.c in one run does not compile"
[ "$(count temp "$W/one/plain_lib.asm")" = 1 ] && [ "$(count temp "$W/one/plain_main.asm")" = 0 ] || fail "def88186cc: one run must define temp in the first file only"
if image d_one "$W/one/plain_lib.asm" "$W/one/plain_main.asm"; then runs d_one "9 8 200 "; else fail "def88186cc: the files of one run do not assemble together: $(grep -m1 -i error "$W/d_one.log")"; fi

rm -rf "$W"
[ $bad -eq 0 ] && echo "multifile checks passed"
[ $bad -eq 0 ]
