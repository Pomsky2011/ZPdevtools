#!/usr/bin/env bash
# The Mode 7 example end to end (examples/mode7): what the rev 17 draw engines can do for a CPU that drives them.
#
#   1. Geometry. The plane and the floor are built pinned (-DSTATIC_TEST) over a *coded* texture, where the colour of each texel is its own coordinates, and run headless on
#      the emulator: check_mode7.py works out which texel every one of the 65,536 pixels should show from the scene's geometry in floating point and compares. Five
#      consecutive frames, which must also be identical (a scene that did not fit in a frame would show as a different, partly drawn one).
#   2. Capacity. The real demo (its own art, the pad driving) runs for a second of console time per scene; the cart counts what it had left over each frame. It must not
#      have been late, overflowed the queue, missed a frame or found every blitter channel busy, and must keep a little spare.
#   3. A probe, not a pass/fail: the floor with every scanline its own launch (MAXH=1), to say how far that is from fitting.
#
#   tests/mode7/run.sh
# Needs: ZeroPoint's build/bin/dump_splash (ZP_BUILD), the toolchain built (zpcc), python3 with Pillow.
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/../.." && pwd)
ZP_BUILD=${ZP_BUILD:-$ROOT/../ZeroPoint/build}
DUMP=$ZP_BUILD/bin/dump_splash
EX=$ROOT/examples/mode7
WORK=${WORK:-$(mktemp -d)}
[ -x "$DUMP" ] || { echo "missing $DUMP (build ZeroPoint)" >&2; exit 2; }
fail=0

# the coded texture: 32 x 32, red = u, green = v (blue is a constant 1)
mkdir -p "$WORK/coded"
python3 - "$WORK/coded" <<'PY'
import json, sys
from PIL import Image
d = sys.argv[1]
im = Image.new("RGB", (32, 32))
im.putdata([(u * 8, v * 8, 8) for v in range(32) for u in range(32)])   # blue 1, so that black can only mean a pixel never drawn
im.save(d + "/floor.png")
json.dump({"textures": [{"name": "floor", "image": "floor.png"}]}, open(d + "/assets.json", "w"))
PY

build() {   # build <dir> <assets> <extra flags...>
  local b=$1 assets=$2; shift 2
  make -s -C "$EX" ZPDEV="$ROOT" BUILD="$b" ASSETS="$assets" EXTRA="$*" > "$b.make.log" 2>&1 || { echo "  FAIL: the example does not build ($*), see $b.make.log"; fail=1; return 1; }
}
stats() {   # stats <rom> <frame>: runs to that frame and prints the cart's counters as "name=value ..."
  ZP_DUMP_PPU=0400:20 timeout 900 "$DUMP" none "$1" "$WORK/$3" "$2" 2>&1 | grep "PPU\[" | python3 -c "
import sys
b = bytes(int(x, 16) for x in sys.stdin.read().split(':')[1].split())
w = [b[i] | (b[i + 1] << 8) for i in range(0, len(b), 2)]
print(' '.join('%s=%d' % kv for kv in zip(['frames', 'spare', 'min', 'idle', 'late', 'over', 'missed', 'dropped', 'groups'], w)))"
}

echo "== geometry"
for scene in plane:0 floor:1; do
  name=${scene%%:*}; n=${scene##*:}
  b=$WORK/static_$name
  build "$b" "$WORK/coded" -DSTATIC_TEST -DSCENE=$n || continue
  timeout 900 "$DUMP" none "$b/mode7.zpb" "$b/frame" 30 31 32 33 34 > "$b.dump.log" 2>&1
  echo " $name"
  python3 "$HERE/check_mode7.py" $name "$b/frame_30.rgba" "$EX/src/main.c" || fail=1
  for f in 31 32 33 34; do
    cmp -s "$b/frame_30.rgba" "$b/frame_$f.rgba" || { echo "  FAIL: frame $f differs from frame 30 in a pinned scene (a scene that did not fit in a frame)"; fail=1; }
  done
done

echo "== capacity (the real demo: its own art, pad driving it)"
for scene in plane:0 floor:1; do
  name=${scene%%:*}; n=${scene##*:}
  b=$WORK/demo_$name
  build "$b" "$EX/assets" -DSCENE=$n || continue
  s=$(stats "$b/mode7.zpb" 90 demo_$name)
  echo "  $name: $s"
  python3 - "$s" "$name" <<'PY' || fail=1
import sys
v = dict(kv.split("=") for kv in sys.argv[1].split())
v = {k: int(x) for k, x in v.items()}
bad = [k for k in ("late", "over", "missed", "dropped") if v[k]]
if bad or v["frames"] < 85 or v["min"] < 1:
    print("  FAIL: %s did not keep up (%s)" % (sys.argv[2], ", ".join(bad) or "frames %d of ~88, spare %d" % (v["frames"], v["min"])))
    sys.exit(1)
print("  ok   : every frame in time, the CPU %d%% busy at its worst" % (100 - 100 * v["min"] // v["idle"]))
PY
done

echo "== probe: every scanline its own launch (MAXH=1)"
b=$WORK/probe
if build "$b" "$EX/assets" -DSCENE=1 -DMAXH=1; then
  echo "  $(stats "$b/mode7.zpb" 90 probe)   (not a pass/fail: late=1 / missed>0 means the CPU cannot launch that fast)"
fi

[ $fail -eq 0 ] && echo "all ok"
exit $fail
