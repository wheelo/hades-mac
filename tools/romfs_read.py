#!/usr/bin/env python3
"""Read one file out of the game's RomFS without extracting the 4.5 GB image.

    python3 tools/romfs_read.py Shaders/NVN/bin/Default.vert --out /tmp/Default.vert

The Program NCA and its IVFC layout come from `make extract` (probe/extraction-manifest.json);
keys stay in memory. Use it to look at a shader, a Lua script or a package manifest while the
runtime is still being built.
"""
import argparse
import json
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'scripts'))

import extract_romfs as romfs                                  # noqa: E402
from extract_exefs import (container_entries, common_tickets, load_keys, nca_ctr_key,  # noqa: E402
                           nca_inventory, program_nca, record_offset)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('path', help='path inside the RomFS, e.g. Shaders/NVN/bin/Default.vert')
    parser.add_argument('--keys', type=Path, required=True)
    parser.add_argument('--manifest', type=Path, default=ROOT / 'probe/extraction-manifest.json')
    parser.add_argument('--out', type=Path, help='write here instead of stdout')
    args = parser.parse_args()

    manifest = json.loads(args.manifest.read_text())
    record = manifest['program']
    source = Path(manifest['source'])
    keys = load_keys(args.keys)
    with source.open('rb') as f:
        _, entries = container_entries(f, source.stat().st_size)
        _, hdr = program_nca(nca_inventory(f, entries, keys), record['title_id'])
        ctr_key = nca_ctr_key(hdr, keys, common_tickets(f, entries))
        section, fs, levels, read = romfs.romfs_section(f, record_offset(record), hdr, ctr_key)
        size, at = romfs.image_read(read, levels)
        files = romfs.list_romfs(at, size)
        match = next((x for x in files if x['path'] == args.path), None)
        if match is None:
            raise SystemExit(f'no such RomFS path: {args.path}')
        data = at(match['offset'], match['size'])
    if args.out:
        args.out.parent.mkdir(parents=True, exist_ok=True)
        args.out.write_bytes(data)
        print(f'{args.path}: {len(data)} bytes -> {args.out}')
    else:
        sys.stdout.buffer.write(data)


if __name__ == '__main__':
    main()
