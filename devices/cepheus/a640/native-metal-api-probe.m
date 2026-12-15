// SPDX-License-Identifier: MIT
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

// One command buffer owns a 4 KiB fill. The guards share its allocation.
static int probe(void)
{
    puts("CEPHEUS_MTL begin");
    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    if (!device) {
        puts("CEPHEUS_MTL no system device");
        return 1;
    }
    NSString *className = NSStringFromClass([device class]);
    printf("CEPHEUS_MTL device=%s class=%s\n", device.name.UTF8String, className.UTF8String);
    if (![className isEqualToString:@"HakiosMetalDevice"] ||
        [device.name rangeOfString:@"0x6040001"].location == NSNotFound)
        return 2;

    enum { guard = 128, filled = 4096, size = filled + 2 * guard };
    id<MTLBuffer> buffer = [device newBufferWithLength:size options:MTLResourceStorageModeShared];
    id<MTLCommandQueue> queue = [device newCommandQueue];
    id<MTLCommandBuffer> command = [queue commandBuffer];
    id<MTLBlitCommandEncoder> blit = [command blitCommandEncoder];
    uint8_t *bytes = buffer.contents;
    if (!bytes || buffer.length < size || !blit) {
        puts("CEPHEUS_MTL buffer or encoder unavailable");
        return 3;
    }
    memset(bytes, 0x3c, size);
    [blit fillBuffer:buffer range:NSMakeRange(guard, filled) value:0xa5];
    [blit endEncoding];
    puts("CEPHEUS_MTL encoded fill=4096");
    [command commit];
    [command waitUntilCompleted];
    unsigned wrong = 0, badGuards = 0;
    for (size_t i = 0; i < size; ++i) {
        if (i >= guard && i < guard + filled) wrong += bytes[i] != 0xa5;
        else badGuards += bytes[i] != 0x3c;
    }
    BOOL passed = command.status == MTLCommandBufferStatusCompleted && !command.error && !wrong && !badGuards;
    printf("CEPHEUS_MTL verified=%d status=%lu wrong=%u guards=%u error=%s\n",
           (int)passed, (unsigned long)command.status, wrong, badGuards,
           command.error ? command.error.localizedDescription.UTF8String : "none");
    return passed ? 0 : 4;
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    @autoreleasepool {
        int result = 5;
        @try {
            result = probe();
        } @catch (NSException *exception) {
            printf("CEPHEUS_MTL exception=%s reason=%s\n",
                   exception.name.UTF8String, exception.reason.UTF8String);
        }
        printf("CEPHEUS_MTL exit=%d; awaiting resident cold reset\n", result);
        for (;;) usleep(100000);
    }
}
