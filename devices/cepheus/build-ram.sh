#!/bin/bash
# Build a local RAM-boot kit from this workspace's prepared 24B156 files.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
WORK=$(cd "$HERE/../.." && pwd)
REPO=$WORK
IOS=$WORK/firmware/ios27-24B156
OUT=${OUT:-$REPO/build/cepheus-24B156-ram}
SYSTEM_IMAGE=${SYSTEM_IMAGE:-$IOS/springboard/system27-24B156-setup.apfs}
ROOT_SEED=${ROOT_SEED:-$REPO/build/cepheus-ram/ios27-24B156-cpus8-native-touch-manual.apfs}
export RAM_UI_DEMO=${RAM_UI_DEMO:-0}
[[ "$RAM_UI_DEMO" = 0 || "$RAM_UI_DEMO" = 1 ]] || { echo 'RAM_UI_DEMO must be 0 or 1' >&2; exit 2; }
export DEVELOPER_DIR=${DEVELOPER_DIR:-/Applications/Xcode-beta.app/Contents/Developer}
export DARWIN_SDK=${DARWIN_SDK:?Set DARWIN_SDK to the existing iPhoneOS16.5.sdk directory}
export DARWIN_LD=${DARWIN_LD:-/usr/bin/ld}
export IOS
mkdir -p "$OUT"
OUT=$(cd "$OUT" && pwd)
export OBJ=$OUT/obj
mkdir -p "$OBJ"
cd "$REPO"

# Fail before building if the prepared inputs do not match this recipe.
python3 - "$IOS" "$SYSTEM_IMAGE" "$ROOT_SEED" "$DARWIN_SDK" <<'PY'
import pathlib, plistlib, sys
ios, system, seed, sdk = map(pathlib.Path, sys.argv[1:])
manifest = plistlib.loads((ios / 'BuildManifest.plist').read_bytes())
assert manifest['ProductBuildVersion'] == '24B156', 'This recipe requires 24B156'
assert 'iPhone12,1' in manifest['SupportedProductTypes'], 'This recipe requires iPhone12,1 files'
assert seed.is_file() and sdk.is_dir(), 'Missing root seed or SDK'
assert 0 < system.stat().st_size <= 3556769792, 'System image exceeds the measured cepheus RAM window'
sys.path.insert(0, 'tools/apfs')
import apfs
c = apfs.Container(str(system))
v = apfs.pick_volume(c, None)
for name in ('/sbin/launchd', '/sbin/launchd.darwin', '/sbin/fsck',
             '/System/Library/CoreServices/SpringBoard.app/SpringBoard',
             '/Applications/Setup.app/Setup', '/Applications/PreBoard.app/PreBoard'):
    assert v.lookup(name), f'Missing system component: {name}'
c.close()
print('Inputs: 24B156, iPhone12,1, stock Setup; system image fits the RAM window')
PY

export KCONFIG_FRAGMENTS=bringup
kernel/build.sh > "$OUT/kernel-build.log" 2>&1
(source kernel/env.sh; cp "$XNU_SRC/BUILD/obj/mach.development.bcm2837" "$OUT/kernel.macho")
IDENTITY="$IOS/DeviceTree.bin" LOADER_CFLAGS=-DHAKIOS_PERSIST_LOGS=0 \
    arch/arm64/boot/build.sh > "$OUT/loader-build.log" 2>&1
cp arch/arm64/boot/loader.efi "$OUT/loader.efi"

# inj26 only needs ldid's '-S FILE' form. Use native ad-hoc signing on macOS.
cat > "$OUT/sign-library.sh" <<'SH'
#!/bin/sh
set -eu
[ "$#" = 2 ] && [ "$1" = -S ] || { echo 'Expected -S FILE' >&2; exit 2; }
exec /usr/bin/codesign --force --sign - --timestamp=none "$2"
SH
chmod +x "$OUT/sign-library.sh"
export LDID=$OUT/sign-library.sh
BUILD=24B156 PRODUCT=iPhone12,1 bash darwin/userland/inj26.sh > "$OUT/libraries-build.log" 2>&1
for library in "$OBJ"/*.dylib; do
    /usr/bin/codesign --verify --strict "$library"
done
# shellcheck source=../../darwin/userland/env.sh
source darwin/userland/env.sh
$DYN -o "$OBJ/rwtouch" "$US/src/rwtouch.c"
pac_strip "$OBJ/rwtouch"
"$LDID" -S "$OBJ/rwtouch"

# Preserve the prepared init and var template, replacing libraries and rwtouch with fresh builds.
# Extract into a new directory so earlier experiments stay available.
ROOT_TREE=$(mktemp -d "$OUT/root-tree.XXXXXX")
python3 - "$ROOT_SEED" "$ROOT_TREE" "$OBJ" <<'PY'
import datetime, os, pathlib, plistlib, shutil, sys
sys.path.insert(0, 'tools/apfs')
import apfs
c = apfs.Container(sys.argv[1])
v = apfs.pick_volume(c, None)
root = pathlib.Path(sys.argv[2])
# mktemp creates 0700; the volume root must retain the seed's traversal permissions.
root.chmod(v.inode(apfs.ROOT_DIR_INO_NUM).mode & 0o7777)
for path, _, fid, _ in apfs.walk(v, apfs.ROOT_DIR_INO_NUM):
    parts = pathlib.PurePosixPath(path).parts
    assert '..' not in parts, 'Unsafe seed path'
    dest = root.joinpath(*[p for p in parts if p != '/'])
    inode = v.inode(fid)
    if inode.is_dir:
        dest.mkdir(parents=True, exist_ok=True)
    elif inode.is_link:
        dest.symlink_to(os.fsdecode(inode.symlink_target_bytes()))
    elif inode.is_reg:
        dest.parent.mkdir(parents=True, exist_ok=True)
        dest.write_bytes(inode.contents())
    else:
        raise ValueError(f'Unsupported seed entry: {path}')
    if not inode.is_link:
        dest.chmod(inode.mode & 0o7777)
c.close()
obj = pathlib.Path(sys.argv[3])
for lib in obj.glob('*.dylib'):
    shutil.copy2(lib, root / 'lib' / lib.name)
shutil.copy2(obj / 'rwtouch', root / 'bin/rwtouch')
(root / 'etc/rc').write_text('# Hand PID 1 to the original Darwin launchd.\nexec /sbin/launchd.darwin\n')
# No synthetic gestures, network waits or background jobs in this interactive kit.
(root / 'etc/rc.jobs').write_text('# Interactive RAM boot; no automatic test jobs.\n')
if os.environ['RAM_UI_DEMO'] == '1':
    # Match root26-darwin.sh's prepared local setup preferences, absent from the old seed.
    buddy = root / 'var/mobile/Library/Preferences/com.apple.purplebuddy.plist'
    template = pathlib.Path('userland/userland/var/mobile/Library/Preferences/com.apple.purplebuddy.plist')
    state = plistlib.loads(template.read_bytes())
    state.update(SetupDone=True, SetupFinishedAllSteps=True, SetupVersion=99, ForceNoBuddy=True,
                 SetupState='SetupUsingAssistant', SetupLastExit=datetime.datetime(2026, 10, 1))
    buddy.parent.mkdir(parents=True, exist_ok=True)
    buddy.write_bytes(plistlib.dumps(state, fmt=plistlib.FMT_BINARY))
    buddy.chmod(0o644)
    # RAM-only UI bring-up: no synthetic temperature readings or watchdog crash loop.
    pref = root / 'var/db/com.apple.xpc.launchd/disabled.plist'
    pref.parent.mkdir(parents=True, exist_ok=True)
    pref.write_bytes(plistlib.dumps({'com.apple.watchdogd': True}))
    pref.chmod(0o644)
    skeleton = root / 'etc/var.skel'
    skeleton.write_text(skeleton.read_text() +
        '\nf\t644\t0\t0\t/private/var/db/com.apple.xpc.launchd/disabled.plist\t/var/db/com.apple.xpc.launchd/disabled.plist\n')
    (root / 'etc/rc').write_text('/hakios/bin/rwtouch wait 115 flick 0.5 0.99 0.5 0.2 220 &\nexec /sbin/launchd.darwin\n')
PY
python3 tools/apfs/mkapfs.py -z -o "$OUT/root.apfs" "hakios=$ROOT_TREE" > "$OUT/root-build.log"
python3 - "$OUT/root.apfs" <<'PY'
import sys
sys.path.insert(0, 'tools/apfs')
import apfs
c = apfs.Container(sys.argv[1])
v = apfs.pick_volume(c, None)
for path in ('/', '/lib', '/lib/libhakios-sb.dylib', '/lib/libhakios-backlight.dylib',
             '/lib/libhakios-brightness.dylib'):
    hit = v.lookup(path)
    assert hit, f'Missing root image path: {path}'
    inode = v.inode(hit[0])
    required = 5 if inode.is_dir else 4
    assert inode.mode & required == required, f'Mobile cannot access /hakios{path}: mode {inode.mode:o}'
c.close()
PY
7zz t "$OUT/root.apfs" > "$OUT/root-7zip-check.log"

python3 arch/arm64/boot/mkidentity.py --blob "$OUT/identity.bin" "$IOS/DeviceTree.bin"
printf 'cepheus\0' > "$OUT/platform.bin"
python3 arch/arm64/boot/mkpayload.py -o "$OUT/loader.xnup" \
    "loader.efi=$OUT/loader.efi" "platform=$OUT/platform.bin" --usb
python3 arch/arm64/boot/mkboot.py --board cepheus -p "$OUT/loader.xnup" -o "$OUT/cepheus-loader-ram.img"
python3 "$WORK/references/hakios-vayu/uefi/verify-bootimg.py" "$OUT/cepheus-loader-ram.img" \
    --fd firmware/cepheus/uefi/SILICIUM_UEFI.fd --dtb firmware/cepheus/uefi/device-tree.dtb \
    --platform cepheus > "$OUT/boot-image-check.log"

# QuartzCore's asynchronous LayerHost path aborts in push_surface after opening Setup.
# This process-local switch passed the same late-gesture test on the Mi 9.
ARGS='-v systrace=0 cpus=8 gpu=0 metal=0 wifi=0 modem=0 cpufreq=0 ddr=0 adsp=0 sound=0 cam=0 haptic=0 sensors=0 backlight=0 touchscreen=1 buttons=0 battery=0 rd=md0 ufs=0 ufs_native=0 ufs_write=0 vtimer_intid=19 var_store=0 verify_launchd_cache=1 software_watchdog=1 autounlock=0 exec_env=backboardd:CA_DISABLE_ASYNCHRONOUS=1'
if [ "$RAM_UI_DEMO" = 1 ]; then
    ARGS=${ARGS/software_watchdog=1/software_watchdog=0}
fi
printf '%s\n' "$ARGS" > "$OUT/bootargs.txt"
python3 arch/arm64/boot/mkpayload.py -o "$OUT/kernel.xnup" \
    "kernel=$OUT/kernel.macho" "ramdisk=$OUT/root.apfs" "identity=$OUT/identity.bin" \
    "platform=$OUT/platform.bin" --cmdline "loader_return_after=300 $ARGS"
ln -sfn "$SYSTEM_IMAGE" "$OUT/system.apfs"
printf '%s\n' "$ROOT_TREE" > "$OUT/root-tree-path.txt"
cp "$HERE/boot-ram.sh" "$OUT/boot-ram.sh"
chmod +x "$OUT/boot-ram.sh"
python3 - "$OUT" "$REPO" "$ROOT_SEED" <<'PY'
import hashlib, json, os, pathlib, subprocess, sys
out, repo, seed = map(pathlib.Path, sys.argv[1:])
files = ['kernel.macho', 'loader.efi', 'root.apfs', 'identity.bin',
         'platform.bin', 'loader.xnup', 'kernel.xnup', 'cepheus-loader-ram.img',
         'system.apfs', 'bootargs.txt', 'boot-ram.sh']
def digest(path):
    h = hashlib.sha256()
    with path.open('rb') as f:
        for data in iter(lambda: f.read(1024 * 1024), b''):
            h.update(data)
    return h.hexdigest()
metadata = {name: {'bytes': (out / name).stat().st_size, 'sha256': digest(out / name)} for name in files}
(out / 'SHA256SUMS').write_text(''.join(f"{entry['sha256']}  {name}\n" for name, entry in metadata.items()))
(out / 'manifest.json').write_text(json.dumps({
    'board': 'cepheus', 'build': '24B156', 'product': 'iPhone12,1',
    'upstream_commit': subprocess.check_output(['git', '-C', str(repo), 'rev-parse', 'HEAD'], text=True).strip(),
    'upstream_has_local_changes': True, 'root_seed': str(seed),
    'system_source': str((out / 'system.apfs').resolve()),
    'system_rebuilt': False, 'kernel_and_libraries_rebuilt': True,
    'setup': '24B156 local port profile; runtime method ABI checks',
    'ram_ui_demo': os.environ['RAM_UI_DEMO'] == '1',
    'watchdogd_disabled_in_ram': os.environ['RAM_UI_DEMO'] == '1',
    'hardware_test_this_build': False, 'files': metadata,
}, ensure_ascii=False, indent=2) + '\n')
PY
printf '\nRAM-boot kit: %s\n' "$OUT"
