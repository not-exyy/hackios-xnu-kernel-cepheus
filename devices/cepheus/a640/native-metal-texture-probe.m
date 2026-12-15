// SPDX-License-Identifier: MIT
// Run the repository's MIT AIR fixtures through the production FD640 Metal queue.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/runtime.h>
#include <dlfcn.h>
#include <mach-o/getsect.h>
#include <mach-o/ldsyms.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include "hakios-metal/hakios_metal.h"

@protocol ProbeQueue
- (hakios_metal_queue *)hakiosQueue;
@end
@protocol ProbeCommand
- (hakios_metal_cb *)hakiosCommandBuffer;
@end

enum { Side = 64, Guarded = Side + 2 };
typedef enum { Sample16, Blend16, Blend8, Mrt, FetchOnce, FetchTwice, Dual, DualOff,
               CoverageOnce, Overlap, TrialCount } Trial;
static const char *const names[TrialCount] = {"sample16", "blend16", "blend8", "mrt", "fetch1", "fetch2",
                                              "dual", "dualoff", "coverage1", "overlap"};
static const uint64_t texel = UINT64_C(0x3800360034003000); // RGBA = (1/8, 1/4, 3/8, 1/2)
static const uint64_t blended = UINT64_C(0x3c003b0034003000); // over opaque blue
static const uint64_t border16 = UINT64_C(0x3400300038003c00);
static const uint32_t border8 = 0xc13e6792;
static const uint64_t blue16 = UINT64_C(0x3c003c0000000000);
static const uint64_t maskSeed = UINT64_C(0x3e0000003f000000); // (0.5, 0.125)
static uint32_t (*submissionFence)(hakios_metal_cb *);
static int (*fencePassed)(hakios_metal_queue *, uint32_t);
static uint32_t previousFence;

static BOOL fail(const char *test, const char *stage, NSError *error)
{
    printf("CEPHEUS_TEXTURE test=%s failed=%s error=%s\n", test, stage,
           error ? error.localizedDescription.UTF8String : "none");
    return NO;
}

static BOOL complete(id<MTLCommandBuffer> cb, id<MTLCommandQueue> queue, const char *test)
{
    [cb commit];
    [cb waitUntilCompleted];
    uint32_t fence = submissionFence([(id<ProbeCommand>)cb hakiosCommandBuffer]);
    int passed = fence != 0 && fencePassed([(id<ProbeQueue>)queue hakiosQueue], fence);
    BOOL fresh = fence > previousFence;
    if (fresh) previousFence = fence;
    printf("CEPHEUS_TEXTURE test=%s status=%lu fence=%u passed=%d fresh=%d error=%s\n",
           test, (unsigned long)cb.status, fence, passed, fresh,
           cb.error ? cb.error.localizedDescription.UTF8String : "none");
    return cb.status == MTLCommandBufferStatusCompleted && !cb.error && passed && fresh;
}

static BOOL interior(unsigned x, unsigned y)
{
    return x > 0 && y > 0 && x <= Side && y <= Side;
}

static id<MTLTexture> makeTarget(id<MTLDevice> device, MTLPixelFormat format, uint64_t initial)
{
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format
        width:Guarded height:Guarded mipmapped:NO];
    d.storageMode = MTLStorageModeShared;
    d.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> t = [device newTextureWithDescriptor:d];
    if (!t) return nil;
    size_t bpp = format == MTLPixelFormatRGBA8Unorm ? 4 : 8;
    uint64_t border = bpp == 8 ? border16 : border8;
    uint8_t bytes[Guarded * Guarded * 8];
    for (unsigned y = 0; y < Guarded; ++y) {
        for (unsigned x = 0; x < Guarded; ++x) {
            uint64_t word = interior(x, y) ? initial : border;
            memcpy(bytes + (y * Guarded + x) * bpp, &word, bpp);
        }
    }
    [t replaceRegion:MTLRegionMake2D(0, 0, Guarded, Guarded) mipmapLevel:0
           withBytes:bytes bytesPerRow:Guarded*bpp];
    return t;
}

static BOOL check(id<MTLTexture> t, uint64_t expected, const char *test, unsigned attachment)
{
    size_t bpp = t.pixelFormat == MTLPixelFormatRGBA8Unorm ? 4 : 8;
    uint64_t border = bpp == 8 ? border16 : border8;
    uint8_t bytes[Guarded * Guarded * 8];
    memset(bytes, 0xa5, sizeof(bytes));
    [t getBytes:bytes bytesPerRow:Guarded*bpp fromRegion:MTLRegionMake2D(0, 0, Guarded, Guarded) mipmapLevel:0];
    unsigned wrong = 0, guards = 0;
    int badX = -1, badY = -1;
    uint64_t first = 0, bad = 0;
    for (unsigned y = 0; y < Guarded; ++y) {
        for (unsigned x = 0; x < Guarded; ++x) {
            uint64_t word = 0;
            memcpy(&word, bytes + (y * Guarded + x) * bpp, bpp);
            if (x == 1 && y == 1) first = word;
            BOOL inside = interior(x, y);
            if (word != (inside ? expected : border)) {
                if (inside) ++wrong;
                else ++guards;
                if (badX < 0) { badX = (int)x; badY = (int)y; bad = word; }
            }
        }
    }
    printf("CEPHEUS_TEXTURE test=%s target=%u pixels=%d expected=%#llx first=%#llx wrong=%u "
           "guard_pixels=%d guard_value=%#llx guards=%u bad_x=%d bad_y=%d bad_value=%#llx\n",
           test, attachment, Side * Side, (unsigned long long)expected, (unsigned long long)first, wrong,
           Guarded * Guarded - Side * Side, (unsigned long long)border, guards, badX, badY,
           (unsigned long long)bad);
    return wrong == 0 && guards == 0;
}

static BOOL runTrial(Trial trial, id<MTLDevice> d, id<MTLCommandQueue> q, id<MTLLibrary> lib)
{
    const char *test = names[trial];
    BOOL sample = trial == Sample16 || trial == Blend16 || trial == Blend8;
    BOOL blend = trial == Blend16 || trial == Blend8;
    BOOL fetch = trial == FetchOnce || trial == FetchTwice;
    BOOL dual = trial == Dual || trial == DualOff;
    BOOL coverage = trial == CoverageOnce || trial == Overlap;
    MTLPixelFormat fmt = trial == Sample16 || trial == Blend16 || dual || coverage ?
        MTLPixelFormatRGBA16Float : MTLPixelFormatRGBA8Unorm;
    MTLPixelFormat secondFmt = coverage ? MTLPixelFormatRG32Float : MTLPixelFormatRGBA16Float;
    MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
    pd.vertexFunction = [lib newFunctionWithName:dual ? @"tri_attr_vs" : sample ? @"tri_color_vs" : @"tri_flat_vs"];
    pd.fragmentFunction = [lib newFunctionWithName:dual ? @"dual_fs" : coverage ? @"coverage_fs" :
                           sample ? @"tri_tex_fs" : fetch ? @"tri_fb_fs" : @"tri_mrt_fs"];
    if (!pd.vertexFunction || !pd.fragmentFunction) return fail(test, "AIR functions", nil);
    pd.colorAttachments[0].pixelFormat = fmt;
    if (trial == Mrt || coverage) pd.colorAttachments[1].pixelFormat = secondFmt;
    id<MTLBuffer> vertices = nil, indices = nil;
    if (dual) {
        // The same FS exports two colours in both trials. Only Dual consumes the second one.
        static const struct { float x, y; uint32_t rgba; } v[] = {
            {-1,-1,~0u}, {1,-1,~0u}, {-1,1,~0u}, {1,-1,~0u}, {1,1,~0u}, {-1,1,~0u}
        };
        vertices = [d newBufferWithBytes:v length:sizeof(v) options:MTLResourceStorageModeShared];
        if (!vertices) return fail(test, "vertices", nil);
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2;
        vd.attributes[1].format = MTLVertexFormatUChar4Normalized;
        vd.attributes[1].offset = 8;
        vd.layouts[0].stride = sizeof(v[0]);
        pd.vertexDescriptor = vd;
        if (trial == Dual) {
            MTLRenderPipelineColorAttachmentDescriptor *a = pd.colorAttachments[0];
            a.blendingEnabled = YES;
            a.sourceRGBBlendFactor = MTLBlendFactorSource1Color;
            a.sourceAlphaBlendFactor = MTLBlendFactorSource1Alpha;
            a.destinationRGBBlendFactor = a.destinationAlphaBlendFactor = MTLBlendFactorZero;
        }
    }
    if (coverage) {
        // Repeat the same six vertex IDs within one draw. No inter-draw barrier can order the two quads.
        static const uint16_t ids[] = {0, 1, 2, 3, 4, 5, 0, 1, 2, 3, 4, 5};
        indices = [d newBufferWithBytes:ids length:sizeof(ids) options:MTLResourceStorageModeShared];
        if (!indices) return fail(test, "indices", nil);
    }
    if (blend) {
        MTLRenderPipelineColorAttachmentDescriptor *a = pd.colorAttachments[0];
        a.blendingEnabled = YES;
        a.sourceRGBBlendFactor = a.sourceAlphaBlendFactor = MTLBlendFactorOne;
        a.destinationRGBBlendFactor = a.destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
    }
    NSError *err = nil;
    id<MTLRenderPipelineState> ps = [d newRenderPipelineStateWithDescriptor:pd error:&err];
    if (!ps) return fail(test, "pipeline", err);

    uint64_t blue = fmt == MTLPixelFormatRGBA16Float ? blue16 : 0xffff0000u;
    id<MTLTexture> out = makeTarget(d, fmt, fetch ? 0xffbf8040u : blue);
    id<MTLTexture> second = trial == Mrt || coverage ? makeTarget(d, secondFmt, coverage ? maskSeed : 0) : nil;
    if (!out || ((trial == Mrt || coverage) && !second)) return fail(test, "targets", nil);
    id<MTLTexture> source = nil;
    id<MTLSamplerState> sampler = nil;
    if (sample) {
        MTLTextureDescriptor *src = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float
            width:1 height:1 mipmapped:NO];
        src.storageMode = MTLStorageModeShared;
        src.usage = MTLTextureUsageShaderRead;
        source = [d newTextureWithDescriptor:src];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = sd.magFilter = MTLSamplerMinMagFilterNearest;
        sd.sAddressMode = sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
        sampler = [d newSamplerStateWithDescriptor:sd];
        if (!source || !sampler) return fail(test, "sample resources", nil);
        [source replaceRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:0 withBytes:&texel bytesPerRow:8];
    }
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    for (unsigned i = 0; i < (second ? 2u : 1u); ++i) {
        pass.colorAttachments[i].texture = i ? second : out;
        pass.colorAttachments[i].loadAction = MTLLoadActionLoad;
        pass.colorAttachments[i].storeAction = MTLStoreActionStore;
    }
    id<MTLCommandBuffer> cmd = [q commandBuffer];
    if (![cmd respondsToSelector:@selector(hakiosCommandBuffer)]) return fail(test, "native command", nil);
    id<MTLRenderCommandEncoder> enc = [cmd renderCommandEncoderWithDescriptor:pass];
    if (!enc) return fail(test, "render encoder", nil);
    [enc setRenderPipelineState:ps];
    [enc setViewport:(MTLViewport){1, 1, Side, Side, 0, 1}];
    [enc setScissorRect:(MTLScissorRect){1, 1, Side, Side}];
    if (sample) {
        [enc setFragmentTexture:source atIndex:0];
        [enc setFragmentSamplerState:sampler atIndex:0];
    }
    if (dual) [enc setVertexBuffer:vertices offset:0 atIndex:0];
    if (coverage) {
        [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:trial == Overlap ? 12 : 6
                        indexType:MTLIndexTypeUInt16 indexBuffer:indices indexBufferOffset:0];
    } else {
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
    }
    if (trial == FetchTwice) [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
    [enc endEncoding];
    if (!complete(cmd, q, test)) return NO;
    const uint64_t expected[TrialCount] = {texel, blended, 0xffdf4020, 0xff804020, 0xff40bf80, 0xff8040bf,
                                           UINT64_C(0x3a003c0034003800), UINT64_C(0x3c003c003c003c00), blue16, blue16};
    BOOL ok = check(out, expected[trial], test, 0);
    // tri_mrt_fs writes (1, 0, 1/4, 3/4) into [[color(1)]].
    // coverage_fs adds (1/8, 1/4) per quad to the mask, leaving colour 0 untouched.
    uint64_t expectedSecond = trial == CoverageOnce ? UINT64_C(0x3ec000003f200000) :
                              trial == Overlap ? UINT64_C(0x3f2000003f400000) : UINT64_C(0x3a00340000003c00);
    if (second && !check(second, expectedSecond, test, 1)) ok = NO;
    return ok;
}

static BOOL probe(void)
{
    id<MTLDevice> d = MTLCreateSystemDefaultDevice();
    if (![NSStringFromClass([d class]) isEqualToString:@"HakiosMetalDevice"] ||
        [d.name rangeOfString:@"0x6040001"].location == NSNotFound) return fail("startup", "FD640 device", nil);
    printf("CEPHEUS_TEXTURE device=%s\n", d.name.UTF8String);
    const char *path = class_getImageName([d class]);
    void *handle = path ? dlopen(path, RTLD_NOLOAD | RTLD_LAZY) : NULL;
    if (handle) {
        submissionFence = dlsym(handle, "hakios_metal_cb_fence");
        fencePassed = dlsym(handle, "hakios_metal_queue_fence_passed");
    }
    id<MTLCommandQueue> q = [d newCommandQueue];
    if (!submissionFence || !fencePassed || ![q respondsToSelector:@selector(hakiosQueue)])
        return fail("startup", "FD640 backend fence API", nil);
    unsigned long size = 0;
    const uint8_t *bytes = getsectiondata(&_mh_execute_header, "__TEXT", "__a640air", &size);
    if (!bytes || size < 88) return fail("startup", "embedded library", nil);
    dispatch_data_t data = dispatch_data_create(bytes, size, NULL, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
    NSError *error = nil;
    id<MTLLibrary> lib = [d newLibraryWithData:data error:&error];
    if (!lib) return fail("startup", "Metal library", error);
    printf("CEPHEUS_TEXTURE library_bytes=%lu functions=%lu\n", size, (unsigned long)lib.functionNames.count);
    unsigned passed = 0;
    for (Trial i = Sample16; i < TrialCount; ++i) {
        @autoreleasepool {
            @try { if (runTrial(i, d, q, lib)) ++passed; }
            @catch (NSException *ex) {
                printf("CEPHEUS_TEXTURE test=%s exception=%s reason=%s\n", names[i], ex.name.UTF8String, ex.reason.UTF8String);
            }
        }
    }
    printf("CEPHEUS_TEXTURE trials=%u passed=%u verified=%u\n", TrialCount, passed, passed == TrialCount);
    return passed == TrialCount;
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    puts("CEPHEUS_TEXTURE begin");
    BOOL ok = NO;
    @autoreleasepool {
        @try { ok = probe(); }
        @catch (NSException *ex) {
            printf("CEPHEUS_TEXTURE startup_exception=%s reason=%s\n", ex.name.UTF8String, ex.reason.UTF8String);
        }
    }
    printf("CEPHEUS_TEXTURE result=%d holding for diagnostic reset\n", !ok);
    for (;;) pause();
}
