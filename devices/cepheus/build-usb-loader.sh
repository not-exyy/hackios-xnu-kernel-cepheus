#!/bin/bash
# Rebuild only the RAM-loaded command server. Reuse the verified UFS firmware and OS.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
WORK=$(cd "$HERE/../.." && pwd)
REPO=$WORK
OUT=${1:-$REPO/build/cepheus-usb-recovery}
KIT=${2:-$REPO/build/cepheus-24B156-ufs-usb}
SEED=$REPO/build/cepheus-24B156-ufs-clock
FD=$REPO/build/cepheus-ufs-ram/SILICIUM_UEFI.fd
export IDENTITY=$WORK/firmware/ios27-24B156/DeviceTree.bin
export LOADER_CFLAGS=-DHAKIOS_PERSIST_LOGS=0
python3 - "$OUT" "$KIT" "$FD" "$SEED" <<'PY'
import hashlib, json, pathlib, sys
out, kit, fd, seed = map(pathlib.Path, sys.argv[1:])
for path in (out, kit):
    if path.exists() and any(path.iterdir()):
        raise SystemExit(f'Choose an empty output directory: {path}')
assert hashlib.sha256(fd.read_bytes()).hexdigest() == '24783bb0db5a21a8680f93022f76083150d645638c6cfcaef7815aa772e32f4c'
proof = json.loads((seed/'ufs-install-proof.json').read_text())
assert proof['readback_matches'] and proof['gpt_unchanged_after_write']
assert hashlib.sha256((seed/'root.apfs').read_bytes()).hexdigest() == '7a9cefeb3c75ae6f162bc10d741816549b67e85cf8d7eab71fc5f489bfe75f4d'
print('Verified UFS firmware, installed System proof and solid-clock RAM root.')
PY
mkdir -p "$OUT/uefi" "$KIT"
OUT=$(cd "$OUT" && pwd)
KIT=$(cd "$KIT" && pwd)
cd "$REPO"
arch/arm64/boot/build.sh > "$OUT/loader-build.log" 2>&1
cp arch/arm64/boot/loader.efi "$OUT/loader.efi"
cp "$FD" "$OUT/uefi/SILICIUM_UEFI.fd"
cp firmware/cepheus/uefi/BootShim.bin firmware/cepheus/uefi/device-tree.dtb "$OUT/uefi/"
cp "$SEED/platform.bin" "$OUT/platform.bin"
python3 arch/arm64/boot/mkpayload.py -o "$OUT/loader.xnup" \
    "loader.efi=$OUT/loader.efi" "platform=$OUT/platform.bin" --usb
python3 arch/arm64/boot/mkboot.py --board cepheus --uefi "$OUT/uefi" \
    --payload "$OUT/loader.xnup" --output "$OUT/cepheus-ufs-loader.img"
python3 "$WORK/references/hakios-vayu/uefi/verify-bootimg.py" "$OUT/cepheus-ufs-loader.img" \
    --fd "$FD" --dtb firmware/cepheus/uefi/device-tree.dtb --platform cepheus > "$OUT/boot-verify.log"
python3 - "$SEED" "$OUT" "$KIT" "$REPO" <<'PY'
import hashlib, json, pathlib, shutil, sys
seed, out, kit, repo = map(pathlib.Path, sys.argv[1:])
for name in ('kernel.macho','root.apfs','flashboot.apfs','identity.bin','platform.bin',
             'bootargs.txt','gpt-install.bin','ufs-install-proof.json'):
    shutil.copy2(seed/name, kit/name)
shutil.copy2(out/'cepheus-ufs-loader.img', kit/'cepheus-ufs-loader.img')
shutil.copy2(repo/'devices/cepheus/boot-ufs.py', kit/'boot-ufs.py')
def sha(path): return hashlib.sha256(path.read_bytes()).hexdigest()
files={p.name:{'bytes':p.stat().st_size,'sha256':sha(p)} for p in kit.iterdir() if p.is_file()}
sources={str(p.relative_to(repo)):sha(p) for p in (repo/'arch/arm64/boot/src').glob('*.c')}
manifest={'ram_only_loader':True,'partition_writes':False,'files':files,'loader_sources':sources,
          'system_sha256':json.loads((kit/'ufs-install-proof.json').read_text())['readback_sha256']}
(kit/'manifest.json').write_text(json.dumps(manifest,indent=2)+'\n')
print(f'Prepared RAM loader: {kit}')
PY
