#!/bin/bash
# Reproduce the seed's static archive tool and add the overlay to the LaunchServices key.
set -eo pipefail
here=$(cd "$(dirname "$0")" && pwd)
cd "$here/../../.."
out=${1:?expected new build directory}
key=${2:?expected SHA-256 of the overlay inventory}
[[ "$key" =~ ^[0-9a-f]{64}$ ]] || { echo "Invalid overlay digest" >&2; exit 2; }
mkdir "$out"
export DEVELOPER_DIR="${DEVELOPER_DIR:-/Applications/Xcode-beta.app/Contents/Developer}"
source kernel/env.sh
cc=(xnu-clang -arch arm64 -Os -static -nostdlib -ffreestanding -fno-stack-protector -fno-builtin -Wall -Wextra -Ilib/libmini)
"${cc[@]}" -c lib/libmini/mini.c -o "$out/mini.o"
"${cc[@]}" -c lib/libmini/start.S -o "$out/start.o"
overlay="-DHAKIOS_LS_OVERLAY_ID=\"$key\""
for binary in baseline var_store; do
    flags=()
    if [[ "$binary" = var_store ]]; then flags+=("$overlay"); fi
    # ld includes the output basename in LC_UUID. Match the filename in both builds.
    "${cc[@]}" "${flags[@]}" -Wl,-e,_start -Wl,-pagezero_size,0x100000000 -o "$out/var_store" \
        init/var_store.c "$out/mini.o" "$out/start.o"
    if [[ "$binary" = baseline ]]; then mv "$out/var_store" "$out/baseline"; fi
    (cd "$out" && shasum -a 256 "$binary")
done
