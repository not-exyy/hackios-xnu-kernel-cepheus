/* SPDX-License-Identifier: MIT
 * A read-only probe for /etc/rc, which starts before launchd and has no XPC.
 * The iOS SDK exports libproc but omits its header. These declarations are
 * from XNU libsyscall/wrappers/libproc/libproc.h and bsd/sys/proc_info.h.
 */
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

extern int proc_listallpids(void *, int);
extern int proc_name(int, void *, uint32_t);
extern int proc_listpidspath(uint32_t, uint32_t, const char *, uint32_t, void *, int);
enum { PGRP_ONLY = 2 };

/* Restrict each file query to the audio server's process group. libproc
 * compares filesystem and inode, covering both open files and loaded code.
 * Report "not seen" as 0. Some platforms omit inaccessible PIDs silently. */
static int
uses(pid_t pid, pid_t group, const char *path)
{
    pid_t matches[32];
    if (group <= 1) return -1;
    int bytes = proc_listpidspath(PGRP_ONLY, (uint32_t)group, path, 0, matches, sizeof(matches));
    if (bytes < 0) return -(errno ? errno : EIO);
    if (bytes > (int)sizeof(matches) || bytes % (int)sizeof(pid_t)) return -EIO;
    for (int i = 0; i < bytes / (int)sizeof(pid_t); i++) {
        if (matches[i] == pid) return 1;
    }
    return bytes == (int)sizeof(matches) ? -EOVERFLOW : 0;
}

static void
sample(unsigned seconds)
{
    static pid_t pids[2048];
    int n = proc_listallpids(pids, sizeof(pids));
    if (n <= 0 || n >= (int)(sizeof(pids) / sizeof(*pids))) {
        printf("CEPHEUS_AUDIO t=%u pid_list_incomplete=%d\n", seconds, n);
        return;
    }
    pid_t server = 0;
    for (int i = 0; i < n; i++) {
        char name[64] = "";
        if (proc_name(pids[i], name, sizeof(name)) > 0 && !strcmp(name, "audiomxd")) {
            server = pids[i];
            break;
        }
    }
    if (!server) {
        printf("CEPHEUS_AUDIO t=%u audiomxd=unseen\n", seconds);
        return;
    }
    pid_t group = getpgid(server);
    int executable = uses(server, group, "/usr/libexec/audiomxd");
    int driver = uses(server, group, "/System/Library/Audio/Plug-Ins/HAL/HakiosAudio.driver/HakiosAudio");
    int source = uses(server, group, "/hakios/overlays/HAL/HakiosAudio.driver/HakiosAudio");
    int routing = uses(server, group, "/Library/Audio/Plug-Ins/HAL/VirtualAudio.plugin/VirtualAudio");
    int device = uses(server, group, "/dev/hakios-audio");
    printf("CEPHEUS_AUDIO t=%u audiomxd=%d executable=%d hal=%d ram_hal=%d virtual=%d device=%d\n",
           seconds, server, executable, driver, source, routing, device);
}

int
main(void)
{
    static const unsigned at[] = {30, 75, 100, 114, 132};
    setvbuf(stdout, NULL, _IONBF, 0);
    for (unsigned i = 0; i < sizeof(at) / sizeof(*at); i++) {
        unsigned delay = at[i] - (i ? at[i - 1] : 0);
        while (delay) delay = sleep(delay);
        sample(at[i]);
    }
    return 0;
}
