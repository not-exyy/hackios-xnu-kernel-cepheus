#!/bin/bash
# Build the isolated OpenDuet test kit on macOS, with no Fastboot commands.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
top=$(cd "$here/../../.." && pwd)
case "${DCVS:-0}" in
    0) packer="$here/pack-kit.py" ;;
    1|2|3|4|5|6|7|8|9) packer="$here/gpu/pack-dcvs.py" ;;
    *) echo "Use DCVS=0 (standard), 1 (DCVS), 2 (FTM5 + stock sweep), 3 (FTM5 boost), 4 (loaded GPU + BW), 5 (45s, FPS and touch), 6 (UI only), 7 (physical FTM5 + BW), 8 (lock screen FPS) or 9 (180s load)" >&2; exit 1 ;;
esac
out=${KIT_OUT:-}
profile=${CEPHEUS_PROFILE:-metal}
camera_level=${CEPHEUS_CAMERA_LEVEL:-1}
case "$profile" in
    metal) ;;
    camera-app|camera-live|camera-video|camera-probe|faceid)
        if [[ "${DCVS:-0}" != 0 || -z "$out" || -n "${A640_INTERACTIVE_REPLAY:-}" ]]; then
            echo "Choose a fresh KIT_OUT and DCVS=0 without replay for $profile" >&2
            exit 1
        fi ;;
    *) echo "Use CEPHEUS_PROFILE=metal, camera-app, camera-live, camera-video, camera-probe or faceid" >&2; exit 1 ;;
esac
case "$profile:$camera_level" in
    camera-probe:1|camera-probe:2|camera-probe:4|metal:1|faceid:1|camera-app:1|camera-live:1|camera-video:1) ;;
    *) echo "Use CEPHEUS_CAMERA_LEVEL=1, 2 or 4 only with camera-probe" >&2; exit 1 ;;
esac
case "${CEPHEUS_VENUS_PROBE:-0}:$profile:${CEPHEUS_CAMERA_SENSOR:-}" in
    0:*|1:camera-app:main|1:camera-video:main) ;;
    1:camera-live:main|1:camera-live:)
        if [[ "${CEPHEUS_VENUS_STAGE:-}:${CEPHEUS_CAMERA_AF:-2}:${CEPHEUS_CAMERA_CLOCK:-}:${CEPHEUS_CAMERA_AVC:-}" != 21:2:1:0 ]]; then
            echo "Manual Venus requires stage 21, AF=2, CLOCK=1 and AVC=0" >&2
            exit 1
        fi ;;
    *) echo "Venus requires main with camera-app, camera-video or camera-live" >&2; exit 1 ;;
esac
camera_seconds=${CEPHEUS_CAMERA_SECONDS:-}
if [[ -n "$camera_seconds" ]]; then
    if [[ "$profile:$camera_level" != camera-probe:4 || ! "$camera_seconds" =~ ^([1-9][0-9]?|1[01][0-9]|120)$ ]]; then
        echo "Use CEPHEUS_CAMERA_SECONDS=1–120 with CEPHEUS_PROFILE=camera-probe and CEPHEUS_CAMERA_LEVEL=4" >&2
        exit 1
    fi
fi
if [[ "${DCVS:-0}" == [23456789] && -z "$out" ]]; then
    echo "Choose a fresh KIT_OUT for extended tests" >&2
    exit 1
fi
if [[ -n "$out" ]]; then
    [[ "$out" = /* ]] || out="$PWD/$out"
    if [[ -e "$out" || -L "$out" ]]; then
        echo "Choose a new KIT_OUT directory" >&2
        exit 1
    fi
fi
work=${1:-$(mktemp -d "${TMPDIR:-/tmp}/cepheus-nabu-build.XXXXXX")}
mkdir -p "$work"
work=$(cd "$work" && pwd)
echo "Build directory $work"
export PYTHON3=${PYTHON3:-$(command -v python3)}
PATH="$(dirname "$PYTHON3"):$PATH"
export PATH
"$PYTHON3" -c 'import sys; assert sys.version_info >= (3,12), "Use Python 3.12 or newer"'
command -v gawk >/dev/null || { echo "Install GNU awk or put gawk on PATH" >&2; exit 1; }
export PYTHONDONTWRITEBYTECODE=1
export DARWIN_SDK="$top/firmware/tools/theos-sdks/iPhoneOS16.5.sdk"
export XNU_SRC="$work/xnu" XNUDEPS="$work/xnu-deps" JOBS=${JOBS:-6} TOOLCHAIN=apple
export KCONFIG_FRAGMENTS="bringup $top/devices/cepheus/a640/a640.config $top/devices/cepheus/a640/audio.config $here/cepheus-bt.config"
if [[ "$profile" != metal ]]; then
    KCONFIG_FRAGMENTS="$KCONFIG_FRAGMENTS $here/cepheus-camera.config"
fi
mig_tool=$(/usr/bin/xcrun --find mig)
MIGCOM="$(dirname "$mig_tool")/../libexec/migcom"
export MIGCOM
test -x "$MIGCOM"
sensor=${CEPHEUS_CAMERA_SENSOR:-}
camera_af=${CEPHEUS_CAMERA_AF:-}
if [[ "$profile" == camera-live ]]; then
    sensor=${sensor:-main}
    camera_af=${camera_af:-2}
fi
repo="$work/darwin"
rear=""
if [[ -n "$sensor" ]]; then
    case "$sensor:$profile:$camera_level" in
        main:camera-probe:[24]|ultrawide:camera-probe:[24]|main:camera-live:1|main:camera-app:1|ultrawide:camera-app:1|main:camera-video:1|ultrawide:camera-video:1) ;;
        *) echo "Use main or ultrawide with camera-probe 2/4, camera-app or camera-video" >&2; exit 1 ;;
    esac
    # The source overlay is materialized once per directory. Keep an older
    # rear tree and the opt-in diagnostic separate from regular camera boots.
    repo="$work/darwin-rear-fast"
    if [[ "${CEPHEUS_VENUS_PROBE:-0}" == 1 ]]; then
        repo="$work/darwin-rear-fast-venus"
    fi
    rear=--rear
fi
if [ ! -e "$repo" ]; then
    "$PYTHON3" "$here/prepare-darwin.py" --destination "$repo" $rear
    # This SDK already exists locally. xz is used only by the Linux download.
    # Resolve migcom outside the build PATH to avoid a loop on repeat builds.
    "$PYTHON3" - "$repo/kernel/deps/stage1.sh" <<'PY'
import sys
from pathlib import Path
p = Path(sys.argv[1])
s = p.read_text().replace("git curl tar xz make", "git curl tar make")
s = s.replace('for tool in mig migcom unifdef; do',
              'ln -sfn "$MIGCOM" "$D/host/bin/migcom"\n\tfor tool in mig unifdef; do')
p.write_text(s)
PY
fi
cd "$repo"
mkdir -p "$XNUDEPS/stage1"
deps="$top/xnu-12377-hakios-deps"
for name in AvailabilityVersions libdispatch libpthread; do
    if [ ! -e "$XNUDEPS/stage1/$name" ]; then
        cp -R "$deps/stage1/$name" "$XNUDEPS/stage1/"
    fi
done
sdk=MacOSX26.5.sdk
test -d "$deps/$sdk/System/Library/Frameworks/Kernel.framework/Headers/DriverKit"
if [ ! -e "$XNUDEPS/$sdk" ]; then ln -s "$deps/$sdk" "$XNUDEPS/$sdk"; fi
if [ ! -e "$XNU_SRC" ]; then
    if [ ! -e "$work/mirror" ]; then
        git clone -q --bare --local "$top/xnu-12377-hakios" "$work/mirror"
        git -C "$work/mirror" tag xnu-12377.121.6 upstream
    fi
    bash kernel/assemble.sh --from "$work/mirror" "$XNU_SRC"
fi
"$PYTHON3" "$here/gpu/prepare-native.py" "$XNU_SRC/bsd/dev/board/a640-native"
cc -Wall -Werror -I "$XNU_SRC/bsd/dev/board/a640-native" "$here/gpu/test-native.c" -o "$work/check-native"
"$work/check-native"
cc -std=c11 -O2 -Wall -Wextra -Werror -pedantic "$here/gpu/test-dcvs.c" -o "$work/check-dcvs"
"$work/check-dcvs"
if [[ "${DCVS:-0}" == [0456789] ]]; then
    "$PYTHON3" "$here/gpu/verify-bw-table.py" >"$work/bw-table.json"
    "$PYTHON3" "$here/gpu/test-blit-load.py"
    if [[ "${DCVS:-0}" == [56789] ]]; then
        "$PYTHON3" "$here/gpu/test-soak.py" "$repo"
        cc -std=c11 -O2 -Wall -Wextra -Werror "$here/gpu/test-bench.c" -o "$work/test-bench"
        "$work/test-bench"
    fi
    for test in test-bw-table test-bw-runtime; do
        cc -std=c11 -O2 -Wall -Wextra -Werror -I "$XNU_SRC/bsd/dev/board" "$here/gpu/$test.c" -o "$work/$test"
        "$work/$test"
    done
fi
bash kernel/build.sh -j"$JOBS" 2>&1 | tee "$work/build.log"
# On an up-to-date incremental build, xnumake can be completely silent.
# Keep the enclosing successful build log, including the exact Mach-O path
# and size, instead of an empty make transcript.
if [[ ! -s "$XNUDEPS/build.log" ]]; then
    kernel="$XNU_SRC/BUILD/obj/mach.development.bcm2837"
    grep -Fq "build.sh: kernel: $kernel ($(stat -Lf %z "$kernel") bytes)" "$work/build.log"
    cp "$work/build.log" "$XNUDEPS/build.log"
fi
staged_root="$(mktemp -d "$work/roots.XXXXXX")"
"$PYTHON3" "$here/prepare-bt.py" --out "$staged_root"
set -- "$XNU_SRC" "$XNUDEPS" --staged-root "$staged_root"
if [[ -n "$sensor" ]]; then set -- "$@" --camera-sensor "$sensor" --camera-af "${camera_af:-0}"; fi
if [[ "$profile" == faceid ]]; then
    "$PYTHON3" "$here/prepare-faceid.py" --out "$staged_root"
    set -- "$@" --faceid
elif [[ "$profile" == camera-live ]]; then
    set -- "$@" --camera-live
elif [[ "$profile" == camera-app ]]; then
    set -- "$@" --camera-app
elif [[ "$profile" == camera-video ]]; then
    set -- "$@" --camera-video
elif [[ "$profile" == camera-probe ]]; then
    set -- "$@" --camera-probe "$camera_level"
    if [[ -n "$camera_seconds" ]]; then
        set -- "$@" --camera-seconds "$camera_seconds"
    fi
fi
if [[ "${DCVS:-0}" == 2 ]]; then set -- "$@" --touch --sweep; fi
if [[ "${DCVS:-0}" == 3 ]]; then set -- "$@" --touch --boost; fi
if [[ "${DCVS:-0}" == 4 ]]; then set -- "$@" --bandwidth; fi
if [[ "${DCVS:-0}" == 5 ]]; then set -- "$@" --bench; fi
if [[ "${DCVS:-0}" == 6 ]]; then set -- "$@" --ui-only; fi
if [[ "${DCVS:-0}" == 7 ]]; then set -- "$@" --physical; fi
if [[ "${DCVS:-0}" == 8 ]]; then set -- "$@" --locked; fi
if [[ "${DCVS:-0}" == 9 ]]; then set -- "$@" --long-load; fi
if [[ -n "$out" ]]; then set -- "$@" --out "$out"; fi
"$PYTHON3" "$packer" "$@"

