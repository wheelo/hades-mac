#!/usr/bin/env python3
"""Generate the loader tables for the three rewritten Hades II 0.0.126424 modules.

Reads what `make rewrite` and `make modules` produced and writes build/runtime_tables.h:
segment layout, every dynamic symbol, RELR + RELA relocations, and the host gates the
rewriter recorded. This is the same table shape the Tears of the Kingdom loader consumes;
the generator itself is title-agnostic apart from the three module names.

    python3 scripts/prepare_runtime.py [--rewritten rewritten/v0] [--elf probe/elf]
"""
import argparse
import json
import struct
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'third_party/d2r'))
from relr import decode_relr                     # noqa: E402

MODULES = ('rtld', 'main', 'sdk')
KINDS = {257, 1025, 1026, 1027}                  # ABS64, GLOB_DAT, JUMP_SLOT, RELATIVE


def layout(fixups):
    values = {}
    for line in fixups.read_text().splitlines():
        if line.startswith('#'):
            _, key, value = line.split()
            values[key] = int(value, 0)
    return values


def dynamic(image):
    mod0 = struct.unpack_from('<I', image, 4)[0]
    assert image[mod0:mod0 + 4] == b'MOD0', 'MOD0 missing'
    dyn = mod0 + struct.unpack_from('<i', image, mod0 + 4)[0]
    tags = {}
    for index in range(4096):
        tag, value = struct.unpack_from('<qQ', image, dyn + 16 * index)
        if tag == 0:
            break
        tags[tag] = value
    else:
        raise ValueError('unterminated dynamic table')
    return tags


def relocations(image, tags, lay):
    relocated, relocs = set(), []
    for where, addend in decode_relr(image, tags, lay['DATA_OFF'], lay['KEY_PAGE_OFF']):
        relocated.add(where)
        relocs.append((where, 1027, 0, addend))
    for address, size in [(tags.get(7), tags.get(8)), (tags.get(23), tags.get(2))]:
        if not address or not size:
            continue
        assert size % 24 == 0, 'unexpected RELA size'
        for offset in range(address, address + size, 24):
            where, info, addend = struct.unpack_from('<QQq', image, offset)
            kind, symbol = info & 0xffffffff, info >> 32
            assert kind in KINDS, f'unsupported relocation {kind}'
            assert lay['DATA_OFF'] <= where <= lay['KEY_PAGE_OFF'] - 8, 'relocation outside data'
            assert where not in relocated, 'duplicate relocation'
            relocated.add(where)
            relocs.append((where, kind, symbol, addend))
    relocs.sort()
    return relocs


def symbols(image, tags, relocs, inventory):
    """Parse the full dynsym up to the highest index a relocation or the inventory mentions.
    The inventory lists only named imports/exports; relocation symbols index the raw table."""
    symtab, strtab, strsz = tags[6], tags[5], tags[10]
    needed = max([r[2] for r in relocs] + [s['index'] for s in inventory['imports'] + inventory['exports']])
    rows = []
    for i in range(needed + 1):
        no, info, _, section, value, size = struct.unpack_from('<IBBHQQ', image, symtab + 24 * i)
        end = image.find(b'\0', strtab + no, strtab + strsz)
        assert end >= 0, 'unterminated dynstr'
        rows.append(dict(name=image[strtab + no:end].decode('utf-8', 'replace'), value=value, size=size,
                         defined=section != 0, binding=info >> 4, type=info & 15))
    return rows


def gates(path):
    rows = []
    if path.is_file():
        for line in path.read_text().splitlines():
            ret, kind, arg, original = line.split()
            assert kind in ('cntpct', 'cntvct', 'svc', 'spin', 'obs'), kind
            rows.append((int(ret, 0), int(original, 0), {'svc': 0, 'spin': 2}.get(kind, 1), int(arg, 0)))
    rows.sort()
    assert len({row[0] for row in rows}) == len(rows), 'duplicate gate return address'
    return rows


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--rewritten', type=Path, default=ROOT / 'rewritten/v0')
    parser.add_argument('--elf', type=Path, default=ROOT / 'probe/elf')
    parser.add_argument('--output', type=Path, default=ROOT / 'build/runtime_tables.h')
    args = parser.parse_args()

    modules = []
    for name in MODULES:
        image_path = args.rewritten / f'{name}.patched.bin'
        if not image_path.is_file():
            raise SystemExit(f'missing {image_path}; run `make rewrite` first')
        inventory_path = args.elf / f'{name}-inventory.json'
        if not inventory_path.is_file():
            raise SystemExit(f'missing {inventory_path}; run `make modules` first')
        image = image_path.read_bytes()
        lay = layout(args.rewritten / f'{name}.fixups.tsv')
        tags = dynamic(image)
        inventory = json.loads(inventory_path.read_text())
        relocs = relocations(image, tags, lay)
        modules.append(dict(
            name=name, image=image, layout=lay, tags=tags,
            symbols=symbols(image, tags, relocs, inventory),
            relocs=relocs,
            gates=gates(args.rewritten / f'{name}.gates.tsv'),
        ))

    lines = ['/* Generated locally from the player\'s own rewritten modules; do not commit. */']
    for n, m in enumerate(modules):
        lines.append(f'static const Reloc reloc_{n}[] = {{')
        lines.extend(f'{{{w}ULL,{k},{s},{a}LL}},' for w, k, s, a in m['relocs'])
        lines.append('};')
        lines.append(f'static const Symbol symbol_{n}[] = {{')
        lines.extend('{' + f'{json.dumps(s["name"])},{s["value"]}ULL,{s["size"]}ULL,{int(s["defined"])},'
                            f'{s["binding"]},{s["type"]}' + '},' for s in m['symbols'])
        lines.append('};')
        lines.append(f'static const Gate gate_{n}[] = {{')
        lines.extend(f'{{{r}ULL,{o}ULL,{t},{a}}},' for r, o, t, a in m['gates'])
        if not m['gates']:
            lines.append('{0,0,0,0},')
        lines.append('};')
    lines.append('static Module modules[] = {')
    for n, m in enumerate(modules):
        lay, tags = m['layout'], m['tags']
        lines.append('{'
                     f'.name={json.dumps(m["name"])},.file_size={len(m["image"])}ULL,'
                     f'.text_end={lay["TEXT_END"]}ULL,.ro_off={lay["RO_OFF"]}ULL,.data_off={lay["DATA_OFF"]}ULL,'
                     f'.patch_off={lay["PATCH_OFF"]}ULL,.key_off={lay["KEY_PAGE_OFF"]}ULL,'
                     f'.symbols=symbol_{n},.nsym={len(m["symbols"])},'
                     f'.relocs=reloc_{n},.nreloc={len(m["relocs"])},'
                     f'.gates=gate_{n},.ngate={len(m["gates"])},'
                     f'.init={tags.get(12, 0)}ULL,.init_array={tags.get(25, 0)}ULL,'
                     f'.init_size={tags.get(27, 0)}ULL'
                     '},')
    lines.append('};')
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text('\n'.join(lines) + '\n')
    detail = [{k: v for k, v in m.items() if k not in ('image', 'symbols', 'relocs', 'gates')} |
              {'symbols': len(m['symbols']), 'relocs': len(m['relocs']), 'gates': len(m['gates'])}
              for m in modules]
    (args.output.parent / 'runtime-layout.json').write_text(json.dumps(detail, indent=2) + '\n')
    print(json.dumps({'modules': [{'name': d['name'], 'relocs': d['relocs'], 'gates': d['gates'],
                                   'symbols': d['symbols']} for d in detail]}, indent=2))


if __name__ == '__main__':
    main()
