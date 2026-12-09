#!/usr/bin/env python3
"""Find the instructions that write a given GOT slot inside a module.

The M1d probe showed `sdk+0xb76ff8` = 0 at run time, and `tools/reloc_of.py` found no RELA/JMPREL
entry for it. So either some code writes it (a static initialiser or a lazy-binding stub) or nothing
does. This scans the module's text for `adrp` + `str`/`add` pairs that resolve to the slot, and also
reports whether DT_RELR covers it.

    python3 tools/who_writes.py 0xb76ff8 [more slots...]
"""
import struct
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
MODULES = ('rtld', 'main', 'sdk')


def load(name):
    data = (ROOT / f'rewritten/v0/{name}.patched.bin').read_bytes()
    layout = {}
    for line in (ROOT / f'rewritten/v0/{name}.fixups.tsv').read_text().splitlines():
        if line.startswith('#'):
            _, key, value = line.split()
            layout[key] = int(value, 0)
    return data, layout


def adrp_target(data, pc):
    word = struct.unpack_from('<I', data, pc)[0]
    immlo = (word >> 29) & 3
    immhi = (word >> 5) & 0x7FFFF
    imm = (immhi << 2) | immlo
    if imm & (1 << 20):
        imm -= 1 << 21
    return ((pc & ~0xFFF) + (imm << 12)) & 0xFFFFFFFFFFFF


def main():
    wanted = {int(a, 16) for a in sys.argv[1:]} or {0xB76FF8}
    for name in MODULES:
        data, layout = load(name)
        text_end = layout.get('TEXT_END', 0)
        text_end = text_end if isinstance(text_end, int) else 0
        print(f'== {name}: text ends at {text_end:#x}')
        page_cache = {}
        hits = 0
        for pc in range(0, min(text_end, len(data) - 8), 4):
            word = struct.unpack_from('<I', data, pc)[0]
            if (word & 0x9F000000) != 0x90000000:      # ADRP
                continue
            page = adrp_target(data, pc)
            page_cache[pc] = page
            nxt = struct.unpack_from('<I', data, pc + 4)[0]
            # STR (unsigned immediate, 64-bit): 1111 1001 00 imm12 Rn Rt
            if (nxt & 0xFFC00000) == 0xF9000000:
                off = ((nxt >> 10) & 0xFFF) * 8
                if page + off in wanted:
                    print(f'   STR  at {pc:#x}: writes {page + off:#x}')
                    hits += 1
            # ADD (immediate): then a later STR [Xd]
            if (nxt & 0xFF800000) == 0x91000000:
                imm12 = (nxt >> 10) & 0xFFF
                if page + imm12 in wanted:
                    print(f'   ADRP+ADD at {pc:#x}: computes {page + imm12:#x}')
                    hits += 1
        if hits == 0:
            print('   no writer found in text')

    # does DT_RELR cover the slot?
    data, layout = load('sdk')
    sys.path.insert(0, str(ROOT / 'third_party/d2r'))
    try:
        from relr import decode_relr
    except Exception as exc:                                  # pragma: no cover
        print('relr module unavailable:', exc)
        return
    mod0 = struct.unpack_from('<I', data, 4)[0]
    dyn = mod0 + struct.unpack_from('<i', data, mod0 + 4)[0]
    tags = {}
    for i in range(512):
        t, v = struct.unpack_from('<qQ', data, dyn + 16 * i)
        if t == 0:
            break
        tags[t] = v
    relr = decode_relr(data, tags, layout['DATA_OFF'], layout['KEY_PAGE_OFF'])
    covered = [w for w, _ in relr if w in wanted]
    print(f'== DT_RELR: {len(relr)} entries, covers wanted slots: {[hex(w) for w in covered] or "no"}')


if __name__ == '__main__':
    main()
