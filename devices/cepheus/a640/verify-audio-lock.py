#!/usr/bin/env python3
"""Verify a saved RX2 capture of SpringBoard's lock and wake test, offline."""
import argparse
import json
from pathlib import Path
import re
import runpy

HERE = Path(__file__).resolve().parent
RESULT = runpy.run_path(str(HERE / 'result.py'))
PHASE = re.compile(r'tl: p ([45]) 1 0 0 at (\d+)')
PLAY = re.compile(r'sound: Darwin plays: the amplifiers are started at .*? UTC '
                  r'\((\d+\.\d) s after the kernel began\)')
PEAK = re.compile(r'sound: the guard until the amplifiers stopped: peaks in (\d+), out (\d+) ')
PERIODIC_PEAK = re.compile(r'sound: the guard, 5 s: peaks in (\d+), out (\d+) ')
FAULTS = ('amplifier held in reset', 'sound: THE AMPLIFIERS DID NOT START',
          'sound: THE AMPLIFIERS ARE GIVEN UP ON')
HAL_EVENT = re.compile(r'CEPHEUS_HAL (initialized|speaker_start|speaker_stop) pid=(\d+) '
                       r'(?:(?:device_open=([01]))(?: error=(\d+))?|frames=(\d+) refused=(\d+) peak=(\d+))')


def guard_window(span, ready, quiet, off):
    """Keep both peaks from one window in this amp cycle, including longer sounds."""
    # Guard counters reset after each five-second report. The final partial
    # interval may contain only filter decay during the three seconds of silence.
    final = PEAK.search(span, quiet, off)
    if final is None or PLAY.search(span, ready, off):
        return None
    for window in [final, *PERIODIC_PEAK.finditer(span, ready, quiet)]:
        if all(0 < int(value) <= 32768 for value in window.groups()):
            return window
    return None


def driver_activity(log):
    """Track complete I/O cycles without treating a silent mix as playback."""
    events = []
    initialized, playing = set(), set()
    nonzero = 0
    for event in HAL_EVENT.finditer(log):
        name, pid = event[1], int(event[2])
        row = dict(event=name, pid=pid)
        if name == 'speaker_stop' and event[5] is not None:
            row.update(frames=int(event[5]), refused=int(event[6]), peak=int(event[7]))
            if pid in playing and row['frames'] > 0 and not row['refused'] and 0 < row['peak'] <= 32768:
                nonzero += 1
            playing.discard(pid)
        elif name == 'initialized':
            playing.discard(pid)
            initialized.discard(pid)
            if event[3] == '1' and event[4] == '0':
                initialized.add(pid)
            row.update(device_open=event[3] == '1', error=event[4])
        elif name == 'speaker_start':
            if event[3] == '1' and pid in initialized:
                playing.add(pid)
            row.update(device_open=event[3] == '1')
        events.append(row)
    return dict(events=events, nonzero_cycles=nonzero,
                service_samples=re.findall(r'CEPHEUS_AUDIO t=\d+ [^\n]+', log))


def correlate(log, hal_only=False):
    """Keep HAL staging, request timing and the DSP signal as separate facts."""
    events = list(PHASE.finditer(log))
    result = {
        'verified': False,
        'hal_overlay': 'CEPHEUS_RESOURCES AudioHAL verified=1 readonly=1 files=5' in log,
        'launchd_cache': 'AMFI launchd cache: verified the 24B156 signature and all cache pages' in log,
        'speaker_ready': 'sound: WHAT DARWIN PLAYS GOES TO THE SPEAKERS' in log,
        'amplifier_fault': any(marker in log for marker in FAULTS),
        'direct_pcm': bool(re.search(r'/hakios/bin/sound_test .*?\braw\b|straight to (?:the device|/dev/hakios-audio)', log)),
        'button_events_us': [int(m[2]) for m in events],
        'hal': driver_activity(log),
        'audibility': 'not measured',
    }
    if result['direct_pcm']:
        return dict(result, reason='direct PCM in this boot can trigger the amplifier independently')
    if result['amplifier_fault']:
        return dict(result, reason='amplifier fault')
    if not all(result[k] for k in ('hal_overlay', 'launchd_cache', 'speaker_ready')):
        return dict(result, reason='missing HAL, verified job cache or speaker startup evidence')
    if hal_only:
        # A manual wake can interrupt the scripted lock/wake interval. A full
        # HAL trace independently identifies the daemon and the signal path.
        # No attribution to a particular app or button press in this mode.
        for sample in result['hal']['service_samples']:
            server = re.search(r'audiomxd=(\d+) executable=1 hal=1 ram_hal=[01] virtual=1 device=1\b', sample)
            if not server:
                continue
            pid = server[1]
            init = log.find(f'CEPHEUS_HAL initialized pid={pid} device_open=1 error=0')
            if init < 0:
                continue
            player = f'CEPHEUS_HAL speaker_start pid={pid} device_open=1'
            for span in log[init:].split(player)[1:]:
                stop = re.search(rf'CEPHEUS_HAL speaker_stop pid={pid} frames=(\d+) refused=0 peak=(\d+)', span)
                start = PLAY.search(span)
                if not stop or not start or not start.start() < stop.start():
                    continue
                amp = span.find('cs35l41: STARTED (')
                ready = span.find('sound: the amplifiers are up ')
                quiet = span.find('sound: three seconds of silence: the amplifiers are stopped')
                off = span.find('cs35l41: stopped, muted and powered down')
                if not start.start() < amp < ready < quiet < off or stop.start() > quiet:
                    continue
                peak = guard_window(span, ready, quiet, off)
                if peak and int(stop[1]) and 0 < int(stop[2]) <= 32768:
                    return dict(result, verified=True, reason='audiomxd delivered guarded nonzero PCM to the speaker path',
                                pid=int(pid), frames=int(stop[1]), hal_peak=int(stop[2]), guard_peak_in=int(peak[1]),
                                guard_peak_out=int(peak[2]), guard_window='final' if peak.re == PEAK else '5 s',
                                amplifier_start_s=float(start[1]))
        return dict(result, reason='no complete non-silent audiomxd and amplifier cycle')
    if [m[1] for m in events] != list('4545'):
        times = [int(value) for value in re.findall(r'tl: f fence \d+ at (\d+)', log)]
        gaps = [[a, b] for a, b in zip(times, times[1:]) if b - a > 10_000_000]
        if gaps:
            result['frame_log_gaps_us'] = gaps
        return dict(result, reason='expected a lock and a wake press, each with a release')
    down, up, wake, released = result['button_events_us']
    if not (0 < up - down < 1_000_000 and 7_900_000 <= wake - up <= 10_000_000 and
            0 < released - wake < 1_000_000):
        return dict(result, reason='power key timing does not match the test')
    span = log[events[0].start():events[2].start()]
    result['sleep_mode'] = 'hakios: input: touch detection mode 0x1fe' in span
    playback = list(PLAY.finditer(span))
    if len(playback) != 1:
        return dict(result, reason='no isolated non-silent write between lock and wake')
    # The kernel prints the amplifier timestamp truncated to tenths of a second.
    result['amplifier_start_s'] = float(playback[0][1])
    if not down / 1e6 - 0.1 <= result['amplifier_start_s'] <= up / 1e6 + 3:
        return dict(result, reason='audio outside the lock event window')
    span = span[playback[0].end():]
    marks = ['cs35l41: STARTED (', 'sound: the amplifiers are up ',
             'sound: three seconds of silence: the amplifiers are stopped',
             'cs35l41: stopped, muted and powered down']
    positions = [span.find(mark) for mark in marks]
    if min(positions) < 0 or positions != sorted(positions):
        return dict(result, reason='incomplete amplifier start or shutdown')
    peak = guard_window(span, *positions[1:])
    if peak is None:
        return dict(result, reason='no nonzero signal measured at the speaker guard')
    result['guard_peak_in'], result['guard_peak_out'] = map(int, peak.groups())
    result['guard_window'] = 'final' if peak.re == PEAK else '5 s'
    if not result['sleep_mode']:
        return dict(result, reason='audio seen but no display sleep event at lock')
    return dict(result, verified=True, reason='lock correlated with nonzero guarded PCM and a complete amplifier cycle')


def verify(run, kit, capture, hal_only=False):
    # Reuse the XNUP, boot options, raw log and UFS validation. Do not overwrite
    # result.json, which describes the independent compositor test.
    report = RESULT['summarize'](run, kit, capture)
    log = RESULT['checked'](run / report['capture'] / 'kernel.log', report['artifacts']['kernel.log'])
    result = correlate(log.decode(), hal_only)
    if result['verified']:
        read_root = runpy.run_path(str(HERE.parent / 'prepare-clock-root.py'))['read_root']
        rc = read_root(kit / 'root.apfs')['/etc/rc'].data
        if b'sound_test' in rc or (not hal_only and (HERE / 'audio-lock.rc').read_bytes().strip() not in rc.splitlines()):
            raise ValueError('The verified RAM root does not match the isolated audio test')
    result['test'] = 'hal' if hal_only else 'lock_and_wake'
    return dict(result, capture=report['capture'], kernel_log=report['artifacts']['kernel.log'],
                ram_root=report['kit_boot_files']['root.apfs'])


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('run', type=Path)
    parser.add_argument('--kit', type=Path, required=True)
    parser.add_argument('--capture', help='saved RX2 capture name, default complete or live')
    parser.add_argument('--hal', action='store_true', help='check the daemon and PCM trace independently of button timing')
    args = parser.parse_args()
    if args.capture and not re.fullmatch(r'[A-Za-z0-9][A-Za-z0-9_-]*', args.capture):
        parser.error('Expected a capture directory name')
    try:
        evidence = verify(args.run, args.kit, args.capture, args.hal)
    except (ValueError, KeyError, OSError) as exc:
        parser.error(str(exc))
    print(json.dumps(evidence, indent=2))
    raise SystemExit(0 if evidence['verified'] else 1)
