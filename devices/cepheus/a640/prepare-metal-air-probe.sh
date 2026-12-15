#!/bin/bash
# SPDX-License-Identifier: MIT
# Usage: prepare-metal-air-probe.sh [OUTPUT_DIRECTORY] [all|probe|manifest]
# The output tree is private to this build. "probe" only needs the SDK, host tools
# and checked-in LLVM bitcode fixtures. "manifest" inventories an existing full build.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../../.." && pwd)
repo=$root
plugin=$repo/components/metal/plugin
default_out=$repo/build/cepheus-a640-vayu-port/metal-air
mkdir -p "${1:-$default_out}"
out=$(cd "${1:-$default_out}" && pwd)
action=${2:-all}
case "$action" in all|probe|manifest) ;; *) echo "expected all, probe or manifest" >&2; exit 2 ;; esac
export DEVELOPER_DIR=${DEVELOPER_DIR:-/Applications/Xcode-beta.app/Contents/Developer}
export PATH="/opt/homebrew/opt/bison/bin:/opt/homebrew/opt/flex/bin:/opt/homebrew/opt/ninja/bin:/opt/homebrew/opt/llvm/bin:$PATH"
export DARWIN_SDK=${DARWIN_SDK:-$root/firmware/tools/theos-sdks/iPhoneOS16.5.sdk}
export DARWIN_LD=${DARWIN_LD:-/usr/bin/ld}
export LDID=${LDID:-$root/firmware/tools/ldid-procursus8/ldid}
export THEOS=${THEOS:-$root/firmware/tools/theos-sdks} IOS_ARCH=arm64e
kerneldeps=${XNUDEPS:-$root/../xnu-12377-hakios-deps}
airdeps=$out/deps
bundle=$out/HakiosMetal.bundle
core=out/ios-a640-mesa/libhakios-metal.a
mesa_src=mesa-25.0.7
if [[ "$action" = manifest ]]; then
    python3 "$here/metal-air-manifest.py" "$out"
    exit
fi
if [[ "$action" = all ]]; then
    mkdir -p "$airdeps/build/mesa"
    for item in host hostinc; do
        if [[ ! -e "$airdeps/$item" ]]; then ln -s "$kerneldeps/$item" "$airdeps/$item"; fi
    done
    tarball=$airdeps/build/mesa/$mesa_src.tar.xz
    if [[ ! -e "$tarball" ]]; then
        cp "${MESA_TARBALL:-$repo/build/cepheus-a640-metal-audit/$mesa_src.tar.xz}" "$tarball"
    fi
    XNUDEPS="$airdeps" bash "$plugin/tools/mk-mesa.sh" >"$out/mesa-build.log" 2>&1
    make -C "$plugin" MESA=1 HAKIOS_METAL_A640=1 IOS_ARCH=arm64e SDK="$DARWIN_SDK" XNUDEPS="$airdeps" \
        IOS_CXX="xcrun clang++ -arch arm64e -isysroot '$DARWIN_SDK' -mios-version-min=16.0" "$core" >"$out/plugin-build.log" 2>&1
fi
export XNUDEPS="$kerneldeps" OBJ="$out"
source "$repo/darwin/userland/env.sh"
sign_binary() {
    pac_strip "$1"
    "$LDID" -S "$1"
    python3 "$here/metal-air-manifest.py" --verify-pages "$1"
}
if [[ "$action" = all ]]; then
    mkdir -p "$bundle"
    libs=$(make -s -C "$plugin" -f /dev/stdin IOS_ARCH=arm64e XNUDEPS="$airdeps" print <<'MK'
include tools/compiler.mk
print:
	@echo $(HAKIOS_METAL_IOS_MESA_LIBS)
MK
)
    weak=()
    for symbol in open first_problem status formats variant_hook; do
        weak+=("-Wl,-U,_native_bridge_metal_$symbol")
    done
    # DYN and libs are argument lists supplied by the platform build.
    $DYN -bundle -framework Foundation -framework IOKit -framework IOSurface -framework Metal -lobjc \
        -I"$plugin/include" -I"$plugin/plugin" "$plugin/plugin/HakiosMetalCA.m" "$plugin/plugin/ca_paths.c" \
        "$plugin/$core" $libs -lc++ "${weak[@]}" -o "$bundle/HakiosMetal"
    cp "$plugin/plugin/HakiosMetal.plist" "$bundle/Info.plist"
    sign_binary "$bundle/HakiosMetal"
fi
python3 "$here/native-metal-air-library.py" "$out/a640.metallib"
$DYN -Wall -Wextra -Werror -framework Foundation -framework Metal -lobjc \
    -Wl,-sectcreate,__TEXT,__a640air,"$out/a640.metallib" \
    "$here/native-metal-air-probe.m" -o "$out/cepheus-metal-api"
sign_binary "$out/cepheus-metal-api"
if [[ "$action" = all ]]; then
    python3 "$here/metal-air-manifest.py" "$out"
fi
