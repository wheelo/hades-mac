#!/usr/bin/env python3
"""Resolve every module's undefined dynamic symbols against the other modules.

The native model does not run a dynamic linker: the host maps the three images, applies their
relative relocations, and hands each import the address of the exporting module's symbol (or a
host function). This check proves that model covers this game before any runtime code exists,
and prints the names that only the host can provide (HLE) instead of guessing later at runtime.

    python3 scripts/check_link.py [--elf probe/elf] [--json probe/link.json]

Reads the verified inventories from prepare_modules.py (no game data is written).
"""
import argparse
import json
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
MODULES = ('rtld', 'main', 'sdk')

# Symbols a C runtime provides on the host: Darwin libc/libc++/compiler helpers.
HOST_PREFIXES = (
    'mem', 'str', 'wcs', '__cxa_', '__gxx_', 'malloc', 'calloc', 'realloc', 'free', 'aligned_alloc',
    'posix_memalign', 'abort', 'exit', 'fopen', 'fclose', 'fread', 'fwrite', 'fseek', 'ftell',
    'printf', 'snprintf', 'sprintf', 'vprintf', 'vsnprintf', 'puts', 'putchar', 'time', 'clock',
    'gettimeofday', 'nanosleep', 'sched_', 'pthread_', 'dl', 'qsort', 'bsearch', 'abs', 'labs',
    'ldexp', 'sqrt', 'sin', 'cos', 'tan', 'atan', 'exp', 'log', 'pow', 'floor', 'ceil', 'fmod',
    'round', 'trunc', 'fabs', 'copysign', 'fmin', 'fmax', 'modf', 'frexp', 'strtod', 'atoi',
)
# The one SDK symbol the host deliberately takes over: the NVN driver entry.
HOST_OVERRIDES = {'nvnBootstrapLoader', 'nnosGetDefaultUserExceptionStackForApplication'}
# Symbols the game imports from a separate RomFS module rather than the ExeFS. Hades II ships
# Epic Online Services as nro/EOSSDK-Switch-Shipping.nro (an NRO, not part of ExeFS); the M0 host
# answers them with offline no-ops instead of loading that module.
EXTERNAL_PREFIXES = ('EOS_',)
# Linker-provided boundary markers: the loader defines these as module-relative addresses
# (rtld itself uses them to walk segments and relocation tables).
LOADER_PREFIXES = ('__EX_', '__got_', '__rel_', '__rela_', '__tbss_', '__tdata_', '__bss_')


def load(elf):
    modules = {}
    for name in MODULES:
        path = elf / f'{name}-inventory.json'
        if not path.is_file():
            raise SystemExit(f'missing {path}; run `make modules` first')
        modules[name] = json.loads(path.read_text())
    return modules


def host_provided(symbol):
    if symbol in HOST_OVERRIDES:
        return True
    return any(symbol.startswith(prefix) for prefix in HOST_PREFIXES)


def external_provided(symbol):
    return any(symbol.startswith(prefix) for prefix in EXTERNAL_PREFIXES)


def loader_provided(symbol):
    return symbol.startswith(LOADER_PREFIXES)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--elf', type=Path, default=ROOT / 'probe/elf')
    parser.add_argument('--json', type=Path, default=ROOT / 'probe/link.json')
    args = parser.parse_args()

    modules = load(args.elf)
    exports = {}
    for name, module in modules.items():
        for symbol in module['exports']:
            exports.setdefault(symbol['name'], []).append(name)

    report = {'modules': {}, 'loader': {}, 'unresolved': {}, 'host': {}, 'external': {},
              'weak': {}, 'ambiguous': {}}
    for name, module in modules.items():
        imports = [(s['name'], s.get('binding', 1)) for s in module['imports'] if s['name']]
        resolved, host, loader, external, weak, unresolved, ambiguous = [], [], [], [], [], [], []
        for symbol, binding in imports:
            owners = [owner for owner in exports.get(symbol, []) if owner != name]
            # STB_WEAK undefined imports resolve to NULL by ABI (the glslc* shader compiler here).
            if binding == 2 and not owners and not host_provided(symbol):
                weak.append(symbol)
            elif host_provided(symbol):
                host.append(symbol)
            elif loader_provided(symbol):
                loader.append(symbol)
            elif external_provided(symbol):
                external.append(symbol)
            elif len(owners) == 1:
                resolved.append({'symbol': symbol, 'module': owners[0]})
            elif len(owners) > 1:
                ambiguous.append({'symbol': symbol, 'modules': owners})
            else:
                unresolved.append(symbol)
        report['modules'][name] = {
            'imports': len(imports),
            'resolved': len(resolved),
            'host': len(host),
            'loader': len(loader),
            'external': len(external),
            'weak': len(weak),
            'unresolved': len(unresolved),
            'ambiguous': len(ambiguous),
        }
        report['host'][name] = host
        report['loader'][name] = loader
        report['external'][name] = external
        report['weak'][name] = weak
        report['unresolved'][name] = unresolved
        report['ambiguous'][name] = ambiguous

    args.json.parent.mkdir(parents=True, exist_ok=True)
    args.json.write_text(json.dumps(report, indent=2) + '\n')

    print(f'{"module":6s} {"imports":>8s} {"cross":>7s} {"host":>6s} {"extern":>7s} {"weak":>6s} {"loader":>7s} {"unres":>6s} {"ambig":>6s}')
    for name in MODULES:
        row = report['modules'][name]
        print(f'{name:6s} {row["imports"]:8d} {row["resolved"]:7d} {row["host"]:6d} {row["external"]:7d} '
              f'{row["weak"]:6d} {row["loader"]:7d} {row["unresolved"]:6d} {row["ambiguous"]:6d}')
    for name in MODULES:
        if report['weak'][name]:
            print(f'\n{name}: weak (resolved to NULL): {", ".join(report["weak"][name])}')
    for name in MODULES:
        if report['external'][name]:
            print(f'\n{name}: external NRO ({len(report["external"][name])}): '
                  f'{report["external"][name][0]} …')
    for name in MODULES:
        if report['unresolved'][name]:
            print(f'\n{name}: unresolved ({len(report["unresolved"][name])})')
            for symbol in report['unresolved'][name][:40]:
                print('  ', symbol)
        if report['ambiguous'][name]:
            print(f'\n{name}: ambiguous ({len(report["ambiguous"][name])})')
            for item in report['ambiguous'][name][:20]:
                print('  ', item['symbol'], '->', ','.join(item['modules']))
    print(f'\nwrote {args.json}')
    return 0 if not any(report['unresolved'][n] for n in MODULES) else 1


if __name__ == '__main__':
    raise SystemExit(main())
