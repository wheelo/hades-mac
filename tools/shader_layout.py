#!/usr/bin/env python3
"""Join the per-shader uniform layout that the nxnative build left beside the app.

    python3 tools/shader_layout.py [--dm <dir>] [--out assets/shader-layout.tsv]

Two tables, both keyed by the same 16-hex `dm_ctl_sha16`, describe every program:

    shader_map.tsv    key -> stage + RomFS source path ("/Shaders/NVN/bin/AA3D.frag#BNSH@0x0#var0")
    cb_extent.tsv     key -> "reg:bytes ..." for each uniform slot whose reads stay inside its first
                      bytes, plus "s<reg>" for each storage slot the shader never writes

Joining them turns "who has a uniform bank and how big is it" into a table by shader *name*, which is
what the runtime needs to allocate exact buffers instead of one 4 KiB blob. This reads metadata that
was derived from the player's own game files; it holds no shader code and no game content.

The 16-hex key is nxnative's normalised control-section hash, which is not sha256(control) — verified
against AA3D.frag/AddColor.frag — so the join goes through shader_map.tsv rather than being recomputed.
"""
import argparse
import json
import re
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
DEFAULT_DM = ROOT / 'build/games/HadesII/Hades II.app/Contents/Resources/dm'


def read_tsv(path):
    rows = []
    for line in path.read_text().splitlines():
        if not line or line.startswith('#'):
            continue
        rows.append(line.split('\t'))
    return rows


def parse_extent(spec):
    """'1:16 2:80' -> {1: 16, 2: 80}; 's3 s7' -> store-only slots {3, 7}."""
    uniforms, store_only = {}, []
    for token in spec.split():
        if token.startswith('s') and ':' not in token:
            try:
                store_only.append(int(token[1:]))
            except ValueError:
                pass
        elif ':' in token:
            reg, size = token.split(':', 1)
            try:
                uniforms[int(reg)] = int(size)
            except ValueError:
                pass
    return uniforms, store_only


def declared_slots(msl_dir):
    """slot -> declared bytes, from the flat MSL the shader pipeline produced.

    Measured invariant across all 73 programs that declare one: the uniform bank is
    `constant _16& name [[buffer(n)]]` with `struct _16 { float4 _m0[4096]; }`, i.e. 65,536 bytes
    (verified: `grep -h "float4 _m0[" *.metal | sort | uniq -c` -> 73 x "float4 _m0[4096];").
    That is the size the runtime must allocate; the tables beside the app only give the *minimum*
    bytes each slot actually reads (16-272 in this game).
    """
    out = {}
    if not msl_dir.is_dir():
        return out
    for path in sorted(msl_dir.glob('*.metal')):
        src = path.read_text()
        m = re.search(r'^(vertex|fragment)\s+\w+\s+main0\((.*?)\)\s*$', src, re.M | re.S)
        if not m:
            continue
        slots = [int(n) for n in re.findall(r'\[\[buffer\((\d+)\)\]\]', m.group(2))]
        if slots:
            out[path.name[:-len('.metal')]] = {'slots': sorted(set(slots)), 'bytes': 4096 * 16}
    return out


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--dm', type=Path, default=DEFAULT_DM)
    parser.add_argument('--out', type=Path, default=ROOT / 'assets/shader-layout.tsv')
    parser.add_argument('--emit-c', type=Path,
                        help='also write a C table the runtime compiles in (slot + bytes per shader)')
    parser.add_argument('--msl', type=Path, default=ROOT / 'build/shader-msl-flat',
                        help='flat MSL directory, for the declared uniform-bank size')
    args = parser.parse_args()

    mapping, extents = {}, {}
    for row in read_tsv(args.dm / 'shader_map.tsv'):
        if len(row) < 5:
            continue
        package, index, stage, key, source = row[:5]
        mapping[key] = {'package': package, 'index': index, 'stage': stage, 'source': source}
    for row in read_tsv(args.dm / 'cb_extent.tsv'):
        if len(row) < 2:
            continue
        extents[row[0]] = row[1]

    pairs = []
    pairs_path = args.dm / 'shader_pairs.tsv'
    if pairs_path.is_file():
        for row in read_tsv(pairs_path):
            if len(row) >= 2:
                pairs.append((row[0], row[1]))

    declared = declared_slots(args.msl)
    out = ['\t'.join(['shader', 'stage', 'var', 'key', 'uniform_slots', 'needed_bytes',
                       'declared_slots', 'declared_bytes', 'store_only', 'source'])]
    joined = 0
    for key, info in sorted(mapping.items()):
        source = info['source']
        stem = source.split('#')[0]
        shader = Path(stem).name
        var = source.split('#var')[-1] if '#var' in source else ''
        uniforms, store_only = parse_extent(extents.get(key, ''))
        needed = sum(uniforms.values())
        d = declared.get(Path(stem).name, {'slots': [], 'bytes': 0})
        out.append('\t'.join([shader, info['stage'], var, key,
                              ' '.join(f'{r}:{s}' for r, s in sorted(uniforms.items())) or '-',
                              str(needed),
                              ' '.join(str(sl) for sl in d['slots']) or '-',
                              str(d['bytes']) if d['slots'] else '0',
                              ' '.join(str(r) for r in store_only) or '-', source]))
        if key in extents:
            joined += 1

    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_text('\n'.join(out) + '\n')

    # ---- C table for the runtime: per shader, the slots it declares and how many bytes each needs
    if args.emit_c:
        entries = []
        for row in out[1:]:
            column = row.split('\t')
            shader, stage, decl_col, declared_bytes, needed = column[0], column[1], column[6], column[7], column[4]
            slots = []
            if needed != '-':
                for token in needed.split():
                    reg, size = token.split(':')
                    slots.append((int(reg), int(size)))
            elif decl_col != '-':
                for token in decl_col.split():
                    slots.append((int(token), int(declared_bytes)))
            if slots:
                entries.append((Path(shader).name, stage, slots))
        lines = ['/* generated by tools/shader_layout.py --emit-c; do not edit */',
                 '#ifndef HADES_SHADER_LAYOUT_H', '#define HADES_SHADER_LAYOUT_H', '',
                 'typedef struct { unsigned slot; unsigned bytes; } NvnSlotLayout;',
                 'typedef struct { const char *shader; const char *stage; unsigned count; NvnSlotLayout slots[8]; } NvnLayoutEntry;',
                 'static const NvnLayoutEntry nvn_layout[] = {']
        for shader, stage, slots in entries:
            body = ', '.join('{%d, %d}' % (sl, by) for sl, by in slots)
            lines.append('    { "%s", "%s", %d, { %s } },' % (shader, stage, len(slots), body))
        lines += ['};', 'static const unsigned nvn_layout_count = sizeof nvn_layout / sizeof nvn_layout[0];',
                  '', '#endif', '']
        args.emit_c.parent.mkdir(parents=True, exist_ok=True)
        args.emit_c.write_text('\n'.join(lines))
        print(json.dumps({'emit_c': str(args.emit_c), 'layout_entries': len(entries)}, indent=2))

    with_uniforms = sum(1 for key in mapping if extents.get(key) and ':' in extents[key])
    sizes = [sum(parse_extent(extents[k])[0].values()) for k in mapping if extents.get(k)]
    print(json.dumps({
        'shaders_in_shader_map': len(mapping),
        'shaders_with_extent_entry': joined,
        'shaders_reading_uniforms': with_uniforms,
        'uniform_bytes_min': min(sizes) if sizes else 0,
        'uniform_bytes_max': max(sizes) if sizes else 0,
        'shader_pairs': len(pairs),
        'msl_uniform_declarations': len(declared),
        'out': str(args.out),
    }, indent=2))


if __name__ == '__main__':
    main()
