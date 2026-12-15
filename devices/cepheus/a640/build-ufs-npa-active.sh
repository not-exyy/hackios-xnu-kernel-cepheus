#!/bin/bash
# Build against an independently reproduced idle/returned availability loader.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
repo=$(cd "$here/../../.." && pwd)
seed=$repo/build/cepheus-usb-recovery
dest=${1:?usage: build-ufs-npa-active.sh NEW_DIRECTORY}
mkdir "$dest"
dest=$(cd "$dest" && pwd)
bash "$here/build-npa-loader.sh" "$dest/baseline" ufs-availability > "$dest/baseline-build.log"
cd "$dest"
baseline_hash=$(shasum -a 256 baseline/cepheus-ufs-npa-available-rx2.img)
test "${baseline_hash%% *}" = 73b73d6da79b53c5a3f424ec0d1d1fb9f541d39da16b6c74b54708c2ccafc09f
cp -R baseline/src .
cp baseline/{loader.c,efi.h,identity.h,ufs-npa-available.h} .
cp "$here/ufs-npa-active.h" .
patch -p1 < "$here/ufs-npa-active.patch"
clang --target=aarch64-unknown-windows -ffreestanding -fno-builtin -fno-stack-protector -fshort-wchar \
    -mgeneral-regs-only -O1 -Wall -Wextra -Wno-unused-parameter -I"$repo/build/boards" \
    -DHAKIOS_PERSIST_LOGS=0 -c loader.c -o loader.obj
lld-link /subsystem:efi_application /entry:efi_main /nodefaultlib /base:0xA1000000 /Brepro /out:loader.efi loader.obj
python3 "$repo/arch/arm64/boot/mkpayload.py" -o loader.xnup loader.efi=loader.efi "platform=$seed/platform.bin" --usb
image=cepheus-ufs-npa-active-rx2.img
python3 "$repo/arch/arm64/boot/mkboot.py" --board cepheus --uefi "$seed/uefi" --payload loader.xnup --output "$image"
python3 "$repo/references/hakios-vayu/uefi/verify-bootimg.py" "$image" \
    --fd "$seed/uefi/SILICIUM_UEFI.fd" --dtb "$seed/uefi/device-tree.dtb" --platform cepheus | tee boot-verify.log
shasum -a 256 loader.efi loader.xnup "$image" > SHA256SUMS
