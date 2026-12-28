"""Produce a unified diff on stdout. No changes to the given kernel tree."""
import difflib
from pathlib import Path
import sys


def render(root):
    path = 'drivers/board/drivers.c'
    before = (root / path).read_text()
    prefixes = [p for p in ('hakios_', 'darwin_') if p + 'drivers_init(' in before]
    marker = '\tif (CONFIG_WIFI_WCN6750) {'
    anchor = '#include "log.h"\n'
    if len(prefixes) != 1 or before.count(marker) != 1 or before.count(anchor) != 1 or 'cepheus_wcn3990_probe' in before:
        raise ValueError('unsupported drivers.c or probe already applied')
    fragment = Path(__file__).with_name('wcn3990_probe.h').read_text().replace('hakios_', prefixes[0])
    after = before.replace(anchor, anchor + '\n' + fragment)
    after = after.replace(marker, '\tcepheus_wcn3990_probe();\n' + marker)
    return ''.join(difflib.unified_diff(before.splitlines(True), after.splitlines(True), 'a/' + path, 'b/' + path))


if __name__ == '__main__':
    print(render(Path(sys.argv[1])), end='')
