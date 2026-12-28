#!/bin/bash
# Host checks only. Run the existing fault-injection suite against both builds.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
cd "$here/../../.."
kit=${1:?expected absolute path to the live widget kit}
guard=build/cepheus-a640-vayu-port/offline-20261213/restore-guard
scratch=$(mktemp -d)
trap 'rm -rf "$scratch"' EXIT
cmp "$kit/diagnostic-source/var_store.c" init/var_store.c
key=$(python3 - "$kit/diagnostic-source/widget-resources-24B156.json" <<'PY'
import hashlib, json, sys
with open(sys.argv[1]) as f:
    inventory = json.load(f)
digest = hashlib.sha256(json.dumps(inventory['files'], sort_keys=True, separators=(',', ':')).encode()).hexdigest()
assert digest == inventory['launchservices_overlay_id']
print(digest)
PY
)
sed -n '/^#define IMAGE_ID /,/^enum { ENT_DIR =/p' init/var_store.c | sed '$d' > "$scratch/widget-store.inc"
flags=(-std=gnu11 -Wall -Wextra -Werror -O1 "-fsanitize=address,undefined" -fno-sanitize-recover=all -fno-omit-frame-pointer)
for mode in original overlay; do
    if [[ "$mode" = overlay ]]; then flags+=("-DHAKIOS_LS_OVERLAY_ID=\"$key\""); fi
    echo "Testing $mode"
    clang "${flags[@]}" -I"$scratch" "$here/test-widget-store.c" -o "$scratch/identity"
    "$scratch/identity"
    clang "${flags[@]}" -Wno-unused-parameter -Wno-unused-variable -Wno-unused-but-set-variable \
        -Iinit -Ilib/libmini "$guard/restore-host.c" -o "$scratch/restore-host"
    count=0
    for scenario in $(sed -n 's/^for case_name in \(.*\); do$/\1/p' "$guard/test-restore.sh"); do
        "$scratch/restore-host" "$scenario"
        count=$((count+1))
    done
    [[ $count -ge 41 ]]
    echo "$count archive checks passed in $mode"
done
