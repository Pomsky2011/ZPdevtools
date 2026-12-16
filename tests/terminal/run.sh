#!/usr/bin/env bash
# The text terminal end to end: builds examples/terminal with -DSTATIC_TEST under each C compiler, runs the ROM headless on the emulator (the font is
# 768 tiles uploaded one by one through the PPU's mailbox, ~2.5 s of console time before the first frame) and checks every pixel of the box against
# check_terminal.py's reconstruction from the font sheet and the colour pairs.
#
#   tests/terminal/run.sh [zpcc|dos ...]        (default: both)
# Needs: ZeroPoint's build/bin/dump_splash (ZP_BUILD), the toolchain built, python3 with Pillow.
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
  if ! make -s -C "$ROOT/examples/terminal" ZPDEV="$ROOT" CC=$cc BUILD="$b" EXTRA=-DSTATIC_TEST > "$WORK/$cc.make.log" 2>&1; then
    echo "  FAIL: the terminal example does not build with $cc (see $WORK/$cc.make.log)"; fail=1; continue
  fi
  timeout 900 "$DUMP" none "$b/term.zpb" "$b/frame" 300 > "$WORK/$cc.dump.log" 2>&1
  echo "== $cc"
  python3 "$HERE/check_terminal.py" "$b" "$b/frame_300.rgba" || fail=1
done
[ $fail -eq 0 ] && echo "all ok"
exit $fail
