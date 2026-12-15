#!/usr/bin/env python3
"""Use the existing input tool to request a lock sound from launchd's SpringBoard."""
import argparse
from hashlib import sha256
import json
from pathlib import Path
import runpy
import shutil
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
ROOT = runpy.run_path(str(HERE.parent / 'prepare-clock-root.py'))
RECORD = runpy.run_path(str(HERE / 'prepare-audio-kit.py'))['record']
LAUNCH = b'exec /sbin/launchd.darwin\n'
SPEAKER = '/overlays/HAL/HakiosAudio.driver/HakiosAudio'
INPUT = '/bin/rwtouch'


def verify(kit):
    launcher = json.loads((kit / 'launcher.json').read_text())
    if RECORD(kit / 'manifest.json')['sha256'] != launcher['manifest_sha256']:
        raise ValueError('Launcher and manifest differ')
    manifest = json.loads((kit / 'manifest.json').read_text())
    for section in ('files', 'native_sources'):
        for path, digest in manifest[section].items():
            if RECORD(kit / path) != digest:
                raise ValueError(f'Kit mismatch at {path}')
    return launcher, manifest


def stage(seed, out, status=None):
    launcher, manifest = verify(seed)
    if out.exists() or seed in out.parents:
        raise ValueError('Use a new output directory outside the seed')
    required = {'adsp=1', 'sound=4', 'verify_launchd_cache=1', 'root_apfs=ufs_darwin',
                'touchscreen=1', 'touch_lat=1', 'buttons=1'}
    if (manifest['stage'] != 'native-ca' or not manifest.get('audio') or
            not required.issubset(manifest['bootargs'].split())):
        raise ValueError('Expected a 24B156 interactive speaker kit with input tracing')
    entries = ROOT['read_root'](seed / 'root.apfs')
    rc = entries['/etc/rc']
    if (not rc.data.endswith(LAUNCH) or
            b'/hakios/bin/cepheus-ca-resources --audio-hal' not in rc.data.splitlines() or
            b'sound_test' in rc.data or b'rwtouch' in rc.data):
        raise ValueError('Expected an interactive RAM root without automated playback or gestures')
    if (entries[SPEAKER] != entries['/lib/HakiosAudio.driver/HakiosAudio'] or
            b'MaxInputChannelCount' not in entries[SPEAKER].data or
            sha256(entries[SPEAKER].data).hexdigest().encode() not in entries['/bin/cepheus-ca-resources'].data):
        raise ValueError('Expected the verified iOS 27 audio driver and read-only HAL mirror')
    # A process created by /etc/rc has no launchd bootstrap. Only send the gesture
    # through /dev/hakios-touch here. SpringBoard owns the actual audio request.
    command = (HERE / 'audio-lock.rc').read_bytes()
    extra = b''
    changes = ['/etc/rc']
    if status:
        if status.name != 'audio-status' or '/bin/audio-status' in entries:
            raise ValueError('Expected a new audio-status binary')
        subprocess.run(['codesign', '--verify', '--strict', status], check=True)
        entries['/bin/audio-status'] = ROOT['Entry'](0o100755, 0, 0, status.read_bytes())
        changes.append('/bin/audio-status')
        extra = b'/hakios/bin/audio-status &\n'
    entries['/etc/rc'] = rc._replace(data=rc.data.removesuffix(LAUNCH) + extra + command + LAUNCH)
    out.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=out.parent) as tmp:
        scratch = Path(tmp)
        for path in (INPUT, SPEAKER):
            executable = scratch / Path(path).name
            executable.write_bytes(entries[path].data)
            executable.chmod(0o755)
            subprocess.run(['codesign', '--verify', '--strict', executable], check=True)
        staged = scratch / 'kit'
        shutil.copytree(seed, staged)
        ROOT['write_root'](entries, scratch, staged / 'root.apfs')
        if ROOT['read_root'](staged / 'root.apfs') != entries:
            raise ValueError('RAM root differs from expected contents after packing')
        manifest['files']['root.apfs'] = RECORD(staged / 'root.apfs')
        manifest['audio']['lock_test'] = {
            'seed_manifest_sha256': launcher['manifest_sha256'],
            'changed_paths': changes, 'command': command.decode().rstrip(),
            'client': 'SpringBoard', 'direct_pcm': False,
        }
        (staged / 'manifest.json').write_text(json.dumps(manifest, indent=2) + '\n')
        launcher.update(kit=str(out), manifest_sha256=RECORD(staged / 'manifest.json')['sha256'],
                        hardware_validation='Diagnostic only. Swipe up, lock and wake automatically. No raw PCM.')
        (staged / 'launcher.json').write_text(json.dumps(launcher, indent=2) + '\n')
        verify(staged)
        staged.rename(out)
    print(launcher['manifest_sha256'], out / 'launcher.json')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('seed', type=Path)
    parser.add_argument('output', type=Path)
    parser.add_argument('--status-tool', type=Path, help='include signed audio-status process diagnostics')
    args = parser.parse_args()
    stage(args.seed.resolve(), args.output.resolve(), args.status_tool)
