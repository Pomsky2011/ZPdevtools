#!/bin/sh
# cpuasm's banked output: .BANKSEG n switches the output to bank n's own image (each bank with code is written to
# <out minus .bin>.bankNN.bin and listed in <out>.segs as a zplink argument), and JSRF label calls a near routine
# (ends in RTS) in another bank through a CALL to a "JSR label / RTL" stub placed at the end of that routine's bank.
#   tests/asm/bankseg.sh [path/to/cpuasm]
HERE=$(cd "$(dirname "$0")" && pwd)
ASM=${1:-$HERE/../../executables/cpuasm}
W=$(mktemp -d)
bad=0
fail() { echo "FAIL: $1"; bad=$((bad+1)); }
hex() { od -An -tx1 -v "$1" | tr -d ' \n'; }

cat > "$W/t.asm" <<'EOS'
.org 0x1000
    REP #$30
    LDA #5
    CALL far_double
    NOP
    JSRF helper
    HLT
helper:
    INC A
    RTS
.BANKSEG 1
.org 0x8000
far_double:
    ASL A
    JSRF helper
    RTL
.BANKSEG 0
other:
    RTS
EOS
"$ASM" "$W/t.asm" "$W/t.bin" >"$W/log" 2>&1 || { cat "$W/log"; fail "two banks do not assemble"; }
# bank 0: REP #$30, LDA #5, CALL 01:8000, NOP, CALL 00:1013 (the stub), NOP, HLT, helper (INC A, RTS), other (RTS), then
# the stub at 1013: JSR 1010 (helper), RTL
want0=7f3037050015008001001513100000ff69191912101018
[ "$(hex "$W/t.bin")" = "$want0" ] || fail "bank 0 bytes: $(hex "$W/t.bin"), wanted $want0"
# bank 1 (loaded at 01:8000): ASL A, CALL 00:1013 (the same stub), NOP, RTL
want1=98151310000018
[ "$(hex "$W/t.bank01.bin")" = "$want1" ] || fail "bank 1 bytes: $(hex "$W/t.bank01.bin"), wanted $want1"
[ "$(cat "$W/t.bin.segs")" = "--cpu $W/t.bank01.bin@0x018000" ] || fail "segs file: $(cat "$W/t.bin.segs")"

# a stale .segs is removed when a later build has no extra banks
printf '.org 0x1000\n    HLT\n' > "$W/one.asm"
cp "$W/t.bin.segs" "$W/one.bin.segs"
"$ASM" "$W/one.asm" "$W/one.bin" >/dev/null 2>&1
[ -e "$W/one.bin.segs" ] && fail "a stale .segs file survived a build with one bank"
[ "$(hex "$W/one.bin")" = "ff" ] || fail "one-bank output changed: $(hex "$W/one.bin")"

# errors: JSRF to a label that does not exist, a bad bank number, JSRF without an operand
printf '.org 0x1000\n    JSRF nowhere\n' > "$W/e1.asm"
"$ASM" "$W/e1.asm" "$W/e1.bin" >"$W/e1.log" 2>&1 && fail "JSRF to an undefined label assembled"
grep -q 'Undefined label: nowhere' "$W/e1.log" || fail "JSRF undefined label: wrong message: $(grep -m1 -i error "$W/e1.log")"
printf '.BANKSEG 300\n    HLT\n' > "$W/e2.asm"
"$ASM" "$W/e2.asm" "$W/e2.bin" >/dev/null 2>&1 && fail ".BANKSEG 300 assembled"
printf '    JSRF\n' > "$W/e3.asm"
"$ASM" "$W/e3.asm" "$W/e3.bin" >/dev/null 2>&1 && fail "JSRF without a label assembled"

# a label in another bank gets that bank in its long address
printf '.org 0x1000\n    JMP >far\n.BANKSEG 2\n.org 0x4000\nfar:\n    HLT\n' > "$W/b.asm"
"$ASM" "$W/b.asm" "$W/b.bin" >/dev/null 2>&1 || fail "long reference into bank 2 does not assemble"
case $(hex "$W/b.bin") in *004002*) ;; *) fail "JMP >far did not encode 02:4000: $(hex "$W/b.bin")";; esac

rm -rf "$W"
[ $bad = 0 ] && echo "all bank segment checks passed"
exit $bad
