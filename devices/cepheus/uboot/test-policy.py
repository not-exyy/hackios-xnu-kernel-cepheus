#!/usr/bin/env python3
"""Compile the actual C policy, READ16 encoder and XNUP entry with a mock transport/LMB."""
from pathlib import Path
import re
import subprocess
import sys
import tempfile

src = Path(sys.argv[1] if len(sys.argv) > 1 else Path(__file__).parent / 'src')

def extract(path, name):
    text = (src / path).read_text()
    start = re.search(r'^.*?\b' + name + r'\s*\(', text, re.M).start()
    return text[start:text.index('\n}', start) + 2]

ufs = 'drivers/ufs/ufs-uclass.c'
scsi = (src / 'include/scsi.h').read_text()
ufsh = (src / 'drivers/ufs/ufs.h').read_text()
defs = '\n'.join(re.findall(r'^#define SCSI_.*', scsi, re.M))
defs += '\n' + re.search(r'enum dma_data_direction\s*\{.*?};', (src/'include/linux/dma-direction.h').read_text(), re.S)[0]
for enum in ['query_opcode', 'dev_cmd_type', 'flag_idn']:
    defs += '\n' + re.search(r'enum '+enum+r'\s*\{.*?};',ufsh,re.S)[0]
defs += '\n' + re.search(r'struct scsi_cmd\s*\{.*?};', scsi,re.S)[0]
defs += '\n' + re.search(r'struct utp_upiu_query\s*\{.*?};', ufsh,re.S)[0]
h = """
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
typedef uint64_t phys_addr_t, lbaint_t;
typedef uint32_t u32, __be32;
typedef uint16_t __be16;
typedef uint8_t __u8;
typedef unsigned long ulong;
#define ARCH_DMA_MINALIGN 64
#define debug(...) ((void)0)
"""
h += defs + '\n' + extract(ufs, 'diagnostic_scsi_read_allowed') + '\n' + extract(ufs, 'diagnostic_ufs_request_allowed') + '\n' + extract('drivers/scsi/scsi.c','scsi_setup_read16')
h += """
#define PAYLOAD_BASE 0xf0000000UL
#define SZ_64M 0x4000000U
#define PAYLOAD_MAX (SZ_64M-0x100000U)
#define XNUP_MAGIC 0x50554e58
#define LMB_MEM_ALLOC_ADDR 11
#define LMB_NOOVERWRITE 42
#define ALIGN(x,n) (((x)+(n)-1)&~((n)-1))
static unsigned char dest[128];
static int reserve_rc, reserve_calls, maps, copies, flushes, nested;
static ulong payload_size;
static int lmb_alloc_mem(int type, int align, phys_addr_t *addr, size_t n, int flags) {
    assert(type==LMB_MEM_ALLOC_ADDR && align==0 && *addr==PAYLOAD_BASE && n==SZ_64M && flags==LMB_NOOVERWRITE);
    reserve_calls++;
    return reserve_rc;
}
static void *map_sysmem(phys_addr_t addr, size_t size) {
    assert(addr==PAYLOAD_BASE && size<=sizeof(dest)); maps++; return dest;
}
static void *tracked_move(void *dst, const void *p, size_t n) {
    copies++; return memmove(dst,p,n);
}
static void flush_dcache_range(phys_addr_t a, phys_addr_t b) {
    assert(a==PAYLOAD_BASE && b>a); flushes++;
}
static int take_loader_from_payload(const void *p, size_t n) {
    assert(p==dest && n==12); nested++; return 0;
}
#undef memmove
#define memmove tracked_move
"""
h += extract('cmd/hakios.c', 'take_payload')
h += """
int main(void) {
    struct scsi_cmd c = {0};
    for (int op=0; op<256; op++)
    for (int dir=0; dir<4; dir++)
    for (int len=0; len<=17; len++)
    for (int action=0; action<256; action++)
    for (int hasdata=0; hasdata<=1; hasdata++) {
        c.cmd[0]=op; c.cmd[1]=action; c.cmdlen=len; c.dma_dir=dir; c.datalen=hasdata;
        bool allowed = (op==0 && len==6 && dir==3 && !hasdata) ||
            (dir==2 && (((op==0x03 || op==0x12) && len==6) ||
             ((op==0x25 || op==0x28) && len==10) ||
             ((op==0x88 || (op==0x9e && action==0x10)) && len==16)));
        assert(diagnostic_scsi_read_allowed(&c)==allowed);
    }
    struct utp_upiu_query q = {0};
    for (int type=0; type<=3; type++)
    for (int op=0; op<256; op++)
    for (int id=0; id<256; id++)
    for (int i=0; i<=1; i++)
    for (int s=0; s<=1; s++) {
        q.opcode=op; q.idn=id; q.index=i; q.selector=s;
        bool allowed = type==0 || (type==1 &&
            (op==1 || op==3 || op==5 || (op==6 && id==1 && !i && !s)));
        assert(diagnostic_ufs_request_allowed(type,&q)==allowed);
    }
    scsi_setup_read16(&c, 0x123456789abcdef0ULL, 0x01234567);
    unsigned char expected[16]={0x88,0,0x12,0x34,0x56,0x78,0x9a,0xbc,0xde,0xf0,0x01,0x23,0x45,0x67,0,0};
    assert(c.cmdlen==16 && !memcmp(c.cmd,expected,16));
    u32 payload[3]={XNUP_MAGIC,4,0x12345678};
    int errors[]={-EEXIST,-EINVAL,-ENOMEM,1};
    for (unsigned i=0; i<sizeof(errors)/sizeof(*errors); i++) {
        reserve_rc=errors[i];
        assert(take_payload(payload,sizeof(payload))==reserve_rc);
        assert(!maps && !copies && !flushes && !nested && !payload_size);
    }
    reserve_rc=0;
    assert(take_payload(payload,sizeof(payload))==0);
    assert(reserve_calls==5 && copies==1 && flushes==1 && nested==1);
    assert(payload_size==12 && !memcmp(dest, payload,12));
    payload[2]++;
    assert(take_payload(payload,sizeof(payload))==0);
    assert(reserve_calls==5 && copies==2 && !memcmp(dest,payload,12));
    payload[1]=UINT32_MAX;
    assert(take_payload(payload,UINT64_C(0x100000010))==-E2BIG);
    assert(copies==2);
    puts("PASS: exhaustive SCSI opcodes/directions/CDB sizes/service actions, UFS management policies, READ16 encoding, XNUP LMB failures and successful retry");
    return 0;
}
"""
# Check that all transfers pass the tested predicates prior to command composition.
text = (src / ufs).read_text()
for func, guard, submission in [('ufs_scsi_exec','diagnostic_scsi_read_allowed','ufshcd_prepare_req_desc_hdr'),('ufshcd_exec_dev_cmd','diagnostic_ufs_request_allowed','ufshcd_comp_devman_upiu')]:
    body = extract(ufs,func)
    assert body.index(guard) < body.index('return -EROFS;') < body.index(submission) < body.index('ufshcd_send_command')
assert text.count('ufshcd_send_command(') == 3
with tempfile.TemporaryDirectory() as tmp:
    cfile, binary = Path(tmp)/'host.c', Path(tmp)/'host'
    cfile.write_text(h)
    subprocess.run(['cc','-std=c11','-O1','-Wall','-Werror',str(cfile),'-o',str(binary)],check=True)
    subprocess.run([str(binary)],check=True)
