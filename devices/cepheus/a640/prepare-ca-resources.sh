#!/bin/bash
# Build RAM-only read-only resource helpers, with a pinned stock CoreImage table.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../../.." && pwd)
out=${1:?usage: prepare-ca-resources.sh NEW_DIRECTORY}
icon=${A640_ICONRENDERING_RESOURCES:-0}
ringtones=${A640_RINGTONE_MANIFEST:-}
if [[ "$icon" != 0 && "$icon" != 1 ]]; then
    echo "Expected A640_ICONRENDERING_RESOURCES=0 or 1" >&2
    exit 2
fi
mkdir "$out"
out=$(cd "$out" && pwd)
export DEVELOPER_DIR=${DEVELOPER_DIR:-/Applications/Xcode-beta.app/Contents/Developer}
python3 - "$here" "$out" "$icon" "$ringtones" <<'PY'
import json,sys
from pathlib import Path
here,out=map(Path,sys.argv[1:3])
tables = [('coreimage', 'ci_files', here/'coreimage-resources-24B156.json')]
if sys.argv[3] == '1':
    tables.append(('iconrendering', 'icon_files', here/'iconrendering-resources-24B156.json'))
if sys.argv[4]:
    tables.append(('ringtones', 'ringtone_files', Path(sys.argv[4])))
for name, symbol, inventory in tables:
    files = json.loads(inventory.read_text())['files']
    (out / f'native-ca-{name}-table.h').write_text(
        '/* Generated from the pinned stock 24B156 inventory. */\n'
        f'static const struct resource_file {symbol}[] = {{\n'
        + ''.join('{'+json.dumps(path)+', '+json.dumps(row['sha256'])+'},\n' for path,row in files.items())
        + '};\n')
PY
sdk="$root/firmware/tools/theos-sdks/iPhoneOS16.5.sdk"
defines=(-DA640_COREIMAGE_RESOURCES=1)
if [[ "$icon" == 1 ]]; then
    defines+=(-DA640_ICONRENDERING_RESOURCES=1)
fi
if [[ -n "$ringtones" ]]; then
    defines+=(-DA640_RINGTONE_RESOURCES=1)
fi
xcrun clang -arch arm64e -isysroot "$sdk" -mios-version-min=16.0 -O2 -Wall -Wextra -Werror -Wno-deprecated-declarations "${defines[@]}" -I"$out" "$here/native-ca-resources.c" -o "$out/ca-resources"
xcrun clang -arch arm64e -isysroot "$sdk" -mios-version-min=16.0 -O2 -Wall -Wextra -Werror "$here/native-ca-load-probe.c" -o "$out/ca-load-probe"
for name in ca-resources ca-load-probe; do
    "$root/arch/arm64/tools/pacstrip" macho "$out/$name" "$out/$name.stripped" > /dev/null
    mv "$out/$name.stripped" "$out/$name"
    if [[ "$name" = ca-resources ]]; then
        "$root/firmware/tools/ldid-procursus8/ldid" -S"$here/native-ca-resources.entitlements" "$out/$name"
    else
        "$root/firmware/tools/ldid-procursus8/ldid" -S "$out/$name"
    fi
    python3 "$here/metal-air-manifest.py" --verify-pages "$out/$name" > "$out/$name-signature.json"
done
python3 - "$here" "$out" "$icon" <<'PY'
import hashlib,json,sys
from pathlib import Path
here,out=map(Path,sys.argv[1:3])
files=[here/n for n in ('native-ca-resources.c','native-ca-resources.entitlements','native-ca-load-probe.c','coreimage-resources-24B156.json','prepare-ca-resources.sh')]+list(out.glob('*'))
if sys.argv[3] == '1':
    files.append(here/'iconrendering-resources-24B156.json')
(out/'build-manifest.json').write_text(json.dumps({str(p):{'bytes':p.stat().st_size,'sha256':hashlib.sha256(p.read_bytes()).hexdigest()} for p in files if p.is_file()},indent=2)+'\n')
PY
