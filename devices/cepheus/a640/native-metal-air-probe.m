// SPDX-License-Identifier: MIT
// Compile as Objective-C with Foundation and Metal. Embed a640-air-library.py's
// output at link time with -sectcreate __TEXT __a640air a640.metallib.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <mach-o/getsect.h>
#include <mach-o/ldsyms.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static int failed(const char *stage, NSError *error)
{
    printf("CEPHEUS_AIR failed=%s error=%s\n", stage, error ? error.localizedDescription.UTF8String : "none");
    return 1;
}

static BOOL completed(id<MTLCommandBuffer> command, const char *stage)
{
    [command commit];
    [command waitUntilCompleted];
    printf("CEPHEUS_AIR command=%s status=%lu error=%s\n", stage, (unsigned long)command.status,
           command.error ? command.error.localizedDescription.UTF8String : "none");
    return command.status == MTLCommandBufferStatusCompleted && !command.error;
}

static int compute(id<MTLDevice> d, id<MTLCommandQueue> q, id<MTLLibrary> lib)
{
    NSError *error = nil;
    id<MTLFunction> fn = [lib newFunctionWithName:@"fill_id"];
    if (!fn || fn.functionType != MTLFunctionTypeKernel) return failed("compute function", nil);
    id<MTLComputePipelineState> pipeline = [d newComputePipelineStateWithFunction:fn error:&error];
    if (!pipeline) return failed("compute pipeline", error);
    puts("CEPHEUS_AIR pipeline=compute");
    enum { guard = 64, count = 64, words = guard + count + guard };
    id<MTLBuffer> buffer = [d newBufferWithLength:words * 4 options:MTLResourceStorageModeShared];
    id<MTLBuffer> constant = [d newBufferWithLength:64 options:MTLResourceStorageModeShared];
    uint32_t *data = buffer.contents;
    uint32_t *c = constant.contents;
    if (!data || !c) return failed("compute buffers", nil);
    for (unsigned round = 0; round < 2; ++round) {
        uint32_t nonce = 0x640a1703u ^ (round * 0x45d9f3bu);
        memset(c, 0, 64);
        *c = nonce;
        for (unsigned i = 0; i < words; ++i) data[i] = 0xfeed0000u ^ i;
        id<MTLCommandBuffer> cmd = [q commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cmd computeCommandEncoder];
        if (!enc) return failed("compute encoder", nil);
        [enc setComputePipelineState:pipeline];
        [enc setBuffer:buffer offset:guard * 4 atIndex:0];
        [enc setBuffer:constant offset:0 atIndex:1];
        [enc dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(count,1,1)];
        [enc endEncoding];
        if (!completed(cmd, "compute")) return 1;
        unsigned wrong = 0, guards = 0;
        for (unsigned i = 0; i < words; ++i) {
            if (i >= guard && i < guard + count) wrong += data[i] != (i - guard) * 0x9e3779b1u + nonce;
            else guards += data[i] != (0xfeed0000u ^ i);
        }
        printf("CEPHEUS_AIR compute round=%u words=%u wrong=%u guards=%u\n", round, count, wrong, guards);
        if (wrong || guards) return 1;
    }
    return 0;
}

static int raster(id<MTLDevice> d, id<MTLCommandQueue> q, id<MTLLibrary> lib)
{
    NSError *error = nil;
    MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
    pd.vertexFunction = [lib newFunctionWithName:@"tri_flat_vs"];
    pd.fragmentFunction = [lib newFunctionWithName:@"tri_flat_fs"];
    pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    if (!pd.vertexFunction || !pd.fragmentFunction) return failed("raster functions", nil);
    id<MTLRenderPipelineState> pipeline = [d newRenderPipelineStateWithDescriptor:pd error:&error];
    if (!pipeline) return failed("raster pipeline", error);
    puts("CEPHEUS_AIR pipeline=render");
    enum { side = 64 };
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                 width:side height:side mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModeShared;
    id<MTLTexture> texture = [d newTextureWithDescriptor:td];
    if (!texture) return failed("raster target", nil);
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = texture;
    pass.colorAttachments[0].loadAction = MTLLoadActionDontCare;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLCommandBuffer> cmd = [q commandBuffer];
    id<MTLRenderCommandEncoder> enc = [cmd renderCommandEncoderWithDescriptor:pass];
    if (!enc) return failed("raster encoder", nil);
    [enc setRenderPipelineState:pipeline];
    [enc setViewport:(MTLViewport){0, 0, side, side, 0, 1}];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
    [enc endEncoding];
    if (!completed(cmd, "render")) return 1;
    uint32_t pixels[side * side];
    memset(pixels, 0xa5, sizeof(pixels));
    [texture getBytes:pixels bytesPerRow:side*4 fromRegion:MTLRegionMake2D(0,0,side,side) mipmapLevel:0];
    unsigned wrong = 0;
    for (unsigned i = 0; i < side*side; ++i) wrong += pixels[i] != 0xff804020u;
    printf("CEPHEUS_AIR render pixels=%u wrong=%u first=%#x last=%#x\n", side*side, wrong, pixels[0], pixels[side*side-1]);
    return wrong != 0;
}

static int probe(void)
{
    puts("CEPHEUS_AIR begin");
    id<MTLDevice> d = MTLCreateSystemDefaultDevice();
    if (!d) return failed("MTLCreateSystemDefaultDevice", nil);
    NSString *cls = NSStringFromClass([d class]);
    printf("CEPHEUS_AIR device=%s class=%s\n", d.name.UTF8String, cls.UTF8String);
    if (![cls isEqualToString:@"HakiosMetalDevice"] || [d.name rangeOfString:@"0x6040001"].location == NSNotFound)
        return failed("FD640 device", nil);
    unsigned long size = 0;
    const uint8_t *bytes = getsectiondata(&_mh_execute_header, "__TEXT", "__a640air", &size);
    if (!bytes || size < 88) return failed("embedded MTLB", nil);
    dispatch_data_t data = dispatch_data_create(bytes, size, NULL, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
    NSError *error = nil;
    id<MTLLibrary> lib = [d newLibraryWithData:data error:&error];
    if (!lib) return failed("MTL library", error);
    printf("CEPHEUS_AIR library bytes=%lu functions=%lu\n", size, (unsigned long)lib.functionNames.count);
    id<MTLCommandQueue> q = [d newCommandQueue];
    if (!q) return failed("command queue", nil);
    if (compute(d,q,lib) || raster(d,q,lib)) return 1;
    puts("CEPHEUS_AIR verified=1");
    return 0;
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    int result = 1;
    @autoreleasepool {
        @try { result = probe(); }
        @catch (NSException *e) {
            printf("CEPHEUS_AIR exception=%s reason=%s\n", e.name.UTF8String, e.reason.UTF8String);
        }
    }
    printf("CEPHEUS_AIR result=%d holding for diagnostic reset\n", result);
    for (;;) pause();
}
