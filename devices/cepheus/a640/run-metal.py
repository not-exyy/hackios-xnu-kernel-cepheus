#!/usr/bin/env python3
"""Launch pinned A640 Metal on Mi 9 with a temporary RAM boot and the existing UFS System."""
import argparse
from datetime import datetime, timezone
from hashlib import sha256
import json
from pathlib import Path
import re
import shutil
import subprocess
import sys
import time
import uuid

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]
CONFIG = HERE / 'metal-run-kit.json'
EVIDENCE = ROOT/'build/cepheus-a640-vayu-port'
SAVE_WAIT_SECONDS = 220


def command(*args, check=True, **kwargs):
    return subprocess.run([str(x) for x in args], cwd=ROOT, check=check, **kwargs)


def reset_native(log_path, *, orderly=False, allow_force=True, wait_seconds=None):
    devices = command('fastboot', 'devices', capture_output=True, text=True).stdout.split()
    if devices == ['xnuloader', 'fastboot']:
        log = []
        for key, expected in [('board', 'board: cepheus'), ('usb', 'usb: rx2 ')]:
            p = command('fastboot', '-s', 'xnuloader', 'getvar', key, capture_output=True, text=True, timeout=8)
            reply = p.stdout + p.stderr
            log.append(reply)
            if expected not in reply:
                raise RuntimeError('Unexpected RAM loader identity')
        if orderly:
            state = command('fastboot', '-s', 'xnuloader', 'getvar', 'result', capture_output=True, text=True, timeout=8)
            reply = state.stdout + state.stderr
            log.append(reply)
            if re.search(r'^result: running\b', reply, re.M):
                p = command('fastboot', '-s', 'xnuloader', 'oem', 'stop', capture_output=True, text=True, timeout=8)
                log.append(p.stdout + p.stderr)
                log_path.write_text('\n'.join(log))
                deadline = time.monotonic() + (wait_seconds or (10 if allow_force else 32))
                while time.monotonic() < deadline:
                    devices = command('fastboot', 'devices', capture_output=True, text=True, timeout=8).stdout.split()
                    if 'xnuloader' not in devices:
                        return
                    try:
                        p = command('fastboot', '-s', 'xnuloader', 'getvar', 'result', capture_output=True, text=True,
                                    timeout=8, check=False)
                    except subprocess.TimeoutExpired:
                        # The cold reset can interrupt a fastboot operation in flight.
                        continue
                    reply = p.stdout + p.stderr
                    if re.search(r'^result: (idle|returned)\b', reply, re.M):
                        break
                    time.sleep(.5)
                else:
                    if not allow_force:
                        raise RuntimeError('The phone is still saving or shutting down. RX2 remains connected.')
            elif not re.search(r'^result: (idle|returned)\b', reply, re.M):
                raise RuntimeError('Unexpected RAM loader state')
        p = command('fastboot', '-s', 'xnuloader', 'reboot', capture_output=True, text=True, timeout=8)
        log.append(p.stdout + p.stderr)
        log_path.write_text('\n'.join(log))
        for _ in range(30):
            if 'xnuloader' not in command('fastboot', 'devices', capture_output=True, text=True).stdout.split():
                break
            time.sleep(.5)
        else:
            raise RuntimeError('RAM loader did not disappear after reset')


def read_report(out):
    return json.loads((out/'result.json').read_text())


def verify_live_metal(out, kit, report, *, continuous, writable, onboard_audio, ringtone_previews):
    def verified_cp(r):
        fence = r.get('fence') or {}
        return (r.get('readback') == '0x600dc0de' and fence.get('expected', 0) != 0 and
                fence.get('observed') == fence['expected'])

    def verified(r):
        power = r.get('gpu_power', {})
        audio = r.get('audio', {})
        return (r.get('evidence_verified') and r['diagnostic']['verdict'] == 'ca_compositor_verified' and
                verified_cp(r) and
                (not continuous or (power.get('renewals', 0) > 0 and not power.get('failed_renewals'))) and
                (not writable or r['ufs'].get('watcher_registered')) and
                (not onboard_audio or (audio.get('speaker_route_ready') and not audio.get('amplifier_fault'))) and
                (not ringtone_previews or audio.get('ringtone_previews_ready')))

    start = float((out/'started.txt').read_text())
    for second in (65, 95, 125, 155):
        if verified(report):
            return report
        delay = start + second - time.time()
        if delay > 0:
            time.sleep(delay)
        capture = f'metal-ready-{second}'
        if command(sys.executable, ROOT/'devices/cepheus/capture-live.py', out/capture, check=False).returncode == 0:
            command(sys.executable, HERE/'result.py', out, '--kit', kit, '--capture', capture, check=False)
            report = read_report(out)
    if verified(report):
        return report
    if report.get('evidence_verified') and report['diagnostic']['verdict'] == 'ca_compositor_verified':
        if not verified_cp(report):
            raise RuntimeError('Metal started without a verified CP fence and readback.')
        if continuous and (not report['gpu_power']['renewals'] or report['gpu_power']['failed_renewals']):
            raise RuntimeError('Metal started, but RX2 did not confirm a healthy renewable GPU lease.')
        if writable and not report['ufs']['watcher_registered']:
            raise RuntimeError('Metal started, but the UFS archive saver did not register.')
        if onboard_audio and (not report['audio'].get('speaker_route_ready') or report['audio'].get('amplifier_fault')):
            raise RuntimeError('Metal started, but the Mi 9 speaker route was not verified.')
        if ringtone_previews:
            raise RuntimeError('Metal started, but the ringtone preview resources were not verified.')
    raise RuntimeError('Hardware Metal compositor was not confirmed. Check the saved RX2 evidence.')


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--out', type=Path, help='new evidence directory, otherwise a unique directory under build')
    p.add_argument('--diagnostic', action='store_true', help='capture the full scenario and then load buttons-v2')
    p.add_argument('--no-restore', action='store_true', help='capture the full scenario and then return to Android')
    p.add_argument('--show', action='store_true', help='verify the pinned kit and show the plan without accessing USB')
    p.add_argument('--stop', action='store_true', help='end the current RAM session and wait for its data save')
    p.add_argument('--candidate', type=Path, nargs='?', const=HERE/'metal-run-candidate.json',
                   help='use the prepared offline candidate, or supply another launcher.json')
    a = p.parse_args()
    if a.stop:
        if a.show or a.diagnostic or a.no_restore or a.candidate:
            p.error('--stop is a separate action')
        log_path = a.out.resolve() if a.out else EVIDENCE/('metal-stop-'+uuid.uuid4().hex[:8]+'.log')
        if log_path.exists():
            p.error('Choose a new stop log')
        if command('fastboot', 'devices', capture_output=True, text=True).stdout.split() != ['xnuloader', 'fastboot']:
            p.error('No Mi 9 RAM session connected via RX2')
        try:
            print('Requesting shutdown and waiting for the UFS archive...', flush=True)
            reset_native(log_path, orderly=True, allow_force=False, wait_seconds=SAVE_WAIT_SECONDS)
        except (OSError, RuntimeError, subprocess.SubprocessError) as error:
            print(str(error), file=sys.stderr, flush=True)
            return 1
        print('RAM session ended. Stop log:', log_path, flush=True)
        return 0
    selected_config = a.candidate.resolve() if a.candidate else CONFIG
    config = json.loads(selected_config.read_text())
    kit = ROOT / config['kit']
    manifest_bytes = (kit/'manifest.json').read_bytes()
    if sha256(manifest_bytes).hexdigest() != config['manifest_sha256']:
        p.error('Pinned Metal kit manifest differs. Restore the recorded kit before running.')
    manifest = json.loads(manifest_bytes)
    for section in ('files', 'native_sources'):
        for name, row in manifest.get(section, {}).items():
            data = (kit/name).read_bytes()
            if len(data) != row['bytes'] or sha256(data).hexdigest() != row['sha256']:
                p.error('Kit hash mismatch: ' + name)
    words = manifest['bootargs'].split()
    touch = int(config.get('touchscreen', 0))
    interactive = bool(config.get('interactive', False))
    writable = config.get('persistent_data') is True
    audio = manifest.get('audio', {})
    onboard_audio = bool(audio) and 'adsp=1' in words and 'sound=4' in words
    ringtone_previews = bool(audio.get('ringtone_overlay'))
    continuous = manifest.get('continuous_session') is True
    diagnostic = a.diagnostic or a.no_restore or (writable and not continuous) or not interactive
    touch_boost = 'ftm5_boost=1' in words
    if manifest['stage'] != 'native-ca' or not all(word in words for word in ('metal=1', 'gpu=0', 'adreno_native=7', f'ufs_write={int(writable)}', 'root_apfs=ufs_darwin', f'touchscreen={touch}')):
        p.error('Unexpected Metal diagnostic profile')
    if writable and (not interactive or not touch_boost or manifest.get('storage_write') != {'first': 8 << 30, 'end': 12 << 30}):
        p.error('Expected an interactive archive-only storage profile')
    if continuous and ('gpu_lease_renew=1' not in words or not interactive):
        p.error('Expected the renewable interactive Metal profile')
    print('Mi 9 A640, XNU 24B156, RAM boot, System /dev/ufs_darwin, read-only.', flush=True)
    if writable:
        print('HakiOS user data: /private/var saved to the two UFS archive slots.', flush=True)
    print('Graphics during the diagnostic: hardware Metal on Adreno 640.', flush=True)
    if 'backlight=2' in words and 'bl_backend=dcs' in words:
        print('Brightness during the diagnostic: hardware OLED control through DSI.', flush=True)
    if onboard_audio:
        print('Audio profile: Mi 9 bottom speaker through the Qualcomm DSP and CS35L41.', flush=True)
    print('Physical touchscreen ' + ('enabled' if touch else 'disabled') + (', interactive input.' if interactive else ', automated Home/Settings scenario.'), flush=True)
    print('Limitation:', config['limitation'], flush=True)
    print('Validation:', config.get('hardware_validation', 'see recorded hardware run'), flush=True)
    print('Kit:', kit, flush=True)
    if diagnostic:
        print('After the Metal run:', 'return to Android' if a.no_restore else 'load the buttons-v2 recovery profile (software graphics)', flush=True)
    elif continuous:
        print('Metal runs until manual stop or a hardware fault. Use --stop for an orderly save and shutdown.', flush=True)
    else:
        print('The script exits once hardware Metal is verified. The phone stays in Metal until its temporary GPU session expires.', flush=True)
    if a.show:
        return 0
    out = a.out.resolve() if a.out else EVIDENCE/('metal-run-'+datetime.now(timezone.utc).strftime('%Y%m%dT%H%M%SZ')+'-'+uuid.uuid4().hex[:6])
    if out.exists():
        p.error('Choose a new evidence directory: ' + str(out))
    result = {'kit': str(kit), 'manifest_sha256': config['manifest_sha256'],
              'mode': 'diagnostic' if diagnostic else 'interactive',
              'metal_result': None, 'metal_left_running': False, 'restored': False}
    exit_code = 1
    try:
        print('Booting the hash-checked Metal RAM kit...', flush=True)
        out.parent.mkdir(parents=True, exist_ok=True)
        bootstrap_log = out.with_suffix('.reset.log')
        reset_native(bootstrap_log, orderly=True, allow_force=False, wait_seconds=SAVE_WAIT_SECONDS)
        boot_flags = ['--write-var-store'] if writable else ['--return-current']
        if continuous:
            boot_flags.append('--continuous')
        early = command(sys.executable, HERE/'run.py', kit, out, *boot_flags, '--capture-after', '35', check=False)
        if not (out/'started.txt').exists() or not (out/'result.json').exists():
            raise RuntimeError('RAM boot or early USB capture failed; exit ' + str(early.returncode))
        report = read_report(out)
        if bootstrap_log.exists():
            shutil.move(bootstrap_log, out/'bootstrap-reset.log')
        shutil.copy2(__file__, out/'launcher.py')
        shutil.copy2(selected_config, out/'selected-metal-kit.json')
        if diagnostic:
            if not report.get('evidence_verified'):
                raise RuntimeError('Early capture did not verify boot inputs and UFS root')
            print(f'Capturing the Metal run through {250 if writable else 290} seconds...', flush=True)
            capture_args = ['--interactive'] if interactive else []
            if writable:
                capture_args.append('--write-var-store')
            command(sys.executable, HERE/'capture-ca-scenario.py', out, '--kit', kit, *capture_args)
            report = read_report(out)
            if not report.get('evidence_verified') or report.get('capture') != 'complete':
                raise RuntimeError('Final capture was not verified; an earlier report cannot complete this run')
        else:
            print('Checking live hardware Metal output...', flush=True)
            report = verify_live_metal(out, kit, report, continuous=continuous, writable=writable,
                                       onboard_audio=onboard_audio, ringtone_previews=ringtone_previews)
            result['metal_left_running'] = True
            print(f"Hardware Metal is running on Mi 9. GPU-linked swaps: {len(report['diagnostic']['gpu_linked_swaps'])}.", flush=True)
        result['metal_result'] = report['diagnostic']['verdict']
        exit_code = 0 if result['metal_result'] == 'ca_compositor_verified' else 1
    except (OSError, RuntimeError, ValueError, subprocess.SubprocessError) as error:
        result['error'] = str(error)
        print(str(error), file=sys.stderr, flush=True)
    finally:
        if out.exists():
            if diagnostic and touch_boost and (out/'started.txt').exists():
                try:
                    reset_native(out/'diagnostic-reset.log', orderly=True, allow_force=not writable,
                                 wait_seconds=SAVE_WAIT_SECONDS if continuous else None)
                except (OSError, RuntimeError, subprocess.SubprocessError) as error:
                    result['stop_error'] = str(error)
                    exit_code = 1
            if diagnostic and not a.no_restore and not (writable and 'stop_error' in result):
                try:
                    print('Restoring verified buttons-v2 software graphics...', flush=True)
                    reset_native(out/('recovery-reset.log' if touch_boost else 'diagnostic-reset.log'))
                    restored = out/'restored'
                    command(sys.executable, HERE/'restore.py', restored, '--reload-loader', '--return-current', '--capture-after', '140')
                    result['restored'] = json.loads((restored/'result.json').read_text())['restored']
                    if not result['restored']:
                        exit_code = 1
                except (OSError, RuntimeError, subprocess.SubprocessError, KeyError) as error:
                    result['restore_error'] = str(error)
                    exit_code = 1
            (out/'launcher-result.json').write_text(json.dumps(result, indent=2)+'\n')
            print('Evidence:', out, flush=True)
    return exit_code

if __name__ == '__main__':
    raise SystemExit(main())
