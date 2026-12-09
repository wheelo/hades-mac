/* Metal probe for the translated NVN shaders.
 *
 * Every MSL program this project produces declares `main0` and takes an argument buffer at
 * buffer(0) (spirv-cross `--msl-argument-buffers`). This tool answers two questions the shader
 * chain alone cannot:
 *   1. does Metal accept each .metallib and expose `main0` on the GPU (library load + lookup);
 *   2. can a vertex/fragment pair actually be linked into a render pipeline (interface match).
 * With --render it also draws one frame into an offscreen texture, reports how many pixels are
 * non-zero and writes a PNG, so the pipeline is proven to execute.
 *
 *   build/metal_probe build/shader-metallib [--render out.png]
 */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <CoreGraphics/CoreGraphics.h>
#import <ImageIO/ImageIO.h>

static void write_png(const char *path, const uint8_t *bgra, unsigned w, unsigned h) {
    CGColorSpaceRef space = CGColorSpaceCreateDeviceRGB();
    CGContextRef ctx = CGBitmapContextCreate((void *)bgra, w, h, 8, w * 4, space,
                                             kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little);
    CGImageRef img = CGBitmapContextCreateImage(ctx);
    CFURLRef url = CFURLCreateFromFileSystemRepresentation(NULL, (const UInt8 *)path, (CFIndex)strlen(path), false);
    CGImageDestinationRef dst = CGImageDestinationCreateWithURL(url, CFSTR("public.png"), 1, NULL);
    if (dst) { CGImageDestinationAddImage(dst, img, NULL); CGImageDestinationFinalize(dst); CFRelease(dst); }
    CFRelease(url); CGImageRelease(img); CGContextRelease(ctx); CGColorSpaceRelease(space);
}

/* Read a render target back through a blit into a shared buffer: getBytes() on the texture
 * returned zeroes on this machine (measured), while the blit copy does not. */
static unsigned read_pixels(id<MTLDevice> dev, id<MTLCommandQueue> q, id<MTLTexture> tex,
                            unsigned w, unsigned h, uint8_t *out) {
    id<MTLBuffer> buf = [dev newBufferWithLength:(NSUInteger)w * h * 4 options:MTLResourceStorageModeShared];
    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    [blit copyFromTexture:tex sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
               sourceSize:MTLSizeMake(w, h, 1) toBuffer:buf destinationOffset:0
        destinationBytesPerRow:w * 4 destinationBytesPerImage:w * h * 4];
    [blit endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    memcpy(out, [buf contents], (size_t)w * h * 4);
    return 0;
}

/* Clear-only check: proves the render pass writes and the blit read-back works, independently of
 * any shader. Run with METAL_PROBE_CLEAR=1. */
static int clear_probe(id<MTLDevice> dev) {
    const unsigned W = 64, H = 64;
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                  width:W height:H mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget;
    id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
    id<MTLCommandQueue> q = [dev newCommandQueue];
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = tex;
    rp.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp.colorAttachments[0].clearColor = MTLClearColorMake(1.0, 0.25, 0.0, 1.0);
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLRenderCommandEncoder> rc = [cb renderCommandEncoderWithDescriptor:rp];
    [rc endEncoding];
    [cb commit]; [cb waitUntilCompleted];
    uint8_t px[W * H * 4];
    read_pixels(dev, q, tex, W, H, px);
    printf("clear probe: first bgra %u,%u,%u,%u (expect ~0,64,255,255 for (1,.25,0,1))\n",
           px[0], px[1], px[2], px[3]);
    return 0;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc < 2) { fprintf(stderr, "usage: metal_probe <metallib dir> [--render out.png]\n"); return 2; }
        NSString *dir = [NSString stringWithUTF8String:argv[1]];
        const char *renderPath = NULL;
        if (argc >= 4 && !strcmp(argv[2], "--render")) renderPath = argv[3];

        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev) { fprintf(stderr, "no Metal device\n"); return 2; }
        if (getenv("METAL_PROBE_CLEAR")) return clear_probe(dev);
        fprintf(stderr, "device: %s\n", [[dev name] UTF8String]);

        NSArray<NSString *> *files = [[NSFileManager defaultManager] contentsOfDirectoryAtPath:dir error:NULL];
        files = [files sortedArrayUsingSelector:@selector(compare:)];
        unsigned loaded = 0, missing = 0, total = 0;
        NSMutableDictionary<NSString *, id<MTLLibrary>> *libs = [NSMutableDictionary new];
        for (NSString *name in files) {
            if (![name hasSuffix:@".metallib"]) continue;
            total++;
            NSError *err = nil;
            id<MTLLibrary> lib = [dev newLibraryWithFile:[dir stringByAppendingPathComponent:name] error:&err];
            if (!lib) { missing++; fprintf(stderr, "  load failed %s: %s\n", [name UTF8String],
                                           [[err localizedDescription] UTF8String]); continue; }
            id<MTLFunction> fn = [lib newFunctionWithName:@"main0"];
            if (!fn) { missing++; fprintf(stderr, "  no main0 in %s\n", [name UTF8String]); continue; }
            loaded++;
            libs[[name stringByDeletingPathExtension]] = lib;
        }
        printf("libraries: %u loaded, %u failed, %u total\n", loaded, missing, total);

        /* Try every vertex library against every fragment library with a plain colour attachment.
         * A pair that links proves the two interfaces agree; the rest are expected to fail on
         * differing stage_in structs, which is interface information, not a shader problem. */
        MTLRenderPipelineDescriptor *desc = [MTLRenderPipelineDescriptor new];
        desc.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        /* The vertex programs read attributes, so a descriptor has to declare a layout. This is a
         * probe layout (32 bytes, eight float attributes), not the game's: the point is to learn
         * whether the interfaces can link at all, not to bind the game's real data. */
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.layouts[0].stride = 32;
        vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        for (int i = 0; i < 8; i++) { vd.attributes[i].format = MTLVertexFormatFloat; vd.attributes[i].offset = i * 4; vd.attributes[i].bufferIndex = 0; }
        desc.vertexDescriptor = vd;
        unsigned pairsOk = 0, pairsTried = 0;
        NSMutableArray<NSArray<NSString *> *> *okPairs = [NSMutableArray new];
        for (NSString *v in libs) {
            if (![v hasSuffix:@".vert"]) continue;
            for (NSString *f in libs) {
                if (![f hasSuffix:@".frag"]) continue;
                pairsTried++;
                desc.vertexFunction = [libs[v] newFunctionWithName:@"main0"];
                desc.fragmentFunction = [libs[f] newFunctionWithName:@"main0"];
                NSError *err = nil;
                id<MTLRenderPipelineState> ps = [dev newRenderPipelineStateWithDescriptor:desc error:&err];
                if (ps) { pairsOk++; [okPairs addObject:@[v, f]]; (void)ps; }
                else if (pairsTried <= 2)
                    fprintf(stderr, "  pair %s + %s: %s\n", [v UTF8String], [f UTF8String],
                            [[err localizedDescription] UTF8String]);
            }
        }
        printf("pipeline pairs: %u linked, %u tried\n", pairsOk, pairsTried);
        for (NSArray<NSString *> *p in [okPairs subarrayWithRange:NSMakeRange(0, MIN((NSUInteger)8, okPairs.count))])
            printf("  linked: %s + %s\n", [p[0] UTF8String], [p[1] UTF8String]);

        /* --probe-tex: pair a runtime fullscreen-triangle vertex shader with a game fragment
         * shader, so the fragment path (argument buffer + texture sampling) is exercised even
         * though the game's own vertex shaders need real matrices to produce geometry. */
        if (renderPath && getenv("METAL_PROBE_TEXFRAG")) {
            NSString *fname = [NSString stringWithUTF8String:getenv("METAL_PROBE_TEXFRAG")];
            id<MTLFunction> ff = [libs[fname] newFunctionWithName:@"main0"];
            if (!ff) { fprintf(stderr, "no fragment %s\n", [fname UTF8String]); return 1; }
            const char *src =
                "#include <metal_stdlib>\n"
                "using namespace metal;\n"
                "struct VOut { float4 pos [[position]]; float4 v0 [[user(locn0)]]; float4 v1 [[user(locn1)]]; };\n"
                "vertex VOut probe_vs(uint vid [[vertex_id]]) {\n"
                "  float2 p[3] = { float2(-1.0,-1.0), float2(3.0,-1.0), float2(-1.0,3.0) };\n"
                "  VOut o; o.pos = float4(p[vid], 0.0, 1.0); o.v0 = float4(1.0); o.v1 = float4(p[vid], 0.0, 1.0);\n"
                "  return o;\n"
                "}\n";
            NSError *e2 = nil;
            id<MTLLibrary> lib2 = [dev newLibraryWithSource:[NSString stringWithUTF8String:src] options:nil error:&e2];
            if (!lib2) { fprintf(stderr, "probe vertex build: %s\n", [[e2 localizedDescription] UTF8String]); return 1; }
            desc.vertexFunction = [lib2 newFunctionWithName:@"probe_vs"];
            desc.fragmentFunction = ff;
            desc.vertexDescriptor = nil;
            NSError *err = nil;
            id<MTLRenderPipelineState> ps = [dev newRenderPipelineStateWithDescriptor:desc error:&err];
            if (!ps) { fprintf(stderr, "probe pipeline: %s\n", [[err localizedDescription] UTF8String]); return 1; }

            MTLTextureDescriptor *wtd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                           width:1 height:1 mipmapped:NO];
            wtd.usage = MTLTextureUsageShaderRead;
            id<MTLTexture> white = [dev newTextureWithDescriptor:wtd];
            uint8_t pixel[4] = {255, 128, 64, 255};
            [white replaceRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:0 withBytes:pixel bytesPerRow:4];
            MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
            id<MTLSamplerState> samp = [dev newSamplerStateWithDescriptor:sd];
            id<MTLArgumentEncoder> enc = [ff newArgumentEncoderWithBufferIndex:0];
            id<MTLBuffer> argbuf = nil;
            if (enc) {
                argbuf = [dev newBufferWithLength:enc.encodedLength options:MTLResourceStorageModeShared];
                [enc setArgumentBuffer:argbuf offset:0];
                for (NSUInteger i = 0; i < 8; i++) [enc setTexture:white atIndex:i];
                for (NSUInteger i = 0; i < 8; i++) [enc setSamplerState:samp atIndex:i];
            }

            const unsigned W = 256, H = 256;
            MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                          width:W height:H mipmapped:NO];
            td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
            td.storageMode = MTLStorageModeShared;   /* getBytes() needs CPU-visible storage */
            id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
            id<MTLCommandQueue> q = [dev newCommandQueue];
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = tex;
            rp.colorAttachments[0].loadAction = MTLLoadActionClear;
            rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
            rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLRenderCommandEncoder> rc = [cb renderCommandEncoderWithDescriptor:rp];
            [rc setRenderPipelineState:ps];
            if (argbuf) [rc setFragmentBuffer:argbuf offset:0 atIndex:0];
            [rc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [rc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            if (cb.error) fprintf(stderr, "command buffer: %s\n", [[cb.error localizedDescription] UTF8String]);

            uint8_t *px = calloc(W * H, 4);
            read_pixels(dev, q, tex, W, H, px);
            unsigned nonzero = 0; uint8_t first[4] = {0,0,0,0};
            for (unsigned i = 0; i < W * H; i++) if (px[i*4] || px[i*4+1] || px[i*4+2]) { if (!nonzero) memcpy(first, px + i*4, 4); nonzero++; }
            printf("texture probe: probe_vs + %s, %u/%u pixels non-zero (first bgra %u,%u,%u,%u) -> %s\n",
                   [fname UTF8String], nonzero, W * H, first[0], first[1], first[2], first[3], renderPath);
            write_png(renderPath, px, W, H);
            free(px);
            return 0;
        }

        /* --bind: encode the fragment's argument buffer (buffer 0) with a white 1x1 texture and a
         * linear sampler, so shaders that sample a texture produce a non-zero image. This is a
         * binding smoke test, not the game's real resources. */
        if (renderPath && getenv("METAL_PROBE_BIND")) {
            NSString *vname = getenv("METAL_PROBE_VERT") ? [NSString stringWithUTF8String:getenv("METAL_PROBE_VERT")] : nil;
            NSString *fname = getenv("METAL_PROBE_FRAG") ? [NSString stringWithUTF8String:getenv("METAL_PROBE_FRAG")] : nil;
            if (!vname) vname = @"Disappear.vert";
            if (!fname) fname = @"Blit2D.frag";
            id<MTLFunction> vf = [libs[vname] newFunctionWithName:@"main0"];
            id<MTLFunction> ff = [libs[fname] newFunctionWithName:@"main0"];
            if (!vf || !ff) { fprintf(stderr, "no such pair %s + %s\n", [vname UTF8String], [fname UTF8String]); return 1; }
            desc.vertexFunction = vf; desc.fragmentFunction = ff;
            NSError *err = nil;
            id<MTLRenderPipelineState> ps = [dev newRenderPipelineStateWithDescriptor:desc error:&err];
            if (!ps) { fprintf(stderr, "pipeline: %s\n", [[err localizedDescription] UTF8String]); return 1; }

            /* white 1x1 texture + linear sampler, both referenced from inside the argument buffer */
            MTLTextureDescriptor *wtd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                           width:1 height:1 mipmapped:NO];
            wtd.usage = MTLTextureUsageShaderRead;
            id<MTLTexture> white = [dev newTextureWithDescriptor:wtd];
            uint8_t pixel[4] = {255, 255, 255, 255};
            [white replaceRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:0 withBytes:pixel bytesPerRow:4];
            MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
            sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
            id<MTLSamplerState> samp = [dev newSamplerStateWithDescriptor:sd];

            id<MTLArgumentEncoder> enc = [ff newArgumentEncoderWithBufferIndex:0];
            id<MTLBuffer> argbuf = nil;
            if (enc) {
                argbuf = [dev newBufferWithLength:enc.encodedLength options:MTLResourceStorageModeShared];
                [enc setArgumentBuffer:argbuf offset:0];
                for (NSUInteger i = 0; i < 8; i++) [enc setTexture:white atIndex:i];
                for (NSUInteger i = 0; i < 8; i++) [enc setSamplerState:samp atIndex:i];
                for (NSUInteger i = 0; i < 8; i++) [enc setBuffer:argbuf offset:0 atIndex:i];
            }

            const unsigned W = 256, H = 256;
            MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                          width:W height:H mipmapped:NO];
            td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
            td.storageMode = MTLStorageModeShared;   /* getBytes() needs CPU-visible storage */
            id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
            id<MTLCommandQueue> q = [dev newCommandQueue];
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = tex;
            rp.colorAttachments[0].loadAction = MTLLoadActionClear;
            rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
            rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLRenderCommandEncoder> enc2 = [cb renderCommandEncoderWithDescriptor:rp];
            [enc2 setRenderPipelineState:ps];
            if (argbuf) [enc2 setFragmentBytes:&argbuf length:sizeof argbuf atIndex:30];  /* unused: iOS-style indirection avoided */
            if (argbuf) [enc2 setFragmentBuffer:argbuf offset:0 atIndex:0];
            [enc2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc2 endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            if (cb.error) fprintf(stderr, "command buffer: %s\n", [[cb.error localizedDescription] UTF8String]);

            uint8_t *px = calloc(W * H, 4);
            read_pixels(dev, q, tex, W, H, px);
            unsigned nonzero = 0;
            for (unsigned i = 0; i < W * H; i++) if (px[i * 4] || px[i * 4 + 1] || px[i * 4 + 2]) nonzero++;
            printf("bound render: %s + %s, %u/%u pixels non-zero, argbuf %s -> %s\n",
                   [vname UTF8String], [fname UTF8String], nonzero, W * H,
                   argbuf ? "yes" : "none", renderPath);
            write_png(renderPath, px, W, H);
            free(px);
            return 0;
        }

        if (renderPath && pairsOk) {
            NSArray<NSString *> *pair = okPairs[0];
            desc.vertexFunction = [libs[pair[0]] newFunctionWithName:@"main0"];
            desc.fragmentFunction = [libs[pair[1]] newFunctionWithName:@"main0"];
            NSError *err = nil;
            id<MTLRenderPipelineState> ps = [dev newRenderPipelineStateWithDescriptor:desc error:&err];
            if (!ps) { fprintf(stderr, "pipeline failed: %s\n", [[err localizedDescription] UTF8String]); return 1; }

            const unsigned W = 256, H = 256;
            MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                          width:W height:H mipmapped:NO];
            td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
            td.storageMode = MTLStorageModeShared;   /* getBytes() needs CPU-visible storage */
            id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
            id<MTLCommandQueue> q = [dev newCommandQueue];
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = tex;
            rp.colorAttachments[0].loadAction = MTLLoadActionClear;
            rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 0);
            rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:ps];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            if (cb.error) fprintf(stderr, "command buffer: %s\n", [[cb.error localizedDescription] UTF8String]);

            uint8_t *px = calloc(W * H, 4);
            read_pixels(dev, q, tex, W, H, px);
            unsigned nonzero = 0;
            for (unsigned i = 0; i < W * H; i++) if (px[i * 4] || px[i * 4 + 1] || px[i * 4 + 2] || px[i * 4 + 3]) nonzero++;
            printf("render: %s + %s, %u/%u pixels non-zero -> %s\n",
                   [pair[0] UTF8String], [pair[1] UTF8String], nonzero, W * H, renderPath);
            write_png(renderPath, px, W, H);
            free(px);
        }
        return 0;
    }
}
