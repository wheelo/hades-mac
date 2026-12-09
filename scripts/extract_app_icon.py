#!/usr/bin/env python3
"""Read the game's own Control data: its icon becomes the app's icon, and control.nacp carries
the display version ("0.0.126424") that `make pins` records.

    python3 scripts/extract_app_icon.py --keys <prod.keys> --output build/AppIcon.icns

Uses the Program extraction manifest, so the container and key are checked before the icon is
trusted. Writes probe/control.json with the NACP fields (no game content beyond the icon).
"""
import argparse
import json
import re
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'scripts'))

import extract_romfs as romfs                                              # noqa: E402
from extract_exefs import (common_tickets, container_entries, load_keys,   # noqa: E402
                           nca_ctr_key, nca_inventory, record_offset)

ICON_PREFERENCE = ('AmericanEnglish', 'BritishEnglish', 'Japanese', 'French', 'German',
                   'LatinAmericanSpanish', 'Spanish', 'Italian', 'Dutch', 'CanadianFrench',
                   'Portuguese', 'Russian', 'Korean', 'TraditionalChinese', 'SimplifiedChinese')


def control_record(records, title_id):
    controls = [(r, h) for r, h in records if r['content_type'] == 2 and r['title_id'] == title_id]
    if not controls:
        raise SystemExit('no Control NCA for this title in the container')
    return controls[-1]


def nacp_fields(data):
    """Field offsets for this title's control.nacp (16 KiB, no leading magic word).

    Verified against the file: title at 0x0000, author at 0x0200, title id at 0x3038 and the
    display version at 0x3060. A NACP that carries its magic word would shift these by 8; the
    version is found by pattern either way, so only the string fields depend on the layout.
    """
    def text(offset, size):
        return data[offset:offset + size].split(b'\0', 1)[0].decode('utf-8', 'replace')

    match = re.search(rb'[0-9]+\.[0-9]+\.[0-9]+', data[0x3060:0x3080])
    return {'display_version': match.group().decode() if match else '',
            'name': text(0x0000, 0x200),
            'author': text(0x0200, 0x100),
            'title_id': f'{struct.unpack_from("<Q", data, 0x3038)[0]:016X}' if len(data) >= 0x3040 else ''}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--keys', type=Path, required=True)
    parser.add_argument('--manifest', type=Path, default=ROOT / 'probe/extraction-manifest.json')
    parser.add_argument('--output', type=Path, default=ROOT / 'build/AppIcon.icns')
    args = parser.parse_args()

    manifest = json.loads(args.manifest.read_text())
    record = manifest['program']
    source = Path(manifest['source'])
    keys = load_keys(args.keys)

    with source.open('rb') as f:
        _, entries = container_entries(f, source.stat().st_size)
        records = nca_inventory(f, entries, keys)
        control, hdr = control_record(records, record['title_id'])
        ctr_key = nca_ctr_key(hdr, keys, common_tickets(f, entries))
        _, _, levels, read = romfs.romfs_section(f, record_offset(control), hdr, ctr_key)
        size, at = romfs.image_read(read, levels)
        files = {item['path']: item for item in romfs.list_romfs(at, size)}

        nacp = files.get('control.nacp')
        if nacp:
            info = nacp_fields(at(nacp['offset'], nacp['size']))
            (ROOT / 'probe/control.json').write_text(json.dumps(info, indent=2) + '\n')
            print(json.dumps(info, indent=2))

        icon = next((files[f'icon_{lang}.dat'] for lang in ICON_PREFERENCE
                     if f'icon_{lang}.dat' in files), None)
        if icon is None:
            raise SystemExit('no icon_*.dat in the Control data')
        with tempfile.TemporaryDirectory() as tmp:
            tmp = Path(tmp)
            (tmp / 'icon.jpg').write_bytes(at(icon['offset'], icon['size']))
            iconset = tmp / 'AppIcon.iconset'
            iconset.mkdir()
            for base in (16, 32, 128, 256, 512):
                for scale in (1, 2):
                    px = base * scale
                    name = f'icon_{base}x{base}{"@2x" if scale == 2 else ""}.png'
                    subprocess.run(['sips', '-s', 'format', 'png', '-z', str(px), str(px),
                                    str(tmp / 'icon.jpg'), '--out', str(iconset / name)],
                                   check=True, capture_output=True)
            args.output.parent.mkdir(parents=True, exist_ok=True)
            subprocess.run(['iconutil', '-c', 'icns', str(iconset), '-o', str(args.output)], check=True)
    print(args.output)


if __name__ == '__main__':
    main()
