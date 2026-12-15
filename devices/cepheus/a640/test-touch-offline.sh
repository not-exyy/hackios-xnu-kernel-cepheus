#!/bin/bash
# Run the real FTM5 decoder and I2C model under host sanitizers, without USB.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
repo=$(cd "$here/../../.." && pwd)
out=${1:?usage: test-touch-offline.sh NEW_DIRECTORY}
mkdir "$out"
out=$(cd "$out" && pwd)
cp -R "$repo/workbench/fakekernel" "$out/fakekernel"
mkdir -p "$out/fakekernel/sys/board"
cp "$repo/include/board/input.h" "$out/fakekernel/sys/board/input.h"
if [[ $(uname -s) = Darwin ]]; then
    # These FIFO tests do not create or wait on fake-kernel threads. Darwin
    # supplies user_ssize_t but not sys/sysmacros.h or condattr_setclock.
    python3 - "$out/fakekernel" <<'PY'
from pathlib import Path
import sys
p = Path(sys.argv[1])
h = p/'fakekernel.h'
h.write_text(h.read_text().replace('#include <sys/sysmacros.h>\n', '').replace('typedef long user_ssize_t;\n', ''))
c = p/'fakekernel.c'
c.write_text(c.read_text().replace('\tpthread_condattr_setclock(&attributes, CLOCK_MONOTONIC);\n', ''))
(p/'sys/errno.h').write_text('#include_next <sys/errno.h>\n')
PY
fi
${CC:-cc} -std=gnu11 -Wall -Wextra -Wno-unknown-pragmas -Wno-unused-parameter \
    -O1 -g -pthread -fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=undefined \
    -I"$repo/workbench" -I"$out/fakekernel" -I"$repo/drivers" -I"$repo/include" \
    -I"$repo/build/boards" \
    "$out/fakekernel/fakekernel.c" "$repo/workbench/touch_ftm5_cepheus_test.c" -o "$out/touch-test"
export ASAN_OPTIONS=detect_leaks=0
for scenario in $("$out/touch-test"); do
    "$out/touch-test" "$scenario" > "$out/$scenario.log" 2>&1
    echo "PASS $scenario"
done
