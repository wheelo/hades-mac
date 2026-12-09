#!/usr/bin/env python3
"""Assemble build/Hades II.app around the already-built loader front end.

    python3 scripts/package_native_app.py

The bundle holds the app binary, the game's own icon, and the three rewritten modules in
Contents/Resources/rewritten/v0. Saves and the M0 loader report live outside the bundle in
~/Library/Logs/Hades II, so replacing the app never touches player data.

Nothing here is game content from anywhere but the player's own dump, and the bundle must not
be shared.
"""
import json
import plistlib
import shutil
import subprocess
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
BUILD = ROOT / 'build'
APP = BUILD / 'Hades II.app'
BINARY = BUILD / 'app/hades-app'
ICON = BUILD / 'AppIcon.icns'
MODULES = ROOT / 'rewritten/v0'
MODULE_FILES = ('rtld.patched.bin', 'main.patched.bin', 'sdk.patched.bin')


def main():
    if not BINARY.is_file():
        raise SystemExit(f'missing {BINARY}; run `make build/app/Hades II` first')
    manifest_path = ROOT / 'probe/extraction-manifest.json'
    if not manifest_path.is_file():
        raise SystemExit('run `make extract` first')
    for name in MODULE_FILES:
        if not (MODULES / name).is_file():
            raise SystemExit(f'missing rewritten/v0/{name}; run `make rewrite` first')

    manifest = json.loads(manifest_path.read_text())
    control = {}
    if (ROOT / 'probe/control.json').is_file():
        control = json.loads((ROOT / 'probe/control.json').read_text())
    version = control.get('display_version', '0.0.126424')

    if APP.exists():
        shutil.rmtree(APP)
    macos = APP / 'Contents/MacOS'
    resources = APP / 'Contents/Resources'
    modules_out = resources / 'rewritten/v0'
    for path in (macos, modules_out):
        path.mkdir(parents=True, exist_ok=True)

    shutil.copy2(BINARY, macos / 'Hades II')
    (macos / 'Hades II').chmod(0o755)
    if ICON.is_file():
        shutil.copy2(ICON, resources / 'AppIcon.icns')
    for name in MODULE_FILES:
        shutil.copy2(MODULES / name, modules_out / name)

    info = {
        'CFBundleName': 'Hades II',
        'CFBundleDisplayName': 'Hades II',
        'CFBundleExecutable': 'Hades II',
        'CFBundleIdentifier': 'local.macnativegames.hades2.m0',
        'CFBundlePackageType': 'APPL',
        'CFBundleShortVersionString': version,
        'CFBundleVersion': version,
        'CFBundleIconFile': 'AppIcon',
        'LSMinimumSystemVersion': '26.0',
        'NSHighResolutionCapable': True,
        'NSHumanReadableCopyright': control.get('author', ''),
        'HadesSourceTitleId': manifest['program']['title_id'],
        'HadesProgramNca': manifest['program']['name'],
    }
    (APP / 'Contents/Info.plist').write_bytes(plistlib.dumps(info))
    (APP / 'Contents/PkgInfo').write_text('APPL????')

    # Ad-hoc signature: the bundle contains the player's own modules, so it is never distributed.
    subprocess.run(['codesign', '--force', '--deep', '--sign', '-', str(APP)], check=True, capture_output=True)

    total = sum(p.stat().st_size for p in APP.rglob('*') if p.is_file())
    print(json.dumps({'app': str(APP), 'version': version,
                      'title_id': manifest['program']['title_id'],
                      'bundle_mb': round(total / 2**20, 1),
                      'icon': ICON.is_file()}, indent=2))
    print('Open it with: open "' + str(APP) + '"')


if __name__ == '__main__':
    main()
