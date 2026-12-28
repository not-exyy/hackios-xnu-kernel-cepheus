#!/usr/bin/env python3
"""Exercise the stage-21 worker and archive barrier together with a pthread camera model."""
from pathlib import Path
import os
import runpy
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
profile = runpy.run_path(str(HERE / 'venus-gallery.py'))
TOP = HERE.parents[2]
source = Path(os.environ.get('CEPHEUS_DARWIN_SRC', TOP / 'references/cepheus-darwin-nabu')) / 'drivers/board/ufs.c'
if not source.is_file():
    raise SystemExit('Set CEPHEUS_DARWIN_SRC to the rear tree prepared with prepare-darwin.py. See DRIVER-SOURCES.md.')
with runpy.run_path(str(HERE.parent / 'test-ufs-var.py'))['synthetic_profile']():
    ufs = profile['patch_ufs'](source.read_text())
assert ufs.index('if (value == 1 && !gallery_begin_save())') < ufs.index('lck_mtx_lock(&ufs_write_mtx);')
assert '!gallery_write_allowed(lba, blocks)' in ufs
device = (HERE / 'venus-device.h').read_text()
probe = (HERE / 'venus-probe.c').read_text()
camera = profile['patch_camera'](device + probe)
assert '!venus_storage_allowed() ||' in camera
camera = camera[:camera.index(probe[:45])]
original = (HERE / 'test-venus-device.c').read_text()

SUPPORT = r"""
static uint32_t level = 5;
static int ufs_write_part = 0;
static uint32_t ufs_parts = 1;
static bool ufs_ready = true, ufs_dead, ufs_closing, ufs_native_on, ufs_native_mapped;
#define UFS_WRITE_FIRST 2097152
#define UFS_WRITE_END 3145728
#define UFS_DARWIN_FIRST (1ULL << 20)
#define UFS_DARWIN_BLOCKS ((1ULL << 23) - 5 - (1ULL << 20))
struct loader_block_part {
    char name[36];
    uint32_t block_size, flags, unit, lun;
    uint64_t start_lba, blocks;
};
static struct {
    struct loader_block_part part[1];
    struct { bool list_in; } kernel_native;
    uint32_t write_part_plus_one, write_first;
} page = { .part = {{ .name="darwin", .block_size=4096, .start_lba=UFS_DARWIN_FIRST, .blocks=UFS_DARWIN_BLOCKS }},
    .write_part_plus_one=1, .write_first=UFS_WRITE_FIRST }, *ufs_page = &page;
static struct { const char *name; uint32_t value; } args[] = {
    {"gallery",1}, {"ufs",2}, {"ufs_native",0}, {"ufs_write",1},
    {"var_store",1}, {"cam",5}, {"venus_probe",1}, {"venus_stage",21}
};
static bool PE_parse_boot_argn(const char *arg, void *out, int bytes) {
    for (unsigned i = 0; i < sizeof(args)/sizeof(*args); i++) {
        if (strcmp(arg,args[i].name)) continue;
        assert(bytes == 4);
        memcpy(out, &args[i].value, 4);
        return true;
    }
    return false;
}
static bool cepheus_camera(void) { return true; }
static bool refusing;
"""

CASES = r"""
bool darwin_camera_stop(bool forced)
{
    assert(!forced && gallery_phase == GALLERY_DRAINING);
    assert(!gallery_write_allowed(2097152,1) && !darwin_ufs_gallery_capture());
    __atomic_store_n(&stopping,true,__ATOMIC_RELEASE);
    if (vio.started) join_worker();
    return !refusing && !venus_app_busy;
}

int main(int argc, char **argv)
{
    assert(argc == 3);
    alarm(45);
    args[0].value = atoi(argv[1]);
    int failure = atoi(argv[2]);
    assert(args[0].value == 1 || args[0].value == 2);
    assert(venus_storage_allowed());
    for (unsigned i=0; i<sizeof(args)/sizeof(*args); i++) {
        uint32_t save = args[i].value;
        args[i].value = 9;
        assert(!venus_storage_allowed() && !gallery_begin_save() && !session_stopping());
        venus_app_prepare();
        assert(!venus_app_busy && !contiguous_calls);
        args[i].value = save;
    }
    args[3].value = 0;
    assert(venus_storage_allowed() && !darwin_ufs_gallery_capture());
    args[3].value = 1;
    page.part[0].lun = 1;
    assert(!venus_storage_allowed() && !gallery_begin_save());
    page.part[0].lun = 0;
    page.part[0].flags = 4;
    assert(!venus_storage_allowed());
    page.part[0].flags = 0;
    ufs_native_mapped = true;
    assert(!venus_storage_allowed());
    ufs_native_mapped = false;
    assert(!gallery_write_allowed(2097152,1));
    queues = aligned_alloc(VP_HOST,VENUS_HFI_SHARED_BYTES);
    encoder = aligned_alloc(VP_HOST,VP_HOST);
    assert(queues && encoder);
    venus_app_prepare();
    wait_ready(true);
    deny_contiguous = true; /* the next 32 MiB cannot be allocated after preview */
    switch_camera();
    switch_camera();
    expire(145000000);     /* an idle, open preview, no movie yet */
    switch_camera();
    assert(contiguous_calls == 1 && blocks == 2);
    assert(!movie_open() && !movie_frame(0) && !movie_frame(1));
    movie_close();
    wait_ready(true);
    assert(contiguous_calls == 1 && blocks == 2);
    if (failure == 1) refusing = true;
    if (failure == 2) __atomic_store_n(&fail_release,true,__ATOMIC_RELEASE);
    assert(gallery_begin_save() == (failure == 0));
    assert(!gallery_begin_save() && !venus_storage_allowed() && session_stopping());
    assert(blocks == (failure == 2 ? 2 : 0));
    assert(venus_quarantined() == (failure == 2));
    assert(!vio.started && allocated == freed);
    venus_app_prepare();
    assert(!vio.started && contiguous_calls == 1 && movie_open() == EPERM);
    uint64_t first = 2097152 + (args[0].value-1) * 524288;
    assert(!gallery_write_allowed(first-1,2) && !gallery_write_allowed(UINT64_MAX,1));
    assert(!gallery_write_allowed(first+524288,1) && !gallery_write_allowed(first+524287,2));
    assert(!gallery_write_allowed(first,0) && !gallery_write_allowed(first,UINT64_MAX));
    assert(gallery_write_allowed(first,1) == !failure);
    assert(gallery_write_allowed(first+524287,1) == !failure);
    page.kernel_native.list_in = true;
    assert(!gallery_write_allowed(first,1));
}
"""

host = original[:original.index('int main(void)')]
gate = ufs[ufs.index('#define CEPHEUS_GPT_SHA256'):ufs.index('/* The claim on the store: 1 takes it')]
host = host.replace('#include "venus-device.h"', SUPPORT + gate + camera)
host = host.replace('if (fail_survey) return;', 'if (fail_survey || !venus_storage_allowed()) return;')
with tempfile.TemporaryDirectory() as work:
    tmp = Path(work)
    (tmp / 'mock.c').write_text(host + CASES)
    subprocess.run(['clang', '-std=c11', '-I', HERE, '-O1', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function',
                    '-pthread', '-fsanitize=address,undefined', '-fno-sanitize-recover=all', tmp / 'mock.c',
                    HERE / 'venus-hfi.c', HERE / 'venus-session.c', '-o', tmp / 'mock'], check=True)
    for slot in (1, 2):
        for fault in (0, 1, 2):
            subprocess.run([tmp / 'mock', str(slot), str(fault)], check=True)
print('Both gallery slots passed preview switches, one wired reserve, drainage, shutdown and quarantine checks')
