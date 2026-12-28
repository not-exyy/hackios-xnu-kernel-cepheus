#!/usr/bin/env python3
"""Build the 24B156 Cepheus UFS System volume from the extracted IPSW and the UI-complete baseline."""
import argparse
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import plistlib
import subprocess
import sys
import tempfile
import uuid

REPO = Path(__file__).resolve().parents[2]
OUT = REPO / 'build/cepheus-ufs-full-apps'
FW = REPO / 'firmware/ios27-24B156'
SOURCE = FW / 'rootfs'
REFERENCE = FW / 'springboard/image-tree'
BASE = OUT.parent / 'cepheus-ufs-ui-complete/image-tree'
WINDOW = 2042368 * 4096


def load_module(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def sha(path):
    with path.open('rb') as handle:
        return hashlib.file_digest(handle, 'sha256').hexdigest()


def tree_entries(root):
    if not root.is_dir() or root.is_symlink():
        yield root
        return
    for directory, dirs, files in os.walk(root):
        dirs.sort()
        yield Path(directory)
        yield from (Path(directory) / name for name in dirs if (Path(directory) / name).is_symlink())
        yield from (Path(directory) / name for name in sorted(files))


def json_file(path, value):
    path.write_text(json.dumps(value, indent=2, ensure_ascii=False) + '\n')


def check_siri_resources(tree):
    # The main settings view belongs to SiriSetup, not SiriCloudSettings.
    # Both frameworks ship the same named table, but lookups are bundle-local.
    framework = tree / 'System/Library/PrivateFrameworks/SiriSetup.framework'
    info = plistlib.loads((framework / 'Info.plist').read_bytes())
    if info.get('CFBundleIdentifier') != 'com.apple.siri.SiriSetup':
        raise ValueError(f'Unexpected Siri settings bundle in {framework}')
    table = plistlib.loads((framework / 'Localizable-Settings.loctable').read_bytes())
    keys = ('MAIN_PLACARD_VIEW_TITLE', 'MAIN_PLACARD_SUBTITLE_CLASSIC',
            'SIRI_ENABLEMENT_ROW_TURN_ON_TITLE', 'LANGUAGE_ROW_TITLE', 'VOICE_ROW_TITLE',
            'RESPONSE_ROW_TITLE', 'VOICE_USAGE_FOOTER', 'RESTRICT_ACCESS_ROW_TITLE',
            'SUGGESTIONS_ROW_TITLE', 'ACCESSIBILITY_SETTINGS_BUTTON_TITLE')
    missing = [key for key in keys if not table.get('en', {}).get(key)]
    if missing:
        raise ValueError(f'Missing Siri settings labels in {framework}: {missing}')


def select():
    selected = {}
    apps = []
    for location in ['Applications', 'private/var/staged_system_apps']:
        for bundle in sorted((SOURCE / location).glob('*.app')):
            if not (bundle / 'Info.plist').is_file():
                continue
            info = plistlib.loads((bundle / 'Info.plist').read_bytes())
            if 'hidden' in info.get('SBAppTags', []):
                continue
            dest = Path('Applications') / bundle.name
            if dest in selected:
                raise ValueError(f'duplicate app at {dest}')
            selected[dest] = (bundle, 'whole')
            apps.append(dict(source=str(bundle.relative_to(SOURCE)), path=str(dest),
                             identifier=info['CFBundleIdentifier'], executable=info['CFBundleExecutable'],
                             tags=info.get('SBAppTags', []),
                             extensions=[str(p.relative_to(bundle)) for p in sorted(bundle.rglob('*.appex'))],
                             xpc_services=[str(p.relative_to(bundle)) for p in sorted(bundle.rglob('*.xpc'))]))
    if len(apps) != 64:
        raise ValueError(f'expected 64 applications from 24B156, found {len(apps)}')

    # System-level view services used by the restored clients retain their stock visibility.
    helpers = ('CameraOverlayAngel', 'ClockAngel', 'InCallService', 'MailCompositionService',
               'MessagesViewService', 'MusicUIService', 'PhotosUIService', 'SharingUIService',
               'StoreKitUIService', 'iMessageAppsViewService')
    for name in helpers:
        rel = Path('Applications') / (name + '.app')
        if 'hidden' not in plistlib.loads((SOURCE/rel/'Info.plist').read_bytes()).get('SBAppTags', []):
            raise ValueError(f'expected hidden service: {rel}')
        selected[rel] = (SOURCE / rel, 'whole')

    # Restore board-excluded resources from the same prepared image profile. For each
    # selected path use the IPSW as source and compare newly converted binaries separately.
    for line in (FW / 'springboard/compact-exclusions.txt').read_text().splitlines():
        if line.startswith('Applications/') or line in ('System/Library/ExtensionKit/Extensions',
                'System/Library/Fonts/CoreAddition/AppleColorEmoji-160px.ttc'):
            continue
        rel = Path(line)
        if (REFERENCE / rel).is_dir() and (SOURCE / rel).is_dir():
            selected[rel] = (SOURCE / rel, 'profile')

    for rel in ('System/Library/AppPlaceholders', 'System/Library/Posters',
                'System/Library/ProceduralWallpaper',
                'System/Library/PrivateFrameworks/PaperBoardUI.framework/XPCServices/SBRendererService.xpc'):
        path = Path(rel)
        selected[path] = (SOURCE / path, 'whole')
    ext = SOURCE / 'System/Library/ExtensionKit/Extensions'
    prefixes = ('AlarmIntents', 'Calendar', 'CameraMessages', 'Contact', 'DocumentAppShortcuts',
                'EventKitUIRemoteUI', 'FaceTimeMessage', 'FindMy', 'FitnessSettings', 'HealthIntents',
                'Mail', 'Maps', 'Messages', 'Music', 'Notes', 'Password', 'Photos', 'Reminders',
                'Safari', 'Shortcuts', 'Wallet', 'Weather')
    for info_file in sorted(ext.glob('*/Info.plist')):
        bundle = info_file.parent
        info = plistlib.loads(info_file.read_bytes())
        point = info.get('EXAppExtensionAttributes', {}).get('EXExtensionPointIdentifier')
        if point == 'com.apple.posterkit.provider' or bundle.name.startswith(prefixes):
            selected[bundle.relative_to(SOURCE)] = (bundle, 'whole')
    return apps, selected


def prepare(directory):
    work = directory / 'image-tree'
    if os.path.lexists(work) or os.path.lexists(directory/'system.apfs'):
        raise ValueError('Use --output with a fresh build directory to reproduce the image.')
    if not BASE.is_dir():
        raise FileNotFoundError(f'Prepared UI-complete tree required: {BASE}')
    subprocess.run(['cp', '-cRp', BASE, work], check=True)
    cpu = load_module('mkimage26', REPO / 'darwin/tools/mkimage26.py')
    cpu.WORK, cpu.ROOT, cpu.PRUNE = str(work), str(SOURCE), False
    apps, groups = select()
    provenance = []
    for destination, (source, policy) in groups.items():
        for entry in tree_entries(source):
            rel = destination / entry.relative_to(source)
            ref, dst, baseline = REFERENCE / rel, work / rel, BASE / rel
            if policy == 'profile' and not os.path.lexists(ref):
                continue
            if entry.is_symlink():
                target = cpu.device_target(os.readlink(entry))
                target = target.replace(str(SOURCE), '', 1) if target.startswith(str(SOURCE) + '/') else target
                if not os.path.lexists(dst):
                    dst.parent.mkdir(parents=True, exist_ok=True)
                    dst.symlink_to(target)
                if not dst.is_symlink() or os.readlink(dst) != target:
                    raise ValueError(f'symlink mismatch: {rel}')
            elif entry.is_dir():
                if dst.is_symlink():
                    raise ValueError(f'symlink at directory destination: {rel}')
                dst.mkdir(parents=True, exist_ok=True)
            else:
                if not entry.is_file() or dst.is_symlink():
                    raise ValueError(f'unexpected file type: {rel}')
                original = sha(entry)
                native = cpu.is_arm64e_macho(str(entry))
                how = 'baseline'
                if not os.path.lexists(baseline):
                    cpu.place((str(rel), str(entry)))
                    how = 'pacstrip' if native else 'IPSW'
                elif policy == 'whole' and entry.name.endswith('.loctable') and sha(baseline) != original:
                    # Expand only a table that exactly matches mkimage26's localization trim.
                    with tempfile.NamedTemporaryFile(dir=directory) as temp:
                        if cpu.trim_loctable(str(entry), temp.name) and sha(Path(temp.name)) == sha(baseline):
                            cpu.place((str(rel), str(entry)))
                            how = 'restore-full-localizations'
                result = sha(dst)
                ref_hash = sha(ref) if native and ref.is_file() else None
                if how == 'pacstrip' and ref_hash is not None and result != ref_hash:
                    raise ValueError(f'CPU transformation differs from prepared reference: {rel}')
                if how == 'IPSW' and result != original:
                    raise ValueError(f'resource hash mismatch: {rel}')
                provenance.append(dict(path=str(rel), source=str(entry.relative_to(SOURCE)), input_sha256=original,
                                       output_sha256=result, method=how, arm64e=native,
                                       **({'reference_sha256':ref_hash} if ref_hash else {})))
    manifest = directory/'provenance.json'
    json_file(manifest, provenance)
    identity = str(uuid.uuid5(uuid.NAMESPACE_URL, 'cepheus-ufs-full-apps/24B156/' + sha(manifest))).upper()
    id_file = work / 'System/Library/CoreServices/HakiosImageID'
    temporary = id_file.with_suffix('.new')
    temporary.write_text(identity + '\n')
    temporary.replace(id_file)
    json_file(directory/'inventory.json', dict(build='24B156', source_product='iPhone12,1', image_id=identity,
        applications=apps, resource_groups={str(k):v[1] for k,v in groups.items() if k.parts[0]!='Applications'},
        candidate_first_tests=['Calculator', 'MobileTimer', 'Contacts', 'MobileNotes', 'MobileCal', 'Photos']))
    print(f'{len(apps)} selected user app bundles, {len(provenance)} input files, identity {identity}', flush=True)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, default=OUT)
    parser.add_argument('--pack-only', action='store_true')
    args = parser.parse_args()
    directory = args.output.resolve()
    directory.mkdir(parents=True, exist_ok=True)
    if not args.pack_only:
        prepare(directory)
        check_siri_resources(directory/'image-tree')
    subprocess.run([sys.executable, REPO/'tools/apfs/mkapfs.py', '-z', '-o', directory/'system.apfs',
                    'System=' + str(directory/'image-tree')], check=True)
    if (directory/'system.apfs').stat().st_size > WINDOW:
        sys.exit('System exceeds the UFS layout window')
