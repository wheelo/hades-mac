#!/usr/bin/env bash
# One-command regression for the self-developed shader/graphics layer.
#
#   games/hades/scripts/verify_layer.sh            # everything
#   games/hades/scripts/verify_layer.sh --quick    # skip the slow builds (assets must exist)
#   make verify-layer
#
# Each check prints PASS or FAIL with the number it measured, so a regression shows up as a number
# that moved rather than as "something went wrong". The expected values are what this machine
# measured on 2026-12-09 (M4 Pro, macOS 26.7.1); they are asserted only where the value is a fixed
# property of the pipeline, and reported (not asserted) where it depends on the game's data.
set -uo pipefail

here=$(cd "$(dirname "$0")/.." && pwd)
cd "$here"
quick=0
[ "${1:-}" = "--quick" ] && quick=1

pass=0; fail=0
declare -a rows
check() { # check <name> <ok|bad> <detail>
  if [ "$2" = ok ]; then pass=$((pass+1)); rows+=("PASS  $1  —  $3")
  else fail=$((fail+1)); rows+=("FAIL  $1  —  $3"); fi
}
note() { printf '   %s\n' "$*"; }
have() { [ -f "$1" ]; }

PY=.venv/bin/python
[ -x "$PY" ] || PY=python3

# ---------- 1. inputs and pins ----------
if have probe/extraction-manifest.json; then
  if "$PY" scripts/verify_pins.py --expected assets/expected-v0.json >/dev/null 2>&1; then
    check "pins" ok "extraction and rewrite match assets/expected-v0.json"
  else
    check "pins" bad "verify_pins failed (see make verify-pins)"
  fi
else
  check "pins" bad "no probe/extraction-manifest.json: run make extract first"
fi

# ---------- 2. the M0 loader ----------
if have build/hades-loader; then
  out=$(HADES_LOAD_ONLY=1 ./build/hades-loader rewritten/v0 2>&1); rc=$?
  if [ $rc -eq 0 ] && printf '%s' "$out" | grep -q "guest code not started"; then
    check "loader (M0)" ok "images mapped, relocated, resolved; exit 0"
  else
    check "loader (M0)" bad "exit $rc"
  fi
else
  check "loader (M0)" bad "no build/hades-loader: run make build/hades-loader"
fi

# ---------- 3. shader products ----------
count_metallib() { ls "$1"/*.metallib 2>/dev/null | wc -l | tr -d ' '; }
if [ "$quick" = 0 ]; then
  note "building the flat shader products (this is the slow part)"
  make --no-print-directory shader-metallib-flat >/dev/null 2>&1
  make --no-print-directory shader-layout >/dev/null 2>&1
fi
n=$(count_metallib build/shader-metallib-flat)
[ "$n" = 88 ] && check "flat metallibs" ok "88 programs" \
              || check "flat metallibs" bad "expected 88, found ${n:-0}"

entries=$(grep -c '^    { "' build/shader-layout.h 2>/dev/null || echo 0)
[ "$entries" = 73 ] && check "uniform layout table" ok "73 shaders with declared slots" \
                    || check "uniform layout table" bad "expected 73 entries, found $entries"

# ---------- 4. the layer itself ----------
if [ -x build/nvn-selftest/nvn-metal ]; then
  out=$(./build/nvn-selftest/nvn-metal build/shader-metallib-flat DefaultBlank.frag.metallib /tmp/verify-selftest.png 2>&1)
  if printf '%s' "$out" | grep -q "230400/230400 pixels drawn"; then
    check "render (offscreen)" ok "230400/230400 pixels from a game shader"
  else
    check "render (offscreen)" bad "$(printf '%s' "$out" | tail -1)"
  fi

  out=$(./build/nvn-selftest/nvn-metal --flat build/shader-metallib-flat Blit2D.frag.metallib /tmp/verify-flat.png 2>&1)
  if printf '%s' "$out" | grep -q "230400/230400 pixels drawn, 2 distinct colours"; then
    check "texture sampling" ok "230400/230400 pixels, 2 colours (checkerboard)"
  else
    check "texture sampling" bad "$(printf '%s' "$out" | tail -1)"
  fi

  out=$(./build/nvn-selftest/nvn-metal --batch build/shader-metallib-flat 2>&1)
  unusable=$(printf '%s' "$out" | sed -n 's/.*, \([0-9]*\) unusable.*/\1/p')
  ran=$(printf '%s' "$out" | sed -n 's/.*programs, \([0-9]*\) ran.*/\1/p')
  if [ "${unusable:-x}" = 0 ] && [ "${ran:-0}" -ge 45 ]; then
    check "fragment coverage" ok "${ran}/64 produce fragments, 0 unusable"
  else
    check "fragment coverage" bad "ran=${ran:-?} unusable=${unusable:-?}"
  fi
else
  check "render (offscreen)" bad "no build/nvn-selftest/nvn-metal: run make nvn-selftest"
  check "texture sampling" bad "skipped"
  check "fragment coverage" bad "skipped"
fi

# ---------- summary ----------
echo
printf '%-6s %-22s %s\n' "state" "check" "measured"
printf '%-6s %-22s %s\n' "------" "----------------------" "------------------------------"
for r in "${rows[@]}"; do
  state=${r%%  *}; rest=${r#*  }
  name=${rest%%  —  *}; detail=${rest#*  —  }
  printf '%-6s %-22s %s\n' "$state" "$name" "$detail"
done
echo
printf '%d passed, %d failed\n' "$pass" "$fail"
[ "$fail" -eq 0 ] || { echo "verify-layer: FAILED"; exit 1; }
echo "verify-layer: all checks pass"
