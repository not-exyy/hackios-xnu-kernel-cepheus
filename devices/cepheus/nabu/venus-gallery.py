#!/usr/bin/env python3
"""Patch a fresh stage-21 camera.c and matching ufs.c for a single Mi 9 gallery save."""
from hashlib import sha256
from pathlib import Path
import argparse
import runpy

UFS_SHA = 'e91564282725df11379b5db42d1a6cd6cd8423233121d2a7dfef7f2876c0c7b0'

UFS_GATE = r'''
/* Only the dedicated gallery build contains this gate. RX2 and OpenDuet
 * independently restrict writes to their backed-up inactive slot. XNU
 * must finish camera DMA before the first writer can take var_busy. */
extern bool darwin_camera_gallery_drain(void);
bool darwin_ufs_gallery_capture(void);
enum { GALLERY_CAPTURE, GALLERY_DRAINING, GALLERY_ARCHIVE };
static unsigned gallery_phase;
static uint64_t gallery_first;

static bool
gallery_arg(const char *arg, uint32_t expected)
{
	uint32_t n = 0;
	return PE_parse_boot_argn(arg, &n, sizeof(n)) && n == expected;
}

static uint32_t
gallery_selection(void)
{
	uint32_t slot = 0;
	if (!PE_parse_boot_argn("gallery", &slot, sizeof(slot)) || (slot != 1 && slot != 2) ||
	    !gallery_arg("ufs", 2) || !gallery_arg("ufs_native", 0) || !gallery_arg("ufs_write", 1) ||
	    !gallery_arg("var_store", 1) || !gallery_arg("cam", 5) || !gallery_arg("venus_probe", 1) ||
	    !gallery_arg("venus_stage", 21) || !ufs_ready || ufs_dead || ufs_closing || ufs_native_on ||
	    ufs_native_mapped || !ufs_page || ufs_write_part < 0 || (uint32_t)ufs_write_part >= ufs_parts ||
	    ufs_page->kernel_native.list_in || ufs_page->write_part_plus_one != (uint32_t)ufs_write_part + 1 ||
	    ufs_page->write_first != 2097152 || UFS_WRITE_FIRST != 2097152 || UFS_WRITE_END != 3145728 ||
	    UFS_DARWIN_FIRST != CEPHEUS_DARWIN_FIRST || UFS_DARWIN_BLOCKS != CEPHEUS_DARWIN_BLOCKS) return 0;
	volatile struct loader_block_part *p = &ufs_page->part[ufs_write_part];
	return !p->flags && !p->unit && !p->lun && p->start_lba == UFS_DARWIN_FIRST &&
	    p->blocks == UFS_DARWIN_BLOCKS && p->block_size == 4096 &&
	    !strncmp((const char *)p->name, "darwin", 7) ? slot : 0;
}

bool
darwin_ufs_gallery_capture(void)
{
	return __atomic_load_n(&gallery_phase, __ATOMIC_ACQUIRE) == GALLERY_CAPTURE && gallery_selection();
}

/* Do not hold a UFS lock across the camera stop barrier. The camera may
 * need to finish a read. A failed drain leaves writes disabled until reboot. */
static bool
gallery_begin_save(void)
{
	uint32_t slot = gallery_selection();
	unsigned initial = GALLERY_CAPTURE;
	if (!slot || !__atomic_compare_exchange_n(&gallery_phase, &initial, GALLERY_DRAINING,
	    false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return false;
	if (!darwin_camera_gallery_drain() || gallery_selection() != slot) {
		printf("camera-store: camera or Venus not idle, writes disabled\n");
		return false;
	}
	gallery_first = 2097152ULL + (slot - 1) * 524288ULL;
	__atomic_store_n(&gallery_phase, GALLERY_ARCHIVE, __ATOMIC_RELEASE);
	printf("camera-store: camera and Venus idle, allowing slot %u\n", slot - 1);
	return true;
}

static bool
gallery_write_allowed(uint64_t lba, uint64_t count)
{
	if (__atomic_load_n(&gallery_phase, __ATOMIC_ACQUIRE) != GALLERY_ARCHIVE ||
	    ufs_native_on || ufs_native_mapped || ufs_page->kernel_native.list_in) return false;
	uint64_t end = gallery_first + 524288;
	return count && lba >= gallery_first && lba < end && count <= end - lba;
}

'''

CAMERA_GATE = r'''
extern bool darwin_ufs_gallery_capture(void);
bool darwin_camera_gallery_drain(void);
bool darwin_camera_stop(bool forced);

static bool
venus_storage_allowed(void)
{
	uint32_t writable = 0;
	if (!PE_parse_boot_argn("ufs_write", &writable, sizeof(writable))) return false;
	return writable == 0 || (writable == 1 && venus_app_mode && darwin_ufs_gallery_capture());
}

bool
darwin_camera_gallery_drain(void)
{
	/* SESSION_STOP permanently closes admission. A quarantined worker
	 * retains its wired pages and never authorizes a UFS writer. */
	return venus_app_mode && cepheus_camera() && !fake && level == 5 && !venus_quarantined() &&
	    darwin_camera_stop(false) && session_stopping() && !venus_quarantined() &&
	    !__atomic_load_n(&venus_app_busy, __ATOMIC_ACQUIRE);
}

'''


def once(source, old, new):
    if source.count(old) != 1:
        raise ValueError(f'Unexpected gallery source at {old!r}')
    return source.replace(old, new)


def patch_ufs(source):
    if sha256(source.encode()).hexdigest() != UFS_SHA:
        raise ValueError('Expected the clean Mi 9 UFS implementation')
    before = '/* The claim on the store: 1 takes it'
    storage = runpy.run_path(str(Path(__file__).resolve().parents[1] / 'ufs_var.py'))
    source = once(source, before, storage['profile_header']() + UFS_GATE + before)
    before = '\tlck_mtx_lock(&ufs_write_mtx);\n\tif (value == 1) {'
    source = once(source, before, '\tif (value == 1 && !gallery_begin_save()) return EBUSY;\n' + before)
    before = 'if (lba < UFS_WRITE_FIRST || lba >= UFS_WRITE_END || blocks > UFS_WRITE_END - lba)'
    return once(source, before, before[:-1] + ' ||\n\t    !gallery_write_allowed(lba, blocks))')


def patch_camera(source):
    before = 'static void\nvenus_app_prepare(void)\n{\n\tif (!venus_dev_allowed()) return;'
    source = once(source, before, CAMERA_GATE + before.replace('!venus_dev_allowed()',
                  '!venus_dev_allowed() || !venus_storage_allowed()'))
    source = once(source, 'uint32_t probe = 0, writable = 1;', 'uint32_t probe = 0;')
    return once(source, '!PE_parse_boot_argn("ufs_write", &writable, sizeof(writable)) || writable != 0 ||',
                '!venus_storage_allowed() ||')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('ufs', type=Path)
    parser.add_argument('camera', type=Path)
    args = parser.parse_args()
    if args.ufs.name != 'ufs.c' or args.camera.name != 'camera.c' or args.ufs.parent != args.camera.parent:
        parser.error('Supply ufs.c and camera.c from the same fresh stage-21 source tree')
    if any(p.is_symlink() or p.stat().st_nlink != 1 for p in (args.ufs, args.camera)):
        parser.error('Expected private copies of both files')
    ufs = patch_ufs(args.ufs.read_text())
    camera = patch_camera(args.camera.read_text())
    args.ufs.write_text(ufs)
    args.camera.write_text(camera)
