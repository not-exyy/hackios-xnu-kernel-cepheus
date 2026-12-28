#!/usr/bin/env python3
"""Offline tests and optional ARM64 build of the camera-only archive helper.

Run test-camera-store.py [--archive path/to/archived-slot.bin] [--build NEW_DIR].
Set XNUDEPS to the directory containing the camera kernel's host/bin/xnu-clang.
The existing userland tree and root.apfs are never modified.
"""
import argparse
from hashlib import sha256
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[2]
SOURCE = REPO / "init/var_store.c"
BASELINE = "d09445c1bd014e03c6609b665ddb01c5a590623cb187716aa06435f04b972917"


def check(ok, error):
    if not ok:
        raise ValueError(error)


def prepare(work):
    check(sha256(SOURCE.read_bytes()).hexdigest() ==
          "62880c315fffc625fc396ca6c2fc2227a669c69ce9d8fa6f9c04db27ee14cb74", "Unexpected var_store source")
    (work / "init").mkdir()
    shutil.copyfile(SOURCE, work / "init/var_store.c")
    subprocess.run(["git", "apply", "--whitespace=error", HERE / "camera-store.patch"], cwd=work, check=True)


def build(work, out):
    check(not out.exists(), "Use a new build directory")
    env = os.environ.copy()
    env.setdefault("DEVELOPER_DIR", subprocess.check_output(["xcode-select", "-p"], text=True).strip())
    script = """
set -eo pipefail
source kernel/env.sh
cc=(xnu-clang -arch arm64 -Os -static -nostdlib -ffreestanding -fno-stack-protector -fno-builtin
    -Wall -Wextra -Ilib/libmini)
for part in mini.c start.S; do
    "${cc[@]}" -c "lib/libmini/$part" -o "$1/$part.o"
done
for name in var_store camera-store; do
    input=init/var_store.c
    if [[ $name == camera-store ]]; then input="$1/$input"; fi
    "${cc[@]}" -Wl,-e,_start -Wl,-pagezero_size,0x100000000 -o "$1/$name" "$input" "$1/mini.c.o" "$1/start.S.o"
done
"""
    subprocess.run(["bash", "-c", script, "build", work], cwd=REPO, env=env, check=True)
    check(sha256((work / "var_store").read_bytes()).hexdigest() == BASELINE,
          "The toolchain did not reproduce the original longmic3 archive utility")
    data = (work / "camera-store").read_bytes()
    check(all(word in data for word in (b"kern.darwin.var_busy\0", b"kern.darwin.var_save\0",
                                        b"/dev/console\0", b"camera-store: committed slot")) and
          not any(word in data for word in (b"kern.hakios.var_", b"bootok\0", b"erase\0")),
          "Unexpected camera storage executable")
    out.mkdir()
    shutil.copy2(work / "camera-store", out)
    print(sha256(data).hexdigest(), out / "camera-store")


HOST = r'''/* Host shim. The only device is the pair of anonymous memory mappings.
 * Source bytes are read from an offline dump, never from /dev. */
#include <assert.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/xattr.h>
#include <dirent.h>
#define MINI_H
#define KAUTH_UID_NONE ((uint32_t)-101)
#define KAUTH_GID_NONE ((uint32_t)-101)

static const char *scenario;
#define IS(s) (!strcmp(scenario,s))
#define FAIL(x) (errno=(x),-1)
static int state, claimed, source, writes, zeroed, published, compared, dbfd=-1, walfd=-1;
static int ticks, console_open, reads, changes;
static unsigned char *slots[2];
static int fake_open(const char *,int,int);
static int fake_close(int);
static ssize_t fake_read(int,void *,size_t);
static ssize_t fake_pread(int,void *,size_t,off_t);
static ssize_t fake_pwrite(int,const void *,size_t,off_t);
static ssize_t fake_getxattr(const char *,const char *,void *,size_t,unsigned,int);
static ssize_t fake_getdirentries(int,void *,size_t,off_t *);
static int fake_sysctl(const char *,void *,size_t *,const void *,size_t);

#define getuid() 0
#define open fake_open
#define close fake_close
#define read fake_read
#define pread fake_pread
#define pwrite fake_pwrite
#define sysctlbyname fake_sysctl
#define getdirentries fake_getdirentries
#define getxattr fake_getxattr
#define listxattr(...) (IS("attributes") ? FAIL(EIO) : 0)
#define lstat_extended(p,s,v,n) (IS("acl") ? FAIL(EIO) : (memset(v,0x55,44),*(n)=44,0))
#define chmod_extended(...) (abort(),-1)
#define mini_syscall(n,a,b,c,d,e,f) (IS("metadata") ? FAIL(EIO) : ((n)==92 ? 4 : 0))
#define usleep(n) (ticks++,0)
#define main camera_main
#include "init/var_store.c"
#undef main
#undef open
#undef close
#undef read
#undef pread
#undef pwrite

static int fake_open(const char *p,int flags,int mode) {
    if (!strcmp(p,"/dev/console")) {
        assert(flags==O_WRONLY);
        console_open++;
        return dup(1);
    }
    if (!strcmp(p,DEVICE)) {
        assert(claimed && flags==O_RDWR);
        if (IS("watch")) assert(state==2 && !writes);
        return 6000;
    }
    assert(!strncmp(p,"ram/",4) && !(flags & (O_WRONLY|O_RDWR)));
    int f=open(p,flags,mode);
    if (dbfd<0 && !strcmp(p,ROOT "/" DB)) dbfd=f;
    if (walfd<0 && !strcmp(p,ROOT "/" DB "-wal")) walfd=f;
    return f;
}
static int fake_close(int f) {
    if (f==6000) return 0;
    if (f==dbfd) dbfd=-1;
    if (f==walfd) walfd=-1;
    return close(f);
}
static ssize_t fake_read(int f,void *buf,size_t n) {
    if (IS("short")) return 0;
    ssize_t got=read(f,buf,n);
    if (got>0 && staging==2 && ((IS("db-change") && f==dbfd) || (IS("wal-change") && f==walfd))) {
        ((unsigned char *)buf)[got-1]^=1;
        changes++;
    }
    return got;
}
static ssize_t fake_getdirentries(int f,void *buf,size_t size,off_t *pos) {
    if (*pos) return IS("directory") ? FAIL(EIO) : 0;
    DIR *d=fdopendir(dup(f));
    assert(d);
    size_t off=0;
    struct dirent *e;
    while ((e=readdir(d))) {
        assert(e->d_reclen <= size-off);
        memcpy((char *)buf+off,e,e->d_reclen);
        off+=e->d_reclen;
    }
    closedir(d);
    *pos=1;
    return off;
}
static ssize_t fake_getxattr(const char *p,const char *name,void *out,size_t n,unsigned at,int flags) {
    assert(!strcmp(p,ROOT) && !strcmp(name,LOAD_COMPLETE) && n==1);
    *(unsigned char *)out=!IS("partial");
    return IS("absent") ? FAIL(ENOATTR) : 1;
}
static int fake_sysctl(const char *key,void *out,size_t *sz,const void *in,size_t n) {
    if (!strcmp(key,"kern.darwin.var_busy")) {
        if (in) {
            assert(n==4);
            if (IS("busy")) return FAIL(EBUSY);
            claimed=*(int *)in;
        } else *(int *)out=claimed && !IS("wrong-pid") ? getpid() : 0;
        return 0;
    }
    if (!strcmp(key,SAVE_SYSCTL)) {
        assert(IS("watch") || IS("watch-cancel"));
        if (in) {
            if (*(int *)in==1) assert(!writes && !claimed && !state);
            else assert(*(int *)in==3 && !claimed && state==2);
            state=*(int *)in;
        } else {
            if (state==1) {
                assert(!claimed && !writes && ticks<=6);
                if (ticks>=5) state=IS("watch") ? 2 : 0;
            }
            *(int *)out=state;
        }
        return 0;
    }
    const char *val="";
    if (!strcmp(key,"kern.bootargs")) {
        val=IS("readonly") ? "var_store=1 ufs_write=0 ufs_native=0" :
            IS("skip") ? "var_store=1 ufs_write=1 ufs_native=0 var_store_skip=mobile" :
            "var_store=1 ufs_write=1 ufs_native=0";
    } else {
        assert(!strcmp(key,"kern.apfs_rw"));
        if (IS("apfs")) val="/private/var: mounted";
    }
    assert(*sz>strlen(val)); strcpy(out,val); *sz=strlen(val)+1;
    return 0;
}

static ssize_t fake_pread(int f,void *buf,size_t n,off_t pos) {
    int s=(pos-STORE_AT)/SLOT_BYTES;
    assert(claimed && f==6000 && s>=0 && s<=1);
    off_t offset=pos-slot_at(s);
    assert(offset>=0 && !(offset%BLOCK) && n<=BUFFER && !(n%BLOCK) && offset+n<=SLOT_BYTES);
    if (IS("header") && s!=source) return FAIL(EIO);
    if (IS("source") && s==source && offset) return FAIL(EIO);
    if (IS("destination") && s!=source && offset) return FAIL(EIO);
    memcpy(buf,slots[s]+offset,n);
    if (s==source && offset && IS("second-read") && zeroed) ((char *)buf)[0]^=1;
    if (s!=source && offset && !published && writes>1 && stream_left) {
        compared++;
        if (IS("readback")) ((char *)buf)[0]^=1;
    }
    reads++;
    return n;
}
static ssize_t fake_pwrite(int f,const void *buf,size_t n,off_t pos) {
    assert(claimed && f==6000 && n<=BUFFER && n && !(n%BLOCK));
    off_t offset=pos-slot_at(1-source);
    assert(!(offset%BLOCK) && offset>=0 && offset+n<=SLOT_BYTES && !published);
    if (!offset) {
        assert(n==BLOCK);
        if (!writes) {
            for (size_t i=0; i<n; i++) assert(!((const uint8_t *)buf)[i]);
            zeroed++;
        } else {
            assert(compared && zeroed && !memcmp(buf,HEAD_MAGIC,8));
            if (IS("final")) return FAIL(EIO);
            published++;
        }
    } else {
        assert(zeroed);
        if (IS("write")) return FAIL(EIO);
    }
    memcpy(slots[1-source]+offset,buf,n);
    writes++;
    return n;
}
int main(int argc,char **argv) {
    assert(argc==4);
    scenario=argv[1];
    FILE *f=fopen(argv[2],"rb");
    struct head h;
    assert(f && fread(&h,sizeof(h),1,f)==1 && h.slot<2 && h.bytes<=SLOT_BYTES-BLOCK);
    source=h.slot;
    for (int i=0; i<2; i++) {
        slots[i]=mmap(NULL,SLOT_BYTES,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANON,-1,0);
        assert(slots[i]!=MAP_FAILED);
    }
    rewind(f);
    assert(fread(slots[source],1,BLOCK+h.bytes,f)==BLOCK+h.bytes);
    fclose(f);
    if (IS("damaged")) slots[1-source][20]=1;
    if (IS("corrupt")) slots[source][BLOCK+55]^=1;
    char *args[]={"camera-store",IS("watch") || IS("watch-cancel") ? "watch" : IS("erase") ? "erase" : "save",NULL};
    int result=camera_main(2,args,NULL);
    assert(console_open==1 && !claimed);
    if (IS("watch")) assert(state==3 && ticks>=5);
    if (IS("db-change") || IS("wal-change")) assert(changes==3);
    if (IS("ok") || IS("watch")) {
        assert(!result && published==1 && zeroed==1 && compared>0);
        struct head *after=(struct head *)slots[1-source];
        assert(after->slot==(uint32_t)(1-source) && after->generation==h.generation+1);
        if (strcmp(argv[3],"-")) {
            f=fopen(argv[3],"wbx");
            assert(f && fwrite(after,1,after->bytes+BLOCK,f)==after->bytes+BLOCK);
            assert(!fclose(f));
        }
    } else {
        assert(result && !published);
        if (IS("destination") || IS("readback") || IS("write") || IS("final") || IS("second-read")) {
            assert(zeroed && !memcmp(slots[1-source],"\0\0\0\0\0\0\0\0",8));
        } else assert(!writes);
    }
}
'''

def fixture(work):
    import struct
    import zlib
    def entry(kind, path, body=b""):
        name = path.encode()
        data = struct.pack("<8IqQ", kind, 0o755, 501, 501, 0, len(name), 0, 0, 0, len(body)) + name + body
        return data + bytes(-len(data) % 8)

    contents = b"".join([
        entry(1, "mobile/Media"), entry(1, "mobile/Media/DCIM"), entry(5, "mobile/Media/DCIM"),
        entry(2, "mobile/Media/Elsewhere", b"a" * 1234),
        entry(1, "mobile/Media/PhotoData"),
        entry(2, "mobile/Media/PhotoData/Ancillary", b"existing metadata"),
        entry(2, "mobile/Media/PhotoData/Photos.sqlite", b"old sqlite"),
        entry(2, "mobile/Media/PhotoData/Photos.sqlite-shm", b"old shared memory"),
        entry(2, "mobile/Media/PhotoData/Photos.sqlite-wal", b"old wal"),
        entry(5, "mobile/Media/PhotoData"),
        entry(5, "mobile/Media"), entry(2, "db/test", b"container metadata")])
    head = struct.pack("<8sIIQQQQII", b"RDWVAR", 1, 1, 262, len(contents), 12, 123, zlib.crc32(contents), 0)
    old = work / "old.bin"
    old.write_bytes(head[:-4] + struct.pack("<I", zlib.crc32(head)) + bytes(4096 - len(head)) + contents)
    media = work / "ram/mobile/Media"
    dcim = media / "DCIM/100APPLE"
    photos = media / "PhotoData"
    dcim.mkdir(parents=True)
    photos.mkdir()
    (dcim / "IMG_0001.JPG").write_bytes(b"fixture-still")
    (dcim / "IMG_0002.MOV").write_bytes(b"fixture-video-and-audio" * 1024)
    (photos / "Photos.sqlite").write_bytes(b"SQLite format 3\0" + bytes(4096-16))
    (photos / "Photos.sqlite-wal").write_bytes(b"example WAL")
    (photos / "Photos.sqlite-shm").write_bytes(b"stale shared memory")
    return old, dcim


def tests(work, archive):
    import runpy
    parser = runpy.run_path(str(HERE / "camera-gallery-proof.py"))
    test = work / "test.c"
    test.write_text(HOST)
    # This definition exists only in the host binary, in the private test directory.
    path = work / "init/var_store.c"
    original = path.read_text()
    check(original.count('"/private/var"') == 1, "Unexpected ROOT definition")
    path.write_text(original.replace('"/private/var"', '"ram"'))
    tool = work / "test"
    subprocess.run(["clang", "-std=gnu11", "-O1", "-Werror", "-Wall", "-Wextra",
                    "-Wno-unused-variable", "-Wno-unused-parameter", "-Wno-unused-but-set-variable",
                    "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-fno-omit-frame-pointer",
                    "-I", REPO / "lib/libmini", test, "-o", tool], check=True)
    path.write_text(original)
    old, dcim = fixture(work)
    def run(case, before=old, out="-"):
        proc = subprocess.run([tool, case, before, out], cwd=work, stdout=subprocess.PIPE)
        check(proc.returncode == 0, f"{case} failed with status {proc.returncode}: {proc.stdout!r}")
        check((b"camera-store: committed slot" in proc.stdout) == (case in ("ok", "watch")),
              f"Unexpected console result for {case}")
        return proc.stdout

    for case in ("partial", "absent", "readonly", "skip", "apfs", "busy", "wrong-pid", "erase",
                 "header", "source", "corrupt", "damaged", "directory", "attributes", "acl",
                 "metadata", "short", "db-change", "wal-change", "watch-cancel", "write",
                 "destination", "second-read", "readback", "final"):
        run(case)
    new, later = work / "new.bin", work / "later.bin"
    photos = dcim.parents[1] / "PhotoData"
    fallback = work / "fallback.bin"
    link = photos / "volatile"
    link.symlink_to("nonexistent")
    log = run("ok", old, fallback)
    check(b"volatile" in log and b"preserving prior ancillary" in log, "Missing fallback diagnostics")
    data = fallback.read_bytes()
    info, files = parser["slot"](data)
    check(info["generation"] == 263 and len(files) == 4 and b"existing metadata" in data and
          all(oldpart not in data for oldpart in (b"old sqlite", b"old shared memory", b"old wal")),
          "Updated catalogue should preserve original ancillary bytes")
    for key, (pos, size) in files.items():
        check(data[pos:pos+size] == (work / "ram" / key.decode()).read_bytes(), "Fallback media mismatch")
    link.unlink()
    alias = photos / "alias"
    alias.write_bytes(b"index")
    os.link(alias, photos / "alias2")
    check(b"preserving prior ancillary" not in run("ok", old, new), "Unexpected fallback on hard link")
    run("no-change", new)
    prior = dcim / "IMG_0001.JPG"
    data = prior.read_bytes()
    (dcim / "IMG_0003.HEIC").write_bytes(b"new")
    prior.write_bytes(b"x" * len(data))
    run("replaced", new)
    prior.unlink()
    run("missing", new)
    prior.write_bytes(data)
    run("watch", new, later)
    for dump, gen, slot in ((new, 263, 0), (later, 264, 1)):
        data = dump.read_bytes()
        info, files = parser["slot"](data)
        check(info["generation"] == gen and info["slot"] == slot, "A/B ordering changed")
        check(b"stale shared memory" not in data and b"container metadata" in data and b"a" * 1234 in data,
              "Unexpected changes outside the camera subtrees")
        check(len(files) == gen - 259, "Missing camera files")
        for key, (pos, size) in files.items():
            check(data[pos:pos+size] == (work / "ram" / key.decode()).read_bytes(), "Camera content mismatch")
    print("Camera archive fault injection and two-generation recovery passed")
    if archive:
        print(run("ok", archive.resolve()).decode(), end="")
        link.symlink_to("nonexistent")
        log = run("ok", archive.resolve())
        check(b"preserving prior ancillary" in log, "Missing fallback on offline source")
        print(log.decode(), end="")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--archive", type=Path, help="Optional offline generation 262 dump (empty DCIM)")
    parser.add_argument("--build", type=Path, help="New directory for the ARM64 camera-store executable")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as d:
        work = Path(d)
        prepare(work)
        tests(work, args.archive)
        if args.build:
            build(work, args.build.resolve())


if __name__ == "__main__":
    main()

