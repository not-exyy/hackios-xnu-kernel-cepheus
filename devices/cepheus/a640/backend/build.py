#!/usr/bin/env python3
"""Build the detached donor object using this checkout's ARM64 XNU command."""
import json
import subprocess
from pathlib import Path

here = Path(__file__).resolve().parent
repo = here.parents[3]
out = repo / 'build/cepheus-a640-donor-backend'
out.mkdir(parents=True, exist_ok=True)
entry = repo.parent / 'xnu-12377-hakios/BUILD/obj/DEVELOPMENT_ARM64_BCM2837/bsd/DEVELOPMENT/adreno.o.json'
db = json.loads(entry.read_text().strip().rstrip(','))
args = db['arguments'].copy()
args[args.index(db['file'])] = str(here / 'backend.c')
args[args.index('-o') + 1] = str(out / 'a640-backend.o')
subprocess.run(args, cwd=db['directory'], check=True)
subprocess.run(['file', out / 'a640-backend.o'], check=True)
subprocess.run(['nm', '-u', out / 'a640-backend.o'], check=True)
fw = repo / 'build/cepheus-a640-stock/firmware/a640_gmu.bin'
for name, source, arguments in [
    ('backend-test', 'test.c', [fw]),
    ('cp-smoke-test', 'test-cp.c', []),
    ('perf-transaction-test', 'test-perf.c', []),
]:
    binary = out / name
    subprocess.run(['xcrun', 'clang', '-std=c11', '-Wall', '-Wextra', '-Werror', '-g',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    here / 'backend.c', here / source, '-o', binary], check=True)
    subprocess.run([binary, *arguments], check=True)
