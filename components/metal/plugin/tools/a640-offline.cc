// SPDX-License-Identifier: MIT
// Check the compiled fixtures and Mesa texture layouts without opening a GPU.
#include <cstdio>

#include "common/freedreno_dev_info.h"
#include "fdl/freedreno_layout.h"
#include "hakios-metal/a6xx.hpp"
#include "fill_id.hpp"
#include "tri_flat_fs.hpp"
#include "tri_flat_vs.hpp"

using namespace hakios::metal;
using namespace hakios::metal::kernels;

static_assert(a640_fill_id.numWords > 0 && a640_fill_id.numSsbos == 1);
static_assert(a640_tri_flat_vs.kind == kStageVertex && a640_tri_flat_vs.k.numWords > 0 && a640_tri_flat_vs.writesPos);
static_assert(a640_tri_flat_fs.kind == kStageFragment && a640_tri_flat_fs.k.numWords > 0 && a640_tri_flat_fs.numColorOutputs == 1);

int main() {
    fd_dev_id id{};
    id.chip_id = 0x06040001;
    const auto* info = fd_dev_info_raw(&id);
    if (!info || info->a6xx.instr_cache_size != 64 || info->a6xx.has_lpac) {
        std::fprintf(stderr, "Missing FD640 Gen2 profile\n");
        return 1;
    }
    std::printf("%s chip 0x%08x, compute/VS/FS words %u/%u/%u\n", fd_dev_name(&id),
                unsigned(id.chip_id), a640_fill_id.numWords, a640_tri_flat_vs.k.numWords, a640_tri_flat_fs.k.numWords);

    constexpr unsigned width = 65, height = 9, levels = 4;
    for (auto format : {PIPE_FORMAT_R8G8B8A8_UNORM, PIPE_FORMAT_B8G8R8A8_UNORM}) {
        for (bool ubwc : {false, true}) {
            fdl_layout layout{};
            layout.tile_mode = ubwc ? a6xx::TILE6_3 : a6xx::TILE6_LINEAR;
            layout.ubwc = ubwc;
            if (!fdl6_layout(&layout, info, format, 1, width, height, 1, levels, 1, false, false, ubwc, nullptr))
                return 1;
            // Gen2 keeps even the smallest compressed mip tiled. Linear layouts have no flag buffer.
            if (layout.ubwc != ubwc || fdl_tile_mode(&layout, levels - 1) != layout.tile_mode ||
                (fdl_ubwc_pitch(&layout, 0) != 0) != ubwc || fdl_pitch(&layout, 0) < width * 4)
                return 1;
            std::printf("%s %s size=%llu pitch=%u mip3-offset=%u mip3-mode=%u metadata-pitch=%u\n",
                        format == PIPE_FORMAT_R8G8B8A8_UNORM ? "RGBA8" : "BGRA8", ubwc ? "UBWC" : "linear",
                        static_cast<unsigned long long>(layout.size), fdl_pitch(&layout, 0),
                        fdl_surface_offset(&layout, levels - 1, 0), fdl_tile_mode(&layout, levels - 1), fdl_ubwc_pitch(&layout, 0));
        }
    }
}
