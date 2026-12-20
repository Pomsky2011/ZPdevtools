#!/bin/sh
# zpcc at -O1, -O2, -Os and -Oz: every regression test must still give the host gcc's answers (compile errors count as failures).
#   tests/cc/opt_check.sh     (needs what run.sh needs: zpcc, cpuasm, gcc and the emulator's zp_run_c)
HERE=$(cd "$(dirname "$0")" && pwd)
bad=0
for lvl in O1 O2 Os Oz; do
    echo "== zpcc -$lvl, every test"
    ZPCC_FLAGS=-$lvl bash "$HERE/run.sh" zpcc | tail -1 | grep -q ' 0 failed' || { echo "FAIL: -$lvl"; bad=$((bad+1)); }
done
[ $bad = 0 ] && echo "optimisation-level checks passed"
exit $bad
