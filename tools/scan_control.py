#!/usr/bin/env python3
"""Locate the constant-buffer descriptors inside an NVN control section (0x880 bytes).

The tables nxnative's build left behind (`cb_extent.tsv`) give, for 55 of our programs, exactly which
uniform slot needs how many bytes ("0:128 1:16" for Phantom.vert). Those 55 are the training set: if
the control section stores that information, the same encoding must reproduce them, and then it can
be applied to the other programs.

This tool is diagnostic: it scans a control section for the known sizes and prints where they occur,
so the encoding can be read off rather than guessed.
"""
import struct
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
PROGRAMS = ROOT / 'build/shader-programs'


def known_extents():
    known = {}
    path = ROOT / 'assets/shader-layout.tsv'
    if not path.is_file():
        return known
    for line in path.read_text().splitlines()[1:]:
        column = line.split('\t')
        if len(column) > 6 and column[4] != '-':
            slots = {}
            for token in column[4].split():
                reg, size = token.split(':')
                slots[int(reg)] = int(size)
            known[(column[0], column[1])] = slots
    return known


def scan(name, sizes):
    path = PROGRAMS / f'{name}.control'
    data = path.read_bytes()
    print(f'== {name}  len={len(data):#x}')
    print(f'   [0x700] = {struct.unpack_from("<II", data, 0x700)}')
    for size in sizes:
        at32 = [o for o in range(0, len(data) - 4, 4) if struct.unpack_from('<I', data, o)[0] == size]
        at16 = [o for o in range(0, len(data) - 2, 2) if struct.unpack_from('<H', data, o)[0] == size]
        print(f'   size {size:4d}: u32 at {[hex(o) for o in at32[:8]]}')
        print(f'                u16 at {[hex(o) for o in at16[:8]]}')


def main():
    known = known_extents()
    if len(sys.argv) > 1:
        for name in sys.argv[1:]:
            for (shader, _stage), slots in known.items():
                if shader == name:
                    scan(name, sorted(set(slots.values())))
                    break
        return
    # default: a handful with distinct sizes
    for name in ('Phantom.vert', 'Phantom.frag', 'GaussianBlur.frag', 'Outline.frag'):
        for (shader, _stage), slots in known.items():
            if shader == name:
                scan(name, sorted(set(slots.values())))
                break


if __name__ == '__main__':
    main()
