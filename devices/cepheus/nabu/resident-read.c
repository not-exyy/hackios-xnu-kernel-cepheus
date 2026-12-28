/* Read-only. Reuse the same Mac USB and Mi 9 identity checks as the slot reader. */
#define main archive_reader_main
#include "rx2-archive-read.c"
#undef main

int main(int argc, char **argv)
{
    if(argc!=3) errx(1,"Specify region and new or partial file");
    int window=!strcmp(argv[1],"window");
    uint64_t length=window? (192ULL<<20)+2*BLOCK :
        !strcmp(argv[1],"recovery") ? 64ULL<<20 : !strcmp(argv[1],"boot") ? 128ULL<<20 : 0;
    if(!length) errx(1,"Unexpected region");
    int fd=open(argv[2],O_WRONLY|O_APPEND|O_CREAT|O_NOFOLLOW|O_EXLOCK|O_NONBLOCK,0600);
    struct stat st;
    if(fd<0 || fstat(fd,&st) || st.st_uid!=geteuid() || (st.st_mode&077) ||
       !S_ISREG(st.st_mode) || st.st_nlink!=1 || st.st_size<0 ||
       (uint64_t)st.st_size>length || st.st_size%BLOCK)
        errx(1,"Unsafe local destination");
    connect_rx2();
    verify_rx2();
    for(position=st.st_size; position<length;) {
        unsigned n=length-position>REQUEST?REQUEST:(unsigned)(length-position);
        char cmd[64];
        if(window)
            snprintf(cmd,sizeof(cmd),"oem darwin-read 0 %" PRIx64 " %x",2042367ULL*BLOCK+position,n);
        else
            snprintf(cmd,sizeof(cmd),"oem read %s %" PRIx64 " %x",argv[1],position,n);
        send_command(cmd);
        expect(window?"OKAYdarwin read only":"OKAY",1);
        upload(n);
        append(fd,data,n);
        position+=n;
    }
    if(fsync(fd)||close(fd)) err(1,"Backup sync");
    return 0;
}
