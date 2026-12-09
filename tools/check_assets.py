#!/usr/bin/env python3
"""Check the Hades II workspace's committed metadata and tooling — no game data needed.

CI cannot run `make verify-layer` (that needs the player's own NSP, keys and derived images), but the
things we *commit* are checkable: the pins, the shader-layout table, the NVN name list, and that every
tool and script still parses. A moved number therefore fails CI instead of passing silently.

    python3 games/hades/tools/check_assets.py
"""
import json
import py_compile
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def main():
    problems = []

    def want(condition, message):
        if not condition:
            problems.append(message)

    # 1. pins identify the right game and drain
    pins = json.loads((ROOT / 'assets/expected-v0.json').read_text())
    want(pins.get('title_id') == '0100A00019DE0000', f"title id is {pins.get('title_id')}")
    build = pins.get('modules', {}).get('main', {}).get('build_id', '')
    want(build.startswith('5219053e5eb156be'), f'main build id is {build[:16]!r}')

    # 2. shader layout: header shape and the number of shaders with declared uniform slots
    rows = [line.split('\t') for line in (ROOT / 'assets/shader-layout.tsv').read_text().splitlines()]
    want(rows and rows[0][0] == 'shader' and len(rows[0]) == 10, 'shader-layout.tsv header changed')
    declared = [r for r in rows[1:] if len(r) > 7 and r[7] not in ('-', '0')]
    want(len(declared) == 73, f'{len(declared)} shaders declare uniform slots, expected 73')
    measured = [r for r in rows[1:] if len(r) > 4 and r[4] != '-']
    want(len(measured) == 55, f'{len(measured)} shaders have measured extents, expected 55')

    # 3. the NVN entry-point list the host table is generated from
    names = (ROOT / 'assets/nvn-names.txt').read_text().split()
    want(len(names) == 535, f'{len(names)} NVN entry names, expected 535')

    # 4. the shader inventory
    inventory = (ROOT / 'assets/shader-inventory.tsv').read_text().splitlines()
    want(len(inventory) == 89, f'{len(inventory) - 1} shader inventory rows, expected 88')

    # 5. everything still parses
    for pattern in ('tools/*.py', 'scripts/*.py', 'third_party/d2r/*.py'):
        for path in sorted(ROOT.glob(pattern)):
            try:
                py_compile.compile(str(path), doraise=True, cfile='/tmp/_check_assets.pyc')
            except py_compile.PyCompileError as e:
                problems.append(f'{path.relative_to(ROOT)}: {e.msg}')
    for script in ('scripts/verify_layer.sh', 'scripts/run_mac.sh', 'scripts/resign_ios.sh',
                   'scripts/make_mac_direct_launch.sh'):
        path = ROOT / script
        if not path.is_file():
            problems.append(f'{script} is missing')
            continue
        result = subprocess.run(['bash', '-n', str(path)], capture_output=True, text=True)
        if result.returncode != 0:
            problems.append(f'{script}: {result.stderr.strip().splitlines()[:1]}')

    if problems:
        print('check_assets: FAILED')
        for p in problems:
            print('  -', p)
        return 1
    print(f'check_assets: ok — {len(declared)} layout rows, {len(measured)} measured, '
          f'{len(names)} NVN names, {len(inventory) - 1} shaders')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
