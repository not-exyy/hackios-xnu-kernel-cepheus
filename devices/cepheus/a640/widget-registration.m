/* SPDX-License-Identifier: MIT
 * Read-only RAM comparison. Ask LaunchServices about one verified system bundle
 * from a process that has a launchd bootstrap. No database reset or app launch. */
#import <Foundation/Foundation.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/sysctl.h>
#include <unistd.h>

@interface LSApplicationWorkspace : NSObject
+ (instancetype)defaultWorkspace;
- (BOOL)applicationIsInstalled:(NSString *)identifier;
- (BOOL)registerApplication:(NSURL *)url;
@end
@interface LSApplicationProxy : NSObject
+ (instancetype)applicationProxyForIdentifier:(NSString *)identifier;
- (NSURL *)bundleURL;
- (NSString *)applicationType;
@end

static NSString *const identifier = @"com.apple.chrono.WidgetRenderer-Default";
static NSString *const bundle = @"/Applications/WidgetRenderer_Default.app";
extern char **environ;

static void report(NSString *message)
{
    dprintf(STDERR_FILENO, "CEPHEUS_WIDGET %s\n", message.UTF8String);
}

static void start_registration_log(void)
{
    const char *path = "/hakios/bin/oslog";
    char *args[] = { (char *)path, "process == 'lsd' AND "
        "(eventMessage CONTAINS[c] 'WidgetRenderer' OR eventMessage CONTAINS[c] 'register')", NULL };
    posix_spawn_file_actions_t actions;
    int error = posix_spawn_file_actions_init(&actions);
    if (error == 0) {
        error = posix_spawn_file_actions_adddup2(&actions, STDERR_FILENO, STDOUT_FILENO);
        if (error == 0) {
            pid_t pid;
            error = posix_spawn(&pid, path, &actions, NULL, args, environ);
        }
        posix_spawn_file_actions_destroy(&actions);
    }
    report([NSString stringWithFormat:@"registration_log_spawn=%d", error]);
}

static BOOL ready(void)
{
    struct statfs fs;
    if (statfs(bundle.fileSystemRepresentation, &fs) || strcmp(fs.f_fstypename, "bindfs") ||
        !(fs.f_flags & MNT_RDONLY) || (fs.f_flags & MNT_NOEXEC) ||
        strcmp(fs.f_mntonname, bundle.fileSystemRepresentation)) return NO;
    NSDictionary *info = [NSDictionary dictionaryWithContentsOfFile:[bundle stringByAppendingPathComponent:@"Info.plist"]];
    return [info[@"CFBundleIdentifier"] isEqual:identifier] &&
           [info[@"CFBundleExecutable"] isEqual:@"WidgetRenderer_Default"] &&
           [info[@"SBAppTags"] containsObject:@"hidden"] &&
           !access("/Applications/Preferences.app/Info.plist", R_OK) &&
           !access("/Applications/Home.app/Info.plist", R_OK) &&
           !access("/System/Library/CoreServices/SpringBoard.app/SpringBoard", X_OK);
}

static void probe(unsigned seconds, BOOL *attempted)
{
    if (!ready()) {
        report(@"skipped=mount-or-system-check");
        return;
    }
    Class workspace = NSClassFromString(@"LSApplicationWorkspace");
    Class proxy = NSClassFromString(@"LSApplicationProxy");
    if (![workspace respondsToSelector:@selector(defaultWorkspace)] ||
        ![proxy respondsToSelector:@selector(applicationProxyForIdentifier:)]) {
        report(@"skipped=missing-api");
        return;
    }
    LSApplicationWorkspace *ws = [workspace defaultWorkspace];
    if (![ws respondsToSelector:@selector(applicationIsInstalled:)]) {
        report(@"skipped=missing-workspace");
        return;
    }
    BOOL prefs = [ws applicationIsInstalled:@"com.apple.Preferences"];
    BOOL home = [ws applicationIsInstalled:@"com.apple.Home"];
    BOOL installed = [ws applicationIsInstalled:identifier];
    LSApplicationProxy *record = [proxy applicationProxyForIdentifier:identifier];
    NSString *path = [record respondsToSelector:@selector(bundleURL)] ? record.bundleURL.path : nil;
    NSString *type = [record respondsToSelector:@selector(applicationType)] ? record.applicationType : nil;
    if (![type isKindOfClass:NSString.class]) type = nil;
    report([NSString stringWithFormat:@"after=%u preferences=%d home=%d installed=%d proxy=%d path_match=%d type=%@",
            seconds, prefs, home, installed, record != nil, [path isEqual:bundle], type ?: @"-"]);
    if (*attempted || !prefs || !home || installed || path.length || seconds < 25) return;
    NSURL *url = [NSURL fileURLWithPath:bundle isDirectory:YES];
    int (*registerURL)(CFURLRef, Boolean) = dlsym(RTLD_DEFAULT, "LSRegisterURL");
    if (registerURL) {
        *attempted = YES;
        int status = registerURL((__bridge CFURLRef)url, false);
        report([NSString stringWithFormat:@"LSRegisterURL status=%d", status]);
    } else if ([ws respondsToSelector:@selector(registerApplication:)]) {
        *attempted = YES;
        BOOL ok = [ws registerApplication:url];
        report([NSString stringWithFormat:@"registerApplication ok=%d", ok]);
    }
}

__attribute__((constructor))
static void start(void)
{
    if (!getprogname() || strcmp(getprogname(), "SpringBoard")) return;
    char args[1024] = {0};
    size_t n = sizeof(args) - 1;
    if (sysctlbyname("kern.bootargs", args, &n, NULL, 0) || !strstr(args, " ufs_write=0 ") ||
        !strstr(args, " var_store_skip=db/hakios-image-id ")) return;
    report(@"probe_started");
    static BOOL attempted;
    dispatch_queue_t q = dispatch_queue_create("org.hakios.widget-probe", DISPATCH_QUEUE_SERIAL);
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 8 * NSEC_PER_SEC), q, ^{ start_registration_log(); });
    const unsigned delays[] = {25, 45, 70, 105};
    for (unsigned i = 0; i < sizeof(delays) / sizeof(*delays); ++i) {
        unsigned delay = delays[i];
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, delay * NSEC_PER_SEC), q, ^{
            @autoreleasepool {
                @try { probe(delay, &attempted); }
                @catch (NSException *exception) { report(exception.name); }
            }
        });
    }
}
