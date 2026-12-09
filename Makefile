# Hades II (Switch 0.0.126424, title 0100A00019DE0000) — native-title workspace.
#
# The game's own ARM64 code is prepared to run on Apple silicon here, the same way games/d3r,
# games/totk and games/odyssey do it: the NSP is decrypted on this machine, the three code
# modules are rewritten for macOS, and a host answers Horizon's services and replays NVN.
# Nothing from the game is in this repository; `make` reads the player's own NSP and keys.
#
# Toolchain: Python 3 with cryptography/lz4/capstone (`make deps` creates .venv for exactly
# those three) and the Xcode command-line tools for the runtime.

PY       ?= .venv/bin/python
TITLE    ?= 0100A00019DE0000
VERSION  ?= 0.0.126424
GAME     ?= # /path/to/Hades II [0100A00019DE0000][0.0.126424][US][Base].nsp
KEYS     ?= $(HOME)/Downloads/ProdKeys.NET-v22.5.0/prod.keys
EXPECTED := assets/expected-v0.json
SHADERS_TSV ?= assets/shader-inventory.tsv
NVN_H    ?= ../../repo_backup/d2r-metal/dm/gfx/nvn/include/nvn.h
ROMS_OUT ?= game/romfs

.PHONY: help deps check-input extract modules rewrite pins verify-pins check-link nvn shaders shader-programs shader-spv shader-msl shader-metallib shader-msl-flat shader-metallib-flat shader-layout nvn-selftest nvn-window nvn-texture nvn-flat nvn-batch nvn-gallery metal-probe verify-layer verify-layer-quick tables loader run app romfs-list romfs-tree clean

help:
	@echo 'Hades II $(VERSION) native-title workspace (title $(TITLE))'
	@echo
	@echo 'targets: deps check-input extract modules rewrite pins verify-pins check-link nvn shaders shader-programs shader-spv shader-msl shader-metallib shader-msl-flat shader-metallib-flat shader-layout nvn-selftest nvn-window nvn-texture nvn-flat nvn-batch nvn-gallery metal-probe verify-layer verify-layer-quick tables loader run app romfs-list romfs-tree clean'
	@echo
	@echo '  GAME=<your base NSP>  KEYS=<prod.keys>  PY=<python with cryptography,lz4,capstone>'
	@echo '  extract      ExeFS (main, main.npdm, rtld, sdk) from the NSP, hash-verified by the container'
	@echo '  modules      NSO -> analysis ELF + dynamic-symbol inventory (probe/elf)'
	@echo '  rewrite      d2r rewrite for macOS (probe/exefs -> rewritten/v0)'
	@echo '  pins         pin this dump (hashes, build IDs, NACP version) into $(EXPECTED)'
	@echo '  verify-pins  compare everything above with $(EXPECTED)'
	@echo '  check-link   resolve every module import against the others / host / loader'
	@echo '  nvn          regenerate runtime/host_nvn_gen.c from assets/nvn-names.txt'
	@echo '  shaders      inventory the precompiled BNSH programs into $(SHADERS_TSV)'
	@echo '  shader-programs  extract each BNSH program (control + code) into build/shader-programs'
	@echo '  shader-spv   translate all programs to SPIR-V with games/totk/prebuilt totk_xlate'
	@echo '  shader-msl   also emit Metal (MSL) with the pinned SPIRV-Cross'
	@echo '  shader-metallib  compile the MSL to .metallib with the Xcode Metal toolchain'
	@echo '  nvn-selftest render one frame through the runtime's own NVN -> Metal layer (game shader)'
	@echo '  nvn-window   the same frame presented in a real CAMetalLayer window'
	@echo '  nvn-texture  a frame with real content (UV gradient, 64 distinct colours) from a game shader'
	@echo '  shader-msl-flat / shader-metallib-flat  flat bindings ([[texture(n)]]) — the working path'
	@echo '  nvn-flat     texture sampling through flat bindings (Blit2D checkerboard)'
	@echo '  nvn-batch    coverage run: every fragment program through the flat path'
	@echo '  nvn-gallery  one PNG per fragment program + manifest.tsv (build/nvn-gallery)'
	@echo '  verify-layer  one-command regression for this whole layer (add -quick to skip builds)'
	@echo '  shader-layout  per-shader uniform slot sizes + real vs/ps pairs into assets/shader-layout.tsv'
	@echo '  metal-probe  load the libraries, link pipelines on the GPU and draw one frame'
	@echo '  tables       generate build/runtime_tables.h from the rewritten modules'
	@echo '  loader       build and run the loader in load-only mode (map, relocate, resolve)'
	@echo '  run          build and run the loader probe that also starts guest code'
	@echo '  app          package build/Hades II.app around the loader probe (game data stays outside)'

deps:
	@test -x "$(PY)" || python3 -m venv .venv
	"$(PY)" -m pip install --disable-pip-version-check -q -r requirements.txt

check-input:
	@test -n "$(GAME)" || { echo 'Set GAME to your own base NSP (title $(TITLE)).'; exit 2; }
	@test -f "$(GAME)" || { echo "No such file: $(GAME)"; exit 2; }
	@test -f "$(KEYS)" || { echo "No such keys file: $(KEYS)"; exit 2; }

probe/exefs/main:
	@test -n "$(GAME)" || { echo 'Set GAME to your own base NSP (title $(TITLE)).'; exit 2; }
	@test -f "$(GAME)" || { echo "No such file: $(GAME)"; exit 2; }
	@test -f "$(KEYS)" || { echo "No such keys file: $(KEYS)"; exit 2; }
	"$(PY)" scripts/extract_exefs.py "$(GAME)" --keys "$(KEYS)" --title-id $(TITLE) --output probe/exefs

extract: probe/exefs/main

probe/elf/modules.json: extract
	"$(PY)" scripts/prepare_modules.py probe/exefs --output probe/elf

modules: probe/elf/modules.json

rewritten/v0/main.patched.bin: modules
	@mkdir -p rewritten/v0
	DM_RULESET=native DM_PRIVATE_GATES=0 "$(PY)" third_party/d2r/patch_nso.py probe/exefs/rtld rewritten/v0 rtld
	DM_RULESET=native DM_PRIVATE_GATES=0 "$(PY)" third_party/d2r/patch_nso.py probe/exefs/main rewritten/v0 main
	DM_RULESET=native DM_PRIVATE_GATES=0 "$(PY)" third_party/d2r/patch_nso.py probe/exefs/sdk rewritten/v0 sdk

rewrite: rewritten/v0/main.patched.bin

verify-pins:
	"$(PY)" scripts/verify_pins.py --expected $(EXPECTED)

check-link: modules
	"$(PY)" scripts/check_link.py

# assets/nvn-names.txt holds the NVN entry-point names the game requests, taken from its own
# main module (SDK API names only; no game content).
nvn:
	"$(PY)" tools/gen_host_nvn.py "$(NVN_H)" assets/nvn-names.txt runtime/host_nvn_gen.c

# Header-level inventory of the 88 precompiled NVN shader programs (no shader code is written).
shaders: extract
	"$(PY)" tools/bnsh_info.py --keys "$(KEYS)" --out $(SHADERS_TSV)

# Game data from here on: control/code blobs and SPIR-V stay under build/ (Git ignores it).
shader-programs: extract
	"$(PY)" tools/bnsh_programs.py --keys "$(KEYS)"

shader-spv: extract
	"$(PY)" tools/translate_shaders.py --keys "$(KEYS)"

shader-msl: extract
	"$(PY)" tools/translate_shaders.py --keys "$(KEYS)" --metal build/shader-msl

# Build the probe that loads the Metal libraries, links pipelines and draws one frame.
build/tools/metal_probe: tools/metal_probe.m
	@mkdir -p build/tools
	xcrun clang -fobjc-arc -O1 -framework Foundation -framework Metal -framework CoreGraphics \
		-framework ImageIO -framework CoreServices tools/metal_probe.m -o build/tools/metal_probe

# The runtime's own NVN -> Metal layer, driven end to end with a game shader (no third-party code).
# The layer compiles in the generated slot table, so it must exist first (shader-layout builds it).
build/nvn-selftest/nvn-metal: runtime/host_nvn_metal.m runtime/nvn_metal.h build/shader-layout.h
	@mkdir -p build/nvn-selftest
	xcrun clang -fobjc-arc -O1 -Ibuild -framework Cocoa -framework QuartzCore -framework Foundation \
		-framework Metal -framework CoreGraphics -framework ImageIO -framework CoreServices \
		runtime/host_nvn_metal.m -o $@

build/shader-layout.h: shader-layout ;

nvn-selftest: shader-metallib build/shader-layout.h build/nvn-selftest/nvn-metal
	./build/nvn-selftest/nvn-metal build/shader-metallib DefaultBlank.frag.metallib build/nvn-selftest/frame.png

# Flat bindings: NVN binds resources by slot, so the runtime emits [[texture(n)]]/[[sampler(n)]]
# instead of an argument buffer. Measured: an argument buffer makes any texture-sampling fragment
# drop the whole render pass on Metal, while flat bindings render correctly.
shader-msl-flat: extract
	"$(PY)" tools/translate_shaders.py --keys "$(KEYS)" --metal build/shader-msl-flat --flat

shader-metallib-flat: shader-msl-flat
	@mkdir -p build/shader-metallib-flat
	@ok=0; bad=0; for f in build/shader-msl-flat/*.metal; do n=$$(basename "$$f" .metal); \
	  if xcrun -sdk macosx metal -c "$$f" -o "build/shader-air/$$n.air" && \
	     xcrun -sdk macosx metallib "build/shader-air/$$n.air" -o "build/shader-metallib-flat/$$n.metallib"; \
	  then ok=$$((ok+1)); else bad=$$((bad+1)); echo "failed: $$n"; fi; done; \
	  echo "flat metal libraries: $$ok ok, $$bad failed"

# A frame whose pixels come from the game's own texture-sampling fragment (flat slot bindings).
nvn-flat: shader-metallib-flat build/shader-layout.h build/nvn-selftest/nvn-metal
	./build/nvn-selftest/nvn-metal --flat build/shader-metallib-flat Blit2D.frag.metallib \
		build/nvn-selftest/flat-blit.png

# Uniform layout per shader, joined from the tables the nxnative build left beside the app
# (metadata only: which uniform slot needs how many bytes, plus the 24 real vertex/pixel pairs).
shader-layout: shader-msl-flat
	"$(PY)" tools/shader_layout.py --out assets/shader-layout.tsv --emit-c build/shader-layout.h

# One command: the whole self-developed layer. Asserts the numbers a regression would move
# (88 metallibs, 73 layout entries, 230400/230400 pixels, 2 colours, 0 unusable pipelines).
verify-layer:
	./scripts/verify_layer.sh

# Same, without rebuilding the shader products (much faster when nothing changed).
verify-layer-quick:
	./scripts/verify_layer.sh --quick

# Every fragment program as a PNG plus manifest.tsv, so the layer's coverage is something you can look at.
nvn-gallery: shader-metallib-flat build/shader-layout.h build/nvn-selftest/nvn-metal
	./build/nvn-selftest/nvn-metal --batch build/shader-metallib-flat build/nvn-gallery

# Coverage: every fragment program drawn through the flat path; reports how many produced fragments.
nvn-batch: shader-metallib-flat build/shader-layout.h build/nvn-selftest/nvn-metal
	./build/nvn-selftest/nvn-metal --batch build/shader-metallib-flat

# A frame with real content from a game shader (UV gradient): many distinct colours, not a flat fill.
nvn-texture: shader-metallib build/nvn-selftest/nvn-metal
	./build/nvn-selftest/nvn-metal --texture build/shader-metallib DefaultBlank.frag.metallib \
		build/nvn-selftest/uv-gradient.png

# The same layer, but the frame goes to a real CAMetalLayer window and is presented by the compositor.
nvn-window: shader-metallib build/nvn-selftest/nvn-metal
	./build/nvn-selftest/nvn-metal --window build/shader-metallib DefaultBlank.frag.metallib \
		build/nvn-selftest/window-frame.png

metal-probe: shader-metallib build/tools/metal_probe
	./build/tools/metal_probe build/shader-metallib --render build/metal-probe-frame.png

# Compile every MSL program to AIR and link a Metal library (needs the Xcode Metal toolchain).
shader-metallib: shader-msl
	@mkdir -p build/shader-air build/shader-metallib
	@ok=0; bad=0; for f in build/shader-msl/*.metal; do n=$$(basename "$$f" .metal); \
	  if xcrun -sdk macosx metal -c "$$f" -o "build/shader-air/$$n.air" && \
	     xcrun -sdk macosx metallib "build/shader-air/$$n.air" -o "build/shader-metallib/$$n.metallib"; \
	  then ok=$$((ok+1)); else bad=$$((bad+1)); echo "failed: $$n"; fi; done; \
	  echo "metal libraries: $$ok ok, $$bad failed"

tables: rewrite modules
	"$(PY)" scripts/prepare_runtime.py

RUNTIME_SRC := runtime/loader.c runtime/svc.c runtime/thread.c runtime/host_socket.c \
	runtime/host_fs.c runtime/host_vi.c runtime/host_hid.c runtime/host_account.c \
	runtime/host_nvn.c runtime/host_nvn_gen.c runtime/gate.S

build/hades-loader: $(RUNTIME_SRC) runtime/loader_main.c runtime/runtime.h build/runtime_tables.h
	xcrun clang -std=c11 -O2 -Wall -Wextra -pthread -Iruntime -Ibuild \
		$(RUNTIME_SRC) runtime/loader_main.c -o build/hades-loader

# The bundled app runs the same loader with --load-only and shows its report in a window.
build/app/hades-app: $(RUNTIME_SRC) runtime/app_frontend.m runtime/runtime.h build/runtime_tables.h
	@mkdir -p build/app
	xcrun clang -std=c11 -O2 -Wall -Wextra -Wno-unused-parameter -pthread -fobjc-arc -Iruntime -Ibuild \
		$(RUNTIME_SRC) runtime/app_frontend.m -framework Cocoa -o build/app/hades-app

# M0 checkpoint: map, relocate and resolve the real images, then stop before guest code.
loader: build/hades-loader
	HADES_LOAD_ONLY=1 ./build/hades-loader rewritten/v0

# M1 probe: the same loader, but it enters nn::init::Start and the module initializers.
run: build/hades-loader
	./build/hades-loader rewritten/v0

build/AppIcon.icns: extract
	"$(PY)" scripts/extract_app_icon.py --keys "$(KEYS)" --output build/AppIcon.icns

# Read the Control data first: pins record the NACP display version it reports.
pins: build/AppIcon.icns
	"$(PY)" tools/make_pins.py --version $(VERSION) --output $(EXPECTED)

app: build/app/hades-app build/AppIcon.icns
	"$(PY)" scripts/package_native_app.py

romfs-list: extract
	"$(PY)" scripts/extract_romfs.py --keys "$(KEYS)" --manifest probe/extraction-manifest.json --title-id $(TITLE) --list

romfs-tree: extract
	"$(PY)" scripts/extract_romfs.py --keys "$(KEYS)" --manifest probe/extraction-manifest.json --title-id $(TITLE) --tree $(ROMS_OUT)

clean:
	rm -rf probe/elf rewritten build/hades-loader build/app "build/Hades II.app"
