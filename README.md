# Hades II (Switch 0.0.126424) — native title workspace

Hades II's own ARM64 code is prepared to run on Apple silicon here, the same way `games/d3r`,
`games/totk` and `games/odyssey` do it: the NSP is decrypted on this machine, the three code
modules are rewritten for macOS, and a host answers Horizon's services and replays NVN on Metal.
**Not an emulator**, and not a recompiled source tree — the game's own instructions run.

**No game content is in this repository, and none will ever be.** You need a legal dump of your
own copy and `prod.keys` from your own Switch. Everything the build writes stays in folders Git
ignores (`probe/`, `rewritten/`, `build/`, `game/`); it holds game data, so never share it.

## Status (9 December 2026)

This workspace is at **M0** of the port, with M1 measured:

| Done, reproducible | Evidence |
|---|---|
| The NSP is identified and its ExeFS is decrypted and hash-verified | title `0100A00019DE0000`, `main` 4,414,519 bytes, `sdk` 6,245,705, `rtld` 8,550 |
| All three modules rewrite for macOS | 7,082 + 14,614 + 9 plain x18 sites, 1 VLA `mov sp, x18`, 98 + 6 gates |
| Every import resolves under the native link model | 553 imports in `main`: 418 cross-module, 86 host libc, 41 EOS NRO, 8 weak, 0 unresolved |
| The loader maps, relocates and resolves the real images | 13,107 + 33,849 + 41 relocations, 569 + 23,007 + 3 symbols |
| A signed `.app` runs that loader from Finder and shows the report | `build/Hades II.app`, 108.9 MB, ad-hoc signed |
| Guest code starts | `nn::init::Start`, `GetInfo`, the rtld callback and the `sm:` handshake run; the game obtains services over TIPC and **CMIF domains** are implemented, so all 18 `appletOE` interface-setup commands now succeed (they previously killed the run with SIGSEGV at the 6th); the stop is now an SDK panic after `ICommonStateGetter::ReceiveMessage` (see the status doc) |

Also verified: the SDK speaks Horizon 12+ **TIPC** (`sm:` Initialize and GetServiceHandle) *and* CMIF **domains** (ConvertCurrentObjectToDomain, domain request/response framing, per-object command dispatch); the host answers all three. Not started: service command implementations, rendering (NVN on Metal), input, audio, saves, and the EOS offline shim. The gap
list with measured counts is in [docs/PORT_STATUS.md](docs/PORT_STATUS.md); a minimal
new-machine build with measured times and disk use is in [docs/BUILD.md](docs/BUILD.md), and the
whole effort — including the two delivery routes and how to sign/run them — is summarised in
[docs/PORT_REPORT.md](docs/PORT_REPORT.md). What is left to do, with counts and a resume command for
each piece, is in [docs/REMAINING_WORK.md](docs/REMAINING_WORK.md). Where the approach comes from, and exactly
what was taken from nxnative (and what was not), is in [docs/INSPIRATION.md](docs/INSPIRATION.md).

## What you need

- An Apple silicon Mac with macOS 26 or newer and the Xcode command-line tools.
- Hades II **0.0.126424** (US base NSP) that you dumped yourself. Other versions are rejected by
  hash — see `assets/expected-v0.json`.
- `prod.keys` dumped from your own Switch. About 5 GB of free disk for the images; add 4.5 GB if
  you extract the RomFS.
- Python 3 with `cryptography`, `lz4` and `capstone` (`make deps` creates `.venv` for them).

## Build your own copy

From `games/hades/`:

```bash
make deps
make extract modules rewrite pins check-link tables \
  GAME="/path/to/Hades II [0100A00019DE0000][0.0.126424][US][Base].nsp" \
  KEYS="$HOME/Downloads/ProdKeys.NET-v22.5.0/prod.keys"
make loader        # M0: map, relocate, resolve — then stop
make app           # build/Hades II.app
open "build/Hades II.app"
```

The app writes its report to `~/Library/Logs/Hades II/m0-loader.log` and shows it in a window;
saves and caches will live beside that log, outside the bundle.

Each step is skipped when its verified output already exists, so after a failure you fix the
cause and rerun the same command. What each target does:

| Target | Result |
|---|---|
| `extract` | ExeFS (`main`, `main.npdm`, `rtld`, `sdk`) into `probe/exefs`, verified by the container |
| `modules` | analysis ELF + dynamic-symbol inventory per module in `probe/elf` |
| `rewrite` | d2r rewrite for macOS into `rewritten/v0` |
| `pins` | records this dump's hashes, build IDs and NACP version in `assets/expected-v0.json` |
| `verify-pins` | stops with a diff if a different version or a changed rule sneaks in |
| `check-link` | proves every import has an owner before runtime code exists |
| `nvn` | regenerates `runtime/host_nvn_gen.c` from `assets/nvn-names.txt` (needs an `nvn.h`; override `NVN_H=…`, default `repo_backup/d2r-metal/.../nvn.h`) |
| `shaders` | inventories the 88 precompiled BNSH programs into `assets/shader-inventory.tsv` |
| `shader-programs` | extracts each BNSH's NVN program (control + code) into `build/shader-programs` |
| `shader-spv` | translates all 88 programs to SPIR-V with the repository's `totk_xlate` (88/88 verified) |
| `shader-msl` | also emits Metal (MSL) with the pinned SPIRV-Cross (88/88, 664 KB) |
| `shader-metallib` | compiles every program to Metal libraries with the Xcode toolchain (88/88, 748 KB) |
| `nvn-selftest` | renders one frame through the runtime's own NVN→Metal layer using a game shader (offscreen, 100% pixels verified) |
| `nvn-window` | the same frame presented in a real `CAMetalLayer` window (`window visible=yes`) |
| `metal-probe` | loads all libraries on the GPU, links pipelines (967/1536 pairings) and draws one frame; a clear-only check proves render + blit read-back (`METAL_PROBE_CLEAR=1`) |
| `tables` | `build/runtime_tables.h` (segments, symbols, relocations, gates) |
| `loader` | builds `build/hades-loader` and runs it with `HADES_LOAD_ONLY=1` |
| `run` | the same loader without the stop: it enters `nn::init::Start` and guest code |
| `app` | packages `build/Hades II.app` with the game's own icon and modules |
| `romfs-list` / `romfs-tree` | list or extract the 4.5 GB RomFS (`game/romfs`) |

`tools/romfs_read.py Shaders/NVN/bin/Default.vert --keys ...` reads a single RomFS file without
extracting the image — useful for looking at shaders, Lua scripts or package manifests.

## What the dump looks like

- Engine: Supergiant's own **Iris** (`SupergiantIris`, build path `Iris_Switch_Latest`), with Lua
  scripting; no Unity/il2cpp/mono.
- Graphics: `main` imports only `nvnBootstrapLoader` and resolves 535 NVN entry points by name;
  the game ships 67 `.shader` manifests over 88 precompiled **BNSH** programs (`Shaders/NVN/bin`,
  64 `.frag` + 24 `.vert`, 768,368 bytes in all, 8.5–12.8 KB each). `make shaders` records their
  header fields and hashes in `assets/shader-inventory.tsv`. The NVN programs inside use the same
  layout as Tears of the Kingdom, so `make shader-spv` translates **all 88 to SPIR-V** with the
  repository's own `totk_xlate`; `make shader-msl` turns those into Metal and `make shader-metallib`
  compiles them with the Xcode Metal toolchain — 88/88 at every step, 0 failures (the code must be
  trimmed to `code[0x30:length]` first, as the repo's own pipeline does).
- Audio: FMOD banks (44 `.bank`, 77 `.fsb`) on top of `nn::audio` and `nn::codec` (Opus).
- Online: Epic Online Services ships as `nro/EOSSDK-Switch-Shipping.nro` (14 MB); the M0 host
  answers `EOS_*` with offline no-ops instead of loading that NRO.
- Data: RomFS 4.5 GB, 5,172 files — 2,990 `.sjson`, 471 `.lua`, 142 `.gpk`, 87 `.pkg`, 120 `.bik`.

## Legal boundary

The app is built from your own game files and must not be shared. No keys, NSO/BNSH images, or
RomFS content belong in the repository; only names of public SDK entry points (`assets/nvn-names.txt`)
and the pins (hashes, build IDs, counts) are kept.
