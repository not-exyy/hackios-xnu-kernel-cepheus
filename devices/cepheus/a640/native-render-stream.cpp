// SPDX-License-Identifier: MIT
// Host producer for this fixed FD640 sysmem pass. The Metal encoder supplies
// stage linkage, constants, MRT, viewport, draw and ordered flush/wait packets.
#include "hakios-metal/fake_gpu.hpp"
#include "hakios-metal/render.hpp"
#include "hakios-metal/texture.hpp"
#include "../a640-ir3/tri_flat_vs.hpp"
#include "../a640-ir3/tri_flat_fs.hpp"
#include <array>
#include <cstdio>
#include <cstdlib>

using namespace hakios::metal;
using namespace hakios::metal::a6xx;

constexpr uint32_t base = 0x12000000, vs = base, fs = base + 512;
constexpr uint32_t tableAddress = base + 0x1000, frame = base + 0x4000;
static_assert(render::kTableBytes == 8192);

static void require(bool ok, const char *why) {
    if (!ok) { std::fprintf(stderr, "FD640 render: %s\n", why); std::exit(1); }
}

static void array(const char *name, const uint32_t *words, size_t count) {
    std::printf("static const uint32_t %s[] = {\n", name);
    for (size_t i = 0; i < count; ++i) {
        if (!(i % 8)) std::putchar('\t');
        std::printf("0x%08xu,", words[i]);
        std::putchar(i + 1 == count || i % 8 == 7 ? '\n' : ' ');
    }
    std::puts("};");
}

// fd6_emit.cc fd6_emit_static_regs and Mesa 25.0.7 freedreno_devices.py
// GPUId(640). These five magic register values differ from the A635 profile.
struct Magic { uint32_t reg, gen4, fd640; };
constexpr Magic magic[] = {
    {REG_A6XX_SP_DBG_ECO_CNTL, 6, 0}, {REG_A6XX_TPL1_DBG_ECO_CNTL, 0x05008000, 0x8000},
    {REG_A6XX_SP_CHICKEN_BITS, 0x1400, 0x420}, {REG_A6XX_UCHE_CLIENT_PF, 0x84, 4},
    {REG_A6XX_RB_UNKNOWN_8E01, 0, 1},
};

static pm4::Stream fd640Stream(const pm4::Stream& input, uint64_t hostMrt) {
    const auto& words = input.words();
    pm4::Stream out;
    unsigned magicMask = 0, skipped = 0, tracked = 0, relocated = 0, draws = 0, events = 0;
    unsigned multiviewWrites = 0, sysmemBinControls = 0;
    for (size_t i = 0; i < words.size();) {
        const pm4::Header h = pm4::decode(words[i++]);
        require(h.kind != pm4::Header::kBad && h.count <= words.size() - i, "invalid PM4 header");
        std::vector<uint32_t> p(words.begin() + i, words.begin() + i + h.count);
        i += h.count;
        if (h.kind == pm4::Header::kCommand) {
            if (h.opcode == CP_DRAW_INDX_OFFSET) {
                require(h.count == 3 && p[1] == 1 && p[2] == 6, "expected six vertices, one instance");
                ++draws;
            }
            if (h.opcode == CP_EVENT_WRITE && h.count == 4) {
                require(events < 2 && p[0] == (events ? CACHE_FLUSH_TS : PC_CCU_FLUSH_COLOR_TS) &&
                        p[1] == tableAddress + events * 4 && p[2] == 0 && p[3] == events + 1,
                        "unexpected timestamp event or address");
                ++events;
            }
            require(h.opcode != CP_BLIT && h.opcode != pm4::kIndirectBuffer, "unexpected secondary command");
            out.packet(h.opcode,p.data(),h.count);
            continue;
        }
        // fd6_rasterizer.cc: these four registers are limited to
        // has_legacy_pipeline_shading_rate, which FD640 lacks.
        if (h.reg >= REG_A6XX_RB_UNKNOWN_8A00 && h.reg <= REG_A6XX_RB_UNKNOWN_8A30 &&
            !(h.reg & 15)) {
            require(h.count == 1 && p[0] == 0, "unexpected shading-rate write");
            skipped |= 1u << ((h.reg - REG_A6XX_RB_UNKNOWN_8A00) / 16);
            continue;
        }
        // fd6_gmem.cc update_render_cntl on A6xx with has_cp_reg_write.
        if (h.reg == REG_A6XX_RB_RENDER_CNTL) {
            require(h.count == 1 && p[0] == 0x10, "unexpected render control");
            const uint32_t args[] = {2, h.reg, p[0]}; // TRACK_RENDER_CNTL
            out.packet(0x6d, args, 3);
            ++tracked;
            continue;
        }
        if (h.reg == REG_A6XX_PC_MULTIVIEW_CNTL) {
            require(h.count == 1 && p[0] == 0, "unexpected multiview state");
            // fd6_emit_static_regs writes zero directly. The per-draw VS
            // path in tu6_emit_vs uses tracker UNK_EVENT_WRITE on FD640.
            if (++multiviewWrites == 2) {
                const uint32_t args[] = {4, h.reg, 0};
                out.packet(0x6d, args, 3);
                continue;
            }
        }
        for (unsigned n = 0; n < h.count; ++n) {
            const uint32_t reg = h.reg + n;
            if (reg == REG_A6XX_GRAS_BIN_CONTROL || reg == REG_A6XX_RB_BIN_CONTROL) {
                // tu6_sysmem_render_begin: !has_lrz_feedback on A640.
                require(p[n] == 0x00c00000, "expected direct sysmem bin control");
                p[n] |= A6XX_GRAS_BIN_CONTROL_FORCE_LRZ_WRITE_DIS;
                ++sysmemBinControls;
            }
            for (unsigned j = 0; j < sizeof(magic)/sizeof(*magic); ++j) {
                if (reg == magic[j].reg) {
                    require(p[n] == magic[j].gen4 && !(magicMask & (1u << j)), "changed static register");
                    p[n] = magic[j].fd640;
                    magicMask |= 1u << j;
                }
            }
            if (reg == REG_A6XX_RB_MRT_BASE) {
                require(n + 1 < h.count && (uint64_t(p[n+1]) << 32 | p[n]) == hostMrt, "MRT relocation");
                p[n] = frame;
                p[n+1] = 0;
                ++relocated;
            }
        }
        out.registers(h.reg,p.data(),h.count);
    }
    require(magicMask == 31 && skipped == 15 && tracked == 1 && relocated == 1 && draws == 1 && events == 2 &&
            multiviewWrites == 2 && sysmemBinControls == 2,
            "draw does not match the FD640 specialization");
    return out;
}

int main() {
    Gpu gpu(std::make_unique<FakeGpu>());
    TextureDesc desc;
    desc.format = PixelFormat::kRGBA8Unorm;
    desc.width = desc.height = 64;
    desc.usage = kTextureUsageRenderTarget | kTextureUsageRead;
    std::string why;
    auto target = Texture::make(gpu, desc, &why);
    require(target && target->bytesPerRow() == 256 && !target->compressed(), "expected 64x64 linear RT");
    RenderPass pass;
    pass.color0 = target.get();
    Draw draw;
    draw.vertexCount = 6;
    draw.viewport = Viewport{0,0,64,64,0,1};
    Program program{kernels::a640_tri_flat_vs, kernels::a640_tri_flat_fs, Linkage{}, "cepheus_tri_flat"};
    render::Options options;
    options.gmem = false;
    std::array<uint32_t, render::kTableBytes / 4> table{};
    pm4::Stream stream;
    const bool encoded = render::encode(stream, program, pass, draw, {}, {}, vs, fs, tableAddress,
                                        reinterpret_cast<uint8_t*>(table.data()), &why, options);
    require(encoded, why.c_str());
    const auto packets = fd640Stream(stream,target->gpuAddress());
    std::puts("/* SPDX-License-Identifier: MIT\n * Generated by native-render-stream.cpp for chip 0x06040001. */");
    std::printf("enum { V640_RENDER_IOVA = %#x, V640_RENDER_FS_OFFSET = %u, V640_RENDER_FB_IOVA = %#x, V640_RENDER_TABLE_IOVA = %#x };\n",
                base,fs-vs,frame,tableAddress);
    array("v640_render_pm4", packets.words().data(),packets.size());
    array("v640_render_vs", program.vs.k.words,program.vs.k.numWords);
    array("v640_render_fs", program.fs.k.words,program.fs.k.numWords);
    size_t used = table.size();
    while (used && table[used-1] == 0) --used;
    require(used > 0 && table[0] == 0 && table[1] == 0, "must start with fresh fences");
    array("v640_render_table_prefix",table.data(),used);
}
