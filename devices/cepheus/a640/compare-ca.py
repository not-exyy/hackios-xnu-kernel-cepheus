#!/usr/bin/env python3
"""Summarize captured CA UI and CPU accounting for identical hardware/software scenarios."""
import argparse
from collections import defaultdict
from hashlib import sha256
import json
from pathlib import Path
import re


def describe(run):
    logs = []
    seen = set()
    for name in ('live', 'home-first', 'page', 'home-return', 'settings', 'scroll', 'scroll-return', 'home', 'complete'):
        capture = run / name
        if not (capture/'kernel.log').exists():
            continue
        metadata = json.loads((capture/'capture.json').read_text())
        data = (capture/'kernel.log').read_bytes()
        if sha256(data).hexdigest() != metadata['artifacts']['kernel.log']['sha256']:
            raise ValueError('Capture log hash mismatch: ' + str(capture))
        for line in data.decode().splitlines():
            if line not in seen:
                logs.append(line)
                seen.add(line)
    log = '\n'.join(logs)
    cpu = defaultdict(list)
    pattern = r'CEPHEUS_CPU sample=(\d+) epoch=(\d+) seconds=(\d+) cpu=(\d+) user_ticks=(\d+) system_ticks=(\d+) idle_ticks=(\d+)'
    for row in re.findall(pattern, log):
        n, epoch, seconds, core, user, system, idle = map(int, row)
        cpu[n].append(dict(epoch=epoch, seconds=seconds, cpu=core, user=user, system=system, idle=idle))
    samples = []
    for n, rows in sorted(cpu.items()):
        fast = [r for r in rows if r['cpu'] < 4]
        busy = sum(r['user'] + r['system'] for r in fast)
        ticks = busy + sum(r['idle'] for r in fast)
        samples.append(dict(sample=n, epoch=rows[0]['epoch'], seconds=rows[0]['seconds'],
                            fast_core_busy_percent=round(100 * busy / ticks, 2) if ticks else None, raw=rows))
    frames = []
    pattern = r'fps: ([\d.]+): (\d+) frames, ([\d.]+) a second while moving \((\d+) in (\d+) ms\), longest (\d+) ms, (\d+) over 20 ms, (\d+) over 34'
    for row in re.findall(pattern, log):
        frames.append(dict(zip(('kernel_seconds', 'frames', 'moving_fps', 'moving_frames', 'moving_ms', 'longest_ms', 'over_20ms', 'over_34ms'), [float(row[0]), int(row[1]), float(row[2]), *map(int, row[3:])])))
    snapshots = {}
    for name in ('home-first', 'page', 'home-return', 'settings', 'scroll', 'scroll-return', 'home', 'complete'):
        path = run / name / 'screen.png'
        if path.exists():
            snapshots[name] = {'path': str(path.resolve()), 'sha256': sha256(path.read_bytes()).hexdigest()}
    return dict(run=str(run.resolve()), result=json.loads((run/'result.json').read_text())['diagnostic']['verdict'],
                cpu_samples=samples, presenter_frames=frames, snapshots=snapshots,
                readonly_resources_verified='CEPHEUS_RESOURCES RenderBox verified=1 readonly=1' in log,
                refused=[line for line in log.splitlines() if 'refused:' in line],
                crashes=[line for line in log.splitlines() if re.search(r'\b(?:backboardd|SpringBoard|iconservicesagen)\w*\[\d+\].*signal ', line)])


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('hardware', type=Path)
    p.add_argument('software', type=Path)
    p.add_argument('output', type=Path)
    a = p.parse_args()
    report = dict(hardware=describe(a.hardware), software=describe(a.software),
                  interpretation='Frame counters include repeated swaps and are not a Metal throughput benchmark. Inspect paired screenshots and per-phase CPU samples. Small-core idle accounting is distorted on this board, so no whole-SoC CPU percentage is reported.')
    a.output.write_text(json.dumps(report, indent=2) + '\n')

if __name__ == '__main__':
    main()
