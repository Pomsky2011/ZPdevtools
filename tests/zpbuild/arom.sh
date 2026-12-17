#!/usr/bin/env bash
# zpbuild --arom: the audio ROM in a cartridge (docs/zpb-format.md "Audio ROM"). Builds a stub cartridge with and without one, parses the result,
# checks the refusals, and (when ZeroPoint's build is next door) that the emulator's ROM loader accepts it. tests/zpbuild/arom.sh
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/../.." && pwd)
BIN=$ROOT/executables
W=$(mktemp -d)
fail=0
ok()   { echo "  ok   : $1"; }
bad()  { echo "  FAIL : $1"; fail=1; }

printf '\xEA\xEA\xEA\xEA\xEA\xEA\xEA\xEA' > $W/code.bin
head -c 256 /dev/zero > $W/pad.bin
$BIN/zplink -o $W/a.elf --cpu $W/code.bin@0x1000 --data $W/pad.bin@0x100000 --entry 0x1000 > /dev/null || { echo "zplink failed"; exit 1; }
python3 - $W <<'PY'
import sys
w=sys.argv[1]
# 2.5 windows of a recognisable pattern: rounds up to 3
open(w+'/audio.bin','wb').write(bytes((i*7+3)&255 for i in range(12288*2+6000)))
open(w+'/big.bin','wb').write(bytes(12288*18+1))
open(w+'/empty.bin','wb').write(b'')
PY
build() { $BIN/zpbuild $W/a.elf -o "$1" --title T --dev D --codesize 4096 --trailer 2 "${@:2}" > $W/log 2>&1; }

build $W/with.zpb --arom $W/audio.bin && ok "builds with an audio ROM" || { bad "builds with an audio ROM"; cat $W/log; }
build $W/without.zpb && ok "builds without" || bad "builds without"

python3 - $W <<'PY' && ok "header flag, payload, tail word and window bytes are right" || bad "container layout"
import sys,struct
w=sys.argv[1]
a=open(w+'/with.zpb','rb').read(); b=open(w+'/without.zpb','rb').read()
audio=open(w+'/audio.bin','rb').read()
sa=struct.unpack_from('<I',a,8)[0]; sb=struct.unpack_from('<I',b,8)[0]
assert a[5]&2 and not b[5]&2, "flag bit 1"
assert sa==sb+3*12288+4, (sa,sb)
data=a[64:64+sa]
assert data[:sb]==b[64:64+sb], "the old payload is untouched"
assert struct.unpack_from('<I',data,sa-4)[0]==3, "tail word"
win=data[sa-4-3*12288:sa-4]
assert win[:len(audio)]==audio and win[len(audio):]==bytes(3*12288-len(audio)), "windows: the file then zero padding"
PY

build $W/x.zpb --arom $W/big.bin && bad "19 windows refused" || ok "19 windows is refused"
build $W/x.zpb --arom $W/empty.bin && bad "empty file refused" || ok "an empty file is refused"
$BIN/zpbuild $W/a.elf -o $W/x.zpb --codesize 4096 --arom $W/audio.bin > $W/log 2>&1 && bad "v3 trailer refused" || ok "the default (v3, chunked) trailer is refused: it would leave the audio ROM unchecked"
$BIN/zpbuild $W/a.elf -o $W/y.zpb --arom $W/audio.bin > $W/log 2>&1 && ok "no --codesize (one hash over the whole payload) is accepted" || { bad "single-region accepted"; cat $W/log; }

DUMP=${ZP_BUILD:-$ROOT/../ZeroPoint/build}/bin/dump_splash
if [ -x "$DUMP" ]; then
  for f in with y; do
    timeout 300 $DUMP none $W/$f.zpb $W/$f 2 > $W/$f.dump 2>&1
    if grep -q "refusing\|Invalid\|Error" $W/$f.dump; then bad "the emulator takes $f.zpb"; head -3 $W/$f.dump; else ok "the emulator takes $f.zpb (loads, verifies, boots)"; fi
  done
fi
[ $fail -eq 0 ] && echo "all ok"
exit $fail
