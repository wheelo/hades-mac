#!/usr/bin/env bash
# Start the Mac build of Hades II without the launcher window.
#
# The packaged app opens a settings window first and waits for Play. This script skips it: it sets
# the same environment the launcher sets (dm/mac/launcher.c) and runs the host directly, which is
# the path measured at 60 fps (frame 4500, p99 16.76 ms, CPU 0.28 W).
#
#   games/hades/scripts/run_mac.sh                 # play
#   games/hades/scripts/run_mac.sh --window        # windowed (DM_WINDOW=1 instead of fullscreen)
#   games/hades/scripts/run_mac.sh --keys "f700:A,f900:A"   # scripted input, no hands needed
#   games/hades/scripts/run_mac.sh --log FILE      # keep the host's output here
#
# The game data is inside the app (Contents/PlugIns/*.bundle), the save is the launcher's own
# (~/Library/Application Support/nxnative/<title ID>/save), so this changes nothing on disk.
set -euo pipefail

here=$(cd "$(dirname "$0")/.." && pwd)
app=${HADES_APP:-$here/build/games/HadesII/Hades II.app}
title=0100A00019DE0000
keys=""
log=""
window=0

while [ $# -gt 0 ]; do
  case "$1" in
    --keys) keys=${2:?--keys needs a value}; shift 2 ;;
    --log) log=${2:?--log needs a value}; shift 2 ;;
    --window) window=1; shift ;;
    -h|--help) awk 'NR>1 && /^#/ { sub(/^# ?/, ""); print; next } NR>1 { exit }' "$0"; exit 0 ;;
    *) printf 'unknown argument: %s (try --help)\n' "$1" >&2; exit 2 ;;
  esac
done

contents=$app/Contents
[ -d "$contents" ] || { echo "no app at $app (build it with the nxnative packing script; see scripts/README.md)" >&2; exit 1; }

sup="$HOME/Library/Application Support/nxnative/$title"
mkdir -p "$sup/save" "$sup/temp"

export DM_SAVE="$sup/save"
export DM_ROOT="$sup"
export DM_TEMP="$sup/temp"
export DM_ROMFS="$contents/PlugIns/GameData.bundle/Contents/Resources/romfs.img"
export DM_MSL_DIR="$contents/PlugIns/ShaderLibraries.bundle/Contents/Resources"
export DM_FONT_DIR="$contents/Resources/dm/font"
export DM_NVN_SHMAP="$contents/Resources/dm/shader_map.tsv"
export DM_CONTROL_NACP="$contents/Resources/control.nacp"
[ -d "$contents/Resources/html" ] && export DM_HTML="$contents/Resources/html"
[ -d "$contents/PlugIns/PipelineArchive.bundle/Contents/Resources" ] && \
    export DM_PSO_BUNDLE="$contents/PlugIns/PipelineArchive.bundle/Contents/Resources"
[ -n "$keys" ] && export DM_KEYS="$keys"
[ "$window" = 1 ] && export DM_WINDOW=1

[ -f "$DM_ROMFS" ] || { echo "missing the game image at DM_ROMFS=$DM_ROMFS" >&2; exit 1; }
[ -f "$DM_MSL_DIR" ] 2>/dev/null || [ -d "$DM_MSL_DIR" ] || { echo "missing shader libraries at $DM_MSL_DIR" >&2; exit 1; }

echo "host: $contents/MacOS/dmhost" >&2
echo "save: $DM_SAVE" >&2
echo "log:  ${log:-<terminal>}" >&2

if [ -n "$log" ]; then
  exec "$contents/MacOS/dmhost" "$contents/Resources/dm" >"$log" 2>&1
else
  exec "$contents/MacOS/dmhost" "$contents/Resources/dm"
fi
