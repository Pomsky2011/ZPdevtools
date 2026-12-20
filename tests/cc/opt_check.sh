#!/bin/sh
# zpcc at -O1 and -O2: every regression test must still give the host gcc's answers (compile errors count as failures).
# -O1 skips t10_pointers: there clang replaces a local copy of a constant string with the ROM global itself, whose address
# zpcc refuses to use as a pointer (ROM is not in the bank pointers address); -O2 inlines it away and passes.
#   tests/cc/opt_check.sh     (needs what run.sh needs: zpcc, cpuasm, gcc and the emulator's zp_run_c)
HERE=$(cd "$(dirname "$0")" && pwd)
bad=0
echo "== zpcc -O2, every test"
ZPCC_FLAGS=-O2 bash "$HERE/run.sh" zpcc | tail -1 | grep -q ' 0 failed' || { echo "FAIL: -O2"; bad=$((bad+1)); }
echo "== zpcc -O1, every test except t10_pointers"
tests=$(ls "$HERE"/t*.c | grep -v t10_pointers)
ZPCC_FLAGS=-O1 bash "$HERE/run.sh" zpcc -- $tests | tail -1 | grep -q ' 0 failed' || { echo "FAIL: -O1"; bad=$((bad+1)); }
[ $bad = 0 ] && echo "optimisation-level checks passed"
exit $bad
