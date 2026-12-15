"""Prepare one RAM boot kit for a UFS-backed cepheus diagnostic."""
import hashlib
import json
import os
from pathlib import Path
import runpy
import shutil
import sys
import tempfile

here = Path(__file__).resolve().parent
seed, dest = map(Path, sys.argv[1:3])
stage = sys.argv[3]
argument = {'inventory': 'adreno_profile=1', 'socinfo': 'adreno_socinfo=1', 'gcc': 'adreno=1', 'drv2-consumers': 'adreno=6', 'rpmh': 'adreno=2',
            'ddr-smem-v11': 'adreno_socinfo=3', 'ddr-smem': 'adreno_socinfo=2', 'arc-mol': 'adreno_hfi_plan=2', 'gmu-parent': 'adreno_gmu_parent=1', 'gmu-clocks': 'adreno_gmu_clocks=1', 'cx-trial': 'adreno_cx_trial=1', 'hfi-plan': 'adreno_hfi_plan=1', 'clock-vote': 'adreno=3', 'parent': 'adreno=4', 'firmware': 'adreno_firmware=1',
            'rsc-history': 'adreno_rsc_state=2', 'rsc': 'adreno_rsc_state=1', 'rsc-uboot': 'adreno_rsc_state=1', 'qmp-link': 'adreno=5', 'pas-caps': 'adreno_pas_caps=1',
            'vayu-hfi': 'adreno_hfi_plan=3', 'native-owner': 'adreno_native=1', 'native-cp': 'adreno_native=2', 'native-blit': 'adreno_native=3', 'native-render': 'adreno_native=5', 'native-compute': 'adreno_native=4', 'native-runtime': 'adreno_native=6', 'native-metal': 'adreno_native=7', 'native-metal-air': 'adreno_native=7', 'native-metal-texture': 'adreno_native=7', 'native-ca': 'adreno_native=7', 'ca-software': ''}[stage]

def digest(p):
    return hashlib.sha256(p.read_bytes()).hexdigest()

def add_ca_framework(entries, packing, inventory_path, resources, helper):
    """Pack a complete stock resource bundle for the verified RAM mount."""
    inventory = json.loads(inventory_path.read_text())
    bundle = Path('/overlays') / Path(inventory['bundle']).name
    for name, row in inventory['files'].items():
        file = resources / name
        data = file.read_bytes()
        if (len(data) != row['bytes'] or hashlib.sha256(data).hexdigest() != row['sha256']
                or row['sha256'].encode() + b'\0' not in helper):
            raise SystemExit('Stock 24B156 resource or mount helper mismatch: ' + str(file))
        relative = bundle / name
        for directory in reversed(relative.parents):
            if str(directory) != '/':
                entries.setdefault(str(directory), entries['/bin'])
        entries[str(relative)] = packing['Entry'](0o100644, 0, 0, data)
    shutil.copy2(inventory_path, dest / inventory_path.name)

def add_audio_hal(entries, packing, helper, proof):
    """Mirror the installed System HAL in RAM, adding only the seed's virtual audio driver."""
    if proof['readback_sha256'] != '17e925ae6ff9abac9cfc7cf4e3f03da97aa02a30290a7400677caf4bbb9714a6':
        raise SystemExit('Audio HAL overlay requires the verified 24B156 System')
    if b'--audio-hal\0' not in helper:
        raise SystemExit('Rebuild ca-resources with audio HAL support')
    apfs = packing['apfs']
    hal = '/System/Library/Audio/Plug-Ins/HAL'
    system = apfs.Container(str(seed.parent/'cepheus-ufs-full-apps/system.apfs'))
    try:
        volume = apfs.pick_volume(system, 'System')
        # A directory mount hides its old contents. Reject unaccounted-for drivers or files.
        original = {
            '': {'AirPlayHalogen.driver'},
            'AirPlayHalogen.driver': {'AirPlayHalogen', 'Info.plist', '_CodeSignature'},
            'AirPlayHalogen.driver/_CodeSignature': {'CodeResources'},
        }
        for directory, expected in original.items():
            path = hal + '/' + directory
            found = volume.lookup(path)
            if not found or found[1] != 4 or {name for name, _, _ in volume.dir_entries(found[0])} != expected:
                raise SystemExit('Unexpected 24B156 audio directory: ' + path)
            entries[('/overlays/HAL/' + directory).rstrip('/')] = entries['/bin']
        entries['/overlays/HAL/HakiosAudio.driver'] = entries['/lib/HakiosAudio.driver']
        for name, mode in (
            ('AirPlayHalogen.driver/AirPlayHalogen', 0o100755),
            ('AirPlayHalogen.driver/Info.plist', 0o100644),
            ('AirPlayHalogen.driver/_CodeSignature/CodeResources', 0o100644),
            ('HakiosAudio.driver/HakiosAudio', 0o100755),
            ('HakiosAudio.driver/Info.plist', 0o100644),
        ):
            if name.startswith('AirPlayHalogen.driver/'):
                inode = volume.inode(volume.lookup(hal + '/' + name)[0])
                row = packing['Entry'](inode.mode, inode.owner, inode.group, inode.contents())
            else:
                row = entries['/lib/' + name]
            # The signed helper also checks these hashes before and after the bind mount.
            if ((row.mode, row.uid, row.gid) != (mode, 0, 0) or name.encode() + b'\0' not in helper or
                    hashlib.sha256(row.data).hexdigest().encode() + b'\0' not in helper):
                raise SystemExit('Audio HAL helper does not match resource: ' + name)
            entries['/overlays/HAL/' + name] = row
    finally:
        system.close()

manifest = json.loads((seed / 'manifest.json').read_text())
for name, record in manifest['files'].items():
    if digest(seed / name) != record['sha256']:
        raise SystemExit(f'Seed hash mismatch: {name}')
proof = json.loads((seed / 'ufs-install-proof.json').read_text())
if not (proof['readback_matches'] and proof['gpt_unchanged_after_write'] and
        proof['readback_sha256'] == manifest.get('source_system_sha256' if stage in ('drv2-consumers', 'vayu-hfi', 'native-owner', 'native-cp', 'native-blit', 'native-render', 'native-compute', 'native-runtime', 'native-metal', 'native-metal-air', 'native-metal-texture', 'native-ca', 'ca-software') else 'system_sha256')):
    raise SystemExit('The seed has no matching System readback proof.')
for name in ('identity.bin', 'platform.bin', 'cepheus-ufs-loader.img', 'root.apfs',
             'gpt-install.bin', 'ufs-install-proof.json', 'flashboot.apfs'):
    shutil.copy2(seed / name, dest / name)
if stage in ('cx-trial', 'gmu-clocks', 'gmu-parent', 'arc-mol', 'ddr-smem', 'ddr-smem-v11', 'rsc-history', 'rsc-uboot', 'drv2-consumers'):
    loader = seed.parent/'cepheus-uboot-rx2/cepheus-uboot-ro-rx2-idle.img'
    if digest(loader) != 'acf30b8988c36aec09bba03af72d5714f893aa33139333326efd34105462a36e':
        raise SystemExit('This diagnostic requires the verified read-only U-Boot RX2 image')
    shutil.copy2(loader, dest/'cepheus-ufs-loader.img')
if stage in ('native-owner', 'native-cp', 'native-blit', 'native-render', 'native-compute', 'native-runtime', 'native-metal', 'native-metal-air', 'native-metal-texture', 'native-ca', 'ca-software'):
    loader = Path(os.environ['A640_NATIVE_LOADER'])
    if digest(loader) != os.environ['A640_NATIVE_LOADER_SHA256']:
        raise SystemExit('Native power-owner loader SHA-256 mismatch')
    shutil.copy2(loader, dest/'cepheus-ufs-loader.img')
words = (seed / 'bootargs.txt').read_text().split()
audio_hal = os.environ.get('A640_CA_AUDIO') == '1'
if audio_hal and (stage not in ('native-ca', 'ca-software') or not os.environ.get('A640_CA_SCENARIO')
                  or not os.environ.get('A640_CA_RESOURCES') or
                  [word for word in words if word.startswith('sound=')] != ['sound=0']):
    raise SystemExit('A640_CA_AUDIO requires a CA resource helper, scenario and sound=0')
buttons = ('buttons=1', 'button_actions=1') if stage in ('drv2-consumers', 'vayu-hfi', 'native-owner', 'native-cp', 'native-blit', 'native-render', 'native-compute', 'native-runtime', 'native-metal', 'native-metal-air', 'native-metal-texture', 'native-ca', 'ca-software') else ('buttons=0',)
for token in ('gpu=0','metal=0',*buttons,'ufs=2','ufs_write=0','ufs_native=0','root_apfs=ufs_darwin'):
    if words.count(token) != 1 or sum(w.startswith(token.split('=')[0]+'=') for w in words) != 1:
        raise SystemExit(f'Unexpected seed boot arguments: {token}')
if any(word.split('=')[0].startswith('adreno') for word in words):
    raise SystemExit('Seed already supplies an Adreno argument.')
if stage in ('native-owner', 'native-cp', 'native-blit', 'native-render', 'native-compute', 'native-runtime', 'native-metal', 'native-metal-air', 'native-metal-texture', 'native-ca', 'ca-software'):
    if stage in ('native-ca', 'ca-software') and os.environ.get('A640_CA_TOUCH') == '1':
        if words.count('touchscreen=1') != 1:
            raise SystemExit('Native touch diagnostic requires the verified touch-enabled seed')
    else:
        words = ['touchscreen=0' if word == 'touchscreen=1' else word for word in words]
if stage in ('native-metal', 'native-metal-air', 'native-metal-texture', 'native-ca'):
    words = ['metal=1' if word == 'metal=0' else word for word in words]
    words.extend(('metal_procs=backboardd', 'metal_fps=1') if stage == 'native-ca' else ('metal_procs=cepheus-metal-api',))
(dest/'bootargs.txt').write_text(' '.join([*words, *([argument] if argument else [])])+'\n')
if stage in ('inventory', 'firmware', 'gmu-clocks', 'gmu-parent', 'native-owner', 'native-cp', 'native-blit', 'native-render', 'native-compute', 'native-runtime', 'native-metal', 'native-metal-air', 'native-metal-texture', 'native-ca', 'ca-software'):
    packing = runpy.run_path(str(here.parent / 'prepare-clock-root.py'))
    entries = packing['read_root'](seed/'root.apfs')
    if stage == 'inventory':
        entries['/bin/phone-dtb'] = entries['/bin/rwtouch']._replace(data=(dest/'phone-dtb').read_bytes())
        probe = (b'/hakios/bin/phone-dtb boot /dev/rufs_boot 1\n'
                 b'/hakios/bin/phone-dtb dtbo /dev/rufs_dtbo 6\n')
        entries['/etc/rc'] = entries['/etc/rc']._replace(data=probe+entries['/etc/rc'].data)
    else:
        base = seed.parent/'cepheus-a640-stock'
        stock = json.loads((here.parent/'a640-stock.json').read_text())
        for directory in ('/fw', '/fw/a640'):
            entries.setdefault(directory, entries['/bin'])
        for file in stock['firmware']:
            source = base/file['path']
            if source.stat().st_size != file['bytes'] or digest(source) != file['sha256']:
                raise SystemExit(f'Firmware hash mismatch: {source}')
            entries['/fw/a640/'+source.name] = packing['Entry'](0o100644,0,0,source.read_bytes())
    if stage in ('native-runtime', 'native-metal', 'native-metal-air', 'native-metal-texture'):
        probe = Path(os.environ['A640_NATIVE_PROBE'])
        if digest(probe) != os.environ['A640_NATIVE_PROBE_SHA256']:
            raise SystemExit('Native Metal probe SHA-256 mismatch')
        name = 'cepheus-metal-api' if stage in ('native-metal', 'native-metal-air', 'native-metal-texture') else 'cepheus-metal-probe'
        entries['/bin/' + name] = packing['Entry'](0o100755, 0, 0, probe.read_bytes())
        entries['/etc/rc'] = entries['/etc/rc']._replace(data=('/hakios/bin/' + name + '\n' + ('sleep 180\n' if stage in ('native-metal', 'native-metal-air', 'native-metal-texture') else '')).encode() + entries['/etc/rc'].data)
    if stage in ('native-metal', 'native-metal-air', 'native-metal-texture', 'native-ca'):
        bundle = Path(os.environ['A640_NATIVE_METAL'])
        executable = bundle / 'HakiosMetal'
        if digest(executable) != os.environ['A640_NATIVE_METAL_SHA256']:
            raise SystemExit('A640 Metal frontend SHA-256 mismatch')
        entries['/lib/HakiosMetal.bundle'] = entries['/bin']
        for file, mode in (('HakiosMetal', 0o100755), ('Info.plist', 0o100644)):
            entries['/lib/HakiosMetal.bundle/' + file] = packing['Entry'](mode, 0, 0, (bundle / file).read_bytes())
    if stage in ('native-ca', 'ca-software') and os.environ.get('A640_CA_SCENARIO'):
        scenario = Path(os.environ['A640_CA_SCENARIO'])
        if digest(scenario) != os.environ['A640_CA_SCENARIO_SHA256']:
            raise SystemExit('CA scenario SHA-256 mismatch')
        entries['/etc/rc'] = entries['/etc/rc']._replace(data=scenario.read_bytes())
        shutil.copy2(scenario, dest/'ca-scenario.rc')
        if os.environ.get('A640_CA_RESOURCES'):
            resources = Path(os.environ['A640_CA_RESOURCES'])
            helper = Path(os.environ['A640_CA_HELPER'])
            cpu = Path(os.environ['A640_CA_CPU'])
            if digest(helper) != os.environ['A640_CA_HELPER_SHA256'] or digest(cpu) != os.environ['A640_CA_CPU_SHA256']:
                raise SystemExit('CA resource/CPU helper SHA-256 mismatch')
            for directory in ('/overlays', '/overlays/RenderBox.framework', '/overlays/RenderBox.framework/_CodeSignature'):
                entries[directory] = entries['/bin']
            expected = {
                'Info.plist': 'd8f18bd4f3c40c2f3057c455eae29897f421f99dc44bafea50c958e87b559835',
                '_CodeSignature/CodeResources': '3c727b0f043e463c0227db49cef54c5567715986d08a46c98923c9bb73585e5a',
                'default.metallib': '88b0364afbfa19ed4fd0abf59b4b489448a1ff698b93001b45b2c57b74aece84',
                'archive.metallib': 'ab9b3b4a6943bf679c3985beb20ea5eb1307fd1c5c0072c09e0cd39e80cb108f',
            }
            for name, sha in expected.items():
                if digest(resources/name) != sha:
                    raise SystemExit('Stock 24B156 RenderBox resource SHA-256 mismatch: ' + name)
                entries['/overlays/RenderBox.framework/' + name] = packing['Entry'](0o100644, 0, 0, (resources/name).read_bytes())
            entries['/bin/cepheus-ca-resources'] = packing['Entry'](0o100755, 0, 0, helper.read_bytes())
            entries['/bin/cepheus-ca-load'] = packing['Entry'](0o100755, 0, 0, cpu.read_bytes())
            if audio_hal:
                add_audio_hal(entries, packing, entries['/bin/cepheus-ca-resources'].data, proof)
            prefix = (b'/hakios/bin/cepheus-ca-resources' + (b' --audio-hal' if audio_hal else b'') +
                      b'\n/hakios/bin/cepheus-ca-load 135 10 15 &\n')
            entries['/etc/rc'] = entries['/etc/rc']._replace(data=prefix + entries['/etc/rc'].data)
            shutil.copy2(helper, dest/'ca-resources')
            shutil.copy2(cpu, dest/'ca-load-probe')
            for variable, inventory in (('A640_CA_COREIMAGE', 'coreimage'), ('A640_CA_ICONRENDERING', 'iconrendering')):
                if os.environ.get(variable):
                    add_ca_framework(entries, packing, here / f'{inventory}-resources-24B156.json',
                                     Path(os.environ[variable]), entries['/bin/cepheus-ca-resources'].data)
    with tempfile.TemporaryDirectory(dir=dest) as t:
        packing['write_root'](entries,Path(t),dest/'root.apfs')
    if packing['read_root'](dest/'root.apfs') != entries:
        raise SystemExit('RAM root content, modes or ownership failed readback.')
manifest = {'stage':stage,'system_sha256_from_ufs_install_proof':proof['readback_sha256'],
            'bootargs':(dest/'bootargs.txt').read_text().strip(),
            'files':{p.name:{'bytes':p.stat().st_size,'sha256':digest(p)}
                     for p in sorted(dest.iterdir()) if p.is_file()}}
if (dest / 'native-source').is_dir():
    manifest['native_sources'] = {
        str(p.relative_to(dest)): {'bytes': p.stat().st_size, 'sha256': digest(p)}
        for p in sorted((dest / 'native-source').rglob('*')) if p.is_file()
    }
(dest/'manifest.json').write_text(json.dumps(manifest,indent=2)+'\n')
