// SPDX-License-Identifier: MIT
// macOS host regression test. The plug-in and IOSurface are real, the GPU is fake.
// Include the implementation to exercise the pass's static completion hook.
#include <assert.h>
#include "../HakiosMetalCA.m"

@interface TestCompletion : NSObject {
    MTLCommandBufferHandler _handler;
    id _turned;
@public
    hakios_metal_device *gpu;
    hakios_metal_cb *commands;
}
- (void)finish;
- (id)turned;
@end

@implementation TestCompletion
- (hakios_metal_device *)hakiosDevice { return gpu; }
- (hakios_metal_cb *)hakiosCommandBuffer { return commands; }
- (MTLCommandBufferStatus)status { return MTLCommandBufferStatusCompleted; }
- (id)device { return self; }
- (void)executeSynchronizationNotifications:(id)encoder { (void)encoder; }
- (BOOL)isStatEnabled { return NO; }
- (void)setCurrentCommandEncoder:(id)encoder { (void)encoder; }
- (MTLCommandBufferErrorOption)errorOptions { return MTLCommandBufferErrorOptionNone; }
- (MTLCommandBufferErrorOption)getSupportedCommandBufferErrorOptions { return MTLCommandBufferErrorOptionNone; }
- (void)hakiosTurnAtCommit:(id)texture { _turned = texture; }
- (id)turned { return _turned; }
- (void)addCompletedHandler:(MTLCommandBufferHandler)handler
{
    assert(_handler == nil);
    _handler = Block_copy(handler);
}
- (void)hakiosCopyAfterGPU:(dispatch_block_t)copy
{
    [self addCompletedHandler:^(id<MTLCommandBuffer> done) { (void)done; copy(); }];
}
- (void)finish
{
    if (_handler != nil) {
        _handler((id<MTLCommandBuffer>)self);
        Block_release(_handler);
        _handler = nil;
    }
}
@end

static HakiosMetalTexture *makeCopy(hakios_metal_device *gpu, IOSurfaceRef surface)
{
    const MTLTextureUsage usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget |
                                  MTLTextureUsageShaderWrite;
    hakios_metal_texture *copy = hakios_metal_texture_new(gpu, MTLTextureType2D, MTLPixelFormatBGRA8Unorm, 40, 2, usage);
    assert(copy != NULL);
    HakiosMetalTexture *t = [[HakiosMetalTexture alloc] initWithHakiosDevice:nil texture:copy descriptor:nil usage:usage];
    [t hakiosShadow:surface];
    return t;
}

// Exercise the encoder's source binding and a CP_BLIT on the fake A640. Read the
// unshadowed destination directly, so getBytes cannot hide a missed source refresh.
static BOOL blitRead(hakios_metal_device *gpu, HakiosMetalTexture *view, uint32_t first, uint32_t second)
{
    hakios_metal_queue *queue = hakios_metal_queue_new(gpu);
    assert(queue != NULL);
    hakios_metal_cb *cb = hakios_metal_cb_new(queue);
    assert(cb != NULL);
    HakiosMetalTexture *linear = [view newTextureViewWithPixelFormat:MTLPixelFormatBGRA8Unorm];
    hakios_metal_texture *source = hm_blit_texture(cb, linear, "source");
    hakios_metal_texture *dest = hakios_metal_texture_new(gpu, MTLTextureType2D, MTLPixelFormatBGRA8Unorm, 2, 1,
                                                          MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
    assert(source != NULL && dest != NULL);
    assert(hakios_metal_cb_blit(cb, source, 0, 0, 0, 2, 1, dest, 0, 0, 0, 2, 1, 0) == 0);
    hakios_metal_cb_commit(cb, NULL, NULL);
    hakios_metal_cb_wait(cb);
    assert(hakios_metal_cb_status(cb) == HAKIOS_METAL_COMPLETED);
    uint32_t pixels[2] = {};
    assert(hakios_metal_texture_read(dest, 0, 0, 2, 1, pixels, sizeof(pixels)) == 0);
    printf("blit through view: %#x %#x, expected %#x %#x\n", pixels[0], pixels[1], first, second);
    hakios_metal_cb_free(cb);
    hakios_metal_texture_free(dest);
    [linear release];
    hakios_metal_queue_free(queue);
    return pixels[0] == first && pixels[1] == second;
}

// Exercise the actual Metal selectors. The underlying surface has 160-byte rows,
// the GPU shadow has a different pitch, and the CPU source has padding of its own.
static BOOL partialWrite(hakios_metal_device *gpu, IOSurfaceRef surface, HakiosMetalTexture *view, unsigned path)
{
    uint32_t expected[80], actual[80];
    const uint32_t pixels[] = {0xff010203, 0xff040506, 0xdeadbeef, 0xff070809, 0xff0a0b0c};
    const MTLRegion region = MTLRegionMake2D(7, 0, 2, 2);
    assert(IOSurfaceLock(surface, 0, NULL) == 0);
    memset(expected, 0xff, sizeof(expected));
    expected[0] = 0xfffeed00 + path;
    memcpy(IOSurfaceGetBaseAddress(surface), expected, sizeof(expected));
    assert(IOSurfaceUnlock(surface, 0, NULL) == 0);
    BOOL deferred = YES;
    if (path == 0) {
        [view replaceRegion:region mipmapLevel:0 withBytes:pixels bytesPerRow:12];
    } else {
        TestCompletion *cb = [TestCompletion new];
        cb->gpu = gpu;
        hakios_metal_queue *queue = hakios_metal_queue_new(gpu);
        assert(queue != NULL);
        cb->commands = hakios_metal_cb_new(queue);
        assert(cb->commands != NULL);
        id<MTLBlitCommandEncoder> blit = (id)[[HakiosMetalBlitCommandEncoder alloc]
            initWithHakiosCommandBuffer:(HakiosMetalCommandBuffer *)cb];
        assert(blit != nil);
        if (path == 1) {
            hakios_metal_texture *source = hakios_metal_texture_new(gpu, MTLTextureType2D, MTLPixelFormatBGRA8Unorm, 2, 2,
                                                                    MTLTextureUsageShaderRead);
            assert(source != NULL);
            assert(hakios_metal_texture_replace(source, 0, 0, 2, 2, pixels, 12) == 0);
            HakiosMetalTexture *t = [[HakiosMetalTexture alloc] initWithHakiosDevice:nil texture:source
                                                         descriptor:nil usage:MTLTextureUsageShaderRead];
            [blit copyFromTexture:(id)t sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:region.size
                        toTexture:(id)view destinationSlice:0 destinationLevel:0 destinationOrigin:region.origin];
            [t release];
        } else {
            HakiosMetalBuffer *b = [[HakiosMetalBuffer alloc] initWithHakiosDevice:(id)cb length:128];
            assert(b != nil);
            memcpy([b contents], pixels, 8);
            memcpy((uint8_t *)[b contents] + 64, pixels + 3, 8);
            [blit copyFromBuffer:(id)b sourceOffset:0 sourceBytesPerRow:64 sourceBytesPerImage:128 sourceSize:region.size
                       toTexture:(id)view destinationSlice:0 destinationLevel:0 destinationOrigin:region.origin];
            [b release];
        }
        [blit endEncoding];
        [blit release];
        hakios_metal_cb_commit(cb->commands, NULL, NULL);
        hakios_metal_cb_wait(cb->commands);
        assert(hakios_metal_cb_status(cb->commands) == HAKIOS_METAL_COMPLETED);
        assert(IOSurfaceLock(surface, 0, NULL) == 0);
        deferred = memcmp(IOSurfaceGetBaseAddress(surface), expected, sizeof(expected)) == 0;
        // A different producer edits a neighbour and the alpha in the copied region.
        // The copy owns the whole destination pixel, even its unchanged alpha.
        expected[46] = 0xffc0ffee;
        expected[47] = 0x00ffffff;
        memcpy(IOSurfaceGetBaseAddress(surface), expected, sizeof(expected));
        assert(IOSurfaceUnlock(surface, 0, NULL) == 0);
        [cb finish];
        hakios_metal_cb_free(cb->commands);
        hakios_metal_queue_free(queue);
        [cb release];
    }
    memcpy(expected + 7, pixels, 8);
    memcpy(expected + 47, pixels + 3, 8);
    assert(IOSurfaceLock(surface, kIOSurfaceLockReadOnly, NULL) == 0);
    BOOL visible = memcmp(IOSurfaceGetBaseAddress(surface), expected, sizeof(expected)) == 0;
    assert(IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, NULL) == 0);
    [view getBytes:actual bytesPerRow:160 fromRegion:MTLRegionMake2D(0, 0, 40, 2) mipmapLevel:0];
    BOOL coherent = memcmp(actual, expected, sizeof(expected)) == 0;
    printf("%s into nested view: completion order %d, IOSurface %d, readback %d\n",
           path == 0 ? "replaceRegion" : path == 1 ? "texture blit" : "buffer blit", deferred, visible, coherent);
    return deferred && visible && coherent;
}

static BOOL allSlices(hakios_metal_device *gpu, MTLTextureType type, unsigned layers)
{
    hakios_metal_texture *texture = hakios_metal_texture_new_layers(gpu, type, MTLPixelFormatRGBA8Unorm, 16, 16,
                                                                   layers, MTLTextureUsageShaderRead);
    assert(texture != NULL);
    HakiosMetalTexture *t = [[HakiosMetalTexture alloc] initWithHakiosDevice:nil texture:texture descriptor:nil
                                                                    usage:MTLTextureUsageShaderRead];
    HakiosMetalTexture *v = [t newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm_sRGB];
    unsigned actual = v != nil ? hakios_metal_texture_depth([v hakiosTexture]) : 0;
    printf("format-only view of type %lu: %u slices, expected %u\n", (unsigned long)type, actual, layers);
    [v release];
    [t release];
    return actual == layers;
}

static BOOL rotatedView(hakios_metal_device *gpu)
{
    const MTLTextureUsage usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    hakios_metal_texture *drawn = hakios_metal_texture_new(gpu, MTLTextureType2D, MTLPixelFormatBGRA8Unorm, 40, 2, usage);
    hakios_metal_texture *upright = hakios_metal_texture_new(gpu, MTLTextureType2D, MTLPixelFormatBGRA8Unorm, 2, 40, usage);
    assert(drawn != NULL && upright != NULL);
    HakiosMetalTexture *t = [[HakiosMetalTexture alloc] initWithHakiosDevice:nil texture:drawn descriptor:nil usage:usage];
    [t hakiosSetTurned:upright rotation:1];
    HakiosMetalTexture *v = [t newTextureViewWithPixelFormat:MTLPixelFormatBGRA8Unorm_sRGB];
    assert(v != nil);
    TestCompletion *cb = [TestCompletion new];
    hm_shadow_target(v, (id<MTLCommandBuffer>)cb);
    BOOL scheduled = [cb turned] == t;
    printf("rotation scheduled on framebuffer owner: %s\n", scheduled ? "yes" : "no");
    [cb release];
    [v release];
    [t release];
    return scheduled;
}

static BOOL distinctControlKeys(void)
{
    // The control-byte cache and the compiler must distinguish the same function constants.
    NSData *air = [NSData dataWithBytes:"AIR" length:3];
    hakios_metal_constant constant = { .index = 7 };
    uint64_t words[4] = { 42, 0, 0, 0 };
    hm_constant_bits(&constant, words, sizeof(words));
    uint64_t original = hm_fold_key(air, &constant, 1, 0, 16);
    unsigned distinct = 0;
    for (unsigned i = 0; i < 4; i++) {
        words[i] ^= 1;
        hm_constant_bits(&constant, words, sizeof(words));
        distinct += original != hm_fold_key(air, &constant, 1, 0, 16);
        words[i] ^= 1;
    }
    printf("constant words distinguished by control-byte cache: %u/4\n", distinct);
    return distinct == 4;
}

static BOOL boundedPassShapes(void)
{
    unsigned recorded = 0;
    for (unsigned i = 0; i < 32; i++) {
        char line[32];
        snprintf(line, sizeof(line), "shape %u", i);
        if (hm_record_pass_shape(line)) recorded++;
        if (recorded != (i < 16 ? i + 1 : 16) || hm_record_pass_shape(line)) return NO;
    }
    printf("distinct render pass shapes logged: %u/32\n", recorded);
    return recorded == 16;
}

static void checkClientSelection(void)
{
    const char *args = "metal=1 metal_procs=backboardd metal_fps=1 fb_te=1";
    const char *app = "/private/var/containers/Bundle/Application/UUID/Game.app/Game";
    const char *extension = "/private/var/containers/Bundle/Application/UUID/Game.app/PlugIns/Game.appex/Widget";
    assert(hm_client_allowed("backboardd", "metal_not=backboardd", NULL));
    assert(hm_client_allowed("iconservicesagent", args, NULL));
    assert(hm_client_allowed("WidgetRenderer_Default", args, NULL));
    assert(!hm_client_allowed("SpringBoard", args, NULL));
    assert(!hm_client_allowed("Game", args, app));
    assert(hm_client_allowed("Game", "metal_apps=1", app));
    assert(!hm_client_allowed("Widget", "arcturus_apps=1", extension));
    assert(hm_client_allowed("Game", "arcturus_procs=Other,Game\tmetal_not=Game2", NULL));
    assert(!hm_client_allowed("Game", "metal_all=1 arcturus_not=Other,Game", app));
    assert(!hm_client_allowed("Game", "metal_apps=1 metal_procs=Game metal_not=Game", app));
    assert(!hm_client_allowed("iconservicesagent", "metal_icon_cpu=1 metal_all=1", NULL));
    assert(!hm_client_allowed("Game", "metal_all=10 xmetal_procs=Game metal_procs=Game2", app));
    assert(!hm_client_allowed("Game", "metal_procs=,Other,, seq=1,Game  ", NULL));
    assert(!hm_client_allowed(NULL, "metal_all=1", NULL));
    puts("Metal client selection and 24B156 defaults passed");
}

int main(void)
{
    @autoreleasepool {
        checkClientSelection();
        if (!boundedPassShapes()) return 1;
        hakios_metal_device *gpu = hakios_metal_open_fake();
        assert(gpu != NULL);
        IOSurfaceRef surface = IOSurfaceCreate((CFDictionaryRef)@{
            (id)kIOSurfaceWidth: @40, (id)kIOSurfaceHeight: @2, (id)kIOSurfaceBytesPerElement: @4,
            (id)kIOSurfaceBytesPerRow: @160, (id)kIOSurfacePixelFormat: @((uint32_t)'BGRA')
        });
        assert(surface != NULL && IOSurfaceGetBytesPerRow(surface) == 160);
        assert(IOSurfaceLock(surface, 0, NULL) == 0);
        memset(IOSurfaceGetBaseAddress(surface), 0xff, 320);
        assert(IOSurfaceUnlock(surface, 0, NULL) == 0);

        HakiosMetalTexture *parent = makeCopy(gpu, surface);
        HakiosMetalTexture *srgb = [parent newTextureViewWithPixelFormat:MTLPixelFormatBGRA8Unorm_sRGB];
        HakiosMetalTexture *view = [srgb newTextureViewWithPixelFormat:MTLPixelFormatBGRA8Unorm_sRGB];
        assert(view != nil);
        TestCompletion *cb = [TestCompletion new];
        hm_shadow_target(view, (id<MTLCommandBuffer>)cb);
        const uint32_t color = 0xff123456;
        assert(hakios_metal_texture_replace([view hakiosTexture], 39, 1, 1, 1, &color, 4) == 0);
        [cb finish];
        assert(IOSurfaceLock(surface, kIOSurfaceLockReadOnly, NULL) == 0);
        uint32_t last = ((uint32_t *)IOSurfaceGetBaseAddress(surface))[79];
        assert(IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, NULL) == 0);
        printf("view writeback: %#x, expected %#x\n", last, color);
        // Two passes captured the same surface before either one completed. Each writes one
        // pixel. Read the second copy on the CPU and the first through a blit. Each must
        // independently see the other's edit without a prior shader binding.
        HakiosMetalTexture *other = makeCopy(gpu, surface);
        TestCompletion *next = [TestCompletion new];
        hm_shadow_target(parent, (id<MTLCommandBuffer>)cb);
        hm_shadow_target(other, (id<MTLCommandBuffer>)next);
        const uint32_t first = 0xff001122, second = 0xff334455;
        assert(hakios_metal_texture_replace([parent hakiosTexture], 0, 0, 1, 1, &first, 4) == 0);
        assert(hakios_metal_texture_replace([other hakiosTexture], 1, 0, 1, 1, &second, 4) == 0);
        [cb finish];
        [next finish];
        uint32_t merged[2] = {};
        [other getBytes:merged bytesPerRow:sizeof(merged) fromRegion:MTLRegionMake2D(0, 0, 2, 1) mipmapLevel:0];
        printf("getBytes after merge: %#x %#x, expected %#x %#x\n", merged[0], merged[1], first, second);
        BOOL copied = blitRead(gpu, view, first, second);
        HakiosMetalTexture *linear = [view newTextureViewWithPixelFormat:MTLPixelFormatBGRA8Unorm];
        assert(linear != nil);
        BOOL cpu = partialWrite(gpu, surface, linear, 0);
        BOOL textureBlit = partialWrite(gpu, surface, linear, 1);
        BOOL bufferBlit = partialWrite(gpu, surface, linear, 2);
        [linear release];
        [other release];
        [next release];
        [cb release];
        [view release];
        [srgb release];
        [parent release];
        CFRelease(surface);
        BOOL array = allSlices(gpu, MTLTextureType2DArray, 3);
        BOOL cube = allSlices(gpu, MTLTextureTypeCube, 6);
        BOOL cubes = allSlices(gpu, MTLTextureTypeCubeArray, 12);
        BOOL keys = distinctControlKeys();
        BOOL rotation = rotatedView(gpu);
        hakios_metal_close(gpu);
        return copied && cpu && textureBlit && bufferBlit && rotation && keys && array && cube && cubes &&
               last == color && merged[0] == first && merged[1] == second ? 0 : 1;
    }
}
