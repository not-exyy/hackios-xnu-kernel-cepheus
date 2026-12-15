#!/bin/bash
# Build a UFS test kit for physical cepheus keys; never flash the device.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
WORK=$(cd "$HERE/../.." && pwd)
REPO=$WORK
OUT=${1:-$REPO/build/cepheus-24B156-ufs-buttons}
SEED=$REPO/build/cepheus-24B156-ufs-usb
export DEVELOPER_DIR=${DEVELOPER_DIR:-/Applications/Xcode-beta.app/Contents/Developer}
: "${USERLAND_SDK:?Set USERLAND_SDK to an iPhoneOS 16.5 SDK directory}"
KERNEL_SDK=${KERNEL_SDK:-$(/usr/bin/xcrun --sdk iphoneos --show-sdk-path)}
python3 - "$OUT" "$SEED" "$USERLAND_SDK" <<'PY'
import hashlib, json, pathlib, sys
out, seed, sdk = map(pathlib.Path, sys.argv[1:])
if out.exists() and any(out.iterdir()):
    raise SystemExit(f'Choose an empty build directory: {out}')
assert sdk.is_dir()
assert hashlib.sha256((seed/'root.apfs').read_bytes()).hexdigest() == '7a9cefeb3c75ae6f162bc10d741816549b67e85cf8d7eab71fc5f489bfe75f4d'
proof=json.loads((seed/'ufs-install-proof.json').read_text())
assert proof['readback_matches'] and proof['gpt_unchanged_after_write']
PY
mkdir -p "$OUT"
OUT=$(cd "$OUT" && pwd)
cd "$REPO"
DARWIN_SDK="$KERNEL_SDK" KCONFIG_FRAGMENTS=bringup kernel/build.sh > "$OUT/kernel-build.log" 2>&1
(source kernel/env.sh; cp "$XNU_SRC/BUILD/obj/mach.development.bcm2837" "$OUT/kernel.macho")
cat > "$OUT/sign-library.sh" <<'SH'
#!/bin/sh
set -eu
[ "$#" = 2 ] && [ "$1" = -S ] || exit 2
exec /usr/bin/codesign --force --sign - --timestamp=none "$2"
SH
chmod +x "$OUT/sign-library.sh"
export IOS=$WORK/firmware/ios27-24B156
export OBJ=$OUT/obj DARWIN_SDK=$USERLAND_SDK DARWIN_LD=/usr/bin/ld LDID=$OUT/sign-library.sh
BUILD=24B156 PRODUCT=iPhone12,1 bash darwin/userland/inj26.sh > "$OUT/libraries-build.log" 2>&1
for name in libhakios.dylib libhakios-sb.dylib; do
    /usr/bin/codesign --verify --strict "$OBJ/$name"
done
# The optional command-line test tool uses the same button IDs as the physical driver.
source darwin/userland/env.sh
$DYN -o "$OBJ/rwtouch" "$US/src/rwtouch.c"
pac_strip "$OBJ/rwtouch"
"$LDID" -S "$OBJ/rwtouch"
/usr/bin/codesign --verify --strict "$OBJ/rwtouch"
python3 - "$HERE" "$SEED" "$OUT" <<'PY'
import hashlib, importlib.util, json, pathlib, shutil, sys, tempfile
here, seed, out=map(pathlib.Path,sys.argv[1:])
spec=importlib.util.spec_from_file_location('clock_root',here/'prepare-clock-root.py')
module=importlib.util.module_from_spec(spec);spec.loader.exec_module(module)
original=module.read_root(seed/'root.apfs');entries=original.copy()
for path, name in (('/lib/libhakios.dylib','libhakios.dylib'),
                   ('/lib/libhakios-sb.dylib','libhakios-sb.dylib'),('/bin/rwtouch','rwtouch')):
    entries[path]=entries[path]._replace(data=(out/'obj'/name).read_bytes())
with tempfile.TemporaryDirectory(dir=out) as temp:
    module.write_root(entries,pathlib.Path(temp),out/'root.apfs')
assert module.read_root(out/'root.apfs')==entries
changed=[p for p in entries if entries[p]!=original[p]]
assert all(p in ('/lib/libhakios.dylib','/lib/libhakios-sb.dylib','/bin/rwtouch') for p in changed)
for name in ('flashboot.apfs','identity.bin','platform.bin','cepheus-ufs-loader.img',
             'gpt-install.bin','ufs-install-proof.json','boot-ufs.py'):
    shutil.copy2(seed/name,out/name)
words=(seed/'bootargs.txt').read_text().split();assert words.count('buttons=0')==1
words[words.index('buttons=0')]='buttons=1'
words.append('button_actions=1')
(out/'bootargs.txt').write_text(' '.join(words)+'\n')
def sha(p):return hashlib.sha256(p.read_bytes()).hexdigest()
manifest={'ufs_read_only':True,'changed_root_paths':changed,'buttons_enabled':True,
          'source_system_sha256':json.loads((out/'ufs-install-proof.json').read_text())['readback_sha256'],
          'files':{p.name:{'bytes':p.stat().st_size,'sha256':sha(p)} for p in out.iterdir() if p.is_file()}}
(out/'manifest.json').write_text(json.dumps(manifest,indent=2)+'\n')
print(f'Buttons UFS kit prepared: {out}')
PY
7zz t "$OUT/root.apfs" > "$OUT/root-verify.log"
