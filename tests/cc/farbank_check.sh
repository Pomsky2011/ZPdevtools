#!/bin/sh
# Functions in other cartridge banks (zpcc): a function marked __attribute__((section(".bankN"))), or defined in a file compiled with
# --bank N, is FAR: CALL + NOP to call it, RTL to return, stack arguments one byte further up; it reaches near code and the runtime
# helpers (RTS routines in bank 0) with JSRF.  cpuasm puts each bank in its own image.  Checks the generated assembly, that the
# whole program assembles into banks 0-3, and that the refusals are refusals.
#   tests/cc/farbank_check.sh     (needs zpcc and cpuasm)
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/../.." && pwd)
ZPCC=${ZPCC:-$ROOT/llvm_compiler/zpcc}
CPUASM=${CPUASM:-$ROOT/executables/cpuasm}
F=$HERE/farbank
W=$(mktemp -d)
bad=0
fail() { echo "FAIL: $1"; bad=$((bad+1)); }
cc() { "$ZPCC" --no-icall-slot -I "$ROOT/include" -I "$F" "$@"; }

cc "$F/far1.c" -o "$W/far1.asm" >"$W/l" 2>&1 || { cat "$W/l"; fail "far1.c does not compile"; }
cc "$F/far2.c" -o "$W/far2.asm" >"$W/l" 2>&1 || { cat "$W/l"; fail "far2.c does not compile"; }
cc "$F/far0.c" -o "$W/far0.asm" >"$W/l" 2>&1 || { cat "$W/l"; fail "far0.c does not compile"; }
cc "$F/near.c" -o "$W/near.asm" >"$W/l" 2>&1 || { cat "$W/l"; fail "near.c does not compile"; }
cc --bank 3 "$F/whole.c" -o "$W/whole.asm" >"$W/l" 2>&1 || { cat "$W/l"; fail "whole.c --bank 3 does not compile"; }

# section of a function: from its label to the next "; Function:" line
body() { awk -v f="$2" '$0 ~ "^; Function: "f"$" {on=1; next} /^; Function:/ {on=0} on' "$1"; }

# --- callee side: far ends in RTL, near in RTS
body "$W/far1.asm" far_add | grep -q 'RTL' || fail "far_add (bank 1) must return with RTL"
body "$W/far1.asm" far_add | grep -q 'RTS' && fail "far_add (bank 1) must not contain RTS"
body "$W/near.asm" near_inc | grep -q 'RTS' || fail "near_inc must return with RTS"
body "$W/near.asm" near_inc | grep -q 'RTL' && fail "near_inc must not contain RTL"
body "$W/far0.asm" far_in_bank0 | grep -q 'RTL' || fail "a .bank0 function is far too: RTL"
grep -q '^\.BANKSEG 1' "$W/far1.asm" || fail "far1.asm: no .BANKSEG 1"
grep -q '^\.BANKSEG 2' "$W/far2.asm" || fail "far2.asm: no .BANKSEG 2"
grep -q 'BANKSEG' "$W/far0.asm" && fail "far0.asm: a bank 0 module must not switch segments"
[ "$(tail -2 "$W/far1.asm" | grep -c 'BANKSEG 0')" = 1 ] || fail "far1.asm must end back in bank 0"

# --- caller side: CALL name then NOP, for far callees; JSR for near
body "$W/near.asm" caller | grep -A1 'CALL far_add' | grep -q NOP || fail "call to far_add: CALL must be followed by NOP"
body "$W/near.asm" caller | grep -A1 'CALL far_in_bank0' | grep -q NOP || fail "call to far_in_bank0: CALL + NOP"
body "$W/near.asm" caller | grep -A1 'CALL far_lmul' | grep -q NOP || fail "call to far_lmul: CALL + NOP"
body "$W/near.asm" caller | grep -q 'JSR near_inc' || fail "a near call from bank 0 stays JSR"
body "$W/near.asm" caller | grep -q 'JSR far_' && fail "a far function must never be called with JSR"

# --- a far function in bank 1 reaches near code and runtime helpers with JSRF
body "$W/far1.asm" far_call_near | grep -q 'JSRF near_inc' || fail "far_call_near: near_inc must be called with JSRF"
body "$W/far1.asm" far_call_near | grep -q 'JSRF __zp_lmul' || fail "far_call_near: the 32-bit runtime must be called with JSRF"
body "$W/far1.asm" far_call_near | grep -q 'JSR ' && fail "far_call_near (bank 1) must not JSR into bank 0"

# --- stack arguments: one byte further up in a far function (its CALL pushed PB too)
near_off=$(body "$W/far0.asm" plain_lmul | grep 'arg1 (stack)' | head -1 | sed 's/.*LDA \([0-9]*\),S.*/\1/')
far_off=$(body "$W/far2.asm" far_lmul | grep 'arg1 (stack)' | head -1 | sed 's/.*LDA \([0-9]*\),S.*/\1/')
[ -n "$near_off" ] && [ -n "$far_off" ] || fail "no stack argument loads found"
[ "$far_off" = $((near_off + 1)) ] || fail "stack argument offset: near $near_off, far $far_off (far must be near + 1)"

# --- --bank 3: both functions are far, and the call between them is a CALL
grep -q '^\.BANKSEG 3' "$W/whole.asm" || fail "whole.asm: no .BANKSEG 3"
body "$W/whole.asm" b3_second | grep -q RTL || fail "--bank 3: b3_second must return with RTL"
body "$W/whole.asm" b3_first | grep -A1 'CALL b3_second' | grep -q NOP || fail "--bank 3: b3_first must CALL b3_second + NOP"
body "$W/whole.asm" b3_first | grep -q 'JSR b3_second' && fail "--bank 3: calls inside the bank must be CALL"

# --- the whole program assembles into banks 0, 1, 2, 3
{ echo ".org 0x1000"; echo ".include \"$ROOT/lib/crt0_entry.asm\""; echo "main:"; echo "    HLT"
  for m in near far0 far1 far2 whole; do echo ".include \"$W/$m.asm\""; done
  echo ".include \"$ROOT/lib/zp_mmio.asm\""; echo ".include \"$ROOT/lib/zp_long.asm\""; } > "$W/prog.asm"
"$CPUASM" "$W/prog.asm" "$W/prog.bin" >"$W/log" 2>&1 || { grep -i error "$W/log" | head -3; fail "the banked program does not assemble"; }
for b in 01 02 03; do [ -s "$W/prog.bank$b.bin" ] || fail "no image for bank $b"; done
[ "$(grep -o -e '--cpu' "$W/prog.bin.segs" | wc -l)" = 3 ] || fail "segs file should list 3 banks: $(cat "$W/prog.bin.segs" 2>/dev/null)"

# --- refusals
refuse() {   # refuse FILE PATTERN
    if cc "$F/$1" -o "$W/r.asm" >"$W/l" 2>&1; then fail "$1 compiled; it must be refused"; return; fi
    grep -q "$2" "$W/l" || fail "$1: wrong message: $(grep -m1 error "$W/l")"
    [ -e "$W/r.asm" ] && fail "$1: output left behind"
    rm -f "$W/r.asm"
}
refuse bad_stack.c "stack arguments"
refuse bad_icall.c "function pointers are not supported in a far bank"
refuse bad_section.c 'expected ".bankN"'
if cc --bank 1 "$F/bad_main.c" -o "$W/r.asm" >"$W/l" 2>&1; then fail "a far main compiled"; fi
grep -q 'main cannot be a far function' "$W/l" || fail "far main: wrong message"
cc --bank 200 "$F/whole.c" -o "$W/r.asm" >/dev/null 2>&1 && fail "--bank 200 accepted"

rm -rf "$W"
[ $bad = 0 ] && echo "far bank checks passed"
exit $bad
