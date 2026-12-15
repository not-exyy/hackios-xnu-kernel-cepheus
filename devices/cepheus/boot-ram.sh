#!/bin/bash
# Run explicitly on the host with the Mi 9 already in Fastboot or HakiOS loader.
set -euo pipefail
KIT=$(cd "$(dirname "$0")" && pwd)
cd "$KIT"
for name in cepheus-loader-ram.img kernel.macho root.apfs identity.bin platform.bin system.apfs bootargs.txt; do
    [ -s "$name" ] || { echo "Missing kit file: $KIT/$name" >&2; exit 1; }
done
command -v fastboot >/dev/null
command -v python3 >/dev/null
SECS=${SECS:-300}
[[ "$SECS" =~ ^[0-9]+$ ]] || { echo 'SECS must be a nonnegative integer' >&2; exit 2; }
SERIAL=${FASTBOOT_SERIAL:-}
if [ -z "$SERIAL" ]; then
    SERIAL=$(fastboot devices | awk 'NF {print $1}')
    [ -n "$SERIAL" ] && [ "$(printf '%s\n' "$SERIAL" | wc -l | tr -d ' ')" = 1 ] || {
        echo 'Connect one device in Fastboot, or set FASTBOOT_SERIAL.' >&2; exit 1;
    }
fi
fb() { fastboot -s "$SERIAL" "$@"; }
product=$(fb getvar product 2>&1)
case "$product" in
*'product: cepheus'*)
    fb boot cepheus-loader-ram.img
    SERIAL=xnuloader
    found=0
    for ((attempt=0; attempt<60; attempt++)); do
        if fb getvar product 2>&1 | grep -q 'product: xnuloader'; then found=1; break; fi
        sleep 1
    done
    [ "$found" = 1 ] || { echo 'HakiOS USB loader did not appear.' >&2; exit 1; }
    ;;
*'product: xnuloader'*) ;;
*) echo "Expected cepheus or xnuloader, got: $product" >&2; exit 1 ;;
esac
fb getvar board 2>&1 | grep -q 'board: cepheus' || {
    echo 'The running loader is not configured for cepheus.' >&2; exit 1;
}
python3 - "$SECS" <<'PY'
import pathlib, struct, sys, time
def entry(name, data):
    return struct.pack('<16sII', name.encode(), len(data), 0) + data + bytes(-len(data) % 16)
args = f'loader_return_after={sys.argv[1]} epoch={int(time.time())} ' + pathlib.Path('bootargs.txt').read_text().strip()
body = b''.join(entry(name, pathlib.Path(file).read_bytes()) for name, file in
                [('kernel', 'kernel.macho'), ('ramdisk', 'root.apfs'), ('identity', 'identity.bin'), ('platform', 'platform.bin')])
body += entry('cmdline', args.encode() + b'\0') + bytes(24)
pathlib.Path('run.xnup').write_bytes(struct.pack('<4sI', b'XNUP', len(body)) + body)
PY
fb oem ramdisk
fb stage system.apfs
fb stage run.xnup
fb oem run
printf 'RAM boot started; return timer: %s seconds.\n' "$SECS"
printf 'After return: fastboot -s %s oem log\n' "$SERIAL"
printf 'Then: fastboot -s %s get_staged kernel.log\n' "$SERIAL"
