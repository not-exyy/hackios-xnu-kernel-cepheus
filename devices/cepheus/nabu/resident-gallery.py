"""One checked var_store transaction per cold boot, on Mi 9 only.

Apply after venus-loader.py and before resident-rx2.py. The command line
must include one gallery=1 or gallery=2 placeholder for writable boots.
OpenDuet checks both archive bodies. RX2 selects the same slot from their
headers, narrows the write range, then fixes up only XNU's RAM boot args.
"""
from hashlib import sha256
from pathlib import Path
import runpy

HERE = Path(__file__).resolve().parent
BASE = runpy.run_path(str(HERE / 'venus-loader.py'))
VA = runpy.run_path(str(HERE / 'venus-loader-archive.py'))
pin = runpy.run_path(str(HERE / 'build-venus-loader.py'))['pin']
once = BASE['once']
POLICY = (HERE / 'resident-gallery.h').read_text()


def bindings(gpt):
    # Reuse the pinned GPT representation. Neither slot's header nor its
    # next generation is embedded in the binary.
    fixed = VA['bindings'](0, gpt, [], 0)
    start = fixed.index('static const uint8_t va_gpt')
    end = fixed.index('static const uint8_t va_heads')
    return VA['ufs']['profile_header']() + fixed[start:end] + '''static uint8_t va_heads[2][4096];
static unsigned va_slot;
static uint64_t va_next;
#define VA_SLOT va_slot
#define VA_NEXT va_next
'''


def patch_duet(source):
    source = VA['patch_duet'](source)
    first = source.index('_Static_assert(VA_SLOT == 0')
    source = source[:first] + source[source.index('static struct ufs_part *va_part;', first):]
    first = source.index('static void va_prepare(void)')
    source = (source[:first] + '#define RG_OPENDUET\n' + POLICY + '\n#undef RG_OPENDUET\n' +
              source[source.index('static int va_zero(', first):])
    # Retain the CDB, partition, FUA and flush checks in venus-loader-archive.h.
    # A change in the GPT or either header after boot permanently cancels admission.
    source = once(source, '''if (lba != VA_FIRST || size != VA_BLOCK || !va_zero(buffer, VA_BLOCK) || !va_matches(part))
			return EFI_WRITE_PROTECTED;''', '''if (lba != VA_FIRST || size != VA_BLOCK || !va_zero(buffer, VA_BLOCK))
			return EFI_WRITE_PROTECTED;
		if (!va_matches(part)) {
			va_state = VA_LOCKED;
			return EFI_WRITE_PROTECTED;
		}''')
    return once(source, 'size != VA_BLOCK || !va_commit(buffer)',
                'size != VA_BLOCK || !va_commit(buffer) || !rg_header(buffer, VA_SLOT)')


def patch_service(source):
    anchor = 'static void\nblock_start(void)'
    source = once(source, anchor, VA['ufs']['profile_header']() + POLICY + '\n' + anchor)
    source = once(source, 'if (block_write_part >= 0) {', '''rg_selected = 0;
	if (block_write_part >= 0) {
		rg_selected = rg_pick(block_bios[block_write_part]);
		if (!rg_selected) block_write_part = -1;
	}
	if (block_write_part >= 0) {''')
    anchor = 'lba >= BLOCK_WRITE_END || count > BLOCK_WRITE_END - lba)'
    source = once(source, anchor, anchor[:-1] + ' || !rg_permits(lba, count))')
    # A write, flush or readback error closes RX2's gate, even if the
    # device accepted the command before reporting a failure.
    anchor = '''if (!EFI_ERROR(s)) {
					block_writes++;'''
    return once(source, anchor, '''if (EFI_ERROR(s)) {
					rg_selected = 0;
					block_write_part = -1;
				} else {
					block_writes++;''')


def patch_run(source):
    anchor = '\t/* --- device tree ---------------------------------------------------- */'
    return once(source, anchor, '''	if (!rg_bind(ba->commandLine, n)) {
		print("gallery: no verified inactive slot or invalid gallery argument\\n");
		return 0;
	}

''' + anchor)


def apply(od, rx):
    """Patch private source copies only. Return (boards_directory, profile_metadata)."""
    gpt, board = VA['private_inputs'](pin)
    originals = [(od / 'OpenDuet.c', BASE['DUET'] / 'OpenDuet.c', BASE['patch_duet'], patch_duet),
                 (rx / 'src/run.c', BASE['RX2'] / 'src/run.c', BASE['patch_rx2'], patch_run),
                 (rx / 'src/ufs_service.c', BASE['RX2'] / 'src/ufs_service.c', str, patch_service)]
    changes = {}
    for path, seed, transform, patch in originals:
        expected = transform(seed.read_text())
        if path.is_symlink() or path.stat().st_nlink != 1 or path.samefile(seed) or path.read_text() != expected:
            raise ValueError(f'Expected a private copy after venus-loader.py: {path}')
        changes[path] = patch(expected)
    boards = rx.parent / 'boards'
    boards.mkdir()
    with (od / 'venus-archive-bindings.h').open('x') as out:
        out.write(bindings(gpt))
    (boards / 'platforms.h').write_bytes(board)
    for path, changed in changes.items():
        path.write_text(changed)
    return boards, dict(gpt_sha256=sha256(gpt).hexdigest(), platforms_sha256=sha256(board).hexdigest(),
                        selection='older slot after GPT, both headers and both archive CRCs',
                        first_block=2097152, end_block_exclusive=3145728, blocks_per_slot=524288,
                        block_bytes=4096, commits_per_boot=1,
                        operation='WRITE10 FUA, SYNCHRONIZE CACHE10, RX2 CRC32 readback')
