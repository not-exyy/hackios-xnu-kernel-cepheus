#!/bin/bash
# Host checks only. The mock HAL uses no real audio or input devices.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
repo=$(cd "$here/../../.." && pwd)
scratch=$(mktemp -d)
trap 'rm -rf "$scratch"' EXIT
for header in CoreFoundation/CoreFoundation.h CoreFoundation/CFPlugInCOM.h \
              CoreAudioTypes/CoreAudioTypes.h mach/mach_time.h; do
    mkdir -p "$scratch/$(dirname "$header")"
    touch "$scratch/$header"
done
if [[ $(uname -s) != Darwin ]]; then
    mkdir -p "$scratch/sys"
    touch "$scratch/sys/ioccom.h"
fi
for variant in default ios27 ios27-diagnostic; do
    defines=()
    if [[ $variant != default ]]; then defines+=(-DHAKIOS_IOS27); fi
    if [[ $variant = ios27-diagnostic ]]; then defines+=(-DHAKIOS_AUDIO_DIAGNOSTIC); fi
    echo "Testing $variant"
    clang -std=gnu11 -Wall -Wextra -Werror -Wno-multichar -O2 -pthread \
        -fsanitize=address,undefined -fno-sanitize-recover=all -I"$scratch" "${defines[@]}" \
        "$repo/workbench/audio_plugin_test.c" -o "$scratch/test" -lm
    "$scratch/test" | while read -r scenario; do
        "$scratch/test" "$scenario"
    done
done
python3 "$here/test-audio-lock.py"
