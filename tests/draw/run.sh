#!/usr/bin/env bash
# The draw example end to end: builds examples/draw with -DSTATIC_TEST under each C compiler, runs the ROM headless on the emulator and checks every pixel of a frame
# against check_draw.py's reconstruction. The scene is drawn by the CPU through the PPU's rev 17 engines, queued a frame ahead (include/zeropoint/zp_draw.h).
#
#   tests/draw/run.sh [zpcc|dos ...]        (default: both)
# Needs: ZeroPoint's build/bin/dump_splash (ZP_BUILD), the toolchain built, python3.
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/../.." && pwd)
ZP_BUILD=${ZP_BUILD:-$ROOT/../ZeroPoint/build}
DUMP=$ZP_BUILD/bin/dump_splash
WORK=${WORK:-$(mktemp -d)}
ccs=("$@"); [ ${#ccs[@]} -eq 0 ] && ccs=(zpcc dos)
[ -x "$DUMP" ] || { echo "missing $DUMP (build ZeroPoint)" >&2; exit 2; }
fail=0
for cc in "${ccs[@]}"; do
  b=$WORK/$cc
  if ! make -s -C "$ROOT/examples/draw" ZPDEV="$ROOT" CC=$cc BUILD="$b" EXTRA=-DSTATIC_TEST > "$WORK/$cc.make.log" 2>&1; then
    echo "  FAIL: the draw example does not build with $cc (see $WORK/$cc.make.log)"; fail=1; continue
  fi
  # five consecutive frames: the CPU must queue a whole scene inside one frame, every frame (a scene that took longer would show as a black or partial frame now and then)
  timeout 600 "$DUMP" none "$b/draw.zpb" "$b/frame" 30 31 32 33 34 > "$WORK/$cc.dump.log" 2>&1
  echo "== $cc"
  for n in 30 31 32 33 34; do python3 "$HERE/check_draw.py" "$b/frame_$n.rgba" || fail=1; done
done
[ $fail -eq 0 ] && echo "all ok"
exit $fail
