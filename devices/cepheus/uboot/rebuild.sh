#!/bin/bash
# Reconstruct the diagnostic U-Boot from a git repository containing the donor commit.
set -euo pipefail
recipe=$(cd "$(dirname "$0")" && pwd)
repo=${1:?Usage: rebuild.sh U_BOOT_GIT_REPO NEW_BUILD_DIRECTORY}
dest=${2:?Usage: rebuild.sh U_BOOT_GIT_REPO NEW_BUILD_DIRECTORY}
rev=ece349ade2973e220f524ce59e59711cc919263f
mkdir "$dest"
dest=$(cd "$dest" && pwd)
git clone -q --no-hardlinks --no-checkout "$repo" "$dest/src"
git -C "$dest/src" checkout -q --detach "$rev"
git -C "$dest/src" apply --index "$recipe/donor.patch"
git -C "$dest/src" apply "$recipe/readonly.patch"
mkdir "$dest/out"
cp "$recipe/donor.config" "$dest/out/.config"
"$dest/src/scripts/config" --file "$dest/out/.config" -d EFI_VARIABLE_FILE_STORE -e EFI_VARIABLE_NO_STORE -d FASTBOOT_FLASH
SOURCE_DATE_EPOCH=$(git -C "$dest/src" show -s --format=%ct HEAD)
export SOURCE_DATE_EPOCH
export KBUILD_BUILD_USER=hakios KBUILD_BUILD_HOST=local LC_ALL=C
if [[ $(uname -s) = Linux ]]; then
    default_cross=aarch64-linux-gnu-
    default_make="make"
else
    default_cross=aarch64-elf-
    default_make="gmake"
fi
make_args=(-C "$dest/src" -s O="$dest/out" CROSS_COMPILE="${CROSS_COMPILE:-$default_cross}" cmd_check_local_export=true NO_SDL=1)
"${MAKE:-$default_make}" "${make_args[@]}" olddefconfig > "$dest/config.log" 2>&1
"${MAKE:-$default_make}" "${make_args[@]}" -j"${JOBS:-10}" all > "$dest/build.log" 2>&1
