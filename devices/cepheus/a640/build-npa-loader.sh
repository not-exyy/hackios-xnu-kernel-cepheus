#!/bin/bash
# Build within an isolated copy, leaving the normal RX2 loader and OS kit intact.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
repo=$(cd "$here/../../.." && pwd)
seed=$repo/build/cepheus-usb-recovery
boot=$repo/arch/arm64/boot
dest=${1:?usage: build-npa-loader.sh NEW_DIRECTORY [MODE]}
mode=${2:-revision}
mkdir "$dest"
dest=$(cd "$dest" && pwd)
cp -R "$boot/src" "$dest/"
cp "$boot"/{loader.c,efi.h} "$dest/"
if [[ -f "$boot/identity.h" ]]; then
    cp "$boot/identity.h" "$dest/"
else
    python3 "$boot/mkidentity.py" --placeholder > "$dest/identity.h"
fi
"$repo/tools/gen_headers.py" > /dev/null
cd "$dest"
verify_hash() {
  actual=$(shasum -a 256 "$1")
  test "${actual%% *}" = "$2" || { echo "SHA-256 mismatch: $1" >&2; exit 1; }
}
flags=()
build() {
  clang --target=aarch64-unknown-windows -ffreestanding -fno-builtin -fno-stack-protector -fshort-wchar \
    -mgeneral-regs-only -O1 -Wall -Wextra -Wno-unused-parameter -I"$repo/build/boards" \
    ${flags[@]+"${flags[@]}"} -DHAKIOS_PERSIST_LOGS=0 -c loader.c -o loader.obj
  lld-link /subsystem:efi_application /entry:efi_main /nodefaultlib /base:0xA1000000 /Brepro /out:loader.efi loader.obj
}
case "$mode" in
    rsc-trace|arc-read|arc-hold|vayu-clock|vayu-smmu|vayu-gmu|vayu-zap|vayu-cp|native-owner)
        ;;
    *)
        verify_hash "$seed/uefi/SILICIUM_UEFI.fd" 24783bb0db5a21a8680f93022f76083150d645638c6cfcaef7815aa772e32f4c
        build
        verify_hash loader.efi addae68fe5ac1d0f7c0ebb7b81269553c088c355686a561bae57fa6fad996dce
        ;;
esac
image=cepheus-npa-revision-rx2.img
if [[ $mode == trace ]]; then
    flags=(-DTRACE_MODE="$TRACE_MODE" -DTRACE_NONCE=0x"${TRACE_NONCE}"ULL)
    cp "$here"/trace-{stage,display,ram,npa}.h .
    if [[ $TRACE_MODE == 4 ]]; then cp "$here/trace-clock.h" .; fi
    if [[ $TRACE_MODE == 2 || $TRACE_MODE == 3 ]]; then cp "$here/trace-resource.h" .; fi
    python3 - <<'PYTRACE'
from pathlib import Path
p=Path('loader.c')
s=p.read_text()
for old,new in [('#ifndef HAKIOS_QEMU_RAMFB','#include "trace-stage.h"\n\n#ifndef HAKIOS_QEMU_RAMFB'),
                ('\twdt_arm();','\twdt_arm();\n\ttrace_boot();')]:
    assert s.count(old)==1
    s=s.replace(old,new)
p.write_text(s)
PYTRACE
    image=cepheus-trace-rx2.img
elif [[ $mode == handoff-guid ]]; then
    cp "$here/handoff-guid.h" .
    patch -p1 < "$here/handoff-guid.patch"
    image=cepheus-handoff-guid-rx2.img
elif [[ $mode == rpmh-cache ]]; then
    cp "$here/rpmh-cache.h" .
    patch -p1 < "$here/rpmh-cache.patch"
    image=cepheus-rpmh-cache-rx2.img
elif [[ $mode == display-npa ]]; then
    cp "$here/display-npa.h" .
    patch -p1 < "$here/ufs-npa-available.patch"
    patch -p1 < "$here/display-npa.patch"
    image=cepheus-display-npa-rx2.img
elif [[ $mode == ufs-availability ]]; then
    cp "$here/ufs-npa-available.h" .
    patch -p1 < "$here/ufs-npa-available.patch"
    image=cepheus-ufs-npa-available-rx2.img
elif [[ $mode == rsc-trace || $mode == arc-read || $mode == arc-hold || $mode == vayu-clock || $mode == vayu-smmu || $mode == vayu-gmu || $mode == vayu-zap || $mode == vayu-cp || $mode == native-owner ]]; then
    case "$mode" in
        rsc-trace) component=rx2 ;;
        arc-read) component=rx2-arc ;;
        arc-hold) component=rx2-hold ;;
        vayu-clock) component=rx2-vayu-clock ;;
        vayu-smmu) component=rx2-vayu-smmu ;;
        vayu-gmu) component=rx2-vayu-gmu ;;
        vayu-zap) component=rx2-vayu-gmu; flags=(-DV640_ZAP_STAGING=1) ;;
        vayu-cp) component=rx2-vayu-gmu; flags=(-DV640_ZAP_STAGING=1 -DV640_CP_STAGING=1) ;;
        native-owner) component=rx2-native; flags=(-DA640_GPU_LEASE_SECONDS="${A640_GPU_LEASE_SECONDS:-120}") ;;
    esac
    python3 "$here/prepare-rsc-trace.py" "$component" "$dest"
    build
    shasum -a 256 loader.efi > SHA256SUMS
    exit 0
else
    patch -p1 < "$here/npa-revision.patch"
fi
build
python3 "$boot/mkpayload.py" -o loader.xnup loader.efi=loader.efi "platform=$seed/platform.bin" --usb
python3 "$boot/mkboot.py" --board cepheus --uefi "$seed/uefi" --payload loader.xnup --output "$image"
python3 "$repo/references/hakios-vayu/uefi/verify-bootimg.py" "$image" \
  --fd "$seed/uefi/SILICIUM_UEFI.fd" --dtb "$seed/uefi/device-tree.dtb" --platform cepheus | tee boot-verify.log
shasum -a 256 loader.efi loader.xnup "$image" > SHA256SUMS
