#!/bin/bash
# SPDX-License-Identifier: MIT
# macOS host build and compatibility test for the A640 coverage_fs fixture.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../../.." && pwd)
repo=$root
port=$repo/build/cepheus-a640-vayu-port
mkdir -p "${1:-$port/llvm21-host}"
out=$(cd "${1:-$port/llvm21-host}" && pwd)
llvm=${LLVM21_ROOT:-/opt/homebrew/Cellar/llvm/21.1.6}
tools=${LLVM_TOOLS:-/opt/homebrew/opt/llvm/bin}
zstd=${ZSTD_ARCHIVE:-/opt/homebrew/opt/zstd/lib/libzstd.a}
mesa=${MESA_SOURCE:-$port/metal-air/deps/build/mesa/mesa-25.0.7}
air=$repo/components/metal/plugin/tools/mesa/air
fixtures=$repo/components/metal/plugin/tests/fixtures
src=$here/native-metal-coverage.ll

# Use the archive subset directly. The old Homebrew llvm-as and llvm-config
# both depend on a removed libz3.4.15.dylib. This subset has no Z3 symbols.
libs=("$llvm"/lib/libLLVM{IRReader,AsmParser,BinaryFormat,Support,Demangle,TargetParser}.a
      "$llvm"/lib/libLLVM{Core,Remarks,BitstreamReader,BitReader,BitWriter,Analysis,Object}.a
      "$llvm"/lib/libLLVM{MC,MCParser,TextAPI,ProfileData,DebugInfoDWARF,DebugInfoDWARFLowLevel}.a)
export LLVM_AS="$out/air-llvm21-as"
"${CC:-/usr/bin/clang}" -std=c17 -O2 -Wall -Wextra -Werror -I"$llvm/include" \
    "$here/air-llvm21-as.c" -o "$LLVM_AS" "${libs[@]}" "$zstd" -lz -lc++
"$LLVM_AS" "$src" -o "$out/coverage.bc"
"$LLVM_AS" "$src" -o - | cmp "$out/coverage.bc" -
"$tools/llvm-dis" - -o "$out/coverage.ll" < "$out/coverage.bc"
diff -u <(sed '/^;/d; /^$/d' "$src") <(sed '/^;/d; /^$/d' "$out/coverage.ll")
"$tools/llvm-bcanalyzer" -dump - < "$out/coverage.bc" > "$out/coverage.dump"
if grep -q '<GUIDLIST' "$out/coverage.dump"; then
    echo "Unexpected GUIDLIST in LLVM 21 output" >&2
    exit 1
fi

# Compile only the AIR reader and its allocation utilities for the host.
for file in air_{module,bitcode,layout}.c air_{module,bitcode}.h; do
    cmp "$air/$file" "$mesa/src/compiler/air/$file"
done
"${CC:-/usr/bin/clang}" -std=gnu11 -O1 -Wl,-dead_strip -DHAVE_PTHREAD -DHAVE_STRNDUP \
    -DHAVE_STRUCT_TIMESPEC=1 -DUTIL_ARCH_LITTLE_ENDIAN=1 -DUTIL_ARCH_BIG_ENDIAN=0 \
    -I"$air" -I"$mesa/src" -I"$mesa/include" "$air"/air_{module,bitcode,layout}.c \
    "$mesa"/src/util/{ralloc,u_printf}.c "$here/test-air-coverage.c" -o "$out/read-air"
"$out/read-air" < "$out/coverage.bc" | tee "$out/reader.log"
python3 -B "$here/native-metal-texture-library.py" "$out/texture.metallib"
(
    cd "$out"
    shasum -a 256 air-llvm21-as coverage.bc coverage.ll coverage.dump read-air reader.log \
        texture.metallib > SHA256SUMS
    shasum -a 256 "$here"/{air-llvm21-as.c,test-air-coverage.c,build-air-llvm21-host.sh} \
        "$src" "$here/native-metal-texture-library.py" "$air"/air_{module,bitcode,layout}.c \
        "$air"/air_{module,bitcode}.h "$mesa"/src/util/{ralloc,u_printf}.c \
        "$fixtures"/{tri_color_vs,tri_flat_vs,tri_tex_fs,tri_mrt_fs,tri_fb_fs,tri_attr_vs,dual_fs}_bc.hpp \
        "$llvm/include/llvm/Config/llvm-config.h" "${libs[@]}" "$zstd" > inputs.sha256
    shasum -a 256 -c SHA256SUMS
)
printf 'LLVM_AS=%q\n' "$LLVM_AS"
