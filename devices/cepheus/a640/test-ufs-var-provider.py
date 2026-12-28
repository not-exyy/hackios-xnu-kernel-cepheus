#!/usr/bin/env python3
"""Exercise the actual archive gate and donor WRITE10 encoder, using no media."""
import struct
import uuid
from pathlib import Path
import re
import subprocess
import sys
import tempfile

here = Path(__file__).resolve().parent
src = Path(sys.argv[1]).resolve()
if not __debug__:
    raise SystemExit('Run tests with assertions enabled')
sys.path.insert(0, str(here.parent))
import ufs_var

board = ufs_var.private_board()
storage = re.search(r'storage\s*\{([^}]*)\}', board)[1]
type_guid, unique_guid = [uuid.UUID(re.search(fr'{key}\s*=\s*"([^"]+)"', storage)[1]).bytes_le
                          for key in ('type-guid', 'unique-guid')]
first, last = [int(re.search(fr'{key}\s*=\s*<(\d+)>', storage)[1]) for key in ('first-lba', 'last-lba')]
expected = struct.pack('<16s16sQQQ72s', type_guid, unique_guid, first, last, 0, 'darwin'.encode('utf-16le'))
assert expected == ufs_var.GPT_RECORD
assert (src/'include/cepheus-ufs-profile.h').read_bytes() == ufs_var.provider_header().encode()
header = src/'include/cepheus-var-provider.h'
assert header.read_bytes() == (here/'ufs-var-provider.h').read_bytes()
subprocess.run([sys.executable, here.parent/'uboot/test-policy.py', src], check=True)

def function(code, start):
    i = code.index(start)
    return code[i:code.index('\n}', i) + 2]

efi = (src/'lib/efi_loader/efi_disk.c').read_text()
ufs = (src/'drivers/ufs/ufs-uclass.c').read_text()
disk = function(efi, 'static efi_status_t efi_disk_rw_blocks(')
assert 'n = var_write(diskobj, lba, buffer_size, buffer);' in disk
assert 'blk_dwrite(' not in efi and 'disk_blk_write(' not in efi
assert 'diskobj->media.read_only = !var_partition(desc, part, part_info, &diskobj->info);' in efi
assert 'if (!diagnostic_scsi_read_allowed(pccb) && !cepheus_var_consume(scsi_dev, pccb))\n\t\treturn -EROFS;' in ufs
assert 'scsi_plat->max_bytes_per_req = UFS_MAX_BYTES;' in ufs
assert '#define UFS_MAX_BYTES\t(128 * 256 * 1024)' in ufs
scsi = (src/'include/scsi.h').read_text()
defs = '\n'.join(re.findall(r'^#define SCSI_.*', scsi, re.M))
defs += '\n' + re.search(r'enum dma_data_direction\s*\{.*?};', (src/'include/linux/dma-direction.h').read_text(), re.S)[0]
defs += '\n' + re.search(r'struct scsi_cmd\s*\{.*?};',scsi,re.S)[0]
code = r'''
#include <stdint.h>
#include <stdio.h>
#include <stdbool.h>
#include <assert.h>
#include <string.h>
#define ARCH_DMA_MINALIGN 64
#define debug(...) ((void)0)
typedef uint64_t u64, efi_uintn_t;
typedef uint32_t u32, lbaint_t;
enum { UCLASS_SCSI=1, UCLASS_BLK, UCLASS_PARTITION, PART_TYPE_EFI, PARTITION_TYPE_GPT };
struct udevice { int cls; void *data; struct udevice *parent; };
struct blk_desc { int uclass_id, lun, target, blksz; u64 lba; int part_type; };
struct disk_partition { u64 start, size, blksz; };
struct disk_part { unsigned partnum; struct disk_partition gpt_part_info; };
struct efi_partition_info { int type; struct { unsigned char gpt[128]; } info; };
struct efi_disk_obj { struct { struct udevice *dev; } header; struct efi_partition_info info; };
#define dev_get_parent(d) ((d)->parent)
#define dev_get_uclass_plat(d) ((d)->data)
#define device_get_uclass_id(d) ((d)->cls)
static unsigned long disk_blk_write(struct udevice *, u64, u64, void *);
'''
code += defs + '\n#include "cepheus-var-provider.h"\n'
code += function((src/'drivers/scsi/scsi.c').read_text(), 'static void scsi_setup_write_ext(')
code += '\nstatic const unsigned char expected[] = {' + ','.join(map(str, expected)) + '};\n'
code += r'''
static struct blk_desc desc = { UCLASS_SCSI,0,0,4096,CEPHEUS_DISK_LAST+1,PART_TYPE_EFI };
static struct disk_part part = {32,{VAR_DISK_FIRST,CEPHEUS_DARWIN_BLOCKS,4096}};
static struct udevice ctl = {UCLASS_SCSI, NULL, NULL}, blk = {UCLASS_BLK,&desc,&ctl}, child = {UCLASS_PARTITION,&part,&blk};
static struct efi_disk_obj disk = {{&child},{PARTITION_TYPE_GPT,{{0}}}};
static unsigned char buffer[4096] __attribute__((aligned(4096)));
static unsigned sent, mode, accepted;
static unsigned long disk_blk_write(struct udevice *d, u64 rel, u64 n, void *p) {
    assert(d == &child);
    sent++;
    if (mode == 1) return 0;
    struct scsi_cmd cmd = {.dma_dir=DMA_TO_DEVICE, .datalen=n*4096, .pdata=p};
    scsi_setup_write_ext(&cmd, rel + part.gpt_part_info.start, n);
    if (mode == 2) cmd.cmd[1] = 0;
    if (mode == 3) cmd.cmd[5] ^= 1;
    if (mode == 4) cmd.pdata++;
    if (!cepheus_var_consume(&ctl,&cmd)) return 0;
    assert(!cepheus_var_consume(&ctl,&cmd));
    accepted++;
    return n;
}
typedef int efi_status_t;
enum { EFI_SUCCESS, EFI_WRITE_PROTECTED, EFI_INVALID_PARAMETER, EFI_MEDIA_CHANGED, EFI_NO_MEDIA, EFI_DISK_WRITE };
#define EFIAPI
#define EFI_ENTRY(...) ((void)0)
#define EFI_EXIT(r) (r)
struct media { bool read_only, logical_partition, media_present; u64 block_size, last_block, io_align, media_id; };
struct efi_block_io { struct media *media; };
static struct media media = {false,true,true,4096,CEPHEUS_DARWIN_BLOCKS-1,4096,1};
static struct efi_block_io io = {&media};
static int efi_disk_rw_blocks(struct efi_block_io *s, u32 id, u64 lba, u64 size, void *p, int op) {
    assert(s==&io && id==1 && op==EFI_DISK_WRITE);
    return var_write(&disk,lba,size,p) == size/4096 ? EFI_SUCCESS : EFI_WRITE_PROTECTED;
}
'''
code += function(efi,'static efi_status_t EFIAPI efi_disk_write_blocks(')
code += r'''
static int req(u64 address, u64 bytes) { return efi_disk_write_blocks(&io,1,address,bytes,buffer); }
static bool consume(const struct scsi_cmd *c) {
    assert(!var_request.controller);
    var_request.controller=&ctl;
    var_request.buffer=buffer;
    var_request.physical=VAR_DISK_FIRST+VAR_SLOT_FIRST;
    var_request.bytes=4096;
    bool ok=cepheus_var_consume(&ctl,c);
    assert(!var_request.controller);
    return ok;
}
int main(void) {
    assert(sizeof(expected)==sizeof(var_gpt) && !memcmp(var_gpt,expected,sizeof(expected)));
    memcpy(disk.info.info.gpt,expected,128);
    const u64 low=2097152, mid=2621440, high=3145728;
    for(int i=0;i<128;i++) {
        disk.info.info.gpt[i]^=1;
        assert(req(low,4096));
        disk.info.info.gpt[i]^=1;
    }
#define REFUSE(field, value) do { __typeof__(field) was=(field); (field)=(value); assert(req(low,4096)); (field)=was; } while(0)
    REFUSE(desc.lun,1); REFUSE(desc.target,1); REFUSE(desc.uclass_id,UCLASS_BLK);
    REFUSE(desc.lba,CEPHEUS_DISK_LAST); REFUSE(desc.blksz,512); REFUSE(desc.part_type,0);
    REFUSE(disk.info.type,0); REFUSE(part.partnum,31); REFUSE(part.gpt_part_info.start,VAR_DISK_FIRST+1);
    REFUSE(part.gpt_part_info.size,CEPHEUS_DARWIN_BLOCKS-1); REFUSE(part.gpt_part_info.blksz,512);
    REFUSE(disk.header.dev,&blk); REFUSE(media.read_only,true); REFUSE(media.logical_partition,false);
    REFUSE(media.media_present,false); REFUSE(media.last_block,CEPHEUS_DARWIN_BLOCKS); REFUSE(media.block_size,512);
    assert(efi_disk_write_blocks(&io,2,low,4096,buffer));
    assert(efi_disk_write_blocks(&io,1,low,4096,buffer+1));
    assert(efi_disk_write_blocks(&io,1,low,4096,NULL));
    assert(req(0,4096) && req(2042368,4096) && req(2091520,4096));
    assert(req(low-1,8192) && req(high,4096) && req(mid-1,8192) && req(high-1,8192));
    assert(req(low,0) && req(low,4095) && req(low,4097) && req(low,1025*4096));
    assert(req(low+(1ULL<<32),4096) && req(UINT64_MAX,4096) && req(low,UINT64_MAX));
    assert(!sent);
    assert(!req(low,4096) && !req(mid-1,4096) && !req(mid,4096) && !req(high-1,4096));
    assert(!req(high-1024,4194304) && !req(mid-1024,4194304));
    assert(sent==6 && accepted==6);
    for(mode=1;mode<=4;mode++) assert(req(low,4096) && !var_request.controller);
    assert(accepted==6);
    struct scsi_cmd c = {.dma_dir=DMA_TO_DEVICE, .datalen=4096, .pdata=buffer};
    scsi_setup_write_ext(&c,VAR_DISK_FIRST+VAR_SLOT_FIRST,1);
    assert(!cepheus_var_consume(&ctl,&c));
    for (unsigned op=0;op<256;op++) for (unsigned flags=0;flags<256;flags++) {
        c.cmd[0]=op; c.cmd[1]=flags;
        assert(consume(&c)==(op==0x2a && flags==0x08));
    }
    scsi_setup_write_ext(&c,VAR_DISK_FIRST+VAR_SLOT_FIRST,1);
    for(unsigned i=2;i<10;i++) for(unsigned v=0;v<256;v++) {
        struct scsi_cmd bad=c; bad.cmd[i]=v;
        assert(consume(&bad)==(c.cmd[i]==v));
    }
    for (int i=0;i<256;i++) {
        struct scsi_cmd bad=c; bad.lun=i; assert(consume(&bad)==(i==0));
        bad=c; bad.target=i; assert(consume(&bad)==(i==0));
        bad=c; bad.cmdlen=i; assert(consume(&bad)==(i==10));
    }
    for (int i=0;i<4;i++) { c.dma_dir=i; assert(consume(&c)==(i==DMA_TO_DEVICE)); }
    c.dma_dir=DMA_TO_DEVICE; c.datalen=0; assert(!consume(&c));
    c.datalen=4097; assert(!consume(&c));
    puts("PASS: exact GPT record, 2 archive slots, EFI bounds, overflow, one-shot controller scope, WRITE10 FUA only, rejected non-archive operations");
}
'''
with tempfile.TemporaryDirectory() as tmp:
    cfile, binary = Path(tmp)/'host.c', Path(tmp)/'host'
    cfile.write_text(code)
    subprocess.run(['cc','-std=c11','-O1','-Wall','-Wextra','-Werror','-fsanitize=undefined','-fno-sanitize-recover=all','-iquote',header.parent,cfile,'-o',binary],check=True)
    subprocess.run([binary],check=True)
