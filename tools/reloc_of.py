#!/usr/bin/env python3
"""Which relocation fills a given GOT slot, and with which symbol.

The M1d probe showed `sdk+0xb76ff8` holding 0 at run time: a thunk in the SDK jumps through it, so an
unbound slot is a real defect. This prints the dynamic tags, then finds the relocation whose r_offset
is the slot, resolving the symbol name — which says whether the loader skipped a relocation type or
deliberately zeroed a weak import.
"""
import json
import struct
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def main():
    elf_path = ROOT / 'probe/elf/sdk.elf'
    elf = elf_path.read_bytes()
    e_phoff = struct.unpack_from('<Q', elf, 32)[0]
    e_phentsize, e_phnum = struct.unpack_from('<HH', elf, 54)
    loads = []
    for i in range(e_phnum):
        o = e_phoff + i * e_phentsize
        p_type, _fl, p_offset, p_vaddr, _pa, p_filesz, p_memsz, _al = struct.unpack_from('<IIQQQQQQ', elf, o)
        if p_type == 1:
            loads.append((p_vaddr, p_offset, max(p_filesz, p_memsz)))

    def read(v, n):
        for va, fo, sz in loads:
            if va <= v and v + n <= va + sz:
                return elf[fo + v - va: fo + v - va + n]
        raise SystemExit(f'no mapping for {v:#x}+{n:#x}')

    mod0 = struct.unpack_from('<I', read(0, 8), 4)[0]
    dyn = mod0 + struct.unpack_from('<i', read(mod0 + 4, 4), 0)[0]
    tags = {}
    for i in range(512):
        t, v = struct.unpack_from('<qQ', read(dyn + 16 * i, 16), 0)
        if t == 0:
            break
        tags[t] = v
    print('DT_RELA %#x size %#x  DT_JMPREL %#x size %#x' % (
        tags.get(7, 0), tags.get(8, 0), tags.get(23, 0), tags.get(24, 0)))

    symtab, strtab = tags.get(6, 0), tags.get(5, 0)

    def symname(idx):
        st_name = struct.unpack_from('<I', read(symtab + 24 * idx, 4), 0)[0]
        out = bytearray()
        while True:
            c = read(strtab + st_name + len(out), 1)
            if c == b'\0':
                break
            out += c
        return out.decode('utf-8', 'replace')

    wanted = {int(a, 16) for a in sys.argv[1:]} or {0xb76ff8, 0xb7cb90}
    for tag, size_tag, label in ((7, 8, 'RELA'), (23, 24, 'JMPREL')):
        start, size = tags.get(tag, 0), tags.get(size_tag, 0)
        if not start or not size:
            continue
        for off in range(start, start + size, 24):
            r_off, r_info, r_add = struct.unpack_from('<QQq', read(off, 24), 0)
            if r_off not in wanted:
                continue
            stype, sidx = r_info & 0xffffffff, r_info >> 32
            print('%s offset=%#x type=%d sym=%d name=%s addend=%d' % (
                label, r_off, stype, sidx, symname(sidx) if sidx else '(none)', r_add))


if __name__ == '__main__':
    main()
