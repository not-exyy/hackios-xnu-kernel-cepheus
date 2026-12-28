/* SPDX-License-Identifier: MIT
 * Expose verified resources from the temporary RAM image before launchd.
 * Uses the ordinary read-only bindfs interface with its required entitlement.
 */
#include <CommonCrypto/CommonDigest.h>
#include <errno.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static const char *source = "/hakios/overlays/RenderBox.framework";
static const char *target = "/System/Library/PrivateFrameworks/RenderBox.framework";
struct resource_file { const char *name; const char *sha; };
static const struct resource_file files[] = {
    {"Info.plist", "d8f18bd4f3c40c2f3057c455eae29897f421f99dc44bafea50c958e87b559835"},
    {"_CodeSignature/CodeResources", "3c727b0f043e463c0227db49cef54c5567715986d08a46c98923c9bb73585e5a"},
    {"default.metallib", "88b0364afbfa19ed4fd0abf59b4b489448a1ff698b93001b45b2c57b74aece84"},
    {"archive.metallib", "ab9b3b4a6943bf679c3985beb20ea5eb1307fd1c5c0072c09e0cd39e80cb108f"},
};
#ifdef A640_COREIMAGE_RESOURCES
#include "native-ca-coreimage-table.h"
#endif
#ifdef A640_ICONRENDERING_RESOURCES
#include "native-ca-iconrendering-table.h"
#endif
#ifdef A640_RINGTONE_RESOURCES
#include "native-ca-ringtones-table.h"
#include "native-ca-alert-tones-table.h"
#endif
#ifdef A640_WIDGET_RESOURCES
#include "native-ca-widget-table.h"
#endif

/* Preserve the entire 24B156 HAL directory when adding the virtual Speaker
 * route from the RAM seed. No DSP or physical amplifier is enabled here. */
static const char *hal_target = "/System/Library/Audio/Plug-Ins/HAL";
static const struct resource_file hal_files[] = {
    {"AirPlayHalogen.driver/AirPlayHalogen", "6c7aec1ba5fbc4b3c7124fa291c6e1aea54129823b66117d724693f3560019ee"},
    {"AirPlayHalogen.driver/Info.plist", "0a184d778c0369999e39a78ab4b7733126a4eafaba6b07b7bc7fb15bc0fee636"},
    {"AirPlayHalogen.driver/_CodeSignature/CodeResources", "3c727b0f043e463c0227db49cef54c5567715986d08a46c98923c9bb73585e5a"},
    {"HakiosAudio.driver/HakiosAudio", "6f0bc0459593da437d25d2bbcebcc7e11d6b7fb2d98558e978cf2599a03ee3e8"},
    {"HakiosAudio.driver/Info.plist", "faa6455af02b4f2530ea4a8978749451411eba42e9dbebf6c73b85a794206efe"},
};

static int check(const char *root, const struct resource_file *table, unsigned count)
{
    for (unsigned i = 0; i < count; ++i) {
        char path[512], text[65];
        unsigned char data[4096], sha[32];
        CC_SHA256_CTX ctx;
        snprintf(path, sizeof(path), "%s/%s", root, table[i].name);
        int fd = open(path, O_RDONLY | O_NOFOLLOW);
        if (fd < 0) return 0;
        CC_SHA256_Init(&ctx);
        ssize_t got;
        while ((got = read(fd, data, sizeof(data))) > 0)
            CC_SHA256_Update(&ctx, data, (CC_LONG)got);
        close(fd);
        if (got < 0) return 0;
        CC_SHA256_Final(sha, &ctx);
        for (unsigned j = 0; j < sizeof(sha); ++j)
            snprintf(text + j * 2, 3, "%02x", sha[j]);
        if (strcmp(text, table[i].sha)) return 0;
        if (strstr(table[i].name, ".metallib") || !strcmp(table[i].name, "Info.plist"))
            printf("CEPHEUS_RESOURCES path=%s sha256=%s\n", path, text);
    }
    return 1;
}
static int mount_bundle(const char *source, const char *target, const struct resource_file *table, unsigned count, const char *name)
{
    if (check(source, table, count) && mount("bindfs", target, MNT_RDONLY, (void *)source) == 0) {
        struct statfs fs;
        if (!statfs(target, &fs) && !strcmp(fs.f_fstypename, "bindfs") && (fs.f_flags & MNT_RDONLY) && check(target, table, count)) {
            printf("CEPHEUS_RESOURCES %s verified=1 readonly=1 files=%u\n", name, count);
            return 1;
        }
    }
    perror("CEPHEUS_RESOURCES readonly resource mount failed");
    return 0;
}
#if defined(A640_RINGTONE_RESOURCES) || defined(A640_WIDGET_RESOURCES)
/* Only create a missing leaf. Keep the parent and all its other entries on System. */
static void mount_resource_leaf(const char *source, const char *parent, const char *leaf,
                                const char *label, const struct resource_file *files,
                                unsigned count, unsigned rejected_flags)
{
    char target[512], directory[512];
    struct stat saved, current;
    struct statfs fs;
    snprintf(target, sizeof(target), "%s/%s", parent, leaf);
    snprintf(directory, sizeof(directory), "%s/%s", source, leaf);
    if (lstat(target, &current) == 0) {
        if (S_ISDIR(current.st_mode) && check(parent, files, count))
            printf("CEPHEUS_RESOURCES %s already provided by System\n", label);
        else
            fprintf(stderr, "CEPHEUS_RESOURCES %s target already exists\n", label);
        return;
    }
    if (errno != ENOENT || stat(parent, &saved) != 0 || !check(source, files, count)) {
        fprintf(stderr, "CEPHEUS_RESOURCES %s source or mountpoint validation failed\n", label);
        return;
    }
    if (sysctlbyname("kern.apfs_synthetic", NULL, NULL, (void *)target, strlen(target)) != 0) {
        fprintf(stderr, "CEPHEUS_RESOURCES %s synthetic mountpoint: %s\n", label, strerror(errno));
        return;
    }
    if (mount("bindfs", target, MNT_RDONLY, directory) != 0) {
        fprintf(stderr, "CEPHEUS_RESOURCES %s mount: %s\n", label, strerror(errno));
        return;
    }
    if (statfs(target, &fs) == 0 && !strcmp(fs.f_fstypename, "bindfs") && (fs.f_flags & MNT_RDONLY) &&
        !(fs.f_flags & rejected_flags) &&
        stat(parent, &current) == 0 && current.st_dev == saved.st_dev &&
        current.st_ino == saved.st_ino && check(parent, files, count)) {
        printf("CEPHEUS_RESOURCES %s verified=1 readonly=1 leaf=1 files=%u\n", label, count);
        return;
    }
    fprintf(stderr, "CEPHEUS_RESOURCES %s overlay validation failed\n", label);
    if (unmount(target, 0) != 0) {
        fprintf(stderr, "CEPHEUS_RESOURCES %s rollback: %s\n", label, strerror(errno));
        for (;;) pause();
    }
}
#endif
int main(int argc, char **argv)
{
    setbuf(stdout, NULL);
    int audio = argc == 2 && !strcmp(argv[1], "--audio-hal");
#ifdef A640_RINGTONE_RESOURCES
    int ringtones = argc == 3 && !strcmp(argv[1], "--audio-hal") && !strcmp(argv[2], "--ringtones");
    audio = audio || ringtones;
#endif
    int good = (argc == 1 || audio) && mount_bundle(source, target, files, sizeof(files)/sizeof(files[0]), "RenderBox");
#ifdef A640_COREIMAGE_RESOURCES
    if (good) good = mount_bundle("/hakios/overlays/CoreImage.framework", "/System/Library/Frameworks/CoreImage.framework", ci_files, sizeof(ci_files)/sizeof(ci_files[0]), "CoreImage");
#endif
#ifdef A640_ICONRENDERING_RESOURCES
    if (good) {
        good = mount_bundle("/hakios/overlays/IconRendering.framework",
                            "/System/Library/PrivateFrameworks/IconRendering.framework",
                            icon_files, sizeof(icon_files)/sizeof(icon_files[0]), "IconRendering");
    }
#endif
    if (good && audio) {
        good = check(hal_target, hal_files, 3) &&
            mount_bundle("/hakios/overlays/HAL", hal_target, hal_files, sizeof(hal_files)/sizeof(hal_files[0]), "AudioHAL");
        if (!good) fprintf(stderr, "CEPHEUS_RESOURCES AudioHAL verification failed, stopping before launchd\n");
    }
#ifdef A640_RINGTONE_RESOURCES
    if (good && ringtones) {
        const char *source = "/private/preboot/cepheus-audio";
        mount_resource_leaf(source, "/Library", "Ringtones", "Ringtones",
                            ringtone_files, sizeof(ringtone_files) / sizeof(ringtone_files[0]), 0);
        if (sizeof(alert_tone_files)) {
            mount_resource_leaf(source, "/System/Library/PrivateFrameworks/ToneLibrary.framework/AlertTones",
                                "EncoreInfinitum", "AlertTones",
                                alert_tone_files, sizeof(alert_tone_files) / sizeof(alert_tone_files[0]), 0);
        }
    }
#endif
#ifdef A640_WIDGET_RESOURCES
    if (good) {
        mount_resource_leaf("/hakios/overlays", "/Applications", "WidgetRenderer_Default.app",
                            "WidgetRenderer_Default", widget_files,
                            sizeof(widget_files) / sizeof(widget_files[0]), MNT_NOEXEC);
    }
#endif
    if (good) return 0;
    /* Keep launchd from consuming an incomplete overlay, until diagnostic reset. */
    for (;;) pause();
}
