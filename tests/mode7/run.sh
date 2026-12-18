#!/usr/bin/env bash
# The Mode 7 example end to end (examples/mode7): what the rev 17 draw engines can do, driven by the PPU microcode and by the CPU.
#
#   1. Geometry. The plane and both floors (the PPU microcode's, a launch per scanline; and the CPU's, rows grouped by scale) are built pinned (-DSTATIC_TEST) over a *coded*
#      texture, where the colour of each texel is its own coordinates, and run headless on the emulator: check_mode7.py works out which texel every one of the 65,536 pixels
#      should show from the scene's geometry in floating point and compares. Five consecutive frames, which must also be identical (a scene that did not fit in a frame
#      would show as a different, partly drawn one).
#   2. Capacity. The real demo (its own art, the pad driving) runs for a second and a half of console time per scene; the cart counts what the CPU had left over each frame
#      and the microcode its launches and how long it waited for the queue. It must not have been late, overflowed the queue, missed a frame or found every blitter channel busy.
#   3. The camera. A fast turn, dumped on consecutive frames: check_spin.py finds which camera each frame fits and requires one step between frames (the microcode reads
#      the camera from two blocks and a selector; ignoring the selector or reading a block half written shows as a repeated or skipped camera).
#   4. A probe, not a pass/fail: the CPU's floor with every scanline its own launch (MAXH=1), to say how far that is from fitting.
#
#   tests/mode7/run.sh
# Needs: ZeroPoint's build/bin/dump_splash (ZP_BUILD), the toolchain built (zpcc, ppuasm), python3 with Pillow.
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/../.." && pwd)
ZP_BUILD=${ZP_BUILD:-$ROOT/../ZeroPoint/build}
DUMP=$ZP_BUILD/bin/dump_splash
EX=$ROOT/examples/mode7
WORK=${WORK:-$(mktemp -d)}
[ -x "$DUMP" ] || { echo "missing $DUMP (build ZeroPoint)" >&2; exit 2; }
fail=0

# the coded texture: 32 x 32, red = u, green = v (blue is a constant 1, so that black can only mean a pixel never drawn)
mkdir -p "$WORK/coded"
python3 - "$WORK/coded" <<'PY'
import json, sys
from PIL import Image
d = sys.argv[1]
im = Image.new("RGB", (32, 32))
im.putdata([(u * 8, v * 8, 8) for v in range(32) for u in range(32)])
im.save(d + "/floor.png")
json.dump({"textures": [{"name": "floor", "image": "floor.png"}]}, open(d + "/assets.json", "w"))
PY

build() {   # build <dir> <assets> <extra flags...>
  local b=$1 assets=$2; shift 2
  make -s -C "$EX" ZPDEV="$ROOT" BUILD="$b" ASSETS="$assets" EXTRA="$*" > "$b.make.log" 2>&1 || { echo "  FAIL: the example does not build ($*), see $b.make.log"; fail=1; return 1; }
}
stats() {   # stats <rom> <frame> <name>: runs to that frame and prints the microcode's control words and the cart's counters as "name=value ..."
  ZP_DUMP_PPU=0370:80 timeout 900 "$DUMP" none "$1" "$WORK/$3" "$2" 2>&1 | grep "PPU\[" | python3 -c "
import sys
b = bytes(int(x, 16) for x in sys.stdin.read().split(':')[1].split())
w = [b[i] | (b[i + 1] << 8) for i in range(0, len(b), 2)]
mc = dict(zip(['ucode_frames', 'spins_lo', 'spins_hi', 'launches'], w[6:10]))
st = dict(zip(['frames', 'spare', 'min', 'idle', 'late', 'over', 'missed', 'dropped', 'groups'], w[16:25]))
mc['spins'] = mc.pop('spins_hi') * 65536 + mc.pop('spins_lo')
print(' '.join('%s=%d' % kv for kv in list(st.items()) + list(mc.items())))"
}

# name | build flags | the checker's overrides | which implementation
floors=("floor (PPU microcode, a launch per scanline)|-DSTATIC_TEST -DSCENE=1|MAXH=1|ppu"
        "floor (CPU, rows grouped by scale)|-DSTATIC_TEST -DSCENE=1 -DCPU_FLOOR|MAXH=4|cpu"
        "floor (PPU), heading along +u (sin = 0: a step of exactly zero)|-DSTATIC_TEST -DSCENE=1 -DSTART_ANGLE=0|MAXH=1 START_ANGLE=0|ppu"
        "floor (CPU), heading along +u|-DSTATIC_TEST -DSCENE=1 -DCPU_FLOOR -DSTART_ANGLE=0|MAXH=4 START_ANGLE=0|cpu"
        "floor (PPU), heading 225 degrees (cos and sin both negative)|-DSTATIC_TEST -DSCENE=1 -DSTART_ANGLE=0xA000|MAXH=1 START_ANGLE=0xA000|ppu"
        "floor (CPU), heading 225 degrees|-DSTATIC_TEST -DSCENE=1 -DCPU_FLOOR -DSTART_ANGLE=0xA000|MAXH=4 START_ANGLE=0xA000|cpu")

echo "== geometry"
b=$WORK/static_plane
if build "$b" "$WORK/coded" -DSTATIC_TEST -DSCENE=0; then
  timeout 900 "$DUMP" none "$b/mode7.zpb" "$b/frame" 30 31 32 33 34 > "$b.dump.log" 2>&1
  echo " plane"
  python3 "$HERE/check_mode7.py" plane "$b/frame_30.rgba" "$EX/src/main.c" || fail=1
  for f in 31 32 33 34; do cmp -s "$b/frame_30.rgba" "$b/frame_$f.rgba" || { echo "  FAIL: frame $f differs from frame 30 in a pinned scene"; fail=1; }; done
fi
i=0
for spec in "${floors[@]}"; do
  i=$((i + 1))
  IFS='|' read -r name flags over kind <<< "$spec"
  b=$WORK/static_floor$i
  build "$b" "$WORK/coded" $flags || continue
  ZP_DUMP_PPU=0370:4432 timeout 900 "$DUMP" none "$b/mode7.zpb" "$b/frame" 30 31 32 33 34 > "$b.dump.log" 2>&1
  echo " $name"
  python3 "$HERE/check_mode7.py" floor "$b/frame_30.rgba" "$EX/src/main.c" $over || fail=1
  python3 "$HERE/check_exact.py" $kind "$b/frame_30.rgba" "$b.dump.log" "$EX/src/main.c" || fail=1
  for f in 31 32 33 34; do cmp -s "$b/frame_30.rgba" "$b/frame_$f.rgba" || { echo "  FAIL: frame $f differs from frame 30 in a pinned scene (a scene that did not fit in a frame)"; fail=1; }; done
done

echo "== the camera, a frame at a time (a fast turn, every frame from the camera the CPU gave it)"
for spec in "PPU microcode||" "CPU|-DCPU_FLOOR|"; do
  IFS='|' read -r name flags _ <<< "$spec"
  b=$WORK/spin_$(echo "$name" | tr -d ' ')
  build "$b" "$WORK/coded" -DSCENE=1 -DANGLE_STEP=2000 $flags || continue
  timeout 900 "$DUMP" none "$b/mode7.zpb" "$b/frame" 40 41 42 43 44 > "$b.dump.log" 2>&1
  echo " $name"
  python3 "$HERE/check_spin.py" "$EX/src/main.c" "$b"/frame_4{0,1,2,3,4}.rgba ANGLE_STEP=2000 || fail=1
done

echo "== capacity (the real demo: its own art, pad driving it)"
for spec in "plane|-DSCENE=0|plane" "floor, PPU microcode|-DSCENE=1|ppu" "floor, CPU|-DSCENE=1 -DCPU_FLOOR|cpu"; do
  IFS='|' read -r name flags kind <<< "$spec"
  b=$WORK/demo_$kind
  build "$b" "$EX/assets" $flags || continue
  s=$(stats "$b/mode7.zpb" 90 demo_$kind)
  echo "  $name: $s"
  python3 - "$s" "$name" "$kind" <<'PY' || fail=1
import sys
v = {k: int(x) for k, x in (kv.split("=") for kv in sys.argv[1].split())}
name, kind = sys.argv[2], sys.argv[3]
bad = [k for k in ("late", "over", "missed", "dropped") if v[k]]
if bad or v["frames"] < 85 or v["min"] < 1:
    print("  FAIL: %s did not keep up (%s)" % (name, ", ".join(bad) or "frames %d of ~88, spare %d" % (v["frames"], v["min"])))
    sys.exit(1)
if kind == "ppu":
    if v["launches"] != 153 or v["groups"] != 153:
        print("  FAIL: the microcode makes %d launches a frame, not 153 (one for each scanline of the floor)" % v["launches"])
        sys.exit(1)
    # the microcode waits for the queue in a loop of about 20 PPU cycles; a frame is 1,133,523
    wait = 100.0 * v["spins"] * 20 / (v["ucode_frames"] * 1133523)
    print("  ok   : %d launches a frame, every frame in time; the CPU %d%% busy at its worst, the PPU waiting for the queue ~%d%% of the time" % (v["launches"], 100 - 100 * v["min"] // v["idle"], wait))
else:
    print("  ok   : every frame in time, the CPU %d%% busy at its worst" % (100 - 100 * v["min"] // v["idle"]))
PY
done

echo "== probe: the CPU's floor with every scanline its own launch (MAXH=1)"
b=$WORK/probe
if build "$b" "$EX/assets" -DSCENE=1 -DCPU_FLOOR -DMAXH=1; then
  echo "  $(stats "$b/mode7.zpb" 90 probe)   (not a pass/fail: late=1 / missed>0 means the CPU cannot launch that fast)"
fi

[ $fail -eq 0 ] && echo "all ok"
exit $fail
