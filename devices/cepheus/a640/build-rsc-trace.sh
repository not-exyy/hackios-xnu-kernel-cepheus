#!/bin/bash
# Rebuild only the isolated DRV2 diagnostic RAM loader.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
base=$(cd "$here/../../../build/cepheus-a640-uboot-ro" && pwd)
dest=${1:?usage: build-rsc-trace.sh NEW_DIRECTORY [--preflight|--lease|--vayu-clock|--vayu-smmu|--vayu-gmu|--vayu-zap|--vayu-cp|--native-owner]}
mode=${2:-}
provider_mode=$mode
case "$mode" in
    '') rx2_mode=rsc-trace ;;
    --preflight) rx2_mode=rsc-trace ;;
    --lease) rx2_mode=arc-hold ;;
    --vayu-clock) provider_mode=--lease; rx2_mode=vayu-clock ;;
    --vayu-smmu) provider_mode=--lease; rx2_mode=vayu-smmu ;;
    --vayu-gmu) provider_mode=--lease; rx2_mode=vayu-gmu ;;
    --vayu-zap) provider_mode=--lease; rx2_mode=vayu-zap ;;
    --vayu-cp) provider_mode=--lease; rx2_mode=vayu-cp ;;
    --native-owner) provider_mode=--lease; rx2_mode=native-owner ;;
    *) exit 2 ;;
esac
mkdir "$dest"
dest=$(cd "$dest" && pwd)
provider=$dest/provider

bash "$base/rebuild.sh" "$base/src" "$provider"
python3 "$base/verify.py" "$provider/out"
python3 "$here/prepare-rsc-trace.py" uboot "$provider/src" ${provider_mode:+"$provider_mode"}
export SOURCE_DATE_EPOCH=1783381843 KBUILD_BUILD_USER=hakios KBUILD_BUILD_HOST=local LC_ALL=C
"${MAKE:-gmake}" -C "$provider/src" -s O="$provider/out" CROSS_COMPILE="${CROSS_COMPILE:-aarch64-elf-}" \
    cmd_check_local_export=true NO_SDL=1 -j"${JOBS:-10}" all > "$provider/trace-build.log" 2>&1
cmp "$provider/out/.config" "$base/out/.config"
cmp "$provider/out/u-boot.dtb" "$base/out/u-boot.dtb"
python3 "$base/test-policy.py" "$provider/src" > "$provider/host-policy.log"
bash "$here/build-npa-loader.sh" "$dest/rx2" "$rx2_mode"

python3 - "$dest" "$mode" <<'PY'
import hashlib
import json
from pathlib import Path
import sys
import uuid

dest = Path(sys.argv[1])
provider = dest / 'provider'
guid = uuid.UUID('16b04d71-6bb8-4419-9ecb-dfa4b457e814').bytes_le
if any(guid not in p.read_bytes() for p in (dest / 'rx2/loader.efi', provider / 'out/u-boot.bin')):
    raise SystemExit('DRV2 table GUID differs between provider and RX2')
files = {}
for name in ('out/u-boot.bin', 'out/u-boot.dtb', 'out/.config', 'trace-build.log', 'host-policy.log'):
    data = (provider / name).read_bytes()
    files[name] = dict(bytes=len(data), sha256=hashlib.sha256(data).hexdigest())
variant = 'cepheus-uboot-readonly-rsc-' + (sys.argv[2].removeprefix('--') or 'trace')
(provider / 'manifest.json').write_text(json.dumps(dict(variant=variant, policy=dict(mode='read-only'), files=files), indent=2) + '\n')
PY

provider_sha=$(shasum -a 256 "$provider/manifest.json" | cut -d ' ' -f 1)
rx2_sha=$(shasum -a 256 "$dest/rx2/loader.efi" | cut -d ' ' -f 1)
args=(--provider-manifest "$provider/manifest.json" --provider-manifest-sha256 "$provider_sha"
      --rx2 "$dest/rx2/loader.efi" --rx2-sha256 "$rx2_sha" "$dest/cepheus-rsc-trace.img")
python3 "$here/build-uboot-rx2.py" "${args[@]}" > "$dest/image.log"
python3 "$here/build-uboot-rx2.py" "${args[@]}" --verify
