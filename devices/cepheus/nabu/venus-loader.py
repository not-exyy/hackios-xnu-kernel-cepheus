"""Instrument copies of the pinned cepheus OpenDuet and read-only RX2."""
from hashlib import sha256
import os
from pathlib import Path

HERE = Path(__file__).resolve().parent
BASE = HERE.parents[2] / 'build/cepheus-a640-vayu-port'
DUET = Path(os.environ.get('CEPHEUS_DUET_DIR', BASE / 'offline-openduet-metal-20261220')) / 'Darwin-OpenCore/boot/opencore/Platform/OpenDuet'
RX2 = Path(os.environ.get('CEPHEUS_RX2_DIR', BASE / 'offline-upstream-20261215/rx2/ro')) / 'rx2'
COMMON = '''#define VP_EFI_GUID {0x719f12d1,0x4467,0x4fcc,{0x89,0x80,0xb6,0xc0,0x25,0x57,0xae,0x36}}
static const uint64_t venus_loader_tag[4] = { 0x97600000, 0x500000, 9, 1 };
'''


def checked(path, original, digest):
    if path.is_symlink() or path.samefile(original):
        raise ValueError(f'Use a separate source copy for {path.name}')
    data = path.read_bytes()
    if sha256(data).hexdigest() != digest:
        raise ValueError(f'Unexpected loader source {path.name}')
    return data.decode()


def once(source, anchor, replace):
    if source.count(anchor) != 1:
        raise ValueError(f'Unexpected loader anchor {anchor!r}')
    return source.replace(anchor, replace)


def patch_duet(source):
    checks, verify = (HERE / 'venus-loader-duet.h').read_text().split('/* VP_VERIFY:')
    before = 'static void read_tree(const uint8_t *dtb)'
    source = once(source, before, COMMON + checks + before)
    before = 'static uint64_t page_attrs(uint64_t base, uint64_t end)'
    source = once(source, before, '/* VP_VERIFY:' + verify + '\n' + before)
    after = 'names[depth] = name;'
    source = once(source, after, after + '\n\t\t\tvp_begin(depth, name);')
    before = '\t\t\t/* Check the actual ABL tree'
    source = once(source, before, '''			if (!vp_property(depth, prop, value, len)) vp.invalid = 1;
''' + before)
    before = '\tmap_all();'
    source = once(source, before, '''	vp.verified = vp_verify(dtb, base, image_bytes);
''' + before)
    # If ABL already cut a hole out of /memory, stock page_attrs may otherwise
    # describe it as MMIO. Exclude it at all three translation levels.
    for expr in ('base, end', 'gb, gb + GiB', 'block, end'):
        call = 'cepheus_zap_overlaps(' + expr + ')'
        source = once(source, call, '(' + call + ' || (vp.verified && vp_overlap(' + expr + ')))')
    after = '\t\tcepheus_zap_ready = 1;'
    source = once(source, after, after + '''
		if (vp.verified && map_count + usable_count + 8 < MAX_DESCRIPTORS) {
			map_insert(VP_BASE, (VP_END - VP_BASE) / PAGE, EfiReservedMemoryType);
			vp.published = 1;
		}''')
    after = 'bs_install_configuration_table(&log_guid, &duet_log);'
    return once(source, after, after + '''
	if (vp.published) {
		static const efi_guid vp_guid = VP_EFI_GUID;
		(void)bs_install_configuration_table(&vp_guid, (void *)(uintptr_t)venus_loader_tag);
	}''')


def patch_rx2(source):
    before = 'static int\nrun_kernel(int have_checkpoint, uint64_t checkpoint)'
    source = once(source, before, (HERE / 'venus-loader-export.h').read_text() + '\n' + before)
    run = '\t\t\tint64_t status = run_on_other_cpu(kernel_mpidr, entry_va + slide, ba_pa, kernel_live, slide, kernel_budget);'
    bind = '\t\t\tif (venus_handoff) venus_recording_bind(kernel_live, slide, kern_lo, kern_hi);\n'
    source = once(source, run, bind + run + '\n\t\t\tvenus_recording_pa = 0;')
    after = '\tdt_begin(&w, "chosen");'
    return COMMON + (HERE / 'venus-loader-rx2.h').read_text() + once(source, after, after + '''
	bool venus_handoff = venus_loader_claim(map_buf, sizeof(map_buf), phys_base, win_size);
	if (venus_handoff)
		dt_prop(&w, "venus-pil", venus_loader_tag, sizeof(venus_loader_tag));''')


def patch_commands(source):
    before = '\t\t} else if (starts_with(cmd, "oem stop")) {'
    return once(source, before, '''		} else if (str_eq(cmd, "oem venus")) {
			if (venus_recording_stage()) fb_reply("OKAY", "");
			else fb_reply("FAIL", "no live Venus recording");
''' + before)


def apply(openduet_dir: Path, rx2_dir: Path):
    duet, rx = openduet_dir / 'OpenDuet.c', rx2_dir / 'src/run.c'
    commands = rx2_dir / 'src/commands.c'
    a = checked(duet, DUET / 'OpenDuet.c', '3991d1ffe9be73fade0581787a7e14d3651c1fdfc0c2678785b1c276b5a760c5')
    b = checked(rx, RX2 / 'src/run.c', 'c8a47f781995d345c19afa5913ad2a31a6aa9b5b36bf36be9b706a0e83d3688b')
    checked(rx2_dir / 'loader.c', RX2 / 'loader.c', 'ccdf3ccab95bcb85d7c986518ca8dfbe17311c3059f8c356c591986b396d0ea0')
    c = checked(commands, RX2 / 'src/commands.c', 'e10d94ab4c3a7c52000d0a6684b7a048c066136e2ac89c5e10ccc8375ebe5c7c')
    a, b, c = patch_duet(a), patch_rx2(b), patch_commands(c)
    duet.write_text(a)
    rx.write_text(b)
    commands.write_text(c)
