#!/bin/bash
# SPDX-License-Identifier: MIT
# Run from any directory on macOS. Optional first argument names the build directory.
set -euo pipefail
if [[ $(uname) != Darwin ]]; then
    echo 'ca-views-test needs macOS Metal and IOSurface'
    exit 0
fi
if [[ -n ${1:-} ]]; then
    mkdir -p "$1"
    out=$(cd "$1" && pwd)
else
    out=$(mktemp -d)
    trap 'rm -rf "$out"' EXIT
fi
cd "$(dirname "$0")/../.."
flags=(-O1 -g -fsanitize=address -DHAKIOS_METAL_A640=1 -Iinclude -Iplugin)
objects=()
for f in pm4 gpu command compute texture render link compiler metallib c_api fake_gpu; do
    clang++ -std=c++17 -Wall -Wextra -Werror "${flags[@]}" -c "src/$f.cpp" -o "$out/$f.o"
    objects+=("$out/$f.o")
done
# As in the iOS bundle these NativeBridge hooks are optional.
clang "${flags[@]}" -Wno-deprecated-declarations -Wno-objc-protocol-property-synthesis -Wno-objc-multiple-method-names \
      -framework Foundation -framework Metal -framework IOKit -framework IOSurface -lobjc -lc++ \
      -Wl,-U,_hakios_bench_mark -Wl,-U,_native_bridge_metal_{open,first_problem,status,formats,variant_hook} \
      plugin/tests/ca_views_test.m plugin/ca_paths.c "${objects[@]}" -o "$out/ca-views-test"
"$out/ca-views-test"
