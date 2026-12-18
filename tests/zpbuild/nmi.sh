#!/usr/bin/env bash
# The NMI reset flag and zplink's default vectors (ZeroPoint's docs/zpb-format.md "NMI reset"): the reset button takes the cartridge's NMI (`$00:FFFA`) when header flags
# bit 2 is set. zplink gives a program a default handler (COP #$F8) unless it covers $FFD0-$FFFF; zpbuild sets the flag when the NMI vector is not empty.
#   tests/zpbuild/nmi.sh
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/../.." && pwd)
BIN=$ROOT/executables
W=$(mktemp -d)
fail=0
ok()   { echo "  ok   : $1"; }
bad()  { echo "  FAIL : $1"; fail=1; }

printf '\xEA\xEA\xEA\xEA\xEA\xEA\xEA\xEA' > $W/code.bin
python3 - $W <<'PY'
import sys
w = sys.argv[1]
# a program's own vectors: a 32-byte block at $FFE0 with the NMI vector ($FFFA) pointing at $9000
v = bytearray(32); v[0xFFFA - 0xFFE0] = 0x00; v[0xFFFB - 0xFFE0] = 0x90
open(w + '/vec.bin', 'wb').write(v)
open(w + '/empty.bin', 'wb').write(bytes(32))
PY
link() { $BIN/zplink -o "$1" --cpu $W/code.bin@0x8000 --entry 0x8000 "${@:2}" > $W/log 2>&1; }
build() { $BIN/zpbuild "$1" -o "$2" --title T --dev D "${@:3}" > $W/log 2>&1; }
flags() { python3 -c "import sys; print(open(sys.argv[1],'rb').read()[5])" "$1"; }
payload() { python3 - "$1" "$2" <<'PY'
import sys
d = open(sys.argv[1], 'rb').read()[64:]
a = int(sys.argv[2], 0)
print(d[a:a + 3].hex() if a + 3 <= len(d) else "short")
PY
}

link $W/def.elf && build $W/def.elf $W/def.zpb && ok "a plain program links and builds" || { bad "a plain program links and builds"; cat $W/log; }
[ "$(flags $W/def.zpb)" = 5 ] && ok "default: flags = signed + NMI reset" || bad "default flags are $(flags $W/def.zpb), not 5"
[ "$(payload $W/def.zpb 0xFFD0)" = "aff8ff" ] && ok "default stub at \$FFD0 is COP #\$F8, HLT" || bad "default stub is $(payload $W/def.zpb 0xFFD0)"
python3 - $W/def.zpb <<'PY' && ok "the NMI vector points at the stub" || bad "the NMI vector does not point at \$FFD0"
import sys
d = open(sys.argv[1], 'rb').read()[64:]
sys.exit(0 if d[0xFFFA] | d[0xFFFB] << 8 == 0xFFD0 else 1)
PY

build $W/def.elf $W/off.zpb --no-nmi-reset && [ "$(flags $W/off.zpb)" = 1 ] && ok "--no-nmi-reset leaves the flag off" || bad "--no-nmi-reset"

link $W/none.elf --no-vectors && build $W/none.elf $W/none.zpb && [ "$(flags $W/none.zpb)" = 1 ] && ok "--no-vectors: no vector, so no flag" || bad "--no-vectors: flags $(flags $W/none.zpb)"
build $W/none.elf $W/none2.zpb --nmi-reset && bad "--nmi-reset with no handler was accepted" || { grep -q "needs an NMI handler" $W/log && ok "--nmi-reset with no handler is refused" || bad "refusal message"; }

link $W/own.elf --data $W/vec.bin@0xFFE0 && build $W/own.elf $W/own.zpb && [ "$(flags $W/own.zpb)" = 5 ] && ok "a program with its own vectors: flag on, and zplink adds none of its own" || bad "own vectors: flags $(flags $W/own.zpb)"
[ "$(payload $W/own.zpb 0xFFD0)" = "000000" ] && ok "...its \$FFD0 stays empty (the default segment was not added)" || bad "default stub added over the program's own vectors"
python3 - $W/own.zpb <<'PY' && ok "...and its own NMI vector is the one in the ROM" || bad "own vector overwritten"
import sys
d = open(sys.argv[1], 'rb').read()[64:]
sys.exit(0 if d[0xFFFA] | d[0xFFFB] << 8 == 0x9000 else 1)
PY

link $W/blank.elf --data $W/empty.bin@0xFFE0 && build $W/blank.elf $W/blank.zpb && [ "$(flags $W/blank.zpb)" = 1 ] && ok "a program that covers the vectors with zeros has an empty NMI vector: flag off" || bad "empty vector block: flags $(flags $W/blank.zpb)"

# a chunked (v3) cartridge reads $FFFA as poison until verified: the flag stays off unless forced
build $W/def.elf $W/v3.zpb --codesize 4096 && [ "$(flags $W/v3.zpb)" = 1 ] && grep -q "NMI reset left off" $W/log && ok "v3 with the vector past --codesize: flag off, and it says why" || bad "v3 default: flags $(flags $W/v3.zpb)"
build $W/def.elf $W/v3f.zpb --codesize 4096 --nmi-reset && [ "$(flags $W/v3f.zpb)" = 5 ] && ok "...--nmi-reset forces it on" || bad "v3 forced"
build $W/def.elf $W/v2.zpb --codesize 4096 --trailer 2 && [ "$(flags $W/v2.zpb)" = 5 ] && ok "v2 (whole-ROM hash): flag on" || bad "v2: flags $(flags $W/v2.zpb)"

[ $fail -eq 0 ] && echo "all ok"
rm -rf "$W"
exit $fail
