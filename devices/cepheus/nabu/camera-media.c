/* Test-only witness. Read RAM originals, never export image or sound on the console. */
#include <CommonCrypto/CommonDigest.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <ctype.h>
#include <strings.h>

static int con;
static fsid_t fsid;
static int local(int fd) {
    struct statfs fs;
    return !fstatfs(fd,&fs) && !strcmp(fs.f_fstypename,"ramfs") &&
        !strcmp(fs.f_mntonname,"/private/var") && !memcmp(&fsid,&fs.f_fsid,sizeof(fsid));
}
static int folder(int parent, const char *name) {
    int fd = openat(parent,name,O_RDONLY|O_DIRECTORY|O_CLOEXEC|O_NOFOLLOW);
    if (fd >= 0 && !local(fd)) { close(fd); return -1; }
    return fd;
}
static off_t bytes(int fd, const char *name) {
    struct stat st;
    return fstatat(fd,name,&st,AT_SYMLINK_NOFOLLOW) || !S_ISREG(st.st_mode) ? -1 : st.st_size;
}
struct sample { ino_t ino; off_t len; unsigned repeats; char sha[65]; };
static struct sample files[24];
static unsigned used;
static unsigned photo_seen, movie_seen;
static void check(int dir,const char *name,unsigned sec) {
    if (strlen(name)<12 || strncmp(name,"IMG_",4) || strspn(name+4,"0123456789")!=4 ||
        (strcasecmp(name+8,".HEIC") && strcasecmp(name+8,".JPG") && strcasecmp(name+8,".MOV"))) return;
    int fd=openat(dir,name,O_RDONLY|O_NOFOLLOW|O_NONBLOCK);
    if(fd<0) return;
    struct stat st;
    if(local(fd) && !fstat(fd,&st) && S_ISREG(st.st_mode) && st.st_size>0) {
        unsigned i=0;
        while(i<used && files[i].ino!=st.st_ino) i++;
        if(i==used && used<24) used++;
        if(i<used) {
            struct sample *s=files+i;
            if(s->ino!=st.st_ino || s->len!=st.st_size) {
                *s=(struct sample){.ino=st.st_ino,.len=st.st_size};
                dprintf(con,"camera-store: %us %s size=%lld\n",sec,name,s->len);
            } else if (++s->repeats >= 2 && !s->sha[0]) {
                CC_SHA256_CTX hash;
                CC_SHA256_Init(&hash);
                static unsigned char buf[65536];
                ssize_t n;
                off_t total=0;
                while((n=read(fd,buf,sizeof(buf)))>0) {
                    total+=n;
                    CC_SHA256_Update(&hash,buf,(CC_LONG)n);
                }
                if (!n && total==s->len && bytes(dir,name)==total) {
                    unsigned char digest[32];
                    CC_SHA256_Final(digest,&hash);
                    for(int j=0;j<32;j++) snprintf(s->sha+2*j,3,"%02x",digest[j]);
                    if (!strcasecmp(name+8,".MOV")) movie_seen=sec+1;
                    else photo_seen=sec+1;
                    dprintf(con,"camera-store: %us original %s %lld %s\n",sec,name,total,s->sha);
                }
            }
        }
    }
    close(fd);
}
int main(int argc, char **argv) {
    int commit=argc==2 && !strcmp(argv[1],"save-pair");
    con=open("/dev/console",O_WRONLY|O_NOCTTY|O_CLOEXEC);
    int root=open("/private/var",O_RDONLY|O_DIRECTORY|O_NOFOLLOW);
    struct statfs fs;
    if(con<0 || root<0 || fstatfs(root,&fs)) return 1;
    fsid=fs.f_fsid;
    if(!local(root)) return 2;
    int mobile=folder(root,"mobile");
    for(unsigned t=0;t<=420;t+=3) {
        int media=folder(mobile,"Media");
        int db=folder(media,"PhotoData");
        int dc=folder(media,"DCIM");
        if(!(t%30)) dprintf(con,"camera-store: %us db=%lld wal=%lld dcim=%d\n",t,
                            bytes(db,"Photos.sqlite"),bytes(db,"Photos.sqlite-wal"),dc);
        DIR *dirs=dc>=0 ? fdopendir(dc) : NULL;
        if(dirs) {
            struct dirent *d;
            while((d=readdir(dirs))) {
                if(strlen(d->d_name)!=8 || strspn(d->d_name,"0123456789")!=3 ||
                    strcmp(d->d_name+3,"APPLE")) continue;
                int child=folder(dc,d->d_name);
                if(child<0) continue;
                DIR *pics=fdopendir(child);
                if(!pics) { close(child); continue; }
                struct dirent *p;
                while((p=readdir(pics))) check(child,p->d_name,t);
                closedir(pics);
            }
            closedir(dirs);
        } else if(dc>=0) close(dc);
        if(db>=0) close(db);
        if(media>=0) close(media);
        /* Only the fresh empty-library test may commit automatically. */
        if(commit && t>=210 && photo_seen && movie_seen &&
           t+1>=movie_seen+18 && t+1>=photo_seen+18 && used==2 &&
           files[0].sha[0] && files[1].sha[0]) {
            dprintf(con,"camera-store: pair ready at %us\n", t);
            const char *path="/hakios/bin/camera-store";
            execl(path,path,"save",(char *)NULL);
            dprintf(con,"camera-store: exec failed\n");
            return 3;
        }
        sleep(3);
    }
    return 0;
}
