"""Compile the probe against the target's actual SMEM parser with a simulated mapping."""
import subprocess
import sys
import tempfile
from pathlib import Path
from make_patch import render

here = Path(__file__).resolve().parent
for arg in sys.argv[1:]:
    root = Path(arg).resolve()
    diff = (root / 'drivers/board/drivers.c').read_text()
    if 'cepheus_wcn3990_probe();' not in diff:
        diff = render(root)
        subprocess.run(['patch', '--dry-run', '-p1'], input=diff, text=True, cwd=root, check=True)
    with tempfile.TemporaryDirectory() as work:
        tmp = Path(work)
        for header in ['libkern/libkern.h', 'vm/memory_types.h', 'mach/mach_types.h']:
            (tmp / header).parent.mkdir(exist_ok=True)
            (tmp / header).touch()
        (tmp / 'mach/mach_types.h').write_text('#pragma once\ntypedef uintptr_t vm_offset_t, vm_size_t; typedef int kern_return_t; typedef void *thread_t;\n')
        for filename in ['wcn3990_probe.h', 'test.c']:
            src = (here / filename).read_text()
            if "darwin_smem_item" in diff:
                src = src.replace('hakios_', 'darwin_')
            if filename == "wcn3990_probe.h" and "cepheus_wcn3990_probe();" in diff and "--- a/" not in diff:
                if src.strip() not in diff:
                    raise ValueError("installed WCN3990 probe differs")
            (tmp / filename).write_text(src)
        subprocess.run(['cc', '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-I.', '-I', root / 'drivers/board',
                        'test.c', '-o', 'test'], cwd=tmp, check=True)
        subprocess.run([tmp / 'test'], cwd=tmp, check=True)
