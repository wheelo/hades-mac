#!/usr/bin/env python3
"""Translate the game's 88 BNSH shaders to SPIR-V with this repository's NVN shader translator.

    python3 tools/translate_shaders.py --keys <prod.keys> [--limit N]

Steps: extract each NVN program (control + code) from the RomFS shaders with the same layout the
translator expects, write a job list, and run `totk_xlate` from games/totk/prebuilt. Verified on
this dump: 88 jobs, 88 successes, SPIR-V magic 0x07230203.

The translator binary is copied into build/tools and its quarantine attribute removed, because a
linker-signed ad-hoc binary carrying com.apple.quarantine is killed with SIGKILL by macOS (measured
exit 137). Nothing under games/totk is modified.

Everything this writes (control/code blobs, .spv) is game data and stays under build/.
"""
import argparse
import json
import os
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
TOTK_XLATE = ROOT.parent / 'totk/prebuilt/macos-arm64/totk_xlate'
SPIRV_CROSS_SRC = ROOT.parent.parent / 'TOTK_build/src/SPIRV-Cross'
TOOLS = ROOT / 'build/tools'


def translator():
    """Local, quarantine-free copy of the repository's translator."""
    dst = TOOLS / 'totk_xlate'
    TOOLS.mkdir(parents=True, exist_ok=True)
    if not dst.is_file() or dst.stat().st_mtime < TOTK_XLATE.stat().st_mtime:
        shutil.copy2(TOTK_XLATE, dst)
        dst.chmod(0o755)
        subprocess.run(['xattr', '-d', 'com.apple.quarantine', str(dst)],
                       capture_output=True)
    return dst


def cross_compiler():
    """Build the pinned SPIRV-Cross (aa217ae, the commit games/odyssey pins) once."""
    dst = ROOT / 'build/spirv-cross/spirv-cross'
    if dst.is_file():
        return dst
    if not (SPIRV_CROSS_SRC / 'main.cpp').is_file():
        raise SystemExit(f'SPIRV-Cross sources not found at {SPIRV_CROSS_SRC}')
    dst.parent.mkdir(parents=True, exist_ok=True)
    sources = ['main.cpp', 'spirv_cfg.cpp', 'spirv_cpp.cpp', 'spirv_cross.cpp',
               'spirv_cross_parsed_ir.cpp', 'spirv_cross_util.cpp', 'spirv_glsl.cpp',
               'spirv_hlsl.cpp', 'spirv_msl.cpp', 'spirv_parser.cpp', 'spirv_reflect.cpp']
    subprocess.run(['xcrun', 'clang++', '-O3', '-DNDEBUG', '-std=c++11', '-arch', 'arm64',
                    '-Wno-deprecated-declarations', f'-I{SPIRV_CROSS_SRC}', f'-I{SPIRV_CROSS_SRC}/include']
                   + [str(SPIRV_CROSS_SRC / f) for f in sources] + ['-o', str(dst)], check=True)
    return dst


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--keys', type=Path, required=True)
    parser.add_argument('--manifest', type=Path, default=ROOT / 'probe/extraction-manifest.json')
    parser.add_argument('--programs', type=Path, default=ROOT / 'build/shader-programs')
    parser.add_argument('--out', type=Path, default=ROOT / 'build/shader-spv')
    parser.add_argument('--jobs', type=Path, default=ROOT / 'build/shader-jobs.json')
    parser.add_argument('--metal', type=Path, help='also emit Metal (MSL) with the pinned spirv-cross')
    parser.add_argument('--flat', action='store_true',
                        help='emit flat bindings ([texture(n)]/[sampler(n)]) instead of an argument buffer')
    parser.add_argument('--limit', type=int)
    args = parser.parse_args()

    nan = ['--keys', str(args.keys), '--manifest', str(args.manifest),
           '--dump', str(args.programs), '--limit', str(args.limit)] if args.limit else \
          ['--keys', str(args.keys), '--manifest', str(args.manifest), '--dump', str(args.programs)]
    subprocess.run([sys.executable, str(ROOT / 'tools/bnsh_programs.py')] + nan, check=True,
                   stdout=subprocess.DEVNULL)

    jobs = []
    for code in sorted(args.programs.glob('*.code')):
        stem = code.name[:-len('.code')]
        c1 = code.with_suffix('.c1')
        jobs.append({'key': stem, 'stage': 'ps' if '.frag' in stem else 'vs',
                     'code': os.path.abspath(code),
                     'c1': c1.read_bytes().hex() if c1.is_file() else '',
                     'debug': False})
    if not jobs:
        raise SystemExit('no programs extracted')
    args.jobs.write_text(json.dumps(jobs))
    args.out.mkdir(parents=True, exist_ok=True)

    result = subprocess.run([str(translator()), str(args.jobs), str(args.out)],
                            capture_output=True, text=True)
    sys.stderr.write(result.stderr)
    print(result.stdout.strip())

    flat = args.flat
    if args.metal:
        cross = cross_compiler()
        args.metal.mkdir(parents=True, exist_ok=True)
        failed = []
        for spv in sorted(args.out.glob('*.spv')):
            dst = args.metal / (spv.stem + '.metal')
            # --msl-argument-buffers groups every resource into one struct at buffer(0); NVN binds
            # resources by slot, so --flat emits what the runtime actually wants: [[texture(n)]],
            # [[sampler(n)]] and [[buffer(n)]] bound directly on the encoder.
            flags = ['--msl', '--msl-version', '20300', '--msl-texture-buffer-native',
                     '--msl-pad-fragment-output']
            if not flat:
                flags.insert(2, '--msl-argument-buffers')
            r = subprocess.run([str(cross), str(spv)] + flags + ['--output', str(dst)],
                               capture_output=True, text=True)
            if r.returncode != 0:
                failed.append(spv.stem)
        print(json.dumps({'metal': len(list(args.metal.glob('*.metal'))), 'metal_failed': failed[:5]},
                         indent=2))

    spv = sorted(args.out.glob('*.spv'))
    magic = b'\x03\x02\x23\x07'
    bad = [p.name for p in spv if p.read_bytes()[:4] != magic]
    print(json.dumps({'jobs': len(jobs), 'spv': len(spv), 'bad_magic': bad[:5],
                      'bytes': sum(p.stat().st_size for p in spv), 'out': str(args.out)}, indent=2))
    return 0 if len(spv) == len(jobs) and not bad else 1


if __name__ == '__main__':
    raise SystemExit(main())
