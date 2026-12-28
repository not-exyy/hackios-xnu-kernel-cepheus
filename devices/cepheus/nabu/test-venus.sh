#!/bin/bash
# macOS offline checks. Optional arguments are existing AVC MOV files.
# Set VENUS_RAW to a saved IMX586 venus.raw to replay the app ioctl client.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
export PYTHONDONTWRITEBYTECODE=1
for check in platform power input live; do
    python3 "$here/test-venus-$check.py"
done
python3 "$here/test-rear-switch.py" --stock
if [[ -n "${VENUS_ABI_DIR:-}" ]]; then
    python3 "$here/test-venus-hfi-abi.py" "$VENUS_ABI_DIR"
fi
flags=(-Wall -Wextra -Werror -O1 "-fsanitize=address,undefined" -fno-sanitize-recover=all)
check_c() {
    local name=$1
    shift
    clang -std=c11 "${flags[@]}" "$@" "$here/test-venus-$name.c" -o "$tmp/$name"
    "$tmp/$name"
}
check_c cp-lease
check_c cp
check_c device -pthread "$here/venus-hfi.c" "$here/venus-session.c"
check_c raw
check_c cadence
check_c hfi "$here/venus-hfi.c"
clang -std=gnu11 "${flags[@]}" -framework CoreMedia -framework CoreVideo -framework CoreFoundation \
    "$here/venus-hfi.c" "$here/venus-avcc.c" "$here/test-venus-client.c" -o "$tmp/client"
"$tmp/client" ${VENUS_RAW:+"$VENUS_RAW"}
clang "${flags[@]}" -I"$here" -framework Foundation -framework CoreMedia -framework CoreVideo \
    -framework CoreFoundation "$here/test-venus-app.m" -o "$tmp/app"
"$tmp/app"
check_c session "$here/venus-hfi.c" "$here/venus-session.c"
check_c uc
check_c cc
check_c smmu
check_c nc
check_c boot "$here/venus-hfi.c"
check_c adopt "$here/venus-hfi.c" "$here/venus-session.c"
check_c pool "$here/venus-hfi.c" "$here/venus-session.c"
check_c publish "$here/venus-hfi.c" "$here/venus-session.c"
check_c benchmark "$here/venus-hfi.c" "$here/venus-session.c"
check_c crypto -I"$here/../../../references/cepheus-darwin-nabu/drivers/board"
check_c proxy -I"$here/../../../references/cepheus-darwin-nabu/drivers/board"
check_c pas
check_c pas -DPAGE_SHIFT=14
python3 "$here/test-venus-loader.py"
python3 "$here/test-venus-loader-export.py"
if python3 -c 'import av' >/dev/null 2>&1; then
    python3 "$here/venus-movie.py" --self-test
fi
check_c votes
if [[ -n "${VENUS_POWER_LOG:-}" ]]; then "$tmp/votes" "$VENUS_POWER_LOG"; fi
if [[ $# -gt 0 ]]; then
    clang "${flags[@]}" -fobjc-arc -Wno-deprecated-declarations \
        -framework AVFoundation -framework Foundation -framework CoreMedia -framework CoreFoundation \
        "$here/venus-hfi.c" "$here/venus-session.c" "$here/venus-avcc.c" \
        "$here/venus-output.c" "$here/test-venus-output.m" -o "$tmp/output"
    if [[ "${VENUS_REMUX:-0}" == 1 ]]; then
        xcrun swiftc -parse-as-library "$here/verify-camera-clip.swift" -o "$tmp/verify"
    fi
    for recording in "$@"; do
        python3 "$here/test-venus-avcc.py" --sanitize "$recording"
        if [[ -x "$tmp/verify" ]]; then
            "$tmp/output" "$recording" "$tmp/replay.mov" | tee "$tmp/output.log"
            "$tmp/verify" "$tmp/replay.mov" > "$tmp/replay.json"
            python3 - "$tmp/replay.json" "$tmp/output.log" <<'END'
import json, re, sys
with open(sys.argv[2]) as f:
    count, idrs = map(int, re.search(r"(\d+) matching samples, (\d+) IDR", f.read()).groups())
with open(sys.argv[1]) as f:
    replay = json.load(f)
assert replay["width"] == 1280 and replay["height"] == 720
assert replay["decoded_frames"] == count > 0 and replay["avc_idr_samples"] == idrs > 0
print("CoreMedia remux decoded", count, "frames,", replay["distinct_decoded_images"], "unique")
END
            rm "$tmp/replay.mov"
        else
            "$tmp/output" "$recording"
        fi
    done
fi
echo "Offline checks passed. No hardware encoding tested."
