#!/usr/bin/env bash
# Make the packaged Mac app start the game on double-click, without the launcher window.
#
# The nxnative Mac app is self-contained (its game data is in Contents/PlugIns), but its main binary
# is a launcher that shows a settings window and waits for Play. This replaces that entry point with
# a small script inside the same bundle: it sets the environment the launcher would set and runs the
# host directly. Nothing is copied and no game data moves, so the app stays portable.
#
#   games/hades/scripts/make_mac_direct_launch.sh                 # the default built app
#   games/hades/scripts/make_mac_direct_launch.sh --app <path>    # another packaged app
#   games/hades/scripts/make_mac_direct_launch.sh --revert        # put the launcher back
#
# Re-run it after a rebuild: the packing script rewrites Info.plist.
#
# A launcher that needs the settings window (frame generation, render scale, language…) still works:
# run Contents/MacOS/nxnative directly, or pass --revert first.
set -euo pipefail

here=$(cd "$(dirname "$0")/.." && pwd)
app=${HADES_APP:-$here/build/games/HadesII/Hades II.app}
title=0100A00019DE0000
revert=0
backup=Contents/MacOS/nxnative.orig

while [ $# -gt 0 ]; do
  case "$1" in
    --app) app=${2:?--app needs a value}; shift 2 ;;
    --revert) revert=1; shift ;;
    -h|--help) awk 'NR>1 && /^#/ { sub(/^# ?/, ""); print; next } NR>1 { exit }' "$0"; exit 0 ;;
    *) printf 'unknown argument: %s (try --help)\n' "$1" >&2; exit 2 ;;
  esac
done

[ -d "$app/Contents/MacOS" ] || { echo "no app at $app" >&2; exit 1; }
plist="$app/Contents/Info.plist"
[ -f "$plist" ] || { echo "no Info.plist in $app" >&2; exit 1; }

current=$(/usr/libexec/PlistBuddy -c 'Print :CFBundleExecutable' "$plist" 2>/dev/null || echo '?')

if [ "$revert" = 1 ]; then
  if [ -f "$app/$backup" ]; then
    mv -f "$app/$backup" "$app/Contents/MacOS/nxnative"
    /usr/libexec/PlistBuddy -c 'Set :CFBundleExecutable nxnative' "$plist"
    rm -f "$app/Contents/MacOS/direct"
    codesign --force --deep --sign - "$app" 2>/dev/null || true
    echo "launcher restored (CFBundleExecutable=$current -> nxnative)"
  else
    echo "nothing to revert: $app/$backup is not there (entry point is $current)"
  fi
  exit 0
fi

# Always rewrite the entry script: its content evolves (it gained a log redirect), and re-running
# this must pick that up. Only the Info.plist rewrite and the backup are conditional.
if [ "$current" = "direct" ] && [ -f "$app/Contents/MacOS/direct" ] && \
   grep -q 'direct.log' "$app/Contents/MacOS/direct" 2>/dev/null; then
  echo "already direct with logging: $app"; exit 0
fi

# the launcher keeps the name nxnative; the bundle entry point becomes a script beside it
if [ ! -f "$app/$backup" ]; then cp -p "$app/Contents/MacOS/nxnative" "$app/$backup"; fi

cat > "$app/Contents/MacOS/direct" <<'SCRIPT'
#!/bin/bash
# Packaged by games/hades/scripts/make_mac_direct_launch.sh: start the host without the launcher.
# Saves and logs keep the launcher's own directories (same title ID), so either entry point shares them.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)          # <app>/Contents/MacOS
contents=${here%/MacOS}
title=0100A00019DE0000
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

cd "$sup"
# Output goes to a log, because a Finder launch has no terminal: without this an early failure is
# invisible and the Dock icon just bounces. games/hades/scripts/run_mac.sh is the same run with a tty.
logdir="$HOME/Library/Logs/Hades II"; mkdir -p "$logdir"

# Single instance. This host maps the guest at fixed virtual addresses, so a second copy cannot map
# them and aborts during start-up — the symptom is a Dock icon that bounces and nothing opens
# (measured: abort in font_load_init.cold.1). Raise the running copy instead.
if pgrep -f "$here/dmhost" >/dev/null 2>&1; then
  echo "$(date '+%F %T') already running: raising the existing window" >>"$logdir/direct.log"
  osascript -e 'tell application id "org.nxnative.0100a00019de0000" to activate' >/dev/null 2>&1 || true
  exit 0
fi

exec "$here/dmhost" "$contents/Resources/dm" >>"$logdir/direct.log" 2>&1
SCRIPT
chmod +x "$app/Contents/MacOS/direct"

/usr/libexec/PlistBuddy -c 'Set :CFBundleExecutable direct' "$plist"
codesign --force --deep --sign - "$app" >/dev/null 2>&1 || echo "warning: ad-hoc signing failed (the app may still run locally)" >&2
xattr -d com.apple.provenance "$app" 2>/dev/null || true

echo "entry point: $current -> direct ($app)"
echo "double-click it, or: open \"$app\""
echo "launcher still available: \"$app/Contents/MacOS/nxnative\"   revert with --revert"
