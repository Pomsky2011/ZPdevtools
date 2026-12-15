#!/usr/bin/env bash
# How much slack does the layers microcode have? Builds it with N spin iterations after every queue launch (gen_layers.py --pad N; one iteration is ~13 PPU
# cycles, plus 8 for the setup) and runs test_layers' saturation (LAYERS_SATONLY: the padded code overruns the window tables, so nothing else can run) on each.
# The first N that goes late says how many cycles per launch the saturated frames could still lose. Prints "pad  late-configs  total-configs".
#   slack.sh [pad ...]        default: 0 8 16 32 64 128 256        TEST=path/to/test_layers   SEED=1
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
TEST=${TEST:-$HERE/../../../ZeroPoint/build/bin/test_layers}
WORK=${WORK:-$(mktemp -d)}
pads=("$@"); [ ${#pads[@]} -eq 0 ] && pads=(0 8 16 32 64 128 256)
for n in "${pads[@]}"; do
  python3 "$HERE/gen_layers.py" --pad "$n" -o "$WORK/pad$n.bin" > /dev/null 2>&1
  [ -f "$WORK/pad$n.bin" ] || { echo "$n: no binary"; continue; }
  out=$(LAYERS_SATONLY=1 "$TEST" "$WORK/pad$n.bin" "${SEED:-1}" 2>&1)
  late=$(printf '%s\n' "$out" | grep -c 'LATE:')
  echo "pad $n: $late configurations late ($(printf '%s\n' "$out" | grep -E 'frames loaded' | head -1 | sed 's/^ *//'))"
done
# put the shipped program back (the runs above rewrote the layout headers, identically)
python3 "$HERE/gen_layers.py" > /dev/null
