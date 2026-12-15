#!/bin/bash
# Build the diagnostic for the port's arm64e userland. No device I/O.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../../.." && pwd)
out=${1:?usage: build-audio-status.sh NEW_DIRECTORY}
mkdir "$out"
export DEVELOPER_DIR=${DEVELOPER_DIR:-/Applications/Xcode-beta.app/Contents/Developer}
sdk="$root/firmware/tools/theos-sdks/iPhoneOS16.5.sdk"
xcrun clang -arch arm64e -isysroot "$sdk" -mios-version-min=16.0 -O2 -Wall -Wextra -Werror \
    "$here/audio-status.c" -o "$out/audio-status.link"
"$root/arch/arm64/tools/pacstrip" macho "$out/audio-status.link" "$out/audio-status" >"$out/link.log"
codesign --force --sign - --timestamp=none "$out/audio-status"
codesign --verify --strict "$out/audio-status"
printf '%s\n' '/hakios/bin/audio-status &' > "$out/audio-status.rc"
cat "$here/audio-lock.rc" >> "$out/audio-status.rc"
shasum -a 256 "$out/audio-status" "$out/audio-status.rc"
