#!/usr/bin/env python3
"""Encode the FD640 fill_id dispatch with the repository's Metal command encoder."""
import argparse
import hashlib
from pathlib import Path
import struct
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
PLUGIN = HERE.parents[2] / 'components/metal/plugin'

# Only the allocation/IOVA transport is synthetic. Buffer, Kernel, descriptors,
# grid, constants, tail events and the PM4 encoder are the production C++ code.
ENCODER = r'''
#include <array>
#include <cassert>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include "hakios-metal/command.hpp"
#include "hakios-metal/a6xx.hpp"
#include "fill_id.hpp"
using namespace hakios::metal;
constexpr uint32_t shader = 0x11000000, table = shader + 4096, io = table + 8192;
class Storage final : public Transport {
public:
    int call(uint32_t req, void *p, size_t) override {
        if (req == kGemNew) {
            auto &bo = *static_cast<MsmGemNew *>(p);
            assert(bo.size == 16384 && allocated == 0);
            bo.handle = ++allocated;
            return 0;
        }
        if (req == kGemInfo) {
            auto &info = *static_cast<MsmGemInfo *>(p);
            assert(info.handle == 1 && info.info == kInfoGetIova);
            info.value = io;
            return 0;
        }
        return req == kGemClose ? 0 : EINVAL;
    }
    void *map(uint32_t h, uint64_t n) override { assert(h == 1 && n == data.size()); return data.data(); }
    void unmap(uint32_t, void *) override {}
    int64_t nowNs() override { return 0; }
private:
    std::array<uint8_t, 16384> data{};
    unsigned allocated = 0;
};
int main() {
    Gpu gpu(std::make_unique<Storage>());
    int error = 0;
    auto bo = gpu.newBo(512, 0, &error);
    assert(bo && !error);
    Buffer ioBuf(std::move(bo), 512);
    // The UBO uses the first 64 bytes; SSBO uses exactly the last 256 bytes.
    Bindings bind;
    bind.buffers = {{&ioBuf, 256}, {&ioBuf, 0}};
    const auto &k = kernels::a640_fill_id;
    static_assert(kernels::a640_fill_id.numWords == 64 && kernels::a640_fill_id.instrlen == 1);
    assert(k.numIbos == 1 && k.numSsbos == 1 && k.numUboRanges == 1 &&
        k.uboRanges[0].block == 1 && k.uboRanges[0].startDword == 0 &&
        k.uboRanges[0].sizeDwords == 16 && k.constlen == 12 && k.instrlen == 1);
    const uint32_t groups[] = {1, 1, 1}, local[] = {64, 1, 1};
    compute::Options options;
    options.hlsqCopies = false; // FD640 is A6xx Gen2, without the Gen4 LPAC register copies.
    options.preloadCap = 64;    // Mesa's a6xx_gen2.instr_cache_size.
    options.tpState = false;   // fill_id has no textures/samplers.
    pm4::Stream stream;
    alignas(64) std::array<uint32_t, compute::kTableBytes / 4> descriptors{};
    std::string why;
    if (!compute::encode(stream, k, groups, local, bind, nullptr, shader, table,
            reinterpret_cast<uint8_t *>(descriptors.data()), &why, options)) {
        std::fprintf(stderr, "%s\n", why.c_str()); return 1;
    }
    const auto ibo = a6xx::bufferIbo(io + 256, 64);
    assert(std::memcmp(ibo.dword, descriptors.data(), sizeof(ibo.dword)) == 0);
    unsigned dispatches = 0, readonlyLoads = 0;
    const auto &w = stream.words();
    for (size_t at = 0; at < w.size();) {
        const auto h = pm4::decode(w[at]);
        assert(h.kind != pm4::Header::kBad && at + 1 + h.count <= w.size());
        if (h.kind == pm4::Header::kRegisters) {
            for (unsigned j = 0; j < h.count; ++j) {
                auto reg = h.reg + j;
                assert(reg != a6xx::REG_A6XX_HLSQ_CS_CTRL_REG1 && reg != a6xx::REG_A6XX_SP_CS_CNTL_0 &&
                       reg != a6xx::REG_A6XX_SP_CS_CNTL_0 + 1);
            }
        } else if (h.opcode == a6xx::CP_EXEC_CS) {
            assert(h.count == 4 && w[at+1] == 0 && w[at+2] == 1 && w[at+3] == 1 && w[at+4] == 1);
            ++dispatches;
        } else if (h.opcode == a6xx::CP_LOAD_STATE6_FRAG && h.count == 3) {
            assert(!w[at+3]);
            const uint32_t address = w[at+2];
            if (address == shader) readonlyLoads |= 1;
            else if (address == table) readonlyLoads |= 2;
            else if (address == io) readonlyLoads |= 4;
            else return 2;
        }
        at += 1 + h.count;
    }
    assert(dispatches == 1 && readonlyLoads == 7);
    uint32_t header[] = {uint32_t(w.size()), compute::kTableBytes/4, k.numWords, compute::kTableTimestampsAt};
    std::fwrite(header, sizeof(header), 1, stdout);
    std::fwrite(w.data(), 4, w.size(), stdout);
    std::fwrite(descriptors.data(), 4, descriptors.size(), stdout);
    std::fwrite(k.words, 4, k.numWords, stdout);
    return std::ferror(stdout) ? 1 : 0;
}
'''


def generate(destination):
    with tempfile.TemporaryDirectory() as tmp:
        directory = Path(tmp)
        source = directory / 'compute.cc'
        source.write_text(ENCODER)
        executable = directory / 'encode'
        units = ['compute', 'pm4', 'gpu', 'texture', 'command', 'render', 'link', 'compiler', 'metallib']
        subprocess.run(['c++', '-std=c++17', '-O1', '-I', str(PLUGIN / 'include'),
                        '-I', str(HERE.parent / 'a640-ir3'), str(source),
                        *(str(PLUGIN / 'src' / (name + '.cpp')) for name in units),
                        '-pthread', '-o', str(executable)], check=True)
        raw = subprocess.check_output([str(executable)])
    nc, nt, ns, ts = struct.unpack_from('<4I', raw)
    if not (0 < nc < 1024 and nt == 2048 and ns == 64 and ts + 8 <= 8192 and
            len(raw) == 16 + (nc + nt + ns) * 4):
        raise ValueError('Unexpected Metal encoder output')
    if hashlib.sha256(raw[-ns*4:]).hexdigest() != 'a38db16e1767076254786858759c791411a46ed11b9b82ccfc28c55e42c32683':
        raise ValueError('FD640 fill_id machine code mismatch')
    commands, table, shader_words = (struct.unpack_from(f'<{count}I', raw, 16 + 4 * offset)
                                     for count, offset in ((nc, 0), (nt, nc), (ns, nc + nt)))
    def array(name, words):
        return (f'static const uint32_t {name}[] = {{\n' +
                ''.join('    ' + ', '.join(f'0x{v:08x}u' for v in words[i:i+6]) + ',\n'
                        for i in range(0, len(words), 6)) + '};\n')
    result = '/* SPDX-License-Identifier: MIT\n * Generated by prepare-native-compute.py using compute::encode. */\n'
    result += f'enum {{ V640_COMPUTE_TIMESTAMP = {ts} }};\n'
    result += array('v640_compute_dispatch', commands) + array('v640_compute_shader', shader_words)
    result += 'static const uint32_t v640_compute_table[2048] = {\n'
    result += ''.join(f'    [{i}] = 0x{v:08x}u,\n' for i, v in enumerate(table) if v) + '};\n'
    destination.mkdir(parents=True, exist_ok=True)
    (destination / 'native-compute-data.h').write_text(result)
    print(f'FD640 compute: {nc} PM4 words, 1 x 64 invocations, SSBO 0x11003100, UBO 0x11003000, tail +{ts}')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('destination', type=Path)
    generate(parser.parse_args().destination)
