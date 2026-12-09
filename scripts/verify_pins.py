#!/usr/bin/env python3
"""Check this machine's extracted and rewritten Hades II 0.0.126424 files against the pins.

Pins live in assets/expected-v0.json, made from this dump: the ExeFS files, the module build
IDs, and the three rewritten images. A different game version, a damaged dump, or a rewrite
whose rules changed stops with a diff rather than producing an app that fails at launch.

    python3 scripts/verify_pins.py [--expected assets/expected-v0.json]
"""
import argparse
import hashlib
import json
import struct
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def sha256(path):
    digest = hashlib.sha256()
    with path.open('rb') as f:
        for block in iter(lambda: f.read(8 * 1024 * 1024), b''):
            digest.update(block)
    return digest.hexdigest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--expected', type=Path, default=ROOT / 'assets/expected-v0.json')
    args = parser.parse_args()
    expected = json.loads(args.expected.read_text())
    rows, failures = [], 0

    def compare(label, path, want, required=True):
        nonlocal failures
        if not path.is_file():
            if required:
                failures += 1
                rows.append((label, 'missing', want[:16]))
            return
        got = sha256(path)
        ok = got == want
        failures += 0 if ok else 1
        rows.append((label, 'ok' if ok else got[:16], want[:16]))

    exefs = ROOT / 'probe/exefs'
    for name, want in expected['exefs_sha256'].items():
        compare(f'exefs/{name}', exefs / name, want)

    rewritten = ROOT / 'rewritten/v0'
    for name, want in expected['rewritten_sha256'].items():
        compare(f'rewritten/{name}', rewritten / name, want)

    control = ROOT / 'probe/control.json'
    if control.is_file() and expected.get('display_version'):
        got = json.loads(control.read_text()).get('display_version', '')
        want = expected['display_version']
        ok = got == want
        failures += 0 if ok else 1
        rows.append(('NACP display version', 'ok' if ok else got or 'missing', want))

    npdm = ROOT / 'probe/main-npdm.json'
    if npdm.is_file():
        info = json.loads(npdm.read_text())
        got = info['title_id'].lower().replace('0x', '')
        ok = got == expected['title_id'].lower()
        failures += 0 if ok else 1
        rows.append(('NPDM title id', 'ok' if ok else got, expected['title_id']))

    width = max(len(row[0]) for row in rows)
    for label, got, want in rows:
        print(f'{label:<{width}}  {got:<18}  {want}')
    print()
    if failures:
        print(f'{failures} check(s) differ from {args.expected.name}')
        raise SystemExit(1)
    print(f'all checks match {args.expected.name}')


if __name__ == '__main__':
    main()
