#!/usr/bin/env bash
# Copy a Hades II save slot to the Mac save folder and/or to the iPhone's app container.
#
#   games/hades/scripts/sync_saves.sh --slot 4                 # Mac + iOS, slot 4 from --source
#   games/hades/scripts/sync_saves.sh --source "~/Downloads/…/Profile4.sav" --to ios
#   games/hades/scripts/sync_saves.sh --slot 4 --to mac --dry-run
#   games/hades/scripts/sync_saves.sh --pull                   # copy the phone's save back to the Mac
#
# Where the saves live:
#   Mac   ~/Library/Application Support/nxnative/0100A00019DE0000/save/
#   iOS   <app container>/Documents/save/            (nxnative keeps its own backups in
#                                                      Documents/save-backups/)
# `activeProfile` is a 16-byte binary: "SGB1" + u32 length + "ProfileN" — the slot the game loads.
#
# Nothing is deleted: the target save folder is copied to a timestamped folder first, both on the Mac
# and inside the phone's save-backups/. The game must not be running while its files are replaced.
set -euo pipefail

here=$(cd "$(dirname "$0")/.." && pwd)
device=""
bundle=${HADES_BUNDLE_ID:-com.wheelo.hades2}
title_id=0100A00019DE0000
mac_save="$HOME/Library/Application Support/nxnative/$title_id/save"
source_path=""
slot=""
to="both"
dry=0
pull=0
default_source="/Users/jz/Downloads/d3r/H2_1.0_100_Save by CloversDad"

usage() { awk 'NR>1 && /^#/ { sub(/^# ?/, ""); print; next } NR>1 { exit }' "$0"; exit "${1:-0}"; }
say() { printf '\n== %s\n' "$*"; }
note() { printf '   %s\n' "$*"; }
die() { printf '\n!! %s\n' "$*" >&2; exit 1; }
run() { if [ "$dry" = 1 ]; then note "(dry run) $*"; else "$@"; fi; }

while [ $# -gt 0 ]; do
  case "$1" in
    --source) source_path=${2:?--source needs a value}; shift 2 ;;
    --slot) slot=${2:?--slot needs a value}; shift 2 ;;
    --to) to=${2:?--to needs mac|ios|both}; shift 2 ;;
    --device) device=${2:?--device needs a value}; shift 2 ;;
    --bundle) bundle=${2:?--bundle needs a value}; shift 2 ;;
    --pull) pull=1; shift ;;
    --dry-run) dry=1; shift ;;
    -h|--help) usage 0 ;;
    *) die "unknown argument: $1 (try --help)" ;;
  esac
done
case "$to" in mac|ios|both) ;; *) die "--to takes mac, ios or both" ;; esac

# ---------- device ----------
resolve_device() {
  [ -n "$device" ] && { echo "$device"; return; }
  local json; json=$(mktemp -t devs)
  xcrun devicectl list devices --json-output "$json" >/dev/null 2>&1 || die "devicectl failed"
  python3 - "$json" <<'PY'
import json, sys
for d in json.load(open(sys.argv[1]))['result']['devices']:
    hw, dp, conn = d.get('hardwareProperties', {}), d.get('deviceProperties', {}), d.get('connectionProperties', {})
    if hw.get('platform') in ('iOS', 'visionOS') and conn.get('transportType') != 'sameMachine':
        print(hw.get('udid') or ''); break
PY
  rm -f "$json"
}

# ---------- source ----------
if [ "$pull" = 1 ]; then
  [ "$to" = mac ] || to=mac
else
  [ -n "$source_path" ] || source_path=$default_source
  [ -e "$source_path" ] || die "no such source: $source_path"
fi

# a folder is searched for Profile<N>.sav; a file is taken as is
if [ "$pull" = 0 ]; then
  if [ -d "$source_path" ]; then
    if [ -n "$slot" ]; then
      src_file="$source_path/Profile$slot.sav"
      [ -f "$src_file" ] || die "no Profile$slot.sav in $source_path"
    else
      src_file=$(ls "$source_path"/Profile*.sav 2>/dev/null | head -1)
      [ -n "$src_file" ] || die "no Profile*.sav in $source_path"
      slot=$(basename "$src_file" .sav | tr -dc '0-9')
    fi
  else
    src_file=$source_path
    [ -n "$slot" ] || slot=$(basename "$src_file" .sav | tr -dc '0-9')
  fi
  [ -n "$slot" ] || die "cannot tell the slot from $src_file (pass --slot N)"
  note "source: $src_file  (slot $slot)"
fi

# activeProfile payload: "SGB1" + u32 length + "ProfileN"
write_active_profile() { # write_active_profile <dir> <slot>
  local dir=$1
  local name="Profile$2"
  local path="$dir/activeProfile"
  local tmp
  tmp=$(mktemp)
  printf 'SGB1' > "$tmp"
  python3 - "$tmp" "$name" <<'PY'
import struct, sys
path, name = sys.argv[1], sys.argv[2]
with open(path, 'ab') as f:
    f.write(struct.pack('<I', len(name)) + name.encode())
PY
  run cp "$tmp" "$path"
  rm -f "$tmp"
  note "activeProfile -> $name"
}

backup_dir() { # backup_dir <dir> <label>
  local dir=$1
  local label=$2
  local stamp
  stamp=$(date '+%Y-%m-%d %H.%M.%S')
  if [ -d "$dir" ] && [ -n "$(ls -A "$dir" 2>/dev/null)" ]; then
    run cp -R "$dir" "$dir-backups/$stamp $label"
    note "backup: $dir-backups/$stamp $label"
  else
    note "nothing to back up in $dir"
  fi
}

# ---------- Mac ----------
if [ "$to" = mac ] || [ "$to" = both ]; then
  say "Mac: $mac_save"
  [ "$pull" = 1 ] && die "--pull with --to mac is not supported (the Mac is already the destination)"
  mkdir -p "$mac_save"
  backup_dir "$mac_save" "before sync"
  run cp "$src_file" "$mac_save/Profile$slot.sav"
  write_active_profile "$mac_save" "$slot"
  note "stored $(basename "$src_file") ($(wc -c < "$src_file" | tr -d ' ') bytes)"
fi

# ---------- iOS ----------
if [ "$to" = ios ] || [ "$to" = both ]; then
  say "iOS: com.wheelo.hades2"
  dev=$(resolve_device)
  [ -n "$dev" ] || die "no iOS device found (connect it, unlock it, trust this Mac)"
  note "device: $dev"

  devcopy() { # devcopy <local> <container path>
    if [ "$dry" = 1 ]; then note "(dry run) devicectl copy $1 -> $2"; return 0; fi
    xcrun devicectl device copy to --device "$dev" \
      --domain-type appDataContainer --domain-identifier "$bundle" \
      --source "$1" --destination "$2" >/dev/null
  }

  if [ "$pull" = 1 ]; then
    say "pulling the phone's save to the Mac"
    mkdir -p "$mac_save"
    backup_dir "$mac_save" "before pull"
    tmpd=$(mktemp -d)
    xcrun devicectl device copy from --device "$dev" \
      --domain-type appDataContainer --domain-identifier "$bundle" \
      --source "Documents/save/activeProfile" --destination "$tmpd/activeProfile" >/dev/null
    active=$(python3 - "$tmpd/activeProfile" <<'PY'
import sys
raw = open(sys.argv[1], 'rb').read()
print(raw[8:].decode('ascii', 'replace') if raw[:4] == b'SGB1' else '')
PY
)
    note "phone slot: ${active:-unknown}"
    if [ -n "$active" ]; then
      xcrun devicectl device copy from --device "$dev" \
        --domain-type appDataContainer --domain-identifier "$bundle" \
        --source "Documents/save/$active.sav" --destination "$mac_save/$active.sav" >/dev/null
      write_active_profile "$mac_save" "${active#Profile}"
      note "pulled $active.sav"
    fi
    rm -rf "$tmpd"
    to=mac
  else
    # keep a copy of what the phone has before replacing it
    stamp=$(date '+%Y-%m-%d %H.%M.%S')
    devcopy_existing() {
      local tmpd; tmpd=$(mktemp -d)
      if xcrun devicectl device copy from --device "$dev" --domain-type appDataContainer \
           --domain-identifier "$bundle" --source "Documents/save/Profile$slot.sav" \
           --destination "$tmpd/old.sav" >/dev/null 2>&1; then
        run mkdir -p "$mac_save-backups/$stamp before ios sync"
        run cp "$tmpd/old.sav" "$mac_save-backups/$stamp before ios sync/Profile$slot.sav"
        note "kept the phone's previous Profile$slot.sav under save-backups/"
      fi
      rm -rf "$tmpd"
    }
    devcopy_existing
    devcopy "$src_file" "Documents/save/Profile$slot.sav"
    tmp=$(mktemp); printf 'SGB1' > "$tmp"
    python3 - "$tmp" "Profile$slot" <<'PY'
import struct, sys
with open(sys.argv[1], 'ab') as f:
    f.write(struct.pack('<I', len(sys.argv[2])) + sys.argv[2].encode())
PY
    devcopy "$tmp" "Documents/save/activeProfile"
    rm -f "$tmp"
    note "pushed Profile$slot.sav and activeProfile"
  fi
fi

say "done"
note "quit the game on the Mac and on the phone before its files are replaced (done above only if it was closed)"
note "on iOS the launcher is skipped by Documents/env.txt (DM_LAUNCHER=0); the save shows in slot $slot"
