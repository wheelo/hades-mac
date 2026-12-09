#!/usr/bin/env python3
"""Pin this machine's extraction and rewrite so later builds can be compared against it.

    python3 tools/make_pins.py            # writes assets/expected-v0.json and probe/main-npdm.json

`make verify-pins` then stops with a diff if a different game version, a damaged dump, or a
changed rewrite rule produces different modules. The pins hold hashes, build IDs and counts
only — no game content.
"""
import argparse
import hashlib
import json
import struct
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
MODULES = ('rtld', 'main', 'sdk')


def sha256(path):
    digest = hashlib.sha256()
    with path.open('rb') as f:
        for block in iter(lambda: f.read(8 * 1024 * 1024), b''):
            digest.update(block)
    return digest.hexdigest()


def npdm_info(path):
    data = path.read_bytes()
    if data[:4] != b'META':
        raise SystemExit(f'{path}: not an NPDM (META)')
    name = data[0x20:0x30].split(b'\0', 1)[0].decode('ascii', 'replace')
    title = struct.unpack_from('<Q', data, 0x480)[0] if len(data) >= 0x488 else 0
    services = []
    for field in data.split(b'\0'):
        if b':' in field or field in (b'hid', b'lm', b'ntc', b'nvdrv', b'pcm', b'set', b'vi'):
            try:
                text = field.decode('ascii')
            except UnicodeDecodeError:
                continue
            if 2 <= len(text) <= 32 and all(32 < ord(c) < 127 for c in text):
                services.append(text)
    return {'program_name': name, 'title_id': f'0x{title:016x}',
            'service_hint': sorted(set(services))[:40]}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--version', default='0.0.126424', help='display version this workspace targets')
    parser.add_argument('--output', type=Path, default=ROOT / 'assets/expected-v0.json')
    args = parser.parse_args()

    exefs = ROOT / 'probe/exefs'
    rewritten = ROOT / 'rewritten/v0'
    manifest_path = ROOT / 'probe/extraction-manifest.json'
    if not manifest_path.is_file():
        raise SystemExit('run `make extract` first')
    manifest = json.loads(manifest_path.read_text())
    title_id = manifest['program']['title_id']
    if not (exefs / 'main').is_file():
        raise SystemExit('run `make extract` first')

    # The display version lives in the Control NCA's NACP (probe/control.json, written by
    # scripts/extract_app_icon.py). Warn rather than guess when it has not been read yet.
    control_path = ROOT / 'probe/control.json'
    control = {}
    if control_path.is_file():
        control = json.loads(control_path.read_text())
        if control.get('display_version') and control['display_version'] != args.version:
            raise SystemExit(f"this dump is {control['display_version']}, not {args.version}; "
                             "check the NSP or pass --version")
    else:
        print('warning: probe/control.json missing; run scripts/extract_app_icon.py to pin the NACP version',
              file=sys.stderr)

    exefs_sha = {path.name: sha256(path) for path in sorted(exefs.iterdir()) if path.is_file()}
    rewritten_sha = {}
    for name in MODULES:
        patched = rewritten / f'{name}.patched.bin'
        if patched.is_file():
            rewritten_sha[patched.name] = sha256(patched)

    npdm = npdm_info(exefs / 'main.npdm')
    (ROOT / 'probe/main-npdm.json').write_text(json.dumps(npdm, indent=2) + '\n')

    modules = {}
    for name in MODULES:
        inventory = ROOT / f'probe/elf/{name}-inventory.json'
        if inventory.is_file():
            info = json.loads(inventory.read_text())
            modules[name] = {'build_id': info['build_id'], 'nso_sha256': info['nso_sha256'],
                             'imports': len(info['imports']), 'exports': len(info['exports']),
                             'needed': info['needed']}

    pins = {
        'title_id': title_id,
        'display_version': control.get('display_version') or args.version,
        'program_name': npdm['program_name'],
        'source': {'container': manifest['container'], 'size': manifest['source_size'],
                   'program_nca': manifest['program']['name']},
        'exefs_sha256': exefs_sha,
        'rewritten_sha256': rewritten_sha,
        'modules': modules,
        'integrity': 'ExeFS blocks verified by the container; RSA signatures not checked',
    }
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(json.dumps(pins, indent=2) + '\n')
    print(json.dumps({'pins': str(args.output), 'title_id': title_id, 'version': args.version,
                      'exefs_files': len(exefs_sha), 'rewritten_files': len(rewritten_sha),
                      'modules': {k: v['build_id'][:16] for k, v in modules.items()}}, indent=2))


if __name__ == '__main__':
    main()
