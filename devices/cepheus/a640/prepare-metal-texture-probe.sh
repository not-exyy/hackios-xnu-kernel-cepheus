#!/bin/bash
# SPDX-License-Identifier: MIT
# Build the arm64e probe for the same Metal bundle as the original AIR run.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../../.." && pwd)
repo=$root
port=$repo/build/cepheus-a640-vayu-port
mkdir -p "${1:-$port/metal-texture}"
out=$(cd "${1:-$port/metal-texture}" && pwd)
bundle=$port/metal-air/HakiosMetal.bundle
expected=a434cb0310d55e4d7b2209f311cef0b93c9691a35d698eb967cb71b909bdbfc0
actual=$(shasum -a 256 "$bundle/HakiosMetal" | cut -d' ' -f1)
[[ "$actual" == "$expected" ]] || { echo "A640 Mesa bundle hash mismatch" >&2; exit 1; }
export DEVELOPER_DIR=${DEVELOPER_DIR:-/Applications/Xcode-beta.app/Contents/Developer}
export DARWIN_SDK=${DARWIN_SDK:-$root/firmware/tools/theos-sdks/iPhoneOS16.5.sdk}
export DARWIN_LD=${DARWIN_LD:-/usr/bin/ld}
export LDID=${LDID:-$root/firmware/tools/ldid-procursus8/ldid}
export THEOS=${THEOS:-$root/firmware/tools/theos-sdks} IOS_ARCH=arm64e
export XNUDEPS=${XNUDEPS:-$root/../xnu-12377-hakios-deps} OBJ=$out
source "$repo/darwin/userland/env.sh"
python3 "$here/native-metal-texture-library.py" "$out/texture.metallib"
$DYN -Wall -Wextra -Werror -framework Foundation -framework Metal -lobjc \
    -I"$repo/components/metal/plugin/include" -Wl,-sectcreate,__TEXT,__a640air,"$out/texture.metallib" \
    "$here/native-metal-texture-probe.m" -o "$out/cepheus-metal-api"
pac_strip "$out/cepheus-metal-api"
"$LDID" -S "$out/cepheus-metal-api"
python3 "$here/metal-air-manifest.py" --verify-pages "$out/cepheus-metal-api"
shasum -a 256 "$out/cepheus-metal-api" "$out/texture.metallib" "$bundle/HakiosMetal"
