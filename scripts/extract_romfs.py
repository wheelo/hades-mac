#!/usr/bin/env python3
"""Read the Program RomFS of a Switch NSP in place: list it, or verify and extract it.

`--list` decrypts only the RomFS header and its directory/file tables (a few MB), so the
13 GB image never has to be written to answer "what is in this game". The default action
verifies the FS header and all six IVFC levels and writes `romfs.bin` plus `index.json`,
exactly as games/totk/scripts/extract_romfs.py does for Tears of the Kingdom.

The title is taken from the ExeFS extraction manifest (games/hades/scripts/extract_exefs.py),
so the same container check runs before any data is trusted.
"""
import argparse
import hashlib
import json
import struct
from collections import Counter
from pathlib import Path

from cryptography.hazmat.primitives.ciphers import modes

from extract_exefs import (container_entries, common_tickets, decrypt, load_keys, nca_ctr_key,
                           nca_inventory, program_nca, read_at, record_offset, require)

LIST_LIMIT = 256 * 1024 * 1024   # RomFS tables are small; refuse absurd sizes instead of reading the image
ROOT = Path(__file__).resolve().parents[1]


def romfs_section(f, nca_offset, hdr, ctr_key):
    """Return (section_index, fs_header, read) for the first RomFS section of the Program NCA."""
    for i in range(4):
        start, end = struct.unpack_from('<II', hdr, 0x240 + i * 16)
        if not start:
            continue
        fs = hdr[0x400 + 512 * i:0x600 + 512 * i]
        require(hashlib.sha256(fs).digest() == hdr[0x280 + 32 * i:0x2a0 + 32 * i], 'FS header hash mismatch')
        if fs[2:5] != bytes([0, 3, 3]):
            continue
        require(fs[8:12] == b'IVFC' and struct.unpack_from('<III', fs, 12) == (0x20000, 32, 7),
                'Unsupported IVFC layout')
        levels = [struct.unpack_from('<QQII', fs, 0x18 + j * 24) for j in range(6)]
        section_size = (end - start) * 512

        def read(relative, size):
            require(0 <= relative <= relative + size <= section_size, 'Section read out of bounds')
            absolute = start * 512 + relative
            aligned = absolute & ~15
            skip = absolute - aligned
            iv = fs[0x140:0x148][::-1] + (aligned // 16).to_bytes(8, 'big')
            return decrypt(ctr_key, modes.CTR(iv), read_at(f, nca_offset + aligned, size + skip))[skip:]

        return i, fs, levels, read
    raise ValueError('No supported RomFS section found')


def image_read(read, levels):
    """Address the last IVFC level (the RomFS image itself) by its own offsets."""
    base = levels[-1][0]
    size = levels[-1][1]

    def at(offset, length):
        require(0 <= offset <= offset + length <= size, 'RomFS image read out of bounds')
        return read(base + offset, length)

    return size, at


def list_romfs(at, size):
    h = struct.unpack('<10Q', at(0, 80))
    require(h[0] == 80, 'RomFS header')
    for off, length in [(h[1], h[2]), (h[3], h[4]), (h[5], h[6]), (h[7], h[8])]:
        require(off + length <= size and length <= LIST_LIMIT, 'RomFS table bounds')
    dirs = at(h[3], h[4])
    entries = at(h[7], h[8])
    files, seen_dirs, seen_files, paths = [], set(), set(), set()

    def name(table, off, n):
        require(off + n <= len(table), 'Name bounds')
        s = table[off:off + n].decode('utf-8')
        require(s not in ('.', '..') and '/' not in s and '\\' not in s and '\0' not in s, 'Unsafe path')
        return s

    todo = [(0, '')]
    while todo:
        off, parent = todo.pop()
        require(off not in seen_dirs and off + 24 <= len(dirs), 'Invalid/cyclic directory')
        seen_dirs.add(off)
        p, sibling, child, file, hash_next, n = struct.unpack_from('<6I', dirs, off)
        part = name(dirs, off + 24, n)
        prefix = parent + part + '/' if part else parent
        if sibling != 0xffffffff:
            todo.append((sibling, parent))
        if child != 0xffffffff:
            todo.append((child, prefix))
        while file != 0xffffffff:
            require(file not in seen_files and file + 32 <= len(entries), 'Invalid/cyclic file')
            seen_files.add(file)
            p, next_file, data, fsize, hash_next, n = struct.unpack_from('<IIQQII', entries, file)
            part = name(entries, file + 32, n)
            require(part != '', 'Empty file name')
            filename = prefix + part
            require(filename not in paths and h[9] + data + fsize <= size, 'Duplicate/out-of-bounds file')
            paths.add(filename)
            files.append(dict(path=filename, offset=h[9] + data, size=fsize))
            file = next_file
    return sorted(files, key=lambda item: item['path'])


def summarize(files):
    by_ext = Counter()
    bytes_by_ext = Counter()
    for item in files:
        suffix = Path(item['path']).suffix.lower() or '(none)'
        by_ext[suffix] += 1
        bytes_by_ext[suffix] += item['size']
    largest = sorted(files, key=lambda item: item['size'], reverse=True)[:25]
    return dict(
        file_count=len(files),
        total_bytes=sum(item['size'] for item in files),
        extensions=[dict(ext=ext, files=by_ext[ext], bytes=bytes_by_ext[ext])
                    for ext in sorted(by_ext, key=lambda e: bytes_by_ext[e], reverse=True)][:40],
        largest=[dict(path=item['path'], size=item['size']) for item in largest],
    )


def extract_tree(at, files, root):
    """Write every RomFS file under root. A file already there with the same size is kept, so an
    interrupted run continues where it stopped (the RomFS itself has no per-file hash to check)."""
    total = sum(item['size'] for item in files)
    done = 0
    for index, item in enumerate(files, 1):
        dest = root / item['path']
        dest.parent.mkdir(parents=True, exist_ok=True)
        if dest.is_file() and dest.stat().st_size == item['size']:
            done += item['size']
            print(f'{index}/{len(files)} kept {item["path"]}', flush=True)
            continue
        position, remaining = item['offset'], item['size']
        with dest.open('wb') as out:
            while remaining:
                length = min(8 * 1024 * 1024, remaining)
                out.write(at(position, length))
                position += length
                remaining -= length
        done += item['size']
        print(f'{index}/{len(files)} {item["path"]}  {done / 2**30:.2f}/{total / 2**30:.2f} GiB', flush=True)


def verify_ivfc(f, nca_offset, fs, levels, read, image_path):
    """Check all six IVFC levels and write the last level (the RomFS image) to image_path."""
    image_path.parent.mkdir(parents=True, exist_ok=True)
    digest = hashlib.sha256()
    counts = []
    parent = fs[0xc8:0xe8]
    with image_path.open('wb') as image:
        for level, (offset, size, power, reserved) in enumerate(levels):
            require(12 <= power <= 24 and reserved == 0, 'IVFC block size')
            block = 1 << power
            require(len(parent) >= (size + block - 1) // block * 32, 'IVFC parent size')
            captured = bytearray() if level < 5 else None
            index = 0
            for pos in range(0, size, 8 * 1024 * 1024):
                chunk = read(offset + pos, min(8 * 1024 * 1024, size - pos))
                for j in range(0, len(chunk), block):
                    payload = chunk[j:j + block]
                    require(hashlib.sha256(payload + bytes(block - len(payload))).digest()
                            == parent[index * 32:index * 32 + 32], f'IVFC level {level} block {index} failed')
                    index += 1
                if captured is not None:
                    captured.extend(chunk)
                else:
                    image.write(chunk)
                    digest.update(chunk)
            counts.append(index)
            if captured is not None:
                parent = bytes(captured)
            print(f'IVFC level {level}: {index} blocks verified', flush=True)
    return counts, digest.hexdigest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--keys', required=True, type=Path)
    parser.add_argument('--manifest', type=Path, default=ROOT / 'probe/extraction-manifest.json')
    parser.add_argument('--title-id', help='base title ID the Program NCA must carry (default: the manifest Program)')
    parser.add_argument('--list', action='store_true', help='list the RomFS from its tables; write nothing')
    parser.add_argument('--tree', type=Path, help='write every RomFS file under this directory (resume-safe)')
    parser.add_argument('--output', type=Path, default=ROOT / 'probe/romfs')
    args = parser.parse_args()

    manifest = json.loads(args.manifest.read_text())
    record = manifest['program']
    # The title is the one this workspace extracted; an explicit --title-id must agree with it.
    title_id = (args.title_id or record['title_id']).strip().upper()
    keys = load_keys(args.keys)
    source = Path(manifest['source'])
    require(source.stat().st_size == manifest['source_size'], 'Source size changed')

    with source.open('rb') as f:
        _, entries = container_entries(f, source.stat().st_size)
        actual, hdr = program_nca(nca_inventory(f, entries, keys), title_id)
        require(actual['name'] == record['name'] and actual['size'] == record['size']
                and record_offset(actual) == record_offset(record),
                'Source Program NCA changed; extract ExeFS again')
        ctr_key = nca_ctr_key(hdr, keys, common_tickets(f, entries))
        section, fs, levels, read = romfs_section(f, record_offset(record), hdr, ctr_key)
        size, at = image_read(read, levels)
        files = list_romfs(at, size)
        summary = summarize(files)
        print(json.dumps(dict(section=section, romfs_size=size, **summary), indent=2), flush=True)
        if args.list:
            return
        if args.tree:
            extract_tree(at, files, args.tree)
            print(f'wrote {len(files)} files under {args.tree}', flush=True)
            return
        require(not args.output.exists(), 'Output already exists; choose a new directory')
        counts, sha = verify_ivfc(f, record_offset(record), fs, levels, read, args.output / 'romfs.bin')
        report = dict(status='pass', program=record['name'], section=section, ivfc_blocks=counts,
                      romfs_size=size, romfs_sha256=sha, files=files,
                      integrity='FS header and all six IVFC levels verified; RSA signature not checked')
        (args.output / 'index.json').write_text(json.dumps(report, indent=2) + '\n')
        print(json.dumps(dict(status='pass', romfs_sha256=sha, file_count=len(files))), flush=True)


if __name__ == '__main__':
    main()
