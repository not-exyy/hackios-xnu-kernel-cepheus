// SPDX-License-Identifier: MIT
// Real HakiosGPU allocation, mapping, submission and readback on cepheus.
#include "hakios-metal/command.hpp"
#include "hakios-metal/texture.hpp"
#include "../a640-ir3/fill_id.hpp"
#include "../a640-ir3/tri_flat_vs.hpp"
#include "../a640-ir3/tri_flat_fs.hpp"
#include <cstdio>
#include <cstring>
#include <CommonCrypto/CommonDigest.h>
#include <fcntl.h>
#include <unistd.h>

using namespace hakios::metal;

int main()
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::string why;
    auto transport = openKernelGpu(&why);
    if (!transport) {
        std::printf("CEPHEUS_METAL open failed %s\n", why.c_str());
        return 1;
    }
    Gpu gpu(std::move(transport));
    const uint64_t generation = gpu.faults();
    if (gpu.chipId() != 0x06040001) {
        std::printf("CEPHEUS_METAL unexpected chip=%#x\n", gpu.chipId());
        return 1;
    }
    auto queue = CommandQueue::make(gpu, &why);
    if (!queue) {
        std::printf("CEPHEUS_METAL queue failed %s\n", why.c_str());
        return 1;
    }
    for (unsigned round = 0; round < 2; ++round) {
        auto buffer = newBuffer(gpu, 4096, &why);
        if (!buffer || !buffer->contents()) {
            std::printf("CEPHEUS_METAL allocation failed %s\n", why.c_str());
            return 1;
        }
        auto *words = static_cast<uint32_t *>(buffer->contents());
        const uint32_t constant = 0xba5e4064u + round;
        for (unsigned i = 0; i < 1024; ++i)
            words[i] = 0x5a3c960fu ^ (i * 0x01010101u);
        words[0] = constant;
        for (unsigned i = 0; i < 64; ++i)
            words[64 + i] = ~(i * 0x9e3779b1u + constant);
        auto command = queue->commandBuffer();
        const uint32_t groups[] = {1, 1, 1}, local[] = {64, 1, 1};
        std::vector<Binding> bindings = {{buffer.get(), 256}, {buffer.get(), 0}};
        const bool encoded = command->dispatch(kernels::a640_fill_id, groups, local, bindings);
        command->commit();
        command->waitUntilCompleted();
        unsigned wrong = 0, guard = 0;
        for (unsigned i = 0; i < 1024; ++i) {
            const bool output = i >= 64 && i < 128;
            const uint32_t expected = i == 0 ? constant : output ?
                (i - 64) * 0x9e3779b1u + constant : 0x5a3c960fu ^ (i * 0x01010101u);
            if (words[i] != expected) {
                if (output) ++wrong;
                else ++guard;
            }
        }
        const bool passed = encoded && command->status() == CommandBuffer::kCompleted &&
            command->fenceNumber() && !wrong && !guard && gpu.faults() == generation;
        std::printf("CEPHEUS_METAL compute round=%u verified=%u fence=%u wrong=%u guards=%u iova=%#llx error=%s\n",
            round, unsigned(passed), command->fenceNumber(), wrong, guard,
            static_cast<unsigned long long>(buffer->gpuAddress()), command->error().c_str());
        if (!passed) return 1;
    }
    TextureDesc description;
    description.format = PixelFormat::kRGBA8Unorm;
    description.width = description.height = 64;
    description.usage = kTextureUsageRead | kTextureUsageRenderTarget;
    auto target = Texture::make(gpu, description, &why);
    if (!target || !target->contents() || target->bytesPerRow() != 256 || target->compressed()) {
        std::printf("CEPHEUS_METAL target failed %s\n", why.c_str());
        return 1;
    }
    std::memset(target->contents(), 0xa5, 64 * 256);
    RenderPass pass;
    pass.color0 = target.get();
    Draw draw;
    draw.vertexCount = 6;
    draw.viewport = Viewport{0, 0, 64, 64, 0, 1};
    Program program{kernels::a640_tri_flat_vs, kernels::a640_tri_flat_fs, Linkage{}, "cepheus_tri_flat"};
    render::Options options;
    options.gmem = false;
    auto command = queue->commandBuffer();
    const bool encoded = command->draw(program, pass, draw, {}, {}, options);
    command->commit();
    command->waitUntilCompleted();
    const auto *pixels = static_cast<const uint32_t *>(target->contents());
    unsigned wrong = 0;
    for (unsigned i = 0; i < 4096; ++i)
        wrong += pixels[i] != 0xff804020u;
    const bool passed = encoded && command->status() == CommandBuffer::kCompleted &&
        command->fenceNumber() && !wrong && gpu.faults() == generation;
    std::printf("CEPHEUS_METAL render verified=%u fence=%u pixels=4096 wrong=%u faults=%llu error=%s\n",
        unsigned(passed), command->fenceNumber(), wrong,
        static_cast<unsigned long long>(gpu.faults()), command->error().c_str());
    if (!passed) return 1;
    int storage = open("/dev/rufs_darwin", O_RDONLY);
    if (storage < 0) storage = open("/dev/ufs_darwin", O_RDONLY);
    uint8_t superblock[4096], digest[CC_SHA256_DIGEST_LENGTH];
    const bool read_ok = storage >= 0 && pread(storage, superblock, sizeof(superblock), 0) == sizeof(superblock) &&
        std::memcmp(superblock + 32, "NXSB", 4) == 0;
    if (storage >= 0) close(storage);
    if (!read_ok) {
        std::printf("CEPHEUS_METAL final UFS read failed\n");
        return 1;
    }
    CC_SHA256(superblock, sizeof(superblock), digest);
    std::printf("CEPHEUS_METAL ufs sha256=");
    for (uint8_t byte : digest) std::printf("%02x", byte);
    std::printf("\n");
    std::printf("CEPHEUS_METAL userland verified=1 chip=0x06040001\n");
    return 0;
}
