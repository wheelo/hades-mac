#!/usr/bin/env python3
"""Extract the NVN programs (control block + GPU code) from the game's BNSH shaders.

    python3 tools/bnsh_programs.py --keys <prod.keys> [--dump DIR] [--limit N]

The container layout is the one this repository already reads for Tears of the Kingdom
(`games/totk/scripts/prepare_shader_seed.py: bnsh_shaders`), and Hades II's files match it exactly
(`BNSH` + `0xfffe` at 12 + `grsc` at 96):

    [28]                     total size
    [124]                    variation count (u32) + offset of the variation table (u64)
    variations[i] (64 bytes) program offset at +16
    program + 8 / 40 / 48    program header offsets for vs / ps / cs
    header + 8               {u64 control_off, u64 code_off, u32 code_size, u32 control_size}

`control` is the NVN pipeline description (the runtime keys its translation cache on
control+code), `code` is the compiled GPU program. Both are game data: --dump writes them under
a build folder that Git ignores, never into assets/.
"""
import argparse
import hashlib
import json
import struct
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'scripts'))

import extract_romfs as romfs                                              # noqa: E402
from extract_exefs import (common_tickets, container_entries, load_keys,   # noqa: E402
                           nca_ctr_key, nca_inventory, program_nca, record_offset)

STAGES = (('vs', 8), ('ps', 40), ('cs', 48))
SHADER_DIR = 'Shaders/NVN/bin/'


def bounded(data, offset, size):
    if offset < 0 or size < 0 or offset + size > len(data):
        raise ValueError(f'range {offset:#x}+{size:#x} outside {len(data):#x}')
    return data[offset:offset + size]


def programs(data):
    """Yield (stage, control, code) for every program of every variation in one BNSH file."""
    if data[:4] != b'BNSH' or data[12:14] != b'\xff\xfe' or data[96:100] != b'grsc':
        raise ValueError('unsupported BNSH header')
    total = struct.unpack_from('<I', data, 28)[0]
    data = bounded(data, 0, total)
    count, variations = struct.unpack_from('<IQ', data, 124)
    if count > 4096:
        raise ValueError('implausible variation count')
    bounded(data, variations, count * 64)
    for i in range(count):
        program = struct.unpack_from('<Q', data, variations + i * 64 + 16)[0]
        if not program:
            continue
        bounded(data, program, 56)
        for stage, relative in STAGES:
            offset = struct.unpack_from('<Q', data, program + relative)[0]
            if not offset:
                continue
            control_off, code_off, code_size, control_size = struct.unpack_from(
                '<QQII', bounded(data, offset + 8, 24))
            control = bounded(data, control_off, control_size)
            code = bounded(data, code_off, code_size)
            if len(control) < 0x7cc or not code:
                continue                      # older/shorter control layout: not NVN ABI
            # The translator takes the program from code[0x30:] for vs/ps (the first 0x30 bytes are
            # a header) and c1 from control[0x700] (repo: prepare_shader_seed.translation_request).
            c1, length = struct.unpack_from('<II', control, 0x700)
            body = code[0 if stage == 'cs' else 0x30:length]
            c1_bytes = code[c1:length]
            if not body:
                continue
            yield stage, control, body, c1_bytes


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--keys', type=Path, required=True)
    parser.add_argument('--manifest', type=Path, default=ROOT / 'probe/extraction-manifest.json')
    parser.add_argument('--dump', type=Path, help='write control/code pairs here (game data: build folder only)')
    parser.add_argument('--out', type=Path, default=ROOT / 'assets/shader-programs.tsv')
    parser.add_argument('--limit', type=int, help='only the first N shader files (for a quick look)')
    args = parser.parse_args()

    manifest = json.loads(args.manifest.read_text())
    record = manifest['program']
    source = Path(manifest['source'])
    keys = load_keys(args.keys)

    rows = []
    with source.open('rb') as f:
        _, entries = container_entries(f, source.stat().st_size)
        _, hdr = program_nca(nca_inventory(f, entries, keys), record['title_id'])
        ctr_key = nca_ctr_key(hdr, keys, common_tickets(f, entries))
        _, _, levels, read = romfs.romfs_section(f, record_offset(record), hdr, ctr_key)
        size, at = romfs.image_read(read, levels)
        files = [x for x in romfs.list_romfs(at, size)
                 if x['path'].startswith(SHADER_DIR) and x['path'].endswith(('.frag', '.vert'))]
        if args.limit:
            files = sorted(files, key=lambda x: x['path'])[:args.limit]
        for item in sorted(files, key=lambda x: x['path']):
            data = at(item['offset'], item['size'])
            try:
                found = list(programs(data))
            except ValueError as e:
                print(f'warning: {item["path"]}: {e}', file=sys.stderr)
                continue
            for index, (stage, control, code, c1) in enumerate(found):
                key = hashlib.sha256(control + code).hexdigest()
                rows.append({'path': item['path'], 'index': index, 'stage': stage,
                             'control_bytes': len(control), 'code_bytes': len(code),
                             'c1_bytes': len(c1), 'key': key})
                if args.dump:
                    out = args.dump / f'{Path(item["path"]).name}.{stage}{index if index else ""}'
                    out.parent.mkdir(parents=True, exist_ok=True)
                    out.with_suffix('.control').write_bytes(control)
                    out.with_suffix('.code').write_bytes(code)
                    out.with_suffix('.c1').write_bytes(c1)

    if not rows:
        raise SystemExit('no NVN programs found')
    args.out.parent.mkdir(parents=True, exist_ok=True)
    header = '\t'.join(['path', 'index', 'stage', 'control_bytes', 'code_bytes', 'c1_bytes', 'key'])
    args.out.write_text('\n'.join([header] + ['\t'.join(str(r[k]) for k in
                        ('path', 'index', 'stage', 'control_bytes', 'code_bytes', 'c1_bytes', 'key')) for r in rows]) + '\n')

    stages = {}
    for r in rows:
        stages[r['stage']] = stages.get(r['stage'], 0) + 1
    controls = sorted({r['control_bytes'] for r in rows})
    codes = [r['code_bytes'] for r in rows]
    print(json.dumps({'programs': len(rows), 'shader_files': len({r['path'] for r in rows}),
                      'stages': stages, 'control_sizes': controls,
                      'code_bytes_min': min(codes), 'code_bytes_max': max(codes),
                      'code_bytes_total': sum(codes), 'out': str(args.out)}, indent=2))


if __name__ == '__main__':
    main()
