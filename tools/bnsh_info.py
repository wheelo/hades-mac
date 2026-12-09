#!/usr/bin/env python3
"""Inventory the game's precompiled NVN shader programs (BNSH) without extracting the RomFS.

    python3 tools/bnsh_info.py --keys <prod.keys> [--out assets/shader-inventory.tsv]

Each `Shaders/NVN/bin/*.frag|*.vert` starts with the container header `BNSH` followed by
word fields, then a metadata area holding attribute/varying/uniform names, then a `_RLT` chunk.
This tool records the header words and offsets only (no shader code), which is what the
translation milestone needs to plan: how many programs there are, of which stage, how large,
and which header variants exist.

Header words as measured on this dump (all 88 programs agree on w0-w3, w5):

    w0  0x48534e42  "BNSH"
    w1  0            (constant)
    w2  0x00020400   (constant)
    w3  0x000cfeff   (constant; looks like a compiler/build id)
    w4  varies       (0x203c/0x2042/0x3042 seen; stage/format bits, not decoded here)
    w5  0x00600000   (constant)
    w6  varies       offset of the "_RLT" chunk (symbol names sit immediately before it)
    w7  varies       equals the file's total size
"""
import argparse
import hashlib
import json
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'scripts'))

import extract_romfs as romfs                                              # noqa: E402
from extract_exefs import (common_tickets, container_entries, load_keys,   # noqa: E402
                           nca_ctr_key, nca_inventory, program_nca, record_offset)

MAGIC = 0x48534E42          # 'BNSH'
SHADER_DIR = 'Shaders/NVN/bin/'


def subchunks(data):
    """Locate the container's sub-chunks by their 4-byte magics.

    Measured layout (all 88 programs agree):
        0x0000 BNSH header (8 words)
        0x0060 "grsc"  + u32 size + u32 size  (spans up to the _STR chunk)
        0x0b00 "_DIC"  descriptor/instruction constant table
        0x2000 "_STR"  + u32 size             symbol names (attributes/varyings/uniforms)
        tail   "_RLT"  + u32 size             relocation chunk, 240-264 bytes
    The GPU program itself sits inside "grsc"; 0x98761234 appears near its head.
    """
    found = {}
    for magic in (b'grsc', b'_DIC', b'_STR', b'_RLT'):
        off = data.find(magic, 8)
        if off >= 0:
            found[magic.decode()] = off
    return found


def header(data):
    if len(data) < 0x20:
        return None
    import struct
    w = struct.unpack_from('<8I', data, 0)
    if w[0] != MAGIC:
        return None
    sub = subchunks(data)
    marker = data.find(b'\x34\x12\x76\x98', 8)
    return {'size': len(data), 'w2': w[2], 'w3': w[3], 'w4': w[4], 'w5': w[5],
            'chunk': w[6], 'total': w[7],
            'rlt': data[w[6]:w[6] + 4] == b'_RLT' if w[6] + 4 <= len(data) else False,
            'grsc': sub.get('grsc', 0), 'dic': sub.get('_DIC', 0),
            'str': sub.get('_STR', 0), 'marker': marker}


def symbols(data, chunk):
    """Names in the metadata area: printable runs ending before the _RLT chunk."""
    out = []
    start = 0x20
    i = start
    while i < chunk:
        if 0x20 <= data[i] < 0x7f:
            j = i
            while j < chunk and 0x20 <= data[j] < 0x7f:
                j += 1
            if j - i >= 3:
                out.append(data[i:j].decode('ascii'))
            i = j
        else:
            i += 1
    return out


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--keys', type=Path, required=True)
    parser.add_argument('--manifest', type=Path, default=ROOT / 'probe/extraction-manifest.json')
    parser.add_argument('--out', type=Path, default=ROOT / 'assets/shader-inventory.tsv')
    parser.add_argument('--symbols', type=Path, help='also write per-program symbol names here')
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
        for item in sorted(files, key=lambda x: x['path']):
            data = at(item['offset'], item['size'])
            info = header(data)
            if info is None:
                print(f'warning: {item["path"]} is not BNSH', file=sys.stderr)
                continue
            names = symbols(data, info['chunk'])
            rows.append({
                'path': item['path'],
                'stage': Path(item['path']).suffix[1:],
                'size': info['size'],
                'w2': f"{info['w2']:#010x}", 'w3': f"{info['w3']:#010x}", 'w4': f"{info['w4']:#010x}",
                'w5': f"{info['w5']:#010x}", 'chunk': info['chunk'], 'total': info['total'],
                'rlt': 'yes' if info['rlt'] else 'no',
                'grsc_off': info['grsc'], 'dic_off': info['dic'], 'str_off': info['str'],
                'code_marker': info['marker'],
                'symbols': len(names),
                'sha256': hashlib.sha256(data).hexdigest(),
            })
            if args.symbols:
                sym = args.symbols / (Path(item['path']).name + '.txt')
                sym.parent.mkdir(parents=True, exist_ok=True)
                sym.write_text('\n'.join(names) + '\n')

    if not rows:
        raise SystemExit('no BNSH programs found')
    out = ['\t'.join(['path', 'stage', 'size', 'w2', 'w3', 'w4', 'w5', 'chunk_off', 'total', 'rlt',
                        'grsc_off', 'dic_off', 'str_off', 'code_marker', 'symbols', 'sha256'])]
    for r in rows:
        out.append('\t'.join(str(r[k]) for k in
                             ('path', 'stage', 'size', 'w2', 'w3', 'w4', 'w5', 'chunk', 'total', 'rlt',
                              'grsc_off', 'dic_off', 'str_off', 'code_marker', 'symbols', 'sha256')))
    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_text('\n'.join(out) + '\n')

    stages = {}
    for r in rows:
        stages[r['stage']] = stages.get(r['stage'], 0) + 1
    variants = sorted({r['w4'] for r in rows})
    sizes = [r['size'] for r in rows]
    chunk_delta = [r['total'] - r['chunk'] for r in rows]
    print(json.dumps({
        'programs': len(rows), 'stages': stages,
        'bytes': sum(sizes), 'size_min': min(sizes), 'size_max': max(sizes),
        'w4_variants': variants,
        'chunk_to_end_min': min(chunk_delta), 'chunk_to_end_max': max(chunk_delta),
        'symbols_min': min(r['symbols'] for r in rows), 'symbols_max': max(r['symbols'] for r in rows),
        'grsc_offsets': sorted({r['grsc_off'] for r in rows}),
        'str_offsets': sorted({r['str_off'] for r in rows}),
        'code_markers': sorted({r['code_marker'] for r in rows}),
        'out': str(args.out),
    }, indent=2))


if __name__ == '__main__':
    main()
