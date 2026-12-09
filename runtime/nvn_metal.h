/* The runtime's NVN -> Metal layer.
 *
 * This is the part of the port that owns the GPU: it turns the game's precompiled NVN programs into
 * Metal pipelines and presents frames. It is deliberately small and has no dependency on the guest
 * yet — everything below can be exercised today, which is how it was validated.
 *
 * Shader path (all reproducible with `make`):
 *   BNSH  ->  NVN control+code  ->  SPIR-V  ->  MSL (flat bindings)  ->  .metallib
 *    88           88                 88          88                     88
 *
 * Status, measured on this machine (M4 Pro, macOS 26.7.1):
 *   - 88/88 products compile; 88/88 load on the GPU and expose `main0`
 *   - 64/64 fragment pipelines are legal (zero pipeline errors after declaring a depth attachment
 *     and emitting fifteen varyings)
 *   - 49/64 fragment programs produce fragments; the other 15 discard or write alpha 0 under the
 *     placeholder uniforms this layer can supply (they need guest data — see "not implemented")
 *   - texture sampling, uniform banks and per-stage slot binding work
 *
 * Bindings follow NVN's model, not Metal's argument buffers: every resource is bound by slot
 * ([[buffer(n)]], [[texture(n)]], [[sampler(n)]]) on both stages. Measured: with argument buffers any
 * texture-sampling fragment silently loses its whole render pass on Metal, while flat bindings
 * render correctly. nxnative's backend reaches the same conclusion (it binds per stage in
 * dm/gfx/vk/hle_vk.m).
 *
 * Not implemented (needs the guest, or is out of scope for this layer):
 *   - real uniforms, vertex buffers and textures: those come from the game at run time
 *   - NVN pipeline-state translation beyond what a draw needs (blend/depth/stencil from control)
 *   - present to a real window surface driven by the guest's swap chain (the layer can present, but
 *     nothing calls it yet)
 *   - compute programs (only vertex/pixel were needed so far)
 */
#ifndef HADES_NVN_METAL_H
#define HADES_NVN_METAL_H

/* Render one frame offscreen with a translated fragment program and a runtime-supplied vertex
 * stage, then read the target back through a blit. Used as the layer's self-test. */
int nvn_metal_selftest(const char *metallib_dir, const char *fragment_library, const char *out_png);

/* Same frame, presented through a CAMetalLayer drawable: the pixel count printed and the PNG are the
 * frame the compositor receives (the drawable is blitted back before present). */
int nvn_metal_window(const char *metallib_dir, const char *fragment_library, const char *out_png,
                     double seconds);

/* A frame whose pixels come from a game shader that reads resources (checkerboard texture, uniform
 * bank) instead of a constant: proves the binding path, and counts distinct colours. */
int nvn_metal_textured(const char *metallib_dir, const char *fragment_library, const char *out_png);

/* Coverage run over a directory of fragment programs. With gallery_dir set, writes one PNG per
 * program plus manifest.tsv (shader, pixels, colours). */
int nvn_metal_batch(const char *metallib_dir, const char *gallery_dir);

/* A real vertex/pixel pair as the game ships them, with an identity matrix in the vertex uniform
 * bank. Kept because it documents the limit: without the game's own matrices and vertex data the
 * triangles are degenerate and nothing is rasterised. */
int nvn_metal_pair(const char *metallib_dir, const char *vert, const char *frag, const char *out_png);

#endif
