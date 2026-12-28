"""One Mi 9 var_store save, bound to a verified inactive slot and its backup."""
from hashlib import sha256
from pathlib import Path
import runpy

HERE = Path(__file__).resolve().parent
ufs = runpy.run_path(str(HERE.parent / 'ufs_var.py'))
once = runpy.run_path(str(HERE / 'venus-loader.py'))['once']


def backup_headers(slot, backup):
    """Audit the actual saved data, including the archive that must survive this boot."""
    if slot not in (0, 1):
        raise ValueError('Expected slot 0 or 1')
    if backup is None:
        raise ValueError('Provide both backed-up slots with --archive-backup')
    directory = backup
    files = [directory / f'archive-{i}.bin' for i in range(2)]
    if not all(p.is_file() and not p.is_symlink() for p in files):
        raise ValueError('Need both var_store backups as regular files')
    block = ufs['BLOCK']

    def read_at(offset, size):
        index, start = divmod(offset - ufs['FIRST'], ufs['SLOT_BYTES'])
        with files[index].open('rb') as f:
            f.seek(start)
            return f.read(size)

    headers = [read_at(ufs['FIRST'] + i * ufs['SLOT_BYTES'], block) for i in range(2)]
    slots = ufs['audit_slots'](read_at)
    for i, record in enumerate(slots):
        length = block + ((record.get('bytes', 0) + block - 1) // block * block)
        if length != files[i].stat().st_size:
            raise ValueError(f'Unexpected length of {files[i]}')
        head = read_at(ufs['FIRST'] + i * ufs['SLOT_BYTES'], block)
        if head != headers[i] or len(head) != block or any(head[ufs['HEADER'].size:]):
            raise ValueError('Backup changed or contains unrecognized var_store header padding')
        record['header_sha256'] = sha256(head).hexdigest()
    active = slots[1 - slot].get('generation', 0)
    if active <= slots[slot].get('generation', 0) or active == (1 << 64) - 1:
        raise ValueError('The selected slot must be empty or older than the verified active slot')
    return headers, slots


def patch_duet(source):
    guard, partition = (HERE / 'venus-loader-archive.h').read_text().split('/* VA_AFTER_IO */')
    before = 'static efi_status ufs_command('
    source = once(source, before, '#include "venus-archive-bindings.h"\n' + guard + before)
    source = once(source, """	if ((duet_config.flags & DUET_CEPHEUS_GPU) &&
	    (dir != UFS_IN || cdb_len != 10 || (cdb[0] != 0x25 && cdb[0] != 0x28)))""",
                  '	if (!va_command(lun, cdb, cdb_len, dir, data, bytes))')
    before = '	return ufs_command(((struct ufs_unit *)self)->lun, cdb, 10, UFS_NONE, NULL, 0);'
    source = once(source, before, """	efi_status status = ufs_command(((struct ufs_unit *)self)->lun, cdb, 10, UFS_NONE, NULL, 0);
	va_dirty = 0;
	if (status != EFI_SUCCESS) va_state = VA_LOCKED;
	return status;""")
    # The whole-unit write entry point cannot dispatch any write, even on a different board.
    source = once(source, '''	if (!UFS_WRITES || (duet_config.flags & DUET_CEPHEUS_GPU)) {
		return EFI_WRITE_PROTECTED;
	}
	return ufs_io(self, media_id, lba, size, buffer, 1);''', '''	(void)self; (void)media_id; (void)lba; (void)size; (void)buffer;
	return EFI_WRITE_PROTECTED;''')
    source = once(source, 'u->media.read_only = !UFS_WRITES || (duet_config.flags & DUET_CEPHEUS_GPU);',
                  'u->media.read_only = 1;')
    source = once(source, '''	if (duet_config.flags & DUET_CEPHEUS_GPU) {
		return EFI_SUCCESS;    /* This profile never has dirty blocks to flush. */
	}
''', '')
    before = '		efi_status st = ufs_command(unit->lun, cdb, 10, write ? UFS_OUT : UFS_IN, dma, chunk);'
    source = once(source, before, '		if (write) cdb[1] = 8; /* WRITE(10) FUA */\n' + before)
    before = 'static efi_status ufs_part_io('
    source = once(source, before, 'static efi_status va_write(struct ufs_part *, uint64_t, uint64_t, void *);\n\n' + before)
    source = once(source, 'return write ? ufs_write_blocks(&part->unit->bio, part->unit->media.media_id, part->start + lba, size, buffer)',
                  'return write ? va_write(part, lba, size, buffer)')
    before = 'static void ufs_start(void)'
    source = once(source, before, partition + before)
    return once(source, '	say("  partitions", ufs_part_count);', '	say("  partitions", ufs_part_count);\n	va_prepare();')


def bindings(slot, gpt, headers, generation):
    def array(name, chunks):
        rows = [', '.join(f'[{i}]={b}' for i, b in enumerate(chunk) if b) or '0' for chunk in chunks]
        return f'static const uint8_t {name}[][4096] = {{\n' + ''.join('{' + row + '},\n' for row in rows) + '};\n'

    if sha256(gpt).hexdigest() != ufs['GPT_SHA256']:
        raise ValueError('GPT differs from the private profile')
    return (ufs['profile_header']() + f'#define VA_SLOT {slot}u\n#define VA_NEXT {generation}ULL\n' +
            array('va_gpt', [gpt[i:i + 4096] for i in range(4096, 20480, 4096)]) +
            array('va_heads', headers))


def private_inputs(pin):
    if not ufs['PLATFORMS_SHA256']:
        raise ValueError('Set CEPHEUS_UFS_PROFILE with a pinned platforms header')
    return (pin(ufs['GPT_PATH'], ufs['GPT_SHA256']),
            pin(ufs['PLATFORMS_PATH'], ufs['PLATFORMS_SHA256']))


def apply(od, rx, slot, backup, pin):
    gpt, board = private_inputs(pin)
    heads, slots = backup_headers(slot, backup)
    boards = rx.parent / 'boards'
    boards.mkdir()
    (boards / 'platforms.h').write_bytes(board)
    source = od / 'OpenDuet.c'
    source.write_text(patch_duet(source.read_text()))
    generation = slots[1 - slot]['generation'] + 1
    (od / 'venus-archive-bindings.h').write_text(bindings(slot, gpt, heads, generation))
    first = (ufs['FIRST'] + slot * ufs['SLOT_BYTES']) // ufs['BLOCK']
    end = first + ufs['SLOT_BYTES'] // ufs['BLOCK']
    service = rx / 'src/ufs_service.c'
    before = 'lba >= BLOCK_WRITE_END || count > BLOCK_WRITE_END - lba)'
    service.write_text(once(service.read_text(), before, before[:-1] +
                            f' ||\n			    lba < {first}ULL || lba >= {end}ULL || count > {end}ULL - lba)'))
    return boards, dict(slot=slot, first_block=first, end_block_exclusive=end, block_bytes=ufs['BLOCK'],
                        backups=slots, generation=generation, platforms_sha256=sha256(board).hexdigest(),
                        gpt_sha256=ufs['GPT_SHA256'], operation='WRITE10 FUA, SYNCHRONIZE CACHE10, RX2 CRC32 readback')
