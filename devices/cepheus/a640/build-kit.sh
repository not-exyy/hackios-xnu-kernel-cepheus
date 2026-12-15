#!/bin/bash
# Build from the current board sources and the verified rx2/solid-clock seed.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
repo=$(cd "$here/../../.." && pwd)
seed=$repo/build/cepheus-24B156-ufs-usb
out=${1:?usage: build-kit.sh NEW_DIRECTORY [inventory|socinfo|gcc|drv2-consumers|rpmh|hfi-plan|vayu-hfi|cx-trial|gmu-clocks|gmu-parent|arc-mol|ddr-smem|ddr-smem-v11|rsc-history|rsc-uboot|clock-vote|parent|rsc|qmp-link|firmware|pas-caps]}
stage=${2:-inventory}
case $stage in inventory|socinfo|gcc|drv2-consumers|rpmh|hfi-plan|vayu-hfi|cx-trial|gmu-clocks|gmu-parent|arc-mol|ddr-smem|ddr-smem-v11|rsc-history|rsc-uboot|clock-vote|parent|rsc|qmp-link|firmware|pas-caps|native-owner|native-cp|native-blit|native-render|native-compute|native-runtime|native-metal|native-metal-air|native-metal-texture|native-ca|ca-software) ;; *) exit 2 ;; esac
if [[ "$stage" = drv2-consumers || "$stage" = vayu-hfi || "$stage" = native-owner || "$stage" = native-cp || "$stage" = native-blit || "$stage" = native-render || "$stage" = native-compute || "$stage" = native-runtime || "$stage" = native-metal || "$stage" = native-metal-air || "$stage" = native-metal-texture || "$stage" = native-ca || "$stage" = ca-software ]]; then
    seed=$repo/build/cepheus-24B156-ufs-buttons-v2
fi
mkdir "$out"
out=$(cd "$out" && pwd)
cd "$repo"
export DEVELOPER_DIR=${DEVELOPER_DIR:-/Applications/Xcode-beta.app/Contents/Developer}
if [[ -d arch/arm64/boot/dts/cepheus ]]; then
    cmp "$here/../board.dts" arch/arm64/boot/dts/cepheus/board.dts
    cmp "$here/../soc.dtsi" arch/arm64/boot/dts/cepheus/soc.dtsi
fi
cp "$here/a640.config" "$out/a640.config"
source kernel/env.sh
if [[ ! -e "$XNU_SRC" ]]; then
    kernel/assemble.sh "$XNU_SRC"
fi
if [[ ! -d "$XNU_SRC/.git" ]] || ! git -C "$XNU_SRC" rev-parse --verify -q refs/tags/upstream >/dev/null; then
    echo "Expected an XNU tree created by kernel/assemble.sh: $XNU_SRC" >&2
    exit 1
fi
firmware_args=()
if [[ -n ${A640_FIRMWARE:-} ]]; then
    firmware_args=(--firmware "$A640_FIRMWARE")
fi
python3 "$here/prepare-native-engine.py" "$XNU_SRC/bsd/dev/board/a640-native" ${firmware_args[@]+"${firmware_args[@]}"}
cp "$here/native-owner.h" "$here/native-runtime.h" "$here/gpu-lease.h" "$XNU_SRC/bsd/dev/board/a640-native/"
KCONFIG_FRAGMENTS="bringup devices/cepheus/a640/a640.config" kernel/build.sh > "$out/kernel-build.log" 2>&1
source kernel/env.sh
cp "$XNU_SRC/BUILD/obj/mach.development.bcm2837" "$out/kernel.macho"
cp "$XNUDEPS/boards/kconfig.h" "$out/kconfig.h"
if [[ "${A640_KERNEL_ONLY:-0}" = 1 ]]; then
    grep -qx '#define CONFIG_ADRENO_A6XX 1' "$out/kconfig.h"
    exit 0
fi
if [[ "$stage" = native-owner || "$stage" = native-cp || "$stage" = native-blit || "$stage" = native-render || "$stage" = native-compute || "$stage" = native-runtime || "$stage" = native-metal || "$stage" = native-metal-air || "$stage" = native-metal-texture || "$stage" = native-ca || "$stage" = ca-software ]]; then
    cp -R "$XNU_SRC/bsd/dev/board/a640-native" "$out/native-source"
fi
grep -qx '#define CONFIG_ADRENO_A6XX 1' "$out/kconfig.h"
if [ "$stage" = inventory ]; then
    export DARWIN_LD=/usr/bin/ld
    export DARWIN_SDK=${USERLAND_SDK:-$(/usr/bin/xcrun --sdk iphoneos --show-sdk-path)}
    source darwin/userland/env.sh
    $DYN -Wall -Wextra -Werror "$here/phone-dtb.c" -lz -o "$out/phone-dtb"
    pac_strip "$out/phone-dtb"
    codesign --force --sign - --timestamp=none "$out/phone-dtb"
    codesign --verify --strict "$out/phone-dtb"
fi
python3 "$here/prepare-kit.py" "$seed" "$out" "$stage"
