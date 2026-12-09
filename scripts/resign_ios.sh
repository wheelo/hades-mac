#!/usr/bin/env bash
# Renew the code signature of Hades II on the paired iPhone. A free (Personal Team) Apple ID signs
# for 7 days; run this again before it expires. Nothing is re-copied: with --romfs separate the
# 4.5 GB game image lives in the app's Documents/romfs.img, and the app keeps the same team and
# bundle identifier, so saves and game data stay put.
#
#   games/hades/scripts/resign_ios.sh                    # paired device, new profile
#   games/hades/scripts/resign_ios.sh --device 00008150-00091C883EBB401C
#   games/hades/scripts/resign_ios.sh --dry-run          # show what would happen
#   games/hades/scripts/resign_ios.sh --keep-profiles    # do not delete the old profile first
#
# Why it deletes the old profile first: Xcode reuses a provisioning profile that has not expired
# yet, and the reinstall then inherits that earlier date instead of getting a fresh 7 days. Same
# reasoning as the repository's scripts/resign_ios.sh.
#
# What it needs: Xcode with your Apple ID (Settings > Accounts), the phone connected and unlocked,
# and the iOS build prepared once by:
#   games/hades/build/refs/nxnative/scripts/build_ipa_from_nsp.py <game folder> -k <prod.keys> \
#       --platform ios --romfs separate --prepare-xcode --team-id <TEAM> --bundle-id <BUNDLE>
set -euo pipefail

root=$(cd "$(dirname "$0")/.." && pwd)
build=${HADES_BUILD:-$root/build/games/HadesII/0100A00019DE0000_build}
project="$build/xcode/DmIOS.xcodeproj"
derived=$build/xcode-derived-data
bundle=${HADES_BUNDLE_ID:-com.wheelo.hades2}
team=${HADES_TEAM_ID:-6EQ3KX6A59}
scheme="Hades II (0100A00019DE0000)"
profiles="$HOME/Library/Developer/Xcode/UserData/Provisioning Profiles"
device=""
dry=0
keep=0
warn_new_profile_days=${HADES_MIN_DAYS:-6}

usage() { awk 'NR>1 && /^#/ { sub(/^# ?/, ""); print; next } NR>1 { exit }' "$0"; exit "${1:-0}"; }
say() { printf '\n== %s\n' "$*"; }
note() { printf '   %s\n' "$*"; }
die() { printf '\n!! %s\n' "$*" >&2; exit 1; }
run() { if [ "$dry" = 1 ]; then note "(dry run) $*"; else "$@"; fi; }

while [ $# -gt 0 ]; do
  case "$1" in
    --device) device=${2:?--device needs a value}; shift 2 ;;
    --keep-profiles) keep=1; shift ;;
    --dry-run) dry=1; shift ;;
    -h|--help) usage 0 ;;
    *) die "unknown argument: $1 (try --help)" ;;
  esac
done

# ---------- preflight ----------
say "checking the machine and the phone"
command -v xcrun >/dev/null || die "no xcrun: install Xcode"
[ -d "$project" ] || die "no Xcode project at $project; prepare it with build_ipa_from_nsp.py --prepare-xcode (see this script's header)"
python=$(command -v python3) || die "no python3"
note "bundle: $bundle   team: $team"

devjson=$(mktemp -t devs)
xcrun devicectl list devices --json-output "$devjson" >/dev/null 2>&1 || die "devicectl failed (is Xcode 15+ installed?)"
devnames=(); devids=(); devlist=()
while IFS=$'\t' read -r dname did dplat; do
  [ -n "${dname:-}" ] || continue
  devnames+=("$dname"); devids+=("$did"); devlist+=("$dname ($did, $dplat)")
done < <("$python" - "$devjson" <<'PY'
import json, sys
for d in json.load(open(sys.argv[1]))['result']['devices']:
    hw, dp = d.get('hardwareProperties', {}), d.get('deviceProperties', {})
    conn = d.get('connectionProperties', {})
    # a simulator is transported over "sameMachine"; only a real device can be signed onto
    if hw.get('platform') in ('iOS', 'visionOS') and conn.get('transportType') != 'sameMachine':
        print('\t'.join([dp.get('name') or '?', hw.get('udid') or '', hw.get('platform', '')]))
PY
)
rm -f "$devjson"
[ ${#devlist[@]} -gt 0 ] || die "no iPhone / iPad found: connect it by cable, unlock it, and trust this Mac"
if [ -z "$device" ]; then
  if [ ${#devlist[@]} -eq 1 ]; then device=${devnames[0]}
  else note "several devices, choose one with --device:"; printf '     %s\n' "${devlist[@]}"; die "several devices paired"; fi
fi
device_udid=""
for i in $(seq 0 $((${#devnames[@]} - 1))); do
  if [ "${devnames[$i]}" = "$device" ] || [ "${devids[$i]}" = "$device" ]; then device_udid=${devids[$i]}; break; fi
done
[ -n "$device_udid" ] || die "device not found among the paired ones: $device"
note "device: $device ($device_udid)"
[ "$keep" = 1 ] && note "keeping existing profiles: the install may only be valid until the old profile's date"

# ---------- 1. drop the stale profile ----------
say "dropping the old provisioning profile for $bundle"
if [ "$keep" = 1 ]; then
  note "profiles kept (--keep-profiles)"
elif [ ! -d "$profiles" ]; then
  note "no $profiles yet: Xcode will make one"
else
  found=0
  while IFS=$'\t' read -r file expiry; do
    [ -n "${file:-}" ] || continue
    found=1
    if [ "$dry" = 1 ]; then note "(dry run) would remove $(basename "$file") (valid until $expiry)"
    else rm -f "$file"; note "removed $(basename "$file") (was valid until $expiry)"; fi
  done < <("$python" - "$profiles" "$bundle" <<'PY'
import glob, os, plistlib, subprocess, sys
profiles, want = sys.argv[1], sys.argv[2]
for f in sorted(glob.glob(os.path.join(profiles, '*.mobileprovision'))):
    raw = subprocess.run(['security', 'cms', '-D', '-i', f], capture_output=True).stdout
    try: d = plistlib.loads(raw)
    except Exception: continue
    aid = d.get('Entitlements', {}).get('application-identifier', '')
    if aid == want or aid.endswith('.' + want):
        print(f + '\t' + str(d.get('ExpirationDate', '?')))
PY
)
  [ "$found" = 1 ] || note "no profile for $bundle on this Mac: Xcode will make one"
fi

# ---------- 2. rebuild (this is what mints the fresh 7-day profile) ----------
say "building Release for the device (unsigned copy, then Xcode signs it)"
run xcrun xcodebuild -project "$project" -scheme "$scheme" -configuration Release \
    -destination "id=$device_udid" -derivedDataPath "$derived" \
    -allowProvisioningUpdates build

app="$derived/Build/Products/Release-iphoneos/DmIOS.app"
[ "$dry" = 1 ] || [ -d "$app" ] || die "build produced no app at $app"

# ---------- 3. install ----------
say "installing on the phone (game data and saves stay in the app container)"
run xcrun devicectl device install app --device "$device_udid" "$app"

# ---------- 4. verify ----------
say "result"
if [ "$dry" = 0 ]; then
  "$python" - "$warn_new_profile_days" "$app" <<'PY'
import datetime, plistlib, subprocess, sys
path, min_days = sys.argv[2] + '/embedded.mobileprovision', float(sys.argv[1])
raw = subprocess.run(['security', 'cms', '-D', '-i', path], capture_output=True, check=True).stdout
d = plistlib.loads(raw)
exp = d['ExpirationDate'].replace(tzinfo=datetime.timezone.utc).astimezone()
now = datetime.datetime.now(datetime.timezone.utc).astimezone()
days = (exp - now).total_seconds() / 86400
flag = '' if days >= min_days else '  <== looks like a reused profile: delete it and run again'
print(f"   profile valid until {exp:%Y-%m-%d %H:%M}  ({days:.1f} days left){flag}")
print(f"   bundle {d.get('Entitlements', {}).get('application-identifier', '?')}")
PY
  note "launching it once, which is the proof the new profile works"
  xcrun devicectl device process launch --device "$device_udid" --terminate-existing "$bundle" >/dev/null \
    && note "launched" || note "could not launch (phone locked?)"
fi
say "done — renew again before the date above (a free Apple ID signs for 7 days)"
