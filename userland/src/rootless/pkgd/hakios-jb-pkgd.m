// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * hakios-jb-pkgd.m — Fuxi iOS 16.5 (20F66) 常驻 root LaunchDaemon（com.hakios.jb.pkgd, r952 根治版）
 *
 * r952 增量根治（基于 r951 全链基线）：
 *   1. Procursus APT 2.9.4-1 (libapt-pkg ParseStanza 0x67cc0) 与 Sileo 2.5.1 (RepoManager::parseSourcesFile
 *      0x100145684) 双向反汇编实锤：flat repository (Suites: ./) 必须写空值 "Components:\n"，严禁
 *      "Components: ./\n"（APT 报 Malformed entry ... absolute Suite Component），亦不可省略 "Components:"
 *      （Sileo 跳过该源）。
 *   2. 开机无条件运行 jb_repair_apt_sources_and_caches()：强制原子覆写修复旧 r951 UFS 上的 ellekit.sources
 *      （即便 ellekit 1.2 已安装），同时扫描并自动修复 sources.list.d 下所有 *.sources 的同类 flat repo
 *      错误与 0644 权限；若发生修复则安全清理脏 pkgcache.bin/srcpkgcache.bin 与 lists/partial、sileolists/partial。
 *   3. JB_REG_SCHEMA_VERSION 升至 5，触发旧 UFS 立即刷新并输出 APT_SOURCES_AUDIT 实测审计日志。
 */
#import <CoreFoundation/CoreFoundation.h>
#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <mach/mach.h>
#include <mach/mach_host.h>
#include <mach/processor_info.h>
#include <notify.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include "cthermes_bridge_policy.h"
#include "jb_adhoc_sign.h"
#include "jb_bootstrap_core.h"
#include "jb_entitlements_extract.h"
#include "jb_launchdaemons_policy.h"
#include "jb_pkg_spawn.h"
#include "jb_pkgd_policy.h"
#include "jb_sileo_reg_policy.h"

extern int proc_pidpath(int pid, void *buffer, uint32_t buffersize);
extern int proc_pidinfo(int pid, int flavor, uint64_t arg, void *buffer, int buffersize);
extern int proc_listpids(uint32_t type, uint32_t typeinfo, void *buffer, int buffersize);

/* 运行时通过 NSClassFromString 调用，避免静态链接任何 PrivateFrameworks */
@interface HakiosLSWorkspace : NSObject
+ (instancetype)defaultWorkspace;
- (BOOL)registerApplicationDictionary:(NSDictionary *)dict;
- (BOOL)unregisterApplication:(NSURL *)bundleURL;
- (BOOL)_LSPrivateRebuildApplicationDatabasesForSystemApps:(BOOL)system internal:(BOOL)internal user:(BOOL)user;
- (BOOL)applicationIsInstalled:(NSString *)bundleID;
@end

@interface HakiosLSAppProxy : NSObject
+ (instancetype)applicationProxyForIdentifier:(NSString *)ident;
@property (readonly) NSURL *bundleURL;
@property (readonly) NSURL *dataContainerURL;
@end

@interface HakiosMCMContainer : NSObject
+ (instancetype)containerWithIdentifier:(NSString *)ident
                      createIfNecessary:(BOOL)create
                                existed:(BOOL *)existed
                                  error:(NSError **)error;
@property (readonly) NSURL *url;
@end

static NSString *const kIdroidStateDir   = @"/private/var/idroid";
static NSString *const kDlCacheDir       = @"/private/var/hakios_jb_dl";
static NSString *const kJbRoot           = @"/private/var/jb";
static NSString *const kJbAppsDir        = @"/private/var/jb/Applications";
static NSString *const kJbTrackedPlist   = @"/private/var/idroid/jb-apps.plist";
static NSString *const kPkgClientSrc     = @"/redwood/bin/idroid-pkgclient";
static const char      kLockPath[]       = "/private/var/idroid/pkgd.lock";
static const char      kSideloadTeam[]   = "IDROIDAPPS";

static pthread_mutex_t g_sync_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_boot_lock = PTHREAD_MUTEX_INITIALIZER;
static volatile int    g_socket_started = 0;
static volatile int    g_sileo_boot_refreshed = 0;

static void pkgd_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

static void
pkgd_log(const char *fmt, ...)
{
    char body[960];
    char line[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(body, sizeof(body), fmt, ap);
    va_end(ap);
    if (n <= 0) {
        return;
    }
    int len = snprintf(line, sizeof(line), "[hakios-jb-pkgd] %s\n", body);
    if (len <= 0) {
        return;
    }
    size_t outLen = (size_t)len < sizeof(line) ? (size_t)len : sizeof(line) - 1u;
    (void)fwrite(line, 1u, outLen, stderr);
    fflush(stderr);
    int cfd = open("/dev/console", O_WRONLY | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
    if (cfd >= 0) {
        (void)write(cfd, line, outLen);
        close(cfd);
    }
    int lfd = open("/private/var/jb_pkgd.log", O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    if (lfd >= 0) {
        (void)write(lfd, line, outLen);
        close(lfd);
    }
}

static void
pkgdSanitizeCopy(char *dst, size_t cap, const char *src)
{
    if (dst == NULL || cap == 0u) {
        return;
    }
    size_t o = 0u;
    if (src != NULL) {
        for (size_t i = 0u; src[i] != '\0' && o + 1u < cap; ++i) {
            unsigned char ch = (unsigned char)src[i];
            dst[o++] = (ch >= 0x20u && ch < 0x7fu) ? (char)ch : '?';
        }
    }
    dst[o] = '\0';
}

static void
pkgdFormatArgv(char *out, size_t cap, uint32_t argc, char *const *argv)
{
    if (out == NULL || cap == 0u) {
        return;
    }
    out[0] = '\0';
    size_t o = 0u;
    for (uint32_t i = 0u; i < argc && argv != NULL && argv[i] != NULL; ++i) {
        if (i > 0u && o > 0u) {
            if (o + 1u >= cap) {
                break;
            }
            out[o++] = ' ';
        }
        for (const char *p = argv[i]; *p != '\0'; ++p) {
            if (o + 4u >= cap) {
                out[o++] = '.';
                out[o++] = '.';
                out[o++] = '.';
                out[o] = '\0';
                return;
            }
            unsigned char ch = (unsigned char)*p;
            out[o++] = (ch >= 0x20u && ch < 0x7fu) ? (char)ch : '?';
        }
    }
    out[o] = '\0';
}

static double
nowMonotonicSec(void)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (double)tv.tv_sec + (double)tv.tv_usec * 1e-6;
}

/* ---- 通用目录/Plist/签名辅助 ---- */

static BOOL
isAbsent(NSString *path)
{
    struct stat st;
    return lstat(path.fileSystemRepresentation, &st) != 0 && errno == ENOENT;
}

static BOOL
isRealDir(NSString *path)
{
    struct stat st;
    return path.length > 0 && lstat(path.fileSystemRepresentation, &st) == 0 && S_ISDIR(st.st_mode);
}

static BOOL
isValidAppName(NSString *name)
{
    return name.length > 4 && [name.pathExtension isEqualToString:@"app"] &&
           ![name hasPrefix:@"."] && [name rangeOfString:@"/"].location == NSNotFound;
}

static NSDictionary *
readPlistDict(NSString *path)
{
    NSData *d = [NSData dataWithContentsOfFile:path];
    if (!d.length) {
        return nil;
    }
    id obj = [NSPropertyListSerialization propertyListWithData:d
                                                       options:NSPropertyListImmutable
                                                        format:NULL
                                                         error:nil];
    return [obj isKindOfClass:[NSDictionary class]] ? (NSDictionary *)obj : nil;
}

static NSDictionary *
extractMachOEntitlementsDict(NSString *machoPath)
{
    if (!machoPath.length) {
        return nil;
    }
    NSData *data = [NSData dataWithContentsOfFile:machoPath options:NSDataReadingMappedIfSafe error:nil];
    if (!data.length) {
        return nil;
    }
    const uint8_t *xml = NULL;
    size_t xmlLen = 0u;
    if (!jb_extract_macho_entitlements_xml((const uint8_t *)data.bytes, data.length, &xml, &xmlLen) ||
        xml == NULL || xmlLen == 0u) {
        return nil;
    }
    NSData *xmlData = [NSData dataWithBytes:xml length:xmlLen];
    id obj = [NSPropertyListSerialization propertyListWithData:xmlData
                                                       options:NSPropertyListImmutable
                                                        format:NULL
                                                         error:nil];
    return [obj isKindOfClass:[NSDictionary class]] ? (NSDictionary *)obj : nil;
}

static BOOL
moveAside(NSString *src, NSString *dst)
{
    return rename(src.fileSystemRepresentation, dst.fileSystemRepresentation) == 0;
}

static NSString *
detectIOSVersion(void)
{
    NSDictionary *sv = readPlistDict(@"/System/Library/CoreServices/SystemVersion.plist");
    NSString *ver = sv[@"ProductVersion"];
    if ([ver isKindOfClass:[NSString class]] && ver.length > 0) {
        return ver;
    }
    return @"16.5";
}

static NSDictionary *
cachedBundleInfo(NSString *dir, NSMutableDictionary<NSString *, id> *cache)
{
    id cached = cache[dir];
    if (cached != nil) {
        return [cached isKindOfClass:[NSDictionary class]] ? (NSDictionary *)cached : nil;
    }
    NSDictionary *info = readPlistDict([dir stringByAppendingPathComponent:@"Info.plist"]);
    id bid = info[@"CFBundleIdentifier"];
    BOOL ok = [bid isKindOfClass:[NSString class]] && [(NSString *)bid length] > 0;
    cache[dir] = ok ? info : NSNull.null;
    return ok ? info : nil;
}

static enum AdhocSignResult
signMachOIfNeeded(NSString *path, NSMutableDictionary<NSString *, id> *cache, BOOL allowResign)
{
    NSString *dir = path.stringByDeletingLastPathComponent;
    NSDictionary *info = cachedBundleInfo(dir, cache);
    NSString *ident = info ? info[@"CFBundleIdentifier"] : path.lastPathComponent;
    id exe = info[@"CFBundleExecutable"];
    BOOL isMain = [exe isKindOfClass:[NSString class]] &&
                  [exe isEqualToString:path.lastPathComponent] &&
                  ([dir.pathExtension isEqualToString:@"app"] || [dir.pathExtension isEqualToString:@"appex"]);
    struct AdhocSignInfo sign = {
        ident.UTF8String,
        kSideloadTeam,
        NULL, 0u,
        NULL, 0u,
        !allowResign
    };
    uint8_t *xml = NULL;
    uint8_t *der = NULL;
    if (isMain && !adhoc_app_entitlements(kSideloadTeam, ident.UTF8String,
                                          &xml, &sign.ents_xml_len,
                                          &der, &sign.ents_der_len)) {
        return ADHOC_SIGN_ERROR;
    }
    sign.ents_xml = xml;
    sign.ents_der = der;
    enum AdhocSignResult res = adhoc_sign_file_info(path.fileSystemRepresentation, &sign);
    free(xml);
    free(der);
    return res;
}

static BOOL
installPkgClientAt(NSString *dstPath, NSMutableDictionary<NSString *, id> *cache)
{
    NSData *src = [NSData dataWithContentsOfFile:kPkgClientSrc];
    if (!src.length) {
        return NO;
    }
    NSData *cur = [NSData dataWithContentsOfFile:dstPath];
    if (cur && [cur isEqualToData:src]) {
        if (chmod(dstPath.fileSystemRepresentation, 0755) != 0) {
            return NO;
        }
        return signMachOIfNeeded(dstPath, cache, NO) != ADHOC_SIGN_ERROR;
    }
    NSString *tmp = [dstPath stringByAppendingString:@".new"];
    unlink(tmp.fileSystemRepresentation);
    if (![src writeToFile:tmp atomically:NO]) {
        unlink(tmp.fileSystemRepresentation);
        return NO;
    }
    if (chmod(tmp.fileSystemRepresentation, 0755) != 0 ||
        signMachOIfNeeded(tmp, cache, NO) == ADHOC_SIGN_ERROR ||
        rename(tmp.fileSystemRepresentation, dstPath.fileSystemRepresentation) != 0) {
        unlink(tmp.fileSystemRepresentation);
        return NO;
    }
    return YES;
}

static BOOL
isMachOFileHeader(const char *path)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return NO;
    }
    uint32_t magic = 0u;
    ssize_t n = read(fd, &magic, sizeof(magic));
    close(fd);
    if (n != (ssize_t)sizeof(magic)) {
        return NO;
    }
    return magic == 0xfeedfacfu || magic == 0xcffaedfeu ||
           magic == 0xcafebabeu || magic == 0xbebafecau;
}

static unsigned
signUnsignedMachOsInTree(NSString *dirPath, unsigned maxDepth, BOOL dylibOnly,
                         NSMutableDictionary<NSString *, id> *cache)
{
    if (!isRealDir(dirPath)) {
        return 0u;
    }
    NSFileManager *fm = [NSFileManager defaultManager];
    NSArray<NSString *> *items = [fm contentsOfDirectoryAtPath:dirPath error:nil];
    if (!items.count) {
        return 0u;
    }
    unsigned signedCnt = 0u;
    for (NSString *item in items) {
        if ([item hasPrefix:@"."]) {
            continue;
        }
        NSString *full = [dirPath stringByAppendingPathComponent:item];
        struct stat st;
        if (lstat(full.fileSystemRepresentation, &st) != 0) {
            continue;
        }
        if (S_ISDIR(st.st_mode)) {
            if (maxDepth > 0u) {
                signedCnt += signUnsignedMachOsInTree(full, maxDepth - 1u, NO, cache);
            }
        } else if (S_ISREG(st.st_mode)) {
            if (dylibOnly && ![item.pathExtension isEqualToString:@"dylib"]) {
                continue;
            }
            if (st.st_size < 4096 || !isMachOFileHeader(full.fileSystemRepresentation)) {
                continue;
            }
            if (signMachOIfNeeded(full, cache, NO) == ADHOC_SIGN_SIGNED) {
                ++signedCnt;
            }
        }
    }
    return signedCnt;
}

static void
signUnsignedTweakTreeNow(void)
{
    NSMutableDictionary<NSString *, id> *cache = [NSMutableDictionary dictionary];
    unsigned total = 0u;
    total += signUnsignedMachOsInTree(@"/private/var/jb/usr/lib/TweakInject", 1u, NO, cache);
    total += signUnsignedMachOsInTree(@"/private/var/jb/Library/PreferenceBundles", 3u, NO, cache);
    total += signUnsignedMachOsInTree(@"/private/var/jb/Library/ControlCenter/Bundles", 3u, NO, cache);
    total += signUnsignedMachOsInTree(@"/private/var/jb/Library/Frameworks", 3u, NO, cache);
    total += signUnsignedMachOsInTree(@"/private/var/jb/usr/lib", 0u, YES, cache);
    total += signUnsignedMachOsInTree(@"/private/var/jb/usr/libexec", 2u, NO, cache);
    if (total > 0u) {
        pkgd_log("ad-hoc signed %u unsigned Mach-O binary/dylib(s) across /private/var/jb", total);
    }
}

static void
ensureRootlessPrefsBridgeAndLog(void)
{
    struct JbPrefsBridgeStats pstats;
    memset(&pstats, 0, sizeof(pstats));
    bool ok = jb_ensure_rootless_prefs_bridge(
        kJbRoot.fileSystemRepresentation,
        "/private/var/mobile",
        "/var/mobile/Library/Preferences",
        true,
        &pstats);
    pkgd_log("JB_PREFS_BRIDGE: ok=%d already=%d linked=%d migrated=%u mob_prefs=%d mob_acc=%d",
             ok ? 1 : 0, pstats.already_linked ? 1 : 0, pstats.symlink_created ? 1 : 0,
             pstats.migrated_files, pstats.mobile_prefs_ready ? 1 : 0,
             pstats.mobile_accessibility_ready ? 1 : 0);
}

/* ---- r954 受控 Rootless /var/jb/Library/LaunchDaemons 守护进程管理器 ---- */

struct JbManagedDaemon {
    BOOL     in_use;
    char     label[192];
    char     plist_path[PATH_MAX];
    char     program[PATH_MAX];
    pid_t    pid;
    BOOL     keep_alive;
    BOOL     stopped;
    BOOL     quarantined;
    uint32_t throttle_sec;
    uint32_t rapid_crashes;
    double   last_start_mono;
};

static pthread_mutex_t g_ld_lock = PTHREAD_MUTEX_INITIALIZER;
static struct JbManagedDaemon g_jb_daemons[JB_LD_MAX_DAEMONS];

static BOOL
extractPlistDaemonSpec(
    NSDictionary *plist,
    NSString *plistPath,
    NSString **outLabel,
    NSArray<NSString *> **outArgv,
    BOOL *outDisabled,
    BOOL *outRunAtLoad,
    BOOL *outKeepAlive,
    uint32_t *outThrottle,
    NSString **outStdOut,
    NSString **outStdErr,
    NSDictionary **outEnv,
    NSString **outUser)
{
    if (![plist isKindOfClass:[NSDictionary class]]) {
        return NO;
    }
    NSString *label = plist[@"Label"];
    if (![label isKindOfClass:[NSString class]] || !label.length) {
        label = plistPath.lastPathComponent.stringByDeletingPathExtension;
    }
    NSMutableArray<NSString *> *args = [NSMutableArray array];
    id progArgs = plist[@"ProgramArguments"];
    if ([progArgs isKindOfClass:[NSArray class]] && [(NSArray *)progArgs count] > 0) {
        for (id item in (NSArray *)progArgs) {
            if ([item isKindOfClass:[NSString class]]) {
                [args addObject:(NSString *)item];
            }
        }
    }
    id prog = plist[@"Program"];
    if ([prog isKindOfClass:[NSString class]] && [(NSString *)prog length] > 0) {
        if (args.count == 0) {
            [args addObject:(NSString *)prog];
        } else if (![args[0] isEqualToString:(NSString *)prog]) {
            [args replaceObjectAtIndex:0 withObject:(NSString *)prog];
        }
    }
    if (args.count == 0) {
        return NO;
    }

    id disObj = plist[@"Disabled"];
    BOOL disabled = [disObj respondsToSelector:@selector(boolValue)] ? [disObj boolValue] : NO;

    id ralObj = plist[@"RunAtLoad"];
    BOOL runAtLoad = [ralObj respondsToSelector:@selector(boolValue)] ? [ralObj boolValue] : NO;

    id kaObj = plist[@"KeepAlive"];
    BOOL keepAlive = NO;
    if ([kaObj isKindOfClass:[NSNumber class]]) {
        keepAlive = [(NSNumber *)kaObj boolValue];
    } else if ([kaObj isKindOfClass:[NSDictionary class]]) {
        /* SuccessfulExit=false 等字典型 KeepAlive 视为启用保活 */
        keepAlive = YES;
    }

    id thrObj = plist[@"ThrottleInterval"];
    uint32_t throttle = JB_LD_MIN_THROTTLE_SEC;
    if ([thrObj respondsToSelector:@selector(unsignedIntValue)]) {
        throttle = [thrObj unsignedIntValue];
    }

    id stdOutObj = plist[@"StandardOutPath"];
    id stdErrObj = plist[@"StandardErrorPath"];
    id envObj = plist[@"EnvironmentVariables"];
    id userObj = plist[@"UserName"];

    *outLabel = label;
    *outArgv = args;
    *outDisabled = disabled;
    *outRunAtLoad = runAtLoad;
    *outKeepAlive = keepAlive;
    *outThrottle = throttle;
    *outStdOut = [stdOutObj isKindOfClass:[NSString class]] ? (NSString *)stdOutObj : nil;
    *outStdErr = [stdErrObj isKindOfClass:[NSString class]] ? (NSString *)stdErrObj : nil;
    *outEnv = [envObj isKindOfClass:[NSDictionary class]] ? (NSDictionary *)envObj : nil;
    *outUser = [userObj isKindOfClass:[NSString class]] ? (NSString *)userObj : nil;
    return YES;
}

static BOOL
spawnManagedDaemonLocked(int slotIdx, NSArray<NSString *> *args, NSString *stdOut, NSString *stdErr,
                         NSDictionary *envDict, NSString *userName);

static void
watchManagedDaemonExit(int slotIdx, pid_t childPid)
{
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        int status = 0;
        while (waitpid(childPid, &status, 0) < 0 && errno == EINTR) {}

        BOOL shouldRestart = NO;
        uint32_t delaySec = 0u;
        char plistCopy[PATH_MAX] = { 0 };
        char labelCopy[192] = { 0 };

        pthread_mutex_lock(&g_ld_lock);
        if (slotIdx >= 0 && (unsigned)slotIdx < JB_LD_MAX_DAEMONS &&
            g_jb_daemons[slotIdx].in_use && g_jb_daemons[slotIdx].pid == childPid) {
            struct JbManagedDaemon *d = &g_jb_daemons[slotIdx];
            d->pid = -1;
            snprintf(labelCopy, sizeof(labelCopy), "%s", d->label);
            snprintf(plistCopy, sizeof(plistCopy), "%s", d->plist_path);
            double aliveSec = nowMonotonicSec() - d->last_start_mono;
            if (!d->stopped && d->keep_alive) {
                if (aliveSec < JB_LD_RAPID_CRASH_WINDOW_S) {
                    ++d->rapid_crashes;
                } else {
                    d->rapid_crashes = 0u;
                }
                delaySec = jb_ld_next_restart_delay_sec(d->throttle_sec, d->rapid_crashes, JB_LD_MAX_RAPID_CRASHES);
                if (delaySec == 0u) {
                    d->quarantined = YES;
                    pkgd_log("jb-ld: quarantined %s after %u rapid exits (last alive=%.1fs status=0x%x)",
                             d->label, d->rapid_crashes, aliveSec, status);
                } else {
                    shouldRestart = YES;
                }
            }
        }
        pthread_mutex_unlock(&g_ld_lock);

        if (shouldRestart && plistCopy[0] != '\0') {
            pkgd_log("jb-ld: %s exited (status=0x%x), restarting in %us", labelCopy, status, delaySec);
            sleep(delaySec);
            @autoreleasepool {
                NSString *pp = [NSString stringWithUTF8String:plistCopy];
                NSDictionary *plist = readPlistDict(pp);
                NSString *label = nil, *so = nil, *se = nil, *usr = nil;
                NSArray<NSString *> *argvArr = nil;
                NSDictionary *envD = nil;
                BOOL dis = NO, ral = NO, ka = NO;
                uint32_t thr = JB_LD_MIN_THROTTLE_SEC;
                if (extractPlistDaemonSpec(plist, pp, &label, &argvArr, &dis, &ral, &ka, &thr, &so, &se, &envD, &usr) &&
                    !dis) {
                    pthread_mutex_lock(&g_ld_lock);
                    if (slotIdx >= 0 && (unsigned)slotIdx < JB_LD_MAX_DAEMONS &&
                        g_jb_daemons[slotIdx].in_use && !g_jb_daemons[slotIdx].stopped &&
                        !g_jb_daemons[slotIdx].quarantined && g_jb_daemons[slotIdx].pid <= 0) {
                        (void)spawnManagedDaemonLocked(slotIdx, argvArr, so, se, envD, usr);
                    }
                    pthread_mutex_unlock(&g_ld_lock);
                }
            }
        }
    });
}

static BOOL
spawnManagedDaemonLocked(int slotIdx, NSArray<NSString *> *args, NSString *stdOut, NSString *stdErr,
                         NSDictionary *envDict, NSString *userName)
{
    struct JbManagedDaemon *d = &g_jb_daemons[slotIdx];
    const char *rawProg = args[0].fileSystemRepresentation;
    if (!jb_ld_is_safe_program_path(rawProg)) {
        pkgd_log("jb-ld: rejected unsafe program path %s for %s", rawProg, d->label);
        return NO;
    }
    char resolved[PATH_MAX];
    if (realpath(rawProg, resolved) == NULL || !jb_ld_is_safe_program_path(resolved)) {
        pkgd_log("jb-ld: rejected unresolved/escaped program %s for %s", rawProg, d->label);
        return NO;
    }
    struct stat pst;
    if (stat(resolved, &pst) != 0 || !S_ISREG(pst.st_mode)) {
        return NO;
    }
    if ((pst.st_mode & 0111u) == 0u) {
        (void)chmod(resolved, 0755);
    }

    /* 启动前确保目标 daemon 二进制已具备有效 ad-hoc 签名 */
    NSMutableDictionary<NSString *, id> *signCache = [NSMutableDictionary dictionary];
    (void)signMachOIfNeeded([NSString stringWithUTF8String:resolved], signCache, NO);

    size_t argc = args.count;
    if (argc == 0u || argc > 64u) {
        return NO;
    }
    char *cargv[66];
    for (size_t i = 0u; i < argc; ++i) {
        cargv[i] = (char *)args[i].UTF8String;
    }
    cargv[0] = resolved;
    cargv[argc] = NULL;

    NSMutableArray<NSString *> *envPairs = [NSMutableArray array];
    BOOL hasPath = NO;
    BOOL hasHome = NO;
    if (envDict != nil) {
        for (id k in envDict) {
            id v = envDict[k];
            if ([k isKindOfClass:[NSString class]] && [v isKindOfClass:[NSString class]]) {
                NSString *ks = (NSString *)k;
                if ([ks isEqualToString:@"PATH"]) hasPath = YES;
                if ([ks isEqualToString:@"HOME"]) hasHome = YES;
                [envPairs addObject:[NSString stringWithFormat:@"%@=%@", ks, (NSString *)v]];
            }
        }
    }
    if (!hasPath) {
        [envPairs addObject:@"PATH=/var/jb/usr/bin:/var/jb/bin:/var/jb/usr/sbin:/var/jb/sbin:/usr/bin:/bin:/usr/sbin:/sbin"];
    }
    if (!hasHome) {
        if ([userName isEqualToString:@"mobile"]) {
            [envPairs addObject:@"HOME=/var/mobile"];
        } else {
            [envPairs addObject:@"HOME=/var/root"];
        }
    }
    size_t envc = envPairs.count < 60u ? envPairs.count : 60u;
    char *cenvp[62];
    for (size_t i = 0u; i < envc; ++i) {
        cenvp[i] = (char *)envPairs[i].UTF8String;
    }
    cenvp[envc] = NULL;

    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    const char *outPath = (stdOut.length > 0 && [stdOut hasPrefix:@"/"]) ? stdOut.fileSystemRepresentation : "/dev/null";
    const char *errPath = (stdErr.length > 0 && [stdErr hasPrefix:@"/"]) ? stdErr.fileSystemRepresentation : "/dev/null";
    posix_spawn_file_actions_addopen(&fa, STDOUT_FILENO, outPath, O_WRONLY | O_CREAT | O_APPEND, 0644);
    posix_spawn_file_actions_addopen(&fa, STDERR_FILENO, errPath, O_WRONLY | O_CREAT | O_APPEND, 0644);

    pid_t child = -1;
    int rc = posix_spawn(&child, resolved, &fa, NULL, cargv, cenvp);
    posix_spawn_file_actions_destroy(&fa);
    if (rc != 0 || child <= 0) {
        pkgd_log("jb-ld: spawn failed label=%s prog=%s rc=%d (%s)", d->label, resolved, rc, strerror(rc));
        return NO;
    }

    d->pid = child;
    d->last_start_mono = nowMonotonicSec();
    snprintf(d->program, sizeof(d->program), "%s", resolved);
    pkgd_log("jb-ld: started label=%s pid=%d prog=%s keepalive=%d",
             d->label, (int)child, resolved, d->keep_alive ? 1 : 0);
    watchManagedDaemonExit(slotIdx, child);
    return YES;
}

static BOOL
loadSingleLaunchDaemonPlist(NSString *plistPath, BOOL forceLoad)
{
    if (!jb_ld_is_safe_plist_path(plistPath.fileSystemRepresentation)) {
        return NO;
    }
    NSDictionary *plist = readPlistDict(plistPath);
    if (!plist) {
        return NO;
    }
    NSString *label = nil, *so = nil, *se = nil, *usr = nil;
    NSArray<NSString *> *argvArr = nil;
    NSDictionary *envD = nil;
    BOOL dis = NO, ral = NO, ka = NO;
    uint32_t thr = JB_LD_MIN_THROTTLE_SEC;
    if (!extractPlistDaemonSpec(plist, plistPath, &label, &argvArr, &dis, &ral, &ka, &thr, &so, &se, &envD, &usr)) {
        return NO;
    }
    if (jb_ld_is_blocked_label(label.UTF8String)) {
        return NO;
    }
    if (!forceLoad && !jb_ld_should_run_at_boot(dis, ral, ka)) {
        return NO;
    }

    BOOL started = NO;
    pthread_mutex_lock(&g_ld_lock);
    int slot = -1;
    int freeSlot = -1;
    for (int i = 0; i < (int)JB_LD_MAX_DAEMONS; ++i) {
        if (g_jb_daemons[i].in_use) {
            if (strcmp(g_jb_daemons[i].label, label.UTF8String) == 0) {
                slot = i;
                break;
            }
        } else if (freeSlot < 0) {
            freeSlot = i;
        }
    }
    if (slot < 0) {
        slot = freeSlot;
    }
    if (slot >= 0) {
        struct JbManagedDaemon *d = &g_jb_daemons[slot];
        if (d->in_use && d->pid > 0 && kill(d->pid, 0) == 0) {
            /* 已在运行，更新策略位即可 */
            d->keep_alive = ka;
            d->throttle_sec = thr;
            d->stopped = NO;
        } else if (!d->in_use || forceLoad || !d->quarantined) {
            d->in_use = YES;
            snprintf(d->label, sizeof(d->label), "%s", label.UTF8String);
            snprintf(d->plist_path, sizeof(d->plist_path), "%s", plistPath.fileSystemRepresentation);
            d->pid = -1;
            d->keep_alive = ka;
            d->stopped = NO;
            if (forceLoad) {
                d->quarantined = NO;
                d->rapid_crashes = 0u;
            }
            d->throttle_sec = thr;
            started = spawnManagedDaemonLocked(slot, argvArr, so, se, envD, usr);
        }
    }
    pthread_mutex_unlock(&g_ld_lock);
    return started;
}

static BOOL
unloadSingleLaunchDaemonPlist(NSString *plistPath)
{
    if (!jb_ld_is_safe_plist_path(plistPath.fileSystemRepresentation)) {
        return NO;
    }
    const char *normTarget = jb_ld_strip_private(plistPath.fileSystemRepresentation);
    NSDictionary *plist = readPlistDict(plistPath);
    NSString *label = [plist[@"Label"] isKindOfClass:[NSString class]] ? plist[@"Label"] : nil;
    BOOL stoppedAny = NO;

    pthread_mutex_lock(&g_ld_lock);
    for (int i = 0; i < (int)JB_LD_MAX_DAEMONS; ++i) {
        struct JbManagedDaemon *d = &g_jb_daemons[i];
        if (!d->in_use) {
            continue;
        }
        BOOL matchPath = (strcmp(jb_ld_strip_private(d->plist_path), normTarget) == 0);
        BOOL matchLabel = (label.length > 0 && strcmp(d->label, label.UTF8String) == 0);
        if (matchPath || matchLabel) {
            d->stopped = YES;
            if (d->pid > 0) {
                (void)kill(d->pid, SIGTERM);
                pkgd_log("jb-ld: unloaded label=%s pid=%d", d->label, (int)d->pid);
            }
            stoppedAny = YES;
        }
    }
    pthread_mutex_unlock(&g_ld_lock);
    return stoppedAny;
}

static void
syncJailbreakLaunchDaemonsNow(void)
{
    NSString *ldDir = @"/private/var/jb/Library/LaunchDaemons";
    /* 1. 停止已被卸载删除 plist 的受管守护进程 */
    pthread_mutex_lock(&g_ld_lock);
    for (int i = 0; i < (int)JB_LD_MAX_DAEMONS; ++i) {
        struct JbManagedDaemon *d = &g_jb_daemons[i];
        if (!d->in_use) {
            continue;
        }
        struct stat st;
        if (lstat(d->plist_path, &st) != 0 && errno == ENOENT) {
            d->stopped = YES;
            if (d->pid > 0) {
                (void)kill(d->pid, SIGTERM);
                pkgd_log("jb-ld: stopped removed daemon label=%s pid=%d", d->label, (int)d->pid);
            }
            d->in_use = NO;
        }
    }
    pthread_mutex_unlock(&g_ld_lock);

    if (!isRealDir(ldDir)) {
        return;
    }
    NSFileManager *fm = [NSFileManager defaultManager];
    NSArray<NSString *> *items = [[fm contentsOfDirectoryAtPath:ldDir error:nil]
                                  sortedArrayUsingSelector:@selector(compare:)];
    unsigned scanned = 0u, started = 0u, running = 0u, skipped = 0u, quarantined = 0u;
    for (NSString *item in items) {
        if (!jb_ld_is_valid_plist_name(item.UTF8String)) {
            continue;
        }
        ++scanned;
        NSString *full = [ldDir stringByAppendingPathComponent:item];
        if (loadSingleLaunchDaemonPlist(full, NO)) {
            ++started;
        }
    }

    pthread_mutex_lock(&g_ld_lock);
    for (int i = 0; i < (int)JB_LD_MAX_DAEMONS; ++i) {
        if (!g_jb_daemons[i].in_use) continue;
        if (g_jb_daemons[i].quarantined) ++quarantined;
        else if (g_jb_daemons[i].pid > 0 && kill(g_jb_daemons[i].pid, 0) == 0) ++running;
    }
    pthread_mutex_unlock(&g_ld_lock);
    if (scanned > running) {
        skipped = scanned - running;
    }
    pkgd_log("JB_LAUNCHDAEMONS_AUDIT: scanned=%u started=%u running=%u skipped=%u quarantined=%u",
             scanned, started, running, skipped, quarantined);
}

/* ---- jb_sync：同步 /private/var/jb/Applications 下的 .app 到 MCMAppContainer + LaunchServices ---- */

static NSData *
sha256Data(NSData *data)
{
    if (!data) {
        return nil;
    }
    uint8_t dig[32];
    adhoc_sha256((const uint8_t *)data.bytes, data.length, dig);
    return [NSData dataWithBytes:dig length:sizeof(dig)];
}

static NSData *
bundleFingerprint(NSString *path)
{
    NSFileManager *fm = [NSFileManager defaultManager];
    NSArray<NSString *> *entries = [fm contentsOfDirectoryAtPath:path error:nil];
    if (!entries) {
        return nil;
    }
    NSMutableData *tree = [NSMutableData data];
    for (NSString *name in [entries sortedArrayUsingSelector:@selector(compare:)]) {
        @autoreleasepool {
            NSString *child = [path stringByAppendingPathComponent:name];
            struct stat st;
            if (lstat(child.fileSystemRepresentation, &st) != 0) {
                return nil;
            }
            NSData *dig = nil;
            if (S_ISDIR(st.st_mode)) {
                dig = bundleFingerprint(child);
            } else if (S_ISLNK(st.st_mode)) {
                NSString *target = [fm destinationOfSymbolicLinkAtPath:child error:nil];
                dig = sha256Data([target dataUsingEncoding:NSUTF8StringEncoding]);
            } else if (S_ISREG(st.st_mode)) {
                dig = sha256Data([NSData dataWithContentsOfFile:child options:NSDataReadingMappedIfSafe error:nil]);
            }
            if (!dig) {
                return nil;
            }
            [tree appendData:sha256Data([name dataUsingEncoding:NSUTF8StringEncoding])];
            [tree appendBytes:&st.st_mode length:sizeof(st.st_mode)];
            [tree appendData:dig];
        }
    }
    return sha256Data(tree);
}

static void
loadRegistrationFrameworksOnce(void)
{
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        (void)dlopen("/System/Library/Frameworks/CoreServices.framework/CoreServices", RTLD_NOW);
        (void)dlopen("/System/Library/Frameworks/MobileCoreServices.framework/MobileCoreServices", RTLD_NOW);
        (void)dlopen("/System/Library/PrivateFrameworks/MobileContainerManager.framework/MobileContainerManager", RTLD_NOW);
    });
}

static NSURL *
lookupOrCreateContainer(NSString *clsName, NSString *bundleID, NSError **err)
{
    loadRegistrationFrameworksOnce();
    Class cls = NSClassFromString(clsName);
    if (cls == Nil) {
        return nil;
    }
    BOOL existed = NO;
    HakiosMCMContainer *c = [cls containerWithIdentifier:bundleID createIfNecessary:YES existed:&existed error:err];
    return c.url;
}

static void
ensureDataContainerLayout(NSString *dataContainerPath, struct JbDirVerifyStats *outStats)
{
    if (!dataContainerPath.length) {
        if (outStats != NULL) {
            memset(outStats, 0, sizeof(*outStats));
        }
        return;
    }
    size_t nSubs = 0u;
    const char *const *subs = jb_sileo_data_container_subdirs(&nSubs);
    (void)jb_ensure_writable_tree(
        dataContainerPath.fileSystemRepresentation,
        true,
        subs,
        nSubs,
        true,
        501,
        501,
        outStats);
}

static void
ensureMobileFallbackLayout(struct JbDirVerifyStats *outStats)
{
    size_t nSubs = 0u;
    const char *const *subs = jb_sileo_mobile_fallback_subdirs(&nSubs);
    (void)jb_ensure_writable_tree(
        "/private/var/mobile",
        false,
        subs,
        nSubs,
        true,
        501,
        501,
        outStats);
}

static NSString *
ensureRootlessSileoCacheLayout(NSString *dataContainerPath, struct JbDirVerifyStats *outStats)
{
    char prefixed[PATH_MAX];
    prefixed[0] = '\0';
    (void)jb_ensure_rootless_sileo_cache_tree(
        kJbRoot.fileSystemRepresentation,
        dataContainerPath.length ? dataContainerPath.fileSystemRepresentation : NULL,
        true,
        501,
        501,
        prefixed,
        sizeof(prefixed),
        outStats);
    return prefixed[0] != '\0' ? [NSString stringWithUTF8String:prefixed] : nil;
}

static NSString *
liveDataContainerPathFor(NSString *bundleID)
{
    loadRegistrationFrameworksOnce();
    Class proxyCls = NSClassFromString(@"LSApplicationProxy");
    if (proxyCls == Nil || !bundleID.length) {
        return nil;
    }
    HakiosLSAppProxy *proxy = [proxyCls applicationProxyForIdentifier:bundleID];
    if (proxy == nil || ![proxy respondsToSelector:@selector(dataContainerURL)]) {
        return nil;
    }
    NSURL *u = proxy.dataContainerURL;
    return u.path.length ? u.path : nil;
}

static void
ensureSileoRuntimeAccessAndAudit(
    NSString *bundleID,
    NSString *dstApp,
    NSString *dataContainerPath,
    NSString *jbDataContainerPath,
    const struct JbDirVerifyStats *dataStats,
    const struct JbDirVerifyStats *mobStats,
    const struct JbDirVerifyStats *jbDataStats)
{
    /* 确保 Sileo 进主界面后读取软件源、dpkg 状态、提权 helper 与 pkgd.sock 全部对 uid=501 可达 */
    const char *aptSourcesDir = "/private/var/jb/etc/apt/sources.list.d";
    const char *dpkgStatus = "/private/var/jb/Library/dpkg/status";
    const char *jbGiveMeRoot = "/private/var/jb/Applications/Sileo.app/giveMeRoot";
    NSString *appGiveMeRootStr = [dstApp stringByAppendingPathComponent:@"giveMeRoot"];

    (void)jb_reg_mkdir_p(aptSourcesDir, 0755);
    (void)chmod(aptSourcesDir, 0755);
    struct stat st;
    if (stat(dpkgStatus, &st) == 0 && S_ISREG(st.st_mode)) {
        (void)chmod(dpkgStatus, 0644);
    }
    (void)chmod(kIdroidStateDir.fileSystemRepresentation, 0755);
    if (stat(HAKIOS_PKGD_SOCK_PATH, &st) == 0 && S_ISSOCK(st.st_mode)) {
        (void)chmod(HAKIOS_PKGD_SOCK_PATH, 0666);
    }

    struct JbAptSourcesRepairStats aptStats;
    memset(&aptStats, 0, sizeof(aptStats));
    char aptErr[256] = { 0 };
    (void)jb_repair_apt_sources_and_caches(kJbRoot.fileSystemRepresentation, &aptStats, aptErr, sizeof(aptErr));

    int aptSrcOk = (stat(aptSourcesDir, &st) == 0 && S_ISDIR(st.st_mode) && (st.st_mode & 0005u) == 0005u) ? 1 : 0;
    int dpkgStOk = (stat(dpkgStatus, &st) == 0 && S_ISREG(st.st_mode) && (st.st_mode & 0004u) == 0004u) ? 1 : 0;
    int gmrJbOk = (stat(jbGiveMeRoot, &st) == 0 && S_ISREG(st.st_mode) && (st.st_mode & 0111u) == 0111u) ? 1 : 0;
    int gmrAppOk = (stat(appGiveMeRootStr.fileSystemRepresentation, &st) == 0 &&
                    S_ISREG(st.st_mode) && (st.st_mode & 0111u) == 0111u) ? 1 : 0;
    int sockOk = (stat(HAKIOS_PKGD_SOCK_PATH, &st) == 0 && S_ISSOCK(st.st_mode) && (st.st_mode & 0666u) == 0666u) ? 1 : 0;
    int ellekitSrcOk = aptStats.ellekit_valid ? 1 : 0;

    NSString *liveContainer = liveDataContainerPathFor(bundleID);
    pkgd_log("SILEO_ENV_AUDIT: container=%s live_container=%s jb_container=%s data_dirs=%u/%u(db=%u:%u/%04o) jb_data_dirs=%u/%u(db=%u:%u/%04o) mobile_dirs=%u/%u(db=%u:%u/%04o) apt_src=%d dpkg_st=%d gmr_jb=%d gmr_app=%d sock=%d ellekit_src=%d",
             dataContainerPath.length ? dataContainerPath.UTF8String : "(none)",
             liveContainer.length ? liveContainer.UTF8String : "(nil)",
             jbDataContainerPath.length ? jbDataContainerPath.UTF8String : "(none)",
             dataStats ? dataStats->ok_dirs : 0u,
             dataStats ? dataStats->total_dirs : 0u,
             dataStats ? dataStats->db_uid : 0u,
             dataStats ? dataStats->db_gid : 0u,
             dataStats ? dataStats->db_mode : 0u,
             jbDataStats ? jbDataStats->ok_dirs : 0u,
             jbDataStats ? jbDataStats->total_dirs : 0u,
             jbDataStats ? jbDataStats->db_uid : 0u,
             jbDataStats ? jbDataStats->db_gid : 0u,
             jbDataStats ? jbDataStats->db_mode : 0u,
             mobStats ? mobStats->ok_dirs : 0u,
             mobStats ? mobStats->total_dirs : 0u,
             mobStats ? mobStats->db_uid : 0u,
             mobStats ? mobStats->db_gid : 0u,
             mobStats ? mobStats->db_mode : 0u,
             aptSrcOk, dpkgStOk, gmrJbOk, gmrAppOk, sockOk, ellekitSrcOk);
}

static BOOL
isRegisteredAt(NSString *bundleID, NSString *expectedPath)
{
    loadRegistrationFrameworksOnce();
    Class wsCls = NSClassFromString(@"LSApplicationWorkspace");
    Class proxyCls = NSClassFromString(@"LSApplicationProxy");
    if (wsCls == Nil) {
        return NO;
    }
    HakiosLSWorkspace *ws = [wsCls defaultWorkspace];
    if (![ws applicationIsInstalled:bundleID]) {
        return NO;
    }
    if (proxyCls == Nil || !expectedPath.length) {
        return YES;
    }
    HakiosLSAppProxy *proxy = [proxyCls applicationProxyForIdentifier:bundleID];
    NSString *livePath = proxy.bundleURL.path;
    if (!livePath.length) {
        return NO;
    }
    char r1[PATH_MAX], r2[PATH_MAX];
    if (realpath(livePath.fileSystemRepresentation, r1) != NULL &&
        realpath(expectedPath.fileSystemRepresentation, r2) != NULL) {
        return strcmp(r1, r2) == 0;
    }
    return [livePath isEqualToString:expectedPath];
}

static BOOL
registerAppInLaunchServices(
    NSString *bundleID,
    NSString *dstApp,
    NSString *dataContainerPath,
    NSDictionary *info)
{
    loadRegistrationFrameworksOnce();
    Class wsCls = NSClassFromString(@"LSApplicationWorkspace");
    if (wsCls == Nil) {
        pkgd_log("jb_sync: LSApplicationWorkspace unavailable");
        return NO;
    }
    HakiosLSWorkspace *ws = [wsCls defaultWorkspace];
    if (ws == nil) {
        pkgd_log("jb_sync: defaultWorkspace is nil");
        return NO;
    }

    NSString *exe = [info[@"CFBundleExecutable"] isKindOfClass:[NSString class]] ? info[@"CFBundleExecutable"] : nil;
    NSDictionary *ents = exe.length ? extractMachOEntitlementsDict([dstApp stringByAppendingPathComponent:exe]) : nil;

    BOOL hasNoContainerEnt = NO;
    if ([ents[@"com.apple.private.security.no-container"] respondsToSelector:@selector(boolValue)] &&
        [ents[@"com.apple.private.security.no-container"] boolValue]) {
        hasNoContainerEnt = YES;
    } else if (ents[@"com.apple.private.security.container-required"] != nil &&
               [ents[@"com.apple.private.security.container-required"] respondsToSelector:@selector(boolValue)] &&
               ![ents[@"com.apple.private.security.container-required"] boolValue]) {
        hasNoContainerEnt = YES;
    }

    /* 主链路：Procursus 1900 uicache / TrollStore 同款 registerApplicationDictionary:（瞬时注册且不破坏 TrollStore 应用）
     * r949 核心修复：即使 Sileo 原生 Mach-O 含 no-container=true，在 LaunchServices 中也必须绑定专属
     * uid=501 可写 dataContainerPath（IsContainerized=@YES + Container + HOME/CFFIXED_USER_HOME/TMPDIR），
     * 避免 Foundation 将 Caches 解析到不可写路径导致 DatabaseManager.swift:39 闪退。
     */
    if ([ws respondsToSelector:@selector(registerApplicationDictionary:)]) {
        NSArray<NSString *> *typesToTry = @[ @"System", @"User" ];
        for (NSString *appType in typesToTry) {
            for (int entPass = 0; entPass < (hasNoContainerEnt ? 2 : 1); ++entPass) {
                NSDictionary *regEnts = ents;
                if (entPass == 1 && ents.count > 0) {
                    /* 仅调整传给 LaunchServices 数据库的元数据副本，绝不修改磁盘 Mach-O 原生签名 */
                    NSMutableDictionary *patchedEnts = [ents mutableCopy];
                    [patchedEnts removeObjectForKey:@"com.apple.private.security.no-container"];
                    [patchedEnts removeObjectForKey:@"com.apple.private.security.container"];
                    patchedEnts[@"com.apple.private.security.container-required"] = @YES;
                    regEnts = patchedEnts;
                }

                NSMutableDictionary *dict = [NSMutableDictionary dictionary];
                dict[@"ApplicationType"] = appType;
                dict[@"CFBundleIdentifier"] = bundleID;
                dict[@"CodeInfoIdentifier"] = bundleID;
                dict[@"CompatibilityState"] = @0;
                dict[@"Path"] = dstApp;
                dict[@"LSInstallType"] = @1;
                dict[@"SignerOrganization"] = @"Apple Inc.";
                dict[@"SignatureVersion"] = @132352;
                dict[@"IsDeletable"] = @NO;
                dict[@"IsAdHocSigned"] = @YES;
                if (regEnts.count > 0) {
                    dict[@"Entitlements"] = regEnts;
                }
                if (dataContainerPath.length > 0) {
                    dict[@"IsContainerized"] = @YES;
                    dict[@"Container"] = dataContainerPath;
                    dict[@"EnvironmentVariables"] = @{
                        @"CFFIXED_USER_HOME" : dataContainerPath,
                        @"HOME" : dataContainerPath,
                        @"TMPDIR" : [dataContainerPath stringByAppendingPathComponent:@"tmp"],
                    };
                } else {
                    dict[@"IsContainerized"] = @NO;
                }

                BOOL reg = [ws registerApplicationDictionary:dict];
                BOOL present = [ws applicationIsInstalled:bundleID];
                BOOL matched = present && isRegisteredAt(bundleID, dstApp);
                NSString *liveContainer = liveDataContainerPathFor(bundleID);
                BOOL containerMatched = dataContainerPath.length == 0 ||
                    jb_container_paths_equal(liveContainer.UTF8String, dataContainerPath.UTF8String);
                pkgd_log("jb_sync: registerApplicationDictionary(%s, type=%s, pass=%d, containerized=%d, ents=%lu) reg=%d present=%d matched=%d liveContainer=%s wantContainer=%s",
                         bundleID.UTF8String, appType.UTF8String, entPass,
                         dataContainerPath.length > 0 ? 1 : 0,
                         (unsigned long)regEnts.count,
                         reg ? 1 : 0, present ? 1 : 0, matched ? 1 : 0,
                         liveContainer.length ? liveContainer.UTF8String : "(nil)",
                         dataContainerPath.length ? dataContainerPath.UTF8String : "(none)");
                if (reg && matched && (containerMatched || entPass == 1 || !hasNoContainerEnt)) {
                    return YES;
                }
            }
        }
    }

    /* 兜底链路：全量重建 LaunchServices 数据库（已补齐全套 rebuildappdatabases entitlements） */
    if (![ws respondsToSelector:@selector(_LSPrivateRebuildApplicationDatabasesForSystemApps:internal:user:)]) {
        pkgd_log("jb_sync: _LSPrivateRebuildApplicationDatabases selector missing");
        return NO;
    }
    BOOL rebuilt = [ws _LSPrivateRebuildApplicationDatabasesForSystemApps:YES internal:YES user:YES];
    BOOL present = [ws applicationIsInstalled:bundleID];
    BOOL matched = present && isRegisteredAt(bundleID, dstApp);
    pkgd_log("jb_sync: fallback LS rebuild(%s) rebuilt=%d present=%d matched=%d",
             bundleID.UTF8String, rebuilt ? 1 : 0, present ? 1 : 0, matched ? 1 : 0);
    return rebuilt && matched;
}

static BOOL
unregisterAppInLaunchServices(NSString *bundleID, NSString *oldAppPath)
{
    loadRegistrationFrameworksOnce();
    Class wsCls = NSClassFromString(@"LSApplicationWorkspace");
    if (wsCls == Nil) {
        return NO;
    }
    HakiosLSWorkspace *ws = [wsCls defaultWorkspace];
    if (ws == nil) {
        return NO;
    }
    if (oldAppPath.length > 0 && [ws respondsToSelector:@selector(unregisterApplication:)]) {
        BOOL ok = [ws unregisterApplication:[NSURL fileURLWithPath:oldAppPath]];
        BOOL still = [ws applicationIsInstalled:bundleID];
        pkgd_log("jb_sync: unregisterApplication(%s) ok=%d still=%d", bundleID.UTF8String, ok ? 1 : 0, still ? 1 : 0);
        if (ok && !still) {
            return YES;
        }
    }
    if ([ws respondsToSelector:@selector(_LSPrivateRebuildApplicationDatabasesForSystemApps:internal:user:)]) {
        BOOL rebuilt = [ws _LSPrivateRebuildApplicationDatabasesForSystemApps:YES internal:YES user:YES];
        return rebuilt && ![ws applicationIsInstalled:bundleID];
    }
    return NO;
}

static BOOL
saveTrackedOwners(NSDictionary *records)
{
    (void)mkdir(kIdroidStateDir.fileSystemRepresentation, 0755);
    NSData *out = [NSPropertyListSerialization dataWithPropertyList:records
                                                             format:NSPropertyListBinaryFormat_v1_0
                                                            options:0
                                                              error:nil];
    return out != nil && [out writeToFile:kJbTrackedPlist atomically:YES];
}

static void
syncJailbreakAppsNow(void)
{
    pthread_mutex_lock(&g_sync_lock);
    @autoreleasepool {
        NSFileManager *fm = [NSFileManager defaultManager];
        NSDictionary *prevRaw = readPlistDict(kJbTrackedPlist);
        if (!prevRaw && !isAbsent(kJbTrackedPlist)) {
            pkgd_log("jb_sync: unreadable ownership plist, skipping");
            pthread_mutex_unlock(&g_sync_lock);
            return;
        }
        NSDictionary *prevTracked = prevRaw ?: @{};
        NSMutableDictionary *persisted = [prevTracked mutableCopy];

        NSError *scanErr = nil;
        NSArray<NSString *> *items = [fm contentsOfDirectoryAtPath:kJbAppsDir error:&scanErr];
        if (!items) {
            if (!isAbsent(kJbAppsDir)) {
                pkgd_log("jb_sync: cannot scan %s (%s)", kJbAppsDir.UTF8String,
                         scanErr.localizedDescription.UTF8String);
                pthread_mutex_unlock(&g_sync_lock);
                return;
            }
            items = @[];
        }
        if (!items.count && !prevTracked.count) {
            pthread_mutex_unlock(&g_sync_lock);
            return;
        }

        NSMutableDictionary<NSString *, id> *tracked = [NSMutableDictionary dictionary];
        NSMutableSet<NSString *> *seenSources = [NSMutableSet set];

        for (NSString *item in [items sortedArrayUsingSelector:@selector(compare:)]) {
            if (!isValidAppName(item)) {
                continue;
            }
            @autoreleasepool {
                NSString *srcApp = [kJbAppsDir stringByAppendingPathComponent:item];
                if (!isRealDir(srcApp)) {
                    continue;
                }
                [seenSources addObject:srcApp];

                NSDictionary *info = readPlistDict([srcApp stringByAppendingPathComponent:@"Info.plist"]);
                NSString *bundleID = [info[@"CFBundleIdentifier"] isKindOfClass:[NSString class]] ? info[@"CFBundleIdentifier"] : nil;
                NSString *exe = [info[@"CFBundleExecutable"] isKindOfClass:[NSString class]] ? info[@"CFBundleExecutable"] : nil;
                if (!bundleID.length || !exe.length || ![exe isEqualToString:exe.lastPathComponent]) {
                    continue;
                }

                struct stat exeSt;
                if (stat([srcApp stringByAppendingPathComponent:exe].fileSystemRepresentation, &exeSt) != 0 ||
                    !S_ISREG(exeSt.st_mode)) {
                    if (prevTracked[bundleID]) {
                        tracked[bundleID] = prevTracked[bundleID];
                    }
                    continue;
                }

                BOOL isSileo = [bundleID isEqualToString:@"org.coolstar.SileoStore"];
                if (isSileo) {
                    NSMutableDictionary<NSString *, id> *srcCache = [NSMutableDictionary dictionary];
                    srcCache[srcApp] = info;
                    (void)installPkgClientAt([srcApp stringByAppendingPathComponent:@"giveMeRoot"], srcCache);
                }

                NSError *cErr = nil;
                NSURL *bundleContainer = lookupOrCreateContainer(@"MCMAppContainer", bundleID, &cErr);
                NSURL *dataContainer = bundleContainer ? lookupOrCreateContainer(@"MCMAppDataContainer", bundleID, &cErr) : nil;
                if (!bundleContainer.path.length || !dataContainer.path.length || !isRealDir(bundleContainer.path)) {
                    pkgd_log("jb_sync: container lookup failed for %s: %s",
                             bundleID.UTF8String, cErr ? cErr.localizedDescription.UTF8String : "nil");
                    if (prevTracked[bundleID]) {
                        tracked[bundleID] = prevTracked[bundleID];
                    }
                    continue;
                }
                struct JbDirVerifyStats dataStats;
                struct JbDirVerifyStats mobStats;
                struct JbDirVerifyStats jbDataStats;
                memset(&dataStats, 0, sizeof(dataStats));
                memset(&mobStats, 0, sizeof(mobStats));
                memset(&jbDataStats, 0, sizeof(jbDataStats));
                ensureDataContainerLayout(dataContainer.path, &dataStats);
                NSString *jbDataContainerPath = nil;
                if (isSileo) {
                    ensureMobileFallbackLayout(&mobStats);
                    jbDataContainerPath = ensureRootlessSileoCacheLayout(dataContainer.path, &jbDataStats);
                }

                NSData *fp = bundleFingerprint(srcApp);
                if (!fp) {
                    if (prevTracked[bundleID]) {
                        tracked[bundleID] = prevTracked[bundleID];
                    }
                    continue;
                }
                NSDictionary *record = @{
                    @"container" : bundleContainer.path,
                    @"dataContainer" : dataContainer.path,
                    @"source" : srcApp,
                    @"app" : item,
                    @"digest" : fp,
                    @"regSchema" : @(JB_REG_SCHEMA_VERSION),
                };
                NSString *dstApp = [bundleContainer.path stringByAppendingPathComponent:item];
                struct stat dstExeSt;
                NSDictionary *prevRec = [prevTracked[bundleID] isKindOfClass:[NSDictionary class]] ? prevTracked[bundleID] : nil;
                BOOL bundleUpToDate =
                    isRealDir(dstApp) &&
                    lstat([dstApp stringByAppendingPathComponent:exe].fileSystemRepresentation, &dstExeSt) == 0 &&
                    S_ISREG(dstExeSt.st_mode) &&
                    prevRec != nil &&
                    [prevRec[@"container"] isEqual:bundleContainer.path] &&
                    [prevRec[@"source"] isEqual:srcApp] &&
                    [prevRec[@"app"] isEqual:item] &&
                    [prevRec[@"digest"] isEqual:fp];
                if (bundleUpToDate) {
                    NSMutableDictionary<NSString *, id> *dstCache = [NSMutableDictionary dictionary];
                    dstCache[dstApp] = info;
                    BOOL helperOk = !isSileo || installPkgClientAt([dstApp stringByAppendingPathComponent:@"giveMeRoot"], dstCache);
                    uint32_t prevSchema = [prevRec[@"regSchema"] respondsToSelector:@selector(unsignedIntValue)]
                                              ? [prevRec[@"regSchema"] unsignedIntValue]
                                              : 0u;
                    NSString *prevData = [prevRec[@"dataContainer"] isKindOfClass:[NSString class]] ? prevRec[@"dataContainer"] : nil;
                    NSString *liveData = liveDataContainerPathFor(bundleID);
                    BOOL forceBoot = isSileo && (__atomic_load_n(&g_sileo_boot_refreshed, __ATOMIC_ACQUIRE) == 0);
                    struct JbRegStateCheck regChk = {
                        .bundle_up_to_date = true,
                        .ls_registered_at_bundle = isRegisteredAt(bundleID, dstApp) ? true : false,
                        .prev_reg_schema = prevSchema,
                        .cur_reg_schema = JB_REG_SCHEMA_VERSION,
                        .prev_data_container = prevData.length ? prevData.UTF8String : NULL,
                        .cur_data_container = dataContainer.path.UTF8String,
                        .ls_live_data_container = liveData.length ? liveData.UTF8String : NULL,
                        .force_refresh_once = forceBoot ? true : false,
                    };
                    BOOL needsRefresh = jb_registration_needs_refresh(&regChk) ? YES : NO;
                    if (helperOk && !needsRefresh) {
                        tracked[bundleID] = record;
                        if (isSileo) {
                            ensureSileoRuntimeAccessAndAudit(bundleID, dstApp, dataContainer.path, jbDataContainerPath, &dataStats, &mobStats, &jbDataStats);
                            pkgd_log("SILEO_READY: registered=1 (cached, schema=%u) bundle=%s data=%s jb_data=%s",
                                     JB_REG_SCHEMA_VERSION, dstApp.UTF8String, dataContainer.path.UTF8String,
                                     jbDataContainerPath.length ? jbDataContainerPath.UTF8String : "(none)");
                        }
                        continue;
                    }
                    if (helperOk) {
                        pkgd_log("jb_sync: forcing LaunchServices overwrite for %s (prevSchema=%u->%u liveData=%s wantData=%s forceBoot=%d)",
                                 bundleID.UTF8String, prevSchema, JB_REG_SCHEMA_VERSION,
                                 liveData.length ? liveData.UTF8String : "(nil)",
                                 dataContainer.path.UTF8String, forceBoot ? 1 : 0);
                    }
                    if (helperOk && registerAppInLaunchServices(bundleID, dstApp, dataContainer.path, info)) {
                        tracked[bundleID] = record;
                        if (isSileo) {
                            __atomic_store_n(&g_sileo_boot_refreshed, 1, __ATOMIC_RELEASE);
                            ensureSileoRuntimeAccessAndAudit(bundleID, dstApp, dataContainer.path, jbDataContainerPath, &dataStats, &mobStats, &jbDataStats);
                            pkgd_log("SILEO_READY: registered=1 (re-registered, schema=%u) bundle=%s data=%s jb_data=%s",
                                     JB_REG_SCHEMA_VERSION, dstApp.UTF8String, dataContainer.path.UTF8String,
                                     jbDataContainerPath.length ? jbDataContainerPath.UTF8String : "(none)");
                        }
                        continue;
                    }
                }

                /* 在容器内 .jb-staging/<App>.app 中暂存并补齐未签名 Mach-O 的 ad-hoc 签名（保留已有 rootless entitlements） */
                NSString *stagingDir = [bundleContainer.path stringByAppendingPathComponent:@".jb-staging"];
                NSString *stagingApp = [stagingDir stringByAppendingPathComponent:item];
                [fm removeItemAtPath:stagingDir error:nil];
                if (![fm createDirectoryAtPath:stagingDir withIntermediateDirectories:YES attributes:nil error:&cErr] ||
                    ![fm copyItemAtPath:srcApp toPath:stagingApp error:&cErr]) {
                    pkgd_log("jb_sync: staging copy failed for %s: %s",
                             bundleID.UTF8String, cErr.localizedDescription.UTF8String);
                    [fm removeItemAtPath:stagingDir error:nil];
                    if (prevTracked[bundleID]) {
                        tracked[bundleID] = prevTracked[bundleID];
                    }
                    continue;
                }

                (void)chmod(stagingApp.fileSystemRepresentation, 0755);
                NSMutableDictionary<NSString *, id> *infoCache = [NSMutableDictionary dictionary];
                infoCache[stagingApp] = info;
                unsigned signedCnt = 0;
                BOOL signFailed = NO;
                for (NSString *rel in [[fm enumeratorAtPath:stagingApp] allObjects]) {
                    @autoreleasepool {
                        NSString *full = [stagingApp stringByAppendingPathComponent:rel];
                        struct stat fst;
                        if (lstat(full.fileSystemRepresentation, &fst) == 0 && !S_ISLNK(fst.st_mode)) {
                            if (S_ISDIR(fst.st_mode) || (fst.st_mode & 0111) != 0) {
                                (void)chmod(full.fileSystemRepresentation, 0755);
                            } else if (S_ISREG(fst.st_mode)) {
                                (void)chmod(full.fileSystemRepresentation, 0644);
                            }
                            if (S_ISREG(fst.st_mode)) {
                                /* allowResign=NO：保护 Sileo 等自带 rootless entitlements 的已签名二进制不被覆盖 */
                                enum AdhocSignResult sr = signMachOIfNeeded(full, infoCache, NO);
                                if (sr == ADHOC_SIGN_SIGNED) {
                                    ++signedCnt;
                                } else if (sr == ADHOC_SIGN_ERROR) {
                                    pkgd_log("jb_sync: ad-hoc sign failed %s/%s", bundleID.UTF8String, rel.UTF8String);
                                    signFailed = YES;
                                    break;
                                }
                            }
                        }
                    }
                }
                if (!signFailed && isSileo) {
                    if (!installPkgClientAt([stagingApp stringByAppendingPathComponent:@"giveMeRoot"], infoCache)) {
                        pkgd_log("jb_sync: failed staging giveMeRoot inside Sileo.app");
                        signFailed = YES;
                    }
                }
                if (signFailed) {
                    [fm removeItemAtPath:stagingDir error:nil];
                    if (prevTracked[bundleID]) {
                        tracked[bundleID] = prevTracked[bundleID];
                    }
                    continue;
                }

                /* 原子替换与备份回滚 */
                NSString *backupDir = [bundleContainer.path stringByAppendingPathComponent:@".jb-backup"];
                [fm removeItemAtPath:backupDir error:nil];
                NSMutableArray<NSString *> *backedUp = [NSMutableArray array];
                BOOL backupOk = YES;
                NSArray<NSString *> *existing = [fm contentsOfDirectoryAtPath:bundleContainer.path error:nil] ?: @[];
                for (NSString *old in existing) {
                    if (!isValidAppName(old)) {
                        continue;
                    }
                    if (!backedUp.count &&
                        ![fm createDirectoryAtPath:backupDir withIntermediateDirectories:YES attributes:nil error:nil]) {
                        backupOk = NO;
                        break;
                    }
                    if (!moveAside([bundleContainer.path stringByAppendingPathComponent:old],
                                   [backupDir stringByAppendingPathComponent:old])) {
                        backupOk = NO;
                        break;
                    }
                    [backedUp addObject:old];
                }

                if (backupOk && !prevTracked[bundleID]) {
                    persisted[bundleID] = record;
                    if (!saveTrackedOwners(persisted)) {
                        [persisted removeObjectForKey:bundleID];
                        backupOk = NO;
                    }
                }

                BOOL swapOk = backupOk && moveAside(stagingApp, dstApp);
                [fm removeItemAtPath:stagingDir error:nil];
                BOOL regOk = swapOk && registerAppInLaunchServices(bundleID, dstApp, dataContainer.path, info);
                if (!regOk) {
                    pkgd_log("jb_sync: registration failed for %s (swap=%d), rolling back",
                             bundleID.UTF8String, swapOk ? 1 : 0);
                    if (swapOk) {
                        [fm removeItemAtPath:dstApp error:nil];
                    }
                    for (NSString *old in backedUp) {
                        (void)moveAside([backupDir stringByAppendingPathComponent:old],
                                        [bundleContainer.path stringByAppendingPathComponent:old]);
                    }
                    (void)rmdir(backupDir.fileSystemRepresentation);
                    if (prevTracked[bundleID]) {
                        tracked[bundleID] = prevTracked[bundleID];
                    }
                    continue;
                }

                [fm removeItemAtPath:backupDir error:nil];
                tracked[bundleID] = record;
                pkgd_log("jb_sync: registered %s -> %s (signed=%u)",
                         bundleID.UTF8String, dstApp.UTF8String, signedCnt);
                if (isSileo) {
                    __atomic_store_n(&g_sileo_boot_refreshed, 1, __ATOMIC_RELEASE);
                    ensureSileoRuntimeAccessAndAudit(bundleID, dstApp, dataContainer.path, jbDataContainerPath, &dataStats, &mobStats, &jbDataStats);
                    pkgd_log("SILEO_READY: registered=1 (fresh, schema=%u) bundle=%s data=%s jb_data=%s",
                             JB_REG_SCHEMA_VERSION, dstApp.UTF8String, dataContainer.path.UTF8String,
                             jbDataContainerPath.length ? jbDataContainerPath.UTF8String : "(none)");
                }
            }
        }

        /* 清理已从 /private/var/jb/Applications 移除的受管 App */
        for (NSString *oldID in prevTracked) {
            if (tracked[oldID] != nil) {
                continue;
            }
            NSDictionary *rec = [prevTracked[oldID] isKindOfClass:[NSDictionary class]] ? prevTracked[oldID] : nil;
            NSString *oldContainer = rec[@"container"];
            NSString *oldSource = rec[@"source"];
            NSString *oldAppName = rec[@"app"];
            if (!oldContainer.length) {
                continue;
            }
            if (oldSource.length && ([seenSources containsObject:oldSource] || !isAbsent(oldSource))) {
                tracked[oldID] = prevTracked[oldID];
                continue;
            }
            if (!isRealDir(oldContainer)) {
                continue;
            }
            NSString *oldAppPath = oldAppName.length ? [oldContainer stringByAppendingPathComponent:oldAppName] : nil;
            NSArray<NSString *> *entries = [fm contentsOfDirectoryAtPath:oldContainer error:nil] ?: @[];
            for (NSString *e in entries) {
                if (isValidAppName(e)) {
                    NSString *p = [oldContainer stringByAppendingPathComponent:e];
                    if (!oldAppPath.length) {
                        oldAppPath = p;
                    }
                    [fm removeItemAtPath:p error:nil];
                }
            }
            (void)unregisterAppInLaunchServices(oldID, oldAppPath);
            pkgd_log("jb_sync: unregistered removed app %s", oldID.UTF8String);
        }

        if (![tracked isEqualToDictionary:persisted]) {
            (void)saveTrackedOwners(tracked);
        }
    }
    pthread_mutex_unlock(&g_sync_lock);
}

/* ---- 下载官方 Procursus 1900 / Sileo 2.5.1 至 /private/var/hakios_jb_dl/ ---- */

static BOOL
downloadSingleFileVerified(
    const char *filename,
    uint64_t wantSize,
    const char *wantSha,
    const char *const *urls,
    size_t nUrls)
{
    char dstPath[PATH_MAX];
    char partPath[PATH_MAX];
    snprintf(dstPath, sizeof(dstPath), "%s/%s", kDlCacheDir.UTF8String, filename);
    snprintf(partPath, sizeof(partPath), "%s/%s.part", kDlCacheDir.UTF8String, filename);

    uint64_t gotSz = 0;
    char gotHex[65];
    if (jb_verify_file_sha256(dstPath, wantSize, wantSha, &gotSz, gotHex)) {
        pkgd_log("cache verified: %s (%llu B)", filename, (unsigned long long)gotSz);
        return YES;
    }

    (void)mkdir(kDlCacheDir.fileSystemRepresentation, 0755);

    NSURLSessionConfiguration *cfg = [NSURLSessionConfiguration ephemeralSessionConfiguration];
    cfg.timeoutIntervalForRequest = 20.0;
    cfg.timeoutIntervalForResource = 180.0;
    cfg.requestCachePolicy = NSURLRequestReloadIgnoringLocalCacheData;
    cfg.waitsForConnectivity = NO;
    NSURLSession *sess = [NSURLSession sessionWithConfiguration:cfg];

    BOOL ok = NO;
    for (size_t i = 0; i < nUrls && !ok; ++i) {
        NSURL *u = [NSURL URLWithString:[NSString stringWithUTF8String:urls[i]]];
        if (!u || ![u.scheme isEqualToString:@"https"]) {
            continue;
        }
        double t0 = nowMonotonicSec();
        pkgd_log("downloading %s from %s", filename, urls[i]);
        NSMutableURLRequest *req = [NSMutableURLRequest requestWithURL:u];
        req.HTTPMethod = @"GET";
        [req setValue:@"Hakios-iDroid-Pkgd/1.1" forHTTPHeaderField:@"User-Agent"];

        dispatch_semaphore_t sem = dispatch_semaphore_create(0);
        NSString *partStr = [NSString stringWithUTF8String:partPath];
        __block BOOL moved = NO;
        __block NSInteger status = 0;
        NSURLSessionDownloadTask *task =
            [sess downloadTaskWithRequest:req
                        completionHandler:^(NSURL *loc, NSURLResponse *resp, NSError *err) {
                            if ([resp isKindOfClass:[NSHTTPURLResponse class]]) {
                                status = ((NSHTTPURLResponse *)resp).statusCode;
                            }
                            if (!err && status == 200 && loc != nil) {
                                NSFileManager *fm = [NSFileManager defaultManager];
                                [fm removeItemAtPath:partStr error:nil];
                                if ([fm moveItemAtURL:loc toURL:[NSURL fileURLWithPath:partStr] error:nil]) {
                                    moved = YES;
                                }
                            } else {
                                pkgd_log("download err url=%s http=%ld domain=%s code=%ld msg=%s",
                                         urls[i], (long)status,
                                         err ? err.domain.UTF8String : "none",
                                         err ? (long)err.code : 0L,
                                         err ? err.localizedDescription.UTF8String : "none");
                            }
                            dispatch_semaphore_signal(sem);
                        }];
        [task resume];
        dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 190LL * NSEC_PER_SEC));

        if (moved) {
            if (jb_verify_file_sha256(partPath, wantSize, wantSha, &gotSz, gotHex)) {
                (void)chmod(partPath, 0644);
                if (rename(partPath, dstPath) == 0) {
                    pkgd_log("downloaded & verified %s (%llu B in %.1fs, sha256=%.16s...)",
                             filename, (unsigned long long)gotSz, nowMonotonicSec() - t0, gotHex);
                    ok = YES;
                } else {
                    (void)unlink(partPath);
                }
            } else {
                pkgd_log("REJECTED corrupt/tampered download %s (got %llu B, sha256=%.16s...)",
                         filename, (unsigned long long)gotSz, gotHex);
                (void)unlink(partPath);
            }
        }
    }

    [sess invalidateAndCancel];
    return ok;
}

static void
runPrepBootstrapOnceIfPresent(void)
{
    const char *prepScript = "/var/jb/prep_bootstrap.sh";
    struct stat st;
    if (stat(prepScript, &st) != 0) {
        return;
    }
    char *argv[] = { (char *)"/var/jb/bin/sh", (char *)prepScript, NULL };
    char *envp[] = {
        (char *)"NO_PASSWORD_PROMPT=1",
        (char *)"PATH=/var/jb/usr/bin:/var/jb/bin:/var/jb/usr/sbin:/var/jb/sbin:/usr/bin:/bin:/usr/sbin:/sbin",
        NULL,
    };
    pid_t pid = -1;
    int rc = posix_spawn(&pid, argv[0], NULL, NULL, argv, envp);
    if (rc == 0) {
        int status = 0;
        while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
        pkgd_log("prep_bootstrap.sh exited status=%d", status);
    } else {
        pkgd_log("prep_bootstrap.sh spawn failed: %s", strerror(rc));
    }
}

static void
makeBootstrapConfig(struct JbBootstrapConfig *cfg, const char *iosVer)
{
    memset(cfg, 0, sizeof(*cfg));
    cfg->jb_root = kJbRoot.UTF8String;
    cfg->dl_cache_dir = kDlCacheDir.UTF8String;
    cfg->pkgclient_src = kPkgClientSrc.UTF8String;
    cfg->ios_version = iosVer;
    cfg->allow_chown = true;
    cfg->create_bin_sh_symlink = true;
    cfg->root_bin_sh_path = "/bin/sh";
}

/* ---- IDPK Unix Socket 提权服务 ---- */

static BOOL
pkgWriteAll(int fd, const void *buf, size_t len)
{
    const uint8_t *p = (const uint8_t *)buf;
    while (len > 0u) {
        ssize_t n = write(fd, p, len);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return NO;
        }
        p += (size_t)n;
        len -= (size_t)n;
    }
    return YES;
}

static BOOL
pkgReadAll(int fd, void *buf, size_t len)
{
    uint8_t *p = (uint8_t *)buf;
    while (len > 0u) {
        ssize_t n = read(fd, p, len);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return NO;
        }
        if (n == 0) {
            return NO;
        }
        p += (size_t)n;
        len -= (size_t)n;
    }
    return YES;
}

static void
pkgSendFrame(int fd, uint8_t tag, const void *data, uint32_t len)
{
    uint8_t hdr[5];
    hdr[0] = tag;
    memcpy(hdr + 1, &len, sizeof(len));
    if (!pkgWriteAll(fd, hdr, sizeof(hdr))) {
        return;
    }
    if (len > 0u) {
        (void)pkgWriteAll(fd, data, len);
    }
}

static void
pkgSendExit(int fd, int32_t code)
{
    pkgSendFrame(fd, 'X', &code, sizeof(code));
}

static void
pkgSendError(int fd, const char *msg)
{
    pkgSendFrame(fd, 'E', msg, (uint32_t)strlen(msg));
    pkgSendExit(fd, 1);
}

static BOOL
authenticatePeer(int cfd, BOOL *outRebootOnly, char *outReason, size_t reasonCap)
{
    if (outRebootOnly) {
        *outRebootOnly = NO;
    }
    if (outReason != NULL && reasonCap > 0u) {
        outReason[0] = '\0';
    }
    int32_t peerPid = 0;
    socklen_t plen = sizeof(peerPid);
    if (getsockopt(cfd, 0 /* SOL_LOCAL */, 2 /* LOCAL_PEERPID */, &peerPid, &plen) != 0 ||
        plen != sizeof(peerPid) || peerPid <= 1) {
        if (outReason != NULL && reasonCap > 0u) {
            snprintf(outReason, reasonCap, "peer_pid_unavailable");
        }
        return NO;
    }

    char peerRaw[4096], peerReal[PATH_MAX];
    if (proc_pidpath(peerPid, peerRaw, (uint32_t)sizeof(peerRaw)) <= 0 ||
        realpath(peerRaw, peerReal) == NULL) {
        if (outReason != NULL && reasonCap > 0u) {
            snprintf(outReason, reasonCap, "peer_pidpath_failed(pid=%d)", (int)peerPid);
        }
        return NO;
    }

    uint32_t shortInfo[16] = { 0 };
    if (proc_pidinfo(peerPid, 13 /* PROC_PIDT_SHORTBSDINFO */, 0, shortInfo, (int)sizeof(shortInfo)) < 16) {
        if (outReason != NULL && reasonCap > 0u) {
            snprintf(outReason, reasonCap, "peer_pidinfo_failed(pid=%d)", (int)peerPid);
        }
        return NO;
    }
    int32_t ppid = (int32_t)shortInfo[1];
    bool strictSbreloadAuth = pkgd_is_env_truthy(getenv("HAKIOS_R958_STRICT_SBRELOAD_AUTH"));
    if (ppid < 1 || (ppid == 1 && (strictSbreloadAuth || !pkgd_is_direct_reboot_helper_path(peerReal)))) {
        if (outReason != NULL && reasonCap > 0u) {
            snprintf(outReason, reasonCap, "peer_ppid_invalid(pid=%d ppid=%d)", (int)peerPid, (int)ppid);
        }
        return NO;
    }

    char parentRaw[4096], parentReal[PATH_MAX];
    parentReal[0] = '\0';
    if (ppid > 1) {
        if (proc_pidpath(ppid, parentRaw, (uint32_t)sizeof(parentRaw)) <= 0 ||
            realpath(parentRaw, parentReal) == NULL) {
            if (outReason != NULL && reasonCap > 0u) {
                snprintf(outReason, reasonCap, "parent_pidpath_failed(pid=%d ppid=%d)", (int)peerPid, (int)ppid);
            }
            return NO;
        }
    }

    char bundleDirBuf[PATH_MAX];
    bool rebootOnly = false;
    int kind = pkgd_validate_peer_paths_ex(
        peerReal, parentReal, ppid, strictSbreloadAuth,
        bundleDirBuf, sizeof(bundleDirBuf), &rebootOnly);
    if (kind == 0) {
        if (outReason != NULL && reasonCap > 0u) {
            snprintf(outReason, reasonCap, "peer_path_not_allowed(peer=%s parent=%s ppid=%d)",
                     peerReal, parentReal[0] ? parentReal : "(pid1)", (int)ppid);
        }
        return NO;
    }

    if (kind == 3) {
        /* r958: 非 Sileo 本地可信调用者（Preferences/SpringBoard/App/Shell/PID1）直连重启工具，严格仅限 rebootOnly */
        if (outRebootOnly) {
            *outRebootOnly = YES;
        }
        return YES;
    }

    NSString *bundleDir = [NSString stringWithUTF8String:bundleDirBuf];
    NSDictionary *info = readPlistDict([bundleDir stringByAppendingPathComponent:@"Info.plist"]);
    NSString *bid = [info[@"CFBundleIdentifier"] isKindOfClass:[NSString class]] ? info[@"CFBundleIdentifier"] : nil;
    if (![bid isEqualToString:@"org.coolstar.SileoStore"]) {
        if (outReason != NULL && reasonCap > 0u) {
            snprintf(outReason, reasonCap, "peer_bundle_id_mismatch(peer=%s bid=%s)",
                     peerReal, bid.length ? bid.UTF8String : "(nil)");
        }
        return NO;
    }
    if (outRebootOnly) {
        *outRebootOnly = rebootOnly ? YES : NO;
    }
    return YES;
}

static void
pkgKillUserspace(BOOL includeBackboard)
{
    int bytes = proc_listpids(1 /* PROC_ALL_PIDS */, 0, NULL, 0);
    if (bytes <= 0) {
        return;
    }
    size_t count = (size_t)bytes / sizeof(int32_t) + 32u;
    int32_t *pids = (int32_t *)calloc(count, sizeof(int32_t));
    if (!pids) {
        return;
    }
    int got = proc_listpids(1, 0, pids, (int)(count * sizeof(int32_t)));
    size_t n = got > 0 ? (size_t)got / sizeof(int32_t) : 0u;
    static const char *const kTargets[] = {
        "/Applications/Preferences.app/Preferences",
        "/System/Library/CoreServices/SpringBoard.app/SpringBoard",
        "Sileo",
        "/usr/libexec/backboardd",
    };
    size_t limit = includeBackboard ? 4u : 3u;
    for (size_t t = 0; t < limit; ++t) {
        for (size_t i = 0; i < n; ++i) {
            if (pids[i] <= 1) {
                continue;
            }
            char p[4096];
            if (proc_pidpath(pids[i], p, (uint32_t)sizeof(p)) > 0) {
                if (strcmp(p, kTargets[t]) == 0 ||
                    (strcmp(kTargets[t], "Sileo") == 0 && strstr(p, "/Sileo.app/Sileo") != NULL)) {
                    (void)kill(pids[i], SIGKILL);
                }
            }
        }
    }
    free(pids);
}

static void
closePipePair(int p[2])
{
    if (p[0] >= 0) { close(p[0]); p[0] = -1; }
    if (p[1] >= 0) { close(p[1]); p[1] = -1; }
}

static int
pkgRunAllowedBinary(int cfd, const char *binPath, uint32_t argc, char *const *argv)
{
    BOOL wantStatusFd5 = NO;
    BOOL wantFinishFd6 = NO;
    for (uint32_t i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "-oAPT::Status-Fd=5") == 0 ||
            strcmp(argv[i], "APT::Status-Fd=5") == 0) {
            wantStatusFd5 = YES;
        } else if (strcmp(argv[i], "-oAPT::Keep-Fds::=6") == 0 ||
                   strcmp(argv[i], "APT::Keep-Fds::=6") == 0) {
            wantFinishFd6 = YES;
        }
    }

    int outPipe[2] = { -1, -1 };
    int errPipe[2] = { -1, -1 };
    int st5Pipe[2] = { -1, -1 };
    int fin6Pipe[2] = { -1, -1 };
    if (pipe(outPipe) != 0 || pkgRelocatePipeAbove(outPipe, 6) != 0 ||
        pipe(errPipe) != 0 || pkgRelocatePipeAbove(errPipe, 6) != 0 ||
        (wantStatusFd5 && (pipe(st5Pipe) != 0 || pkgRelocatePipeAbove(st5Pipe, 6) != 0)) ||
        (wantFinishFd6 && (pipe(fin6Pipe) != 0 || pkgRelocatePipeAbove(fin6Pipe, 6) != 0))) {
        closePipePair(outPipe);
        closePipePair(errPipe);
        closePipePair(st5Pipe);
        closePipePair(fin6Pipe);
        pkgSendError(cfd, "hakios-jb-pkgd: pipe failed\n");
        return 1;
    }

    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_adddup2(&fa, outPipe[1], STDOUT_FILENO);
    posix_spawn_file_actions_adddup2(&fa, errPipe[1], STDERR_FILENO);
    if (wantStatusFd5) {
        posix_spawn_file_actions_adddup2(&fa, st5Pipe[1], 5);
    }
    if (wantFinishFd6) {
        posix_spawn_file_actions_adddup2(&fa, fin6Pipe[1], 6);
    }
    posix_spawn_file_actions_addclose(&fa, outPipe[0]);
    posix_spawn_file_actions_addclose(&fa, outPipe[1]);
    posix_spawn_file_actions_addclose(&fa, errPipe[0]);
    posix_spawn_file_actions_addclose(&fa, errPipe[1]);
    if (wantStatusFd5) {
        posix_spawn_file_actions_addclose(&fa, st5Pipe[0]);
        posix_spawn_file_actions_addclose(&fa, st5Pipe[1]);
    }
    if (wantFinishFd6) {
        posix_spawn_file_actions_addclose(&fa, fin6Pipe[0]);
        posix_spawn_file_actions_addclose(&fa, fin6Pipe[1]);
    }

    char *envp[10];
    int ei = 0;
    envp[ei++] = (char *)"PATH=/var/jb/usr/bin:/var/jb/bin:/var/jb/usr/sbin:/var/jb/sbin:/usr/bin:/bin:/usr/sbin:/sbin";
    envp[ei++] = (char *)"HOME=/var/root";
    envp[ei++] = (char *)"TMPDIR=/var/jb/tmp";
    envp[ei++] = (char *)"TERM=dumb";
    envp[ei++] = (char *)"DEBIAN_FRONTEND=noninteractive";
    if (wantFinishFd6) {
        envp[ei++] = (char *)"CYDIA=6 1";
        envp[ei++] = (char *)"SILEO=6 1";
    }
    envp[ei] = NULL;

    pid_t child = -1;
    int rc = posix_spawn(&child, binPath, &fa, NULL, argv, envp);
    posix_spawn_file_actions_destroy(&fa);
    close(outPipe[1]);
    close(errPipe[1]);
    if (st5Pipe[1] >= 0) close(st5Pipe[1]);
    if (fin6Pipe[1] >= 0) close(fin6Pipe[1]);
    if (rc != 0) {
        close(outPipe[0]);
        close(errPipe[0]);
        if (st5Pipe[0] >= 0) close(st5Pipe[0]);
        if (fin6Pipe[0] >= 0) close(fin6Pipe[0]);
        char msg[192];
        snprintf(msg, sizeof(msg), "hakios-jb-pkgd: spawn %s failed: %s\n", binPath, strerror(rc));
        pkgd_log("pkgd: spawn failed bin=%s rc=%d (%s)", binPath, rc, strerror(rc));
        pkgSendError(cfd, msg);
        return 1;
    }

    struct pollfd pfds[4] = {
        { outPipe[0], POLLIN, 0 },
        { errPipe[0], POLLIN, 0 },
        { st5Pipe[0], POLLIN, 0 },
        { fin6Pipe[0], POLLIN, 0 },
    };
    static const uint8_t kTags[4] = { 'O', 'E', '5', '6' };
    int openCount = 2 + (st5Pipe[0] >= 0 ? 1 : 0) + (fin6Pipe[0] >= 0 ? 1 : 0);
    uint8_t buf[4096];
    while (openCount > 0) {
        int pr = poll(pfds, 4, -1);
        if (pr < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        for (int i = 0; i < 4; ++i) {
            if (pfds[i].fd < 0 || !pfds[i].revents) {
                continue;
            }
            if (pfds[i].revents & (POLLIN | POLLHUP | POLLERR)) {
                ssize_t n = read(pfds[i].fd, buf, sizeof(buf));
                if (n > 0) {
                    pkgSendFrame(cfd, kTags[i], buf, (uint32_t)n);
                } else if (n == 0 || (n < 0 && errno != EINTR)) {
                    close(pfds[i].fd);
                    pfds[i].fd = -1;
                    --openCount;
                }
            }
        }
    }
    for (int i = 0; i < 4; ++i) {
        if (pfds[i].fd >= 0) {
            close(pfds[i].fd);
        }
    }

    int status = 0;
    while (waitpid(child, &status, 0) < 0 && errno == EINTR) {}
    int32_t code = WIFEXITED(status) ? WEXITSTATUS(status)
                                     : (WIFSIGNALED(status) ? 128 + WTERMSIG(status) : 1);
    pkgSendExit(cfd, code);
    return code;
}

static void
postPackageOpHousekeeping(void)
{
    @autoreleasepool {
        NSString *ver = detectIOSVersion();
        struct JbBootstrapConfig cfg;
        makeBootstrapConfig(&cfg, ver.UTF8String);
        char err[256];
        (void)jb_refresh_managed_runtime(&cfg, err, sizeof(err));
        ensureRootlessPrefsBridgeAndLog();
        signUnsignedTweakTreeNow();
        syncJailbreakLaunchDaemonsNow();
        syncJailbreakAppsNow();
    }
}

static void
handlePkgClient(int cfd)
{
    BOOL rebootOnly = NO;
    char authReason[192] = { 0 };
    if (!authenticatePeer(cfd, &rebootOnly, authReason, sizeof(authReason))) {
        pkgd_log("pkgd: rejected unauthorized peer (reason=%s)", authReason[0] ? authReason : "unknown");
        pkgSendError(cfd, "hakios-jb-pkgd: unauthorized caller\n");
        close(cfd);
        return;
    }

    uint32_t hdr[2] = { 0u, 0u };
    if (!pkgReadAll(cfd, hdr, sizeof(hdr)) || hdr[0] != HAKIOS_PKGD_MAGIC ||
        hdr[1] == 0u || hdr[1] > HAKIOS_PKGD_MAX_ARGS) {
        pkgd_log("pkgd: rejected invalid request magic=0x%x argc=%u", hdr[0], hdr[1]);
        pkgSendError(cfd, "hakios-jb-pkgd: invalid request\n");
        close(cfd);
        return;
    }

    uint32_t argc = hdr[1];
    char **argv = (char **)calloc((size_t)argc + 1u, sizeof(char *));
    if (!argv) {
        pkgd_log("pkgd: rejected oom allocating argv (argc=%u)", argc);
        close(cfd);
        return;
    }

    size_t total = 0u;
    BOOL ok = YES;
    for (uint32_t i = 0; i < argc; ++i) {
        uint32_t len = 0u;
        if (!pkgReadAll(cfd, &len, sizeof(len)) || len > HAKIOS_PKGD_MAX_ARG_LEN ||
            total + len > HAKIOS_PKGD_MAX_TOTAL_BYTES) {
            ok = NO;
            break;
        }
        argv[i] = (char *)malloc((size_t)len + 1u);
        if (!argv[i] || (len > 0u && !pkgReadAll(cfd, argv[i], len))) {
            ok = NO;
            break;
        }
        argv[i][len] = '\0';
        total += len;
    }
    if (!ok) {
        pkgd_log("pkgd: rejected truncated request argc=%u", argc);
        pkgSendError(cfd, "hakios-jb-pkgd: truncated request\n");
        goto done;
    }

    char argvSummary[512];
    pkgdFormatArgv(argvSummary, sizeof(argvSummary), argc, argv);
    pkgd_log("pkgd: request uid=%u rebootOnly=%d argc=%u argv=[%s]",
             (unsigned)getuid(), rebootOnly ? 1 : 0, argc, argvSummary);

    const char *cmd = pkgd_resolve_command_name(argv[0]);
    if (!cmd) {
        pkgd_log("pkgd: rejected command not permitted argv=[%s]", argvSummary);
        pkgSendError(cfd, "hakios-jb-pkgd: command not permitted\n");
        goto done;
    }

    if (strcmp(cmd, "sbreload") == 0) {
        if (argc != 1u) {
            pkgd_log("pkgd: rejected invalid sbreload arguments argc=%u", argc);
            pkgSendError(cfd, "hakios-jb-pkgd: invalid sbreload arguments\n");
        } else {
            pkgd_log("pkgd: exec cmd=sbreload");
            pkgKillUserspace(NO);
            pkgSendExit(cfd, 0);
        }
        goto done;
    }

    if (strcmp(cmd, "ldrestart") == 0 || strcmp(cmd, "reboot") == 0 ||
        strcmp(cmd, "userspace_reboot") == 0) {
        BOOL argsOk = (argc == 1u) || (argc == 2u && strcmp(cmd, "reboot") == 0 && strcmp(argv[1], "-q") == 0);
        if (!argsOk) {
            pkgd_log("pkgd: rejected invalid reboot arguments cmd=%s argc=%u", cmd, argc);
            pkgSendError(cfd, "hakios-jb-pkgd: invalid reboot arguments\n");
        } else {
            pkgd_log("pkgd: exec cmd=%s", cmd);
            pkgKillUserspace(YES);
            pkgSendExit(cfd, 0);
        }
        goto done;
    }

    if (strcmp(cmd, "launchctl") == 0) {
        const char *lctlTarget = NULL;
        enum JbLaunchctlAction act = jb_ld_parse_launchctl_action(argc, argv, &lctlTarget);
        if (act == JB_LCTL_REBOOT_USERSPACE) {
            pkgd_log("pkgd: exec cmd=launchctl reboot argv=[%s]", argvSummary);
            pkgKillUserspace(YES);
            pkgSendExit(cfd, 0);
        } else if (act == JB_LCTL_SBRELOAD) {
            pkgd_log("pkgd: exec cmd=launchctl sbreload argv=[%s]", argvSummary);
            pkgKillUserspace(NO);
            pkgSendExit(cfd, 0);
        } else if (act == JB_LCTL_LOAD_PLIST && !rebootOnly && lctlTarget != NULL) {
            pkgd_log("pkgd: exec cmd=launchctl load plist=%s", lctlTarget);
            NSString *pp = [NSString stringWithUTF8String:lctlTarget];
            (void)loadSingleLaunchDaemonPlist(pp, YES);
            pkgSendExit(cfd, 0);
        } else if (act == JB_LCTL_UNLOAD_PLIST && !rebootOnly && lctlTarget != NULL) {
            pkgd_log("pkgd: exec cmd=launchctl unload plist=%s", lctlTarget);
            NSString *pp = [NSString stringWithUTF8String:lctlTarget];
            (void)unloadSingleLaunchDaemonPlist(pp);
            pkgSendExit(cfd, 0);
        } else {
            pkgd_log("pkgd: rejected launchctl action not permitted argv=[%s]", argvSummary);
            pkgSendError(cfd, "hakios-jb-pkgd: launchctl action not permitted\n");
        }
        goto done;
    }

    if (rebootOnly) {
        pkgd_log("pkgd: rejected command not permitted for reboot helper cmd=%s argv=[%s]", cmd, argvSummary);
        pkgSendError(cfd, "hakios-jb-pkgd: command not permitted for reboot helper\n");
        goto done;
    }

    if (strcmp(cmd, "sync") == 0) {
        if (argc != 1u) {
            pkgd_log("pkgd: rejected invalid sync arguments argc=%u", argc);
            pkgSendError(cfd, "hakios-jb-pkgd: invalid sync arguments\n");
        } else {
            sync();
            pkgSendExit(cfd, 0);
        }
        goto done;
    }

    if (strcmp(cmd, "whoami") == 0) {
        if (argc != 1u) {
            pkgd_log("pkgd: rejected invalid whoami arguments argc=%u", argc);
            pkgSendError(cfd, "hakios-jb-pkgd: invalid whoami arguments\n");
        } else {
            pkgSendFrame(cfd, 'O', "root\n", 5u);
            pkgSendExit(cfd, 0);
        }
        goto done;
    }

    if (strcmp(cmd, "uicache") == 0) {
        pkgd_log("pkgd: exec cmd=uicache");
        syncJailbreakAppsNow();
        pkgSendExit(cfd, 0);
        goto done;
    }

    if (pkgd_is_allowed_pkg_manager(cmd)) {
        char binPath[128];
        snprintf(binPath, sizeof(binPath), "/var/jb/usr/bin/%s", cmd);
        char *orig0 = argv[0];
        argv[0] = binPath;
        pkgd_log("pkgd: exec cmd=%s argc=%u argv=[%s]", cmd, argc, argvSummary);
        int rc = pkgRunAllowedBinary(cfd, binPath, argc, argv);
        pkgd_log("pkgd: exec done cmd=%s rc=%d", cmd, rc);
        argv[0] = orig0;
        postPackageOpHousekeeping();
        goto done;
    }

    if (pkgd_is_scoped_file_op(cmd)) {
        uint32_t posIdx[HAKIOS_PKGD_MAX_ARGS];
        uint32_t nPos = 0u;
        BOOL afterDashDash = NO;
        for (uint32_t i = 1u; i < argc; ++i) {
            if (!afterDashDash && strcmp(argv[i], "--") == 0) {
                afterDashDash = YES;
                continue;
            }
            if (!afterDashDash && argv[i][0] == '-' && argv[i][1] != '\0') {
                if (argv[i][1] == '-') {
                    pkgd_log("pkgd: rejected flag not permitted cmd=%s flag=%s argv=[%s]", cmd, argv[i], argvSummary);
                    pkgSendError(cfd, "hakios-jb-pkgd: flag not permitted\n");
                    goto done;
                }
                for (const char *f = argv[i] + 1; *f != '\0'; ++f) {
                    if (*f != 'f' && *f != 'r' && *f != 'R' && *f != 'p' && *f != 'v' &&
                        *f != 'n' && *f != 's' && *f != 'i' && *f != 'a') {
                        pkgd_log("pkgd: rejected flag not permitted cmd=%s flag=%s argv=[%s]", cmd, argv[i], argvSummary);
                        pkgSendError(cfd, "hakios-jb-pkgd: flag not permitted\n");
                        goto done;
                    }
                }
                continue;
            }
            posIdx[nPos++] = i;
        }

        BOOL allowed = NO;
        if (strcmp(cmd, "mv") == 0 || strcmp(cmd, "cp") == 0) {
            if (nPos >= 2u && pkgd_is_writable_path(argv[posIdx[nPos - 1u]])) {
                allowed = YES;
                for (uint32_t k = 0u; k + 1u < nPos; ++k) {
                    if (!pkgd_is_readable_source_path(argv[posIdx[k]])) {
                        allowed = NO;
                        break;
                    }
                }
            }
        } else if (strcmp(cmd, "ln") == 0) {
            if (nPos == 2u && pkgd_is_writable_path(argv[posIdx[0]]) && pkgd_is_writable_path(argv[posIdx[1]])) {
                allowed = YES;
            }
        } else if (strcmp(cmd, "chmod") == 0) {
            if (nPos >= 2u && pkgd_is_valid_chmod_mode(argv[posIdx[0]])) {
                allowed = YES;
                for (uint32_t k = 1u; k < nPos; ++k) {
                    if (!pkgd_is_writable_path(argv[posIdx[k]])) {
                        allowed = NO;
                        break;
                    }
                }
            }
        } else if (strcmp(cmd, "chown") == 0) {
            if (nPos >= 2u && pkgd_is_valid_chown_spec(argv[posIdx[0]])) {
                allowed = YES;
                for (uint32_t k = 1u; k < nPos; ++k) {
                    if (!pkgd_is_writable_path(argv[posIdx[k]])) {
                        allowed = NO;
                        break;
                    }
                }
            }
        } else {
            if (nPos >= 1u) {
                allowed = YES;
                for (uint32_t k = 0u; k < nPos; ++k) {
                    if (!pkgd_is_writable_path(argv[posIdx[k]])) {
                        allowed = NO;
                        break;
                    }
                }
            }
        }

        if (!allowed) {
            pkgd_log("pkgd: rejected path outside package-manager directories cmd=%s argv=[%s]", cmd, argvSummary);
            pkgSendError(cfd, "hakios-jb-pkgd: path outside package-manager directories\n");
            goto done;
        }

        char binPath[128];
        snprintf(binPath, sizeof(binPath), "/var/jb/usr/bin/%s", cmd);
        if (access(binPath, X_OK) != 0) {
            snprintf(binPath, sizeof(binPath), "/var/jb/bin/%s", cmd);
        }
        char *orig0 = argv[0];
        argv[0] = binPath;
        pkgd_log("pkgd: exec cmd=%s argc=%u argv=[%s]", cmd, argc, argvSummary);
        int rc = pkgRunAllowedBinary(cfd, binPath, argc, argv);
        pkgd_log("pkgd: exec done cmd=%s rc=%d", cmd, rc);
        argv[0] = orig0;
        goto done;
    }

    pkgd_log("pkgd: rejected command not permitted cmd=%s argv=[%s]", cmd, argvSummary);
    pkgSendError(cfd, "hakios-jb-pkgd: command not permitted\n");

done:
    for (uint32_t i = 0; i < argc; ++i) {
        free(argv[i]);
    }
    free(argv);
    close(cfd);
}

static void
startPkgSocketServerOnce(void)
{
    if (__atomic_exchange_n(&g_socket_started, 1, __ATOMIC_ACQ_REL) != 0) {
        return;
    }
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        (void)mkdir(kIdroidStateDir.fileSystemRepresentation, 0755);
        (void)chmod(kIdroidStateDir.fileSystemRepresentation, 0755);
        (void)unlink(HAKIOS_PKGD_SOCK_PATH);
        int sfd = socket(AF_UNIX, SOCK_STREAM, 0);
        if (sfd < 0) {
            pkgd_log("socket failed: %s", strerror(errno));
            return;
        }
        struct sockaddr_un addr;
        memset(&addr, 0, sizeof(addr));
        addr.sun_family = AF_UNIX;
        snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", HAKIOS_PKGD_SOCK_PATH);
        if (bind(sfd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
            pkgd_log("bind %s failed: %s", HAKIOS_PKGD_SOCK_PATH, strerror(errno));
            close(sfd);
            return;
        }
        (void)chmod(HAKIOS_PKGD_SOCK_PATH, 0666);
        if (listen(sfd, 16) != 0) {
            pkgd_log("listen failed: %s", strerror(errno));
            close(sfd);
            return;
        }
        pkgd_log("listening on %s", HAKIOS_PKGD_SOCK_PATH);
        for (;;) {
            int cfd = accept(sfd, NULL, NULL);
            if (cfd < 0) {
                if (errno == EINTR) {
                    continue;
                }
                break;
            }
            dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
                @autoreleasepool {
                    handlePkgClient(cfd);
                }
            });
        }
        close(sfd);
    });
}

/* ---- 后台非阻塞初始化与自恢复 ---- */

static void
bootstrapBackgroundWorker(void)
{
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        pthread_mutex_lock(&g_boot_lock);
        @autoreleasepool {
            NSString *iosVer = detectIOSVersion();
            struct JbBootstrapConfig cfg;
            makeBootstrapConfig(&cfg, iosVer.UTF8String);
            static const char *const kEllekitUrls[] = { JB_ELLEKIT_URL_1 };

            char err[512];
            struct JbBootstrapStats stats;
            if (jb_is_initialized(cfg.jb_root)) {
                pkgd_log("rootless /private/var/jb already ready; running lightweight runtime refresh");
                struct JbAptSourcesRepairStats aptStats;
                memset(&aptStats, 0, sizeof(aptStats));
                char aptErr[256] = { 0 };
                if (jb_repair_apt_sources_and_caches(cfg.jb_root, &aptStats, aptErr, sizeof(aptErr))) {
                    pkgd_log("APT_SOURCES_AUDIT: ellekit_valid=%d scanned=%u repaired=%u ellekit_repaired=%u cache_cleaned=%u",
                             aptStats.ellekit_valid ? 1 : 0, aptStats.scanned_files,
                             aptStats.repaired_files, aptStats.ellekit_repaired,
                             aptStats.stale_cache_removed);
                } else {
                    pkgd_log("APT_SOURCES_AUDIT: repair warn: %s", aptErr);
                }
                if (!jb_bootstrap_install_or_refresh(&cfg, &stats, err, sizeof(err))) {
                    pkgd_log("lightweight refresh warn: %s", err);
                }
                ensureRootlessPrefsBridgeAndLog();
                signUnsignedTweakTreeNow();
                startPkgSocketServerOnce();
                syncJailbreakLaunchDaemonsNow();
                syncJailbreakAppsNow();
                if (!jb_is_package_installed(cfg.jb_root, "ellekit")) {
                    pkgd_log("ellekit 1.2 missing; downloading official ElleKit for mobilesubstrate");
                    if (downloadSingleFileVerified(
                            JB_ELLEKIT_FILENAME, JB_ELLEKIT_SIZE, JB_ELLEKIT_SHA256,
                            kEllekitUrls, sizeof(kEllekitUrls) / sizeof(kEllekitUrls[0]))) {
                        char ekDeb[PATH_MAX];
                        char ekErr[256] = { 0 };
                        snprintf(ekDeb, sizeof(ekDeb), "%s/%s", kDlCacheDir.UTF8String, JB_ELLEKIT_FILENAME);
                        if (jb_install_ellekit_from_deb(ekDeb, cfg.jb_root, ekErr, sizeof(ekErr))) {
                            char refErr[256] = { 0 };
                            (void)jb_refresh_managed_runtime(&cfg, refErr, sizeof(refErr));
                            pkgd_log("ellekit 1.2 installed & repo configured (mobilesubstrate provided)");
                        } else {
                            pkgd_log("ellekit 1.2 install warn: %s", ekErr);
                        }
                    } else {
                        pkgd_log("ellekit 1.2 download warn: unavailable (will retry next boot)");
                    }
                }
                pthread_mutex_unlock(&g_boot_lock);
                return;
            }

            /* 首次初始化：优先本地缓存 /private/var/hakios_jb_dl/，缺失则按国内高速可达序拉取 */
            static const char *const kBootUrls[] = { JB_BOOTSTRAP_URL_1 };
            static const char *const kSileoUrls[] = { JB_SILEO_URL_1, JB_SILEO_URL_3, JB_SILEO_URL_2 };

            unsigned attempt = 0u;
            for (;;) {
                @autoreleasepool {
                    ++attempt;
                    BOOL bOk = downloadSingleFileVerified(
                        JB_BOOTSTRAP_FILENAME, JB_BOOTSTRAP_SIZE, JB_BOOTSTRAP_SHA256,
                        kBootUrls, sizeof(kBootUrls) / sizeof(kBootUrls[0]));
                    BOOL sOk = bOk && downloadSingleFileVerified(
                        JB_SILEO_FILENAME, JB_SILEO_SIZE, JB_SILEO_SHA256,
                        kSileoUrls, sizeof(kSileoUrls) / sizeof(kSileoUrls[0]));
                    if (bOk && sOk) {
                        double t0 = nowMonotonicSec();
                        pkgd_log("both official packages verified; extracting to %s", cfg.jb_root);
                        if (jb_bootstrap_install_or_refresh(&cfg, &stats, err, sizeof(err))) {
                            pkgd_log("bootstrap installed in %.1fs (boot=%zu entries, sileo=%zu entries)",
                                     nowMonotonicSec() - t0, stats.bootstrap_entries, stats.sileo_entries);
                            runPrepBootstrapOnceIfPresent();
                            if (downloadSingleFileVerified(
                                    JB_ELLEKIT_FILENAME, JB_ELLEKIT_SIZE, JB_ELLEKIT_SHA256,
                                    kEllekitUrls, sizeof(kEllekitUrls) / sizeof(kEllekitUrls[0]))) {
                                char ekDeb[PATH_MAX];
                                char ekErr[256] = { 0 };
                                snprintf(ekDeb, sizeof(ekDeb), "%s/%s", kDlCacheDir.UTF8String, JB_ELLEKIT_FILENAME);
                                if (jb_install_ellekit_from_deb(ekDeb, cfg.jb_root, ekErr, sizeof(ekErr))) {
                                    pkgd_log("ellekit 1.2 installed & repo configured (mobilesubstrate provided)");
                                } else {
                                    pkgd_log("ellekit 1.2 install warn: %s", ekErr);
                                }
                            } else {
                                pkgd_log("ellekit 1.2 download warn: unavailable (will retry next boot)");
                            }
                            (void)jb_refresh_managed_runtime(&cfg, err, sizeof(err));
                            {
                                struct JbAptSourcesRepairStats aptStats;
                                memset(&aptStats, 0, sizeof(aptStats));
                                char aptErr[256] = { 0 };
                                (void)jb_repair_apt_sources_and_caches(cfg.jb_root, &aptStats, aptErr, sizeof(aptErr));
                                pkgd_log("APT_SOURCES_AUDIT: ellekit_valid=%d scanned=%u repaired=%u ellekit_repaired=%u cache_cleaned=%u",
                                         aptStats.ellekit_valid ? 1 : 0, aptStats.scanned_files,
                                         aptStats.repaired_files, aptStats.ellekit_repaired,
                                         aptStats.stale_cache_removed);
                            }
                            ensureRootlessPrefsBridgeAndLog();
                            signUnsignedTweakTreeNow();
                            startPkgSocketServerOnce();
                            syncJailbreakLaunchDaemonsNow();
                            syncJailbreakAppsNow();
                            break;
                        }
                        pkgd_log("bootstrap extract failed: %s", err);
                    }
                    unsigned backoffSec = (attempt <= 15u) ? 3u : ((attempt <= 25u) ? 10u : 30u);
                    pkgd_log("attempt #%u incomplete; waiting %us before retry (Wi-Fi/cache)", attempt, backoffSec);
                    sleep(backoffSec);
                }
            }
        }
        pthread_mutex_unlock(&g_boot_lock);
    });
}

static void
watchSpringBoardFinishedStartup(void)
{
    static int token = 0;
    notify_register_dispatch(
        "com.apple.springboard.finishedstartup",
        &token,
        dispatch_get_global_queue(QOS_CLASS_UTILITY, 0),
        ^(int t) {
            (void)t;
            if (jb_is_initialized(kJbRoot.UTF8String)) {
                pkgd_log("SpringBoard finished startup; verifying JB app registrations");
                syncJailbreakAppsNow();
            }
        });
}

/* ============================================================================
 * R957: Zero-Dark-Wakeup CTHermes Status Bridge
 *
 * HakiOS does not run Apple's `thermalmonitord`, so CTHermes's top HUD (`● —M · 0mA`)
 * sees ENOENT on `/tmp/CTHermes/run/CTHermesStatus.txt`.
 * This lightweight daemon thread activates ONLY when `/tmp/CTHermes` or `/var/tmp/CTHermes`
 * exists, reads live 64-bit signed `AppleSmartBattery` `InstantAmperage` via dynamic
 * `dlopen(IOKit)` (0 PrivateFrameworks, 0 extra LC_LOAD_DYLIB; fallback `kern.hakios.*`)
 * plus big-core MHz and Mach CPU usage every 2s while LIT, and blocks with 0 wakeups on a
 * condvar during confirmed dark standby (`com.apple.springboard.hasBlankedScreen` +
 * `kern.hakios.fb_dark`). Escape hatch: `HAKIOS_R957_NO_CTHERMES_BRIDGE=1`.
 * ============================================================================ */

typedef uint32_t cth_io_object_t;
typedef cth_io_object_t cth_io_service_t;
typedef cth_io_object_t cth_io_registry_entry_t;
typedef CFMutableDictionaryRef (*cth_io_matching_fn)(const char *);
typedef cth_io_service_t (*cth_io_get_service_fn)(mach_port_t, CFDictionaryRef);
typedef CFTypeRef (*cth_io_create_prop_fn)(cth_io_registry_entry_t, CFStringRef, CFAllocatorRef, uint32_t);
typedef int (*cth_io_release_fn)(cth_io_object_t);

typedef struct {
    bool                    inited;
    bool                    ok;
    cth_io_matching_fn      matching;
    cth_io_get_service_fn   get_service;
    cth_io_create_prop_fn   create_prop;
    cth_io_release_fn       release_obj;
} cth_iokit_api_t;

static cth_iokit_api_t  g_cth_iokit;
static pthread_mutex_t  g_cth_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t   g_cth_cond = PTHREAD_COND_INITIALIZER;
static volatile int     g_cth_started = 0;
static int              g_cth_sb_blanked = 0;
static bool             g_cth_notify_ok = false;

static int
cthReadSysctlInt(const char *name, int fallback)
{
    int val = 0;
    size_t sz = sizeof(val);
    if (sysctlbyname(name, &val, &sz, NULL, 0) == 0 && sz == sizeof(val)) {
        return val;
    }
    return fallback;
}

static bool
cthInitIOKitOnce(void)
{
    if (g_cth_iokit.inited) {
        return g_cth_iokit.ok;
    }
    g_cth_iokit.inited = true;
    void *h = dlopen("/System/Library/Frameworks/IOKit.framework/IOKit", RTLD_LAZY | RTLD_LOCAL);
    if (h == NULL) {
        return false;
    }
    g_cth_iokit.matching = (cth_io_matching_fn)dlsym(h, "IOServiceMatching");
    g_cth_iokit.get_service = (cth_io_get_service_fn)dlsym(h, "IOServiceGetMatchingService");
    g_cth_iokit.create_prop = (cth_io_create_prop_fn)dlsym(h, "IORegistryEntryCreateCFProperty");
    g_cth_iokit.release_obj = (cth_io_release_fn)dlsym(h, "IOObjectRelease");
    g_cth_iokit.ok = (g_cth_iokit.matching != NULL && g_cth_iokit.get_service != NULL &&
                      g_cth_iokit.create_prop != NULL && g_cth_iokit.release_obj != NULL);
    return g_cth_iokit.ok;
}

static bool
cthReadCFInt64Prop(cth_io_service_t svc, CFStringRef key, int64_t *out)
{
    CFTypeRef ref = g_cth_iokit.create_prop(svc, key, kCFAllocatorDefault, 0u);
    if (ref == NULL) {
        return false;
    }
    bool ok = false;
    if (CFGetTypeID(ref) == CFNumberGetTypeID()) {
        int64_t v = 0;
        if (CFNumberGetValue((CFNumberRef)ref, kCFNumberSInt64Type, &v)) {
            *out = v;
            ok = true;
        }
    } else if (CFGetTypeID(ref) == CFBooleanGetTypeID()) {
        *out = CFBooleanGetValue((CFBooleanRef)ref) ? 1 : 0;
        ok = true;
    }
    CFRelease(ref);
    return ok;
}

static bool
cthReadAppleSmartBattery(cth_sample_t *s)
{
    if (!cthInitIOKitOnce()) {
        return false;
    }
    CFMutableDictionaryRef match = g_cth_iokit.matching("AppleSmartBattery");
    if (match == NULL) {
        return false;
    }
    cth_io_service_t svc = g_cth_iokit.get_service(MACH_PORT_NULL, match);
    if (svc == 0u) {
        return false;
    }
    int64_t v = 0;
    bool got_amp = false;
    if (cthReadCFInt64Prop(svc, CFSTR("InstantAmperage"), &v) ||
        cthReadCFInt64Prop(svc, CFSTR("Amperage"), &v)) {
        s->cur_ma = cth_clamp_int((int)v, -20000, 20000);
        got_amp = true;
    }
    if (cthReadCFInt64Prop(svc, CFSTR("Voltage"), &v)) {
        s->volt_mv = cth_clamp_int((int)v, 0, 10000);
    }
    if (cthReadCFInt64Prop(svc, CFSTR("CurrentCapacity"), &v)) {
        s->soc_pct = cth_clamp_int((int)v, 0, 100);
    }
    if (cthReadCFInt64Prop(svc, CFSTR("Temperature"), &v)) {
        /* AppleSmartBattery Temperature is in centi-degrees C (e.g. 3350 -> 33.5C -> 335 deci-C) */
        s->temp_deci_c = cth_clamp_int((int)((v >= 0 ? (v + 5) : (v - 5)) / 10), -400, 1200);
    }
    if (cthReadCFInt64Prop(svc, CFSTR("IsCharging"), &v)) {
        s->charging = (v != 0) ? 1 : 0;
    }
    g_cth_iokit.release_obj(svc);
    return got_amp;
}

static int
cthSampleCpuUsagePct(uint64_t *prev_active, uint64_t *prev_total)
{
    mach_port_t host = mach_host_self();
    if (host == MACH_PORT_NULL) {
        return 0;
    }
    natural_t ncpus = 0u;
    processor_info_array_t info = NULL;
    mach_msg_type_number_t info_cnt = 0u;
    kern_return_t kr = host_processor_info(host, PROCESSOR_CPU_LOAD_INFO, &ncpus, &info, &info_cnt);
    (void)mach_port_deallocate(mach_task_self(), host);
    if (kr != KERN_SUCCESS || info == NULL || ncpus == 0u) {
        return 0;
    }
    uint64_t active = 0ULL;
    uint64_t total = 0ULL;
    for (natural_t i = 0u; i < ncpus; ++i) {
        uint64_t u = (uint64_t)(uint32_t)info[i * CPU_STATE_MAX + CPU_STATE_USER];
        uint64_t sy = (uint64_t)(uint32_t)info[i * CPU_STATE_MAX + CPU_STATE_SYSTEM];
        uint64_t ni = (uint64_t)(uint32_t)info[i * CPU_STATE_MAX + CPU_STATE_NICE];
        uint64_t idl = (uint64_t)(uint32_t)info[i * CPU_STATE_MAX + CPU_STATE_IDLE];
        active += u + sy + ni;
        total += u + sy + ni + idl;
    }
    (void)vm_deallocate(mach_task_self(), (vm_address_t)info, (vm_size_t)info_cnt * sizeof(integer_t));
    int pct = cth_calc_cpu_pct(*prev_active, *prev_total, active, total);
    *prev_active = active;
    *prev_total = total;
    return pct;
}

static bool
cthDirExists(const char *path, struct stat *out_st)
{
    struct stat st;
    if (stat(path, &st) == 0 && S_ISDIR(st.st_mode)) {
        if (out_st != NULL) {
            *out_st = st;
        }
        return true;
    }
    return false;
}

static bool
cthAtomicWriteStatus(const char *dir, const char *payload, size_t len)
{
    char tmpPath[256];
    char dstPath[256];
    int nt = snprintf(tmpPath, sizeof(tmpPath), "%s/.CTHermesStatus.r957.%d.tmp", dir, (int)getpid());
    int nd = snprintf(dstPath, sizeof(dstPath), "%s/CTHermesStatus.txt", dir);
    if (nt <= 0 || (size_t)nt >= sizeof(tmpPath) || nd <= 0 || (size_t)nd >= sizeof(dstPath)) {
        return false;
    }
    int fd = open(tmpPath, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) {
        return false;
    }
    ssize_t wr = write(fd, payload, len);
    int cr = close(fd);
    if (wr != (ssize_t)len || cr != 0) {
        (void)unlink(tmpPath);
        return false;
    }
    (void)chmod(tmpPath, 0644);
    if (rename(tmpPath, dstPath) != 0) {
        (void)unlink(tmpPath);
        return false;
    }
    return true;
}

static bool
cthAnyTargetDirPresent(void)
{
    return cthDirExists("/tmp/CTHermes", NULL) || cthDirExists("/var/tmp/CTHermes", NULL);
}

static unsigned
cthWriteStatusToActiveDirs(const char *payload, size_t len)
{
    static const char *const kDirs[] = {
        "/tmp/CTHermes/run",
        "/tmp/CTHermes",
        "/var/tmp/CTHermes/run",
        "/var/tmp/CTHermes",
    };
    struct stat seen[4];
    unsigned seenCnt = 0u;
    unsigned written = 0u;

    for (unsigned i = 0u; i < 4u; ++i) {
        struct stat st;
        if (!cthDirExists(kDirs[i], &st)) {
            continue;
        }
        bool dup = false;
        for (unsigned j = 0u; j < seenCnt; ++j) {
            if (seen[j].st_dev == st.st_dev && seen[j].st_ino == st.st_ino) {
                dup = true;
                break;
            }
        }
        if (dup) {
            continue;
        }
        seen[seenCnt++] = st;
        if (cthAtomicWriteStatus(kDirs[i], payload, len)) {
            ++written;
        }
    }
    return written;
}

static void *
cthermesBridgeThreadMain(void *arg)
{
    (void)arg;
    uint64_t prevActive = 0ULL;
    uint64_t prevTotal = 0ULL;
    bool loggedFirst = false;

    for (;;) {
        int fbDark = cthReadSysctlInt("kern.hakios.fb_dark", -1);
        bool dirPresent = cthAnyTargetDirPresent();

        pthread_mutex_lock(&g_cth_lock);
        int sbBlanked = g_cth_sb_blanked;
        bool notifyOk = g_cth_notify_ok;
        pthread_mutex_unlock(&g_cth_lock);

        cth_wait_mode_t mode = cth_eval_wait_mode(dirPresent, fbDark, sbBlanked, notifyOk);
        if (mode == CTH_WAIT_LIT_2S) {
            cth_sample_t s;
            memset(&s, 0, sizeof(s));
            bool gotIOKit = cthReadAppleSmartBattery(&s);
            if (!gotIOKit) {
                int rawMa = cthReadSysctlInt("kern.hakios.battery_current_ma", 0);
                s.cur_ma = cth_normalize_qcom_ma_to_apple(rawMa);
                s.volt_mv = cthReadSysctlInt("kern.hakios.battery_voltage_mv", 0);
                s.soc_pct = cthReadSysctlInt("kern.hakios.battery_soc", 0);
                s.temp_deci_c = cthReadSysctlInt("kern.hakios.battery_temperature_c", 0) * 10;
                s.charging = (cthReadSysctlInt("kern.hakios.battery_charging", 0) != 0) ? 1 : 0;
            }
            int c0 = cthReadSysctlInt("kern.hakios.cpu_c0_mhz", 0);
            int c1 = cthReadSysctlInt("kern.hakios.cpu_c1_mhz", 0);
            int c2 = cthReadSysctlInt("kern.hakios.cpu_c2_mhz", 0);
            int big = cthReadSysctlInt("kern.hakios.cpu_freq_mhz", 0);
            s.freq_mhz = cth_pick_display_freq_mhz(c0, c1, c2, big);
            s.cpu_pct = cthSampleCpuUsagePct(&prevActive, &prevTotal);

            char line[256];
            size_t len = cth_format_status_line(&s, line, sizeof(line));
            if (len > 0u) {
                unsigned nw = cthWriteStatusToActiveDirs(line, len);
                if (!loggedFirst && nw > 0u) {
                    loggedFirst = true;
                    pkgd_log("CTHERMES_BRIDGE: active dirs=%u src=%s freq=%dMHz cur=%dmA volt=%dmV soc=%d%% temp=%d.%dC cpu=%d%%",
                             nw, gotIOKit ? "AppleSmartBattery" : "sysctl",
                             s.freq_mhz, s.cur_ma, s.volt_mv, s.soc_pct,
                             s.temp_deci_c / 10, (s.temp_deci_c < 0 ? -s.temp_deci_c : s.temp_deci_c) % 10,
                             s.cpu_pct);
                }
            }
        }

        pthread_mutex_lock(&g_cth_lock);
        /* If SpringBoard blanked state transitioned while we sampled, re-poll fresh fb_dark immediately */
        if (g_cth_sb_blanked != sbBlanked) {
            pthread_mutex_unlock(&g_cth_lock);
            continue;
        }
        /* Re-check blanked state under lock before sleeping so we never miss a wake signal */
        cth_wait_mode_t waitMode = cth_eval_wait_mode(dirPresent, fbDark, g_cth_sb_blanked, g_cth_notify_ok);
        if (waitMode == CTH_WAIT_DARK_INDEFINITE) {
            pthread_cond_wait(&g_cth_cond, &g_cth_lock);
        } else {
            uint32_t waitMs = (waitMode == CTH_WAIT_LIT_2S) ? CTH_LIT_POLL_MS :
                              (waitMode == CTH_WAIT_DARK_FALLBACK_15S ? CTH_DARK_FALLBACK_MS : CTH_NO_DIR_POLL_MS);
            struct timeval tv;
            gettimeofday(&tv, NULL);
            struct timespec ts;
            uint64_t nsec = (uint64_t)tv.tv_usec * 1000ULL + (uint64_t)(waitMs % 1000u) * 1000000ULL;
            ts.tv_sec = tv.tv_sec + (time_t)(waitMs / 1000u) + (time_t)(nsec / 1000000000ULL);
            ts.tv_nsec = (long)(nsec % 1000000000ULL);
            (void)pthread_cond_timedwait(&g_cth_cond, &g_cth_lock, &ts);
        }
        pthread_mutex_unlock(&g_cth_lock);
    }
    return NULL;
}

static void
startCTHermesBridgeWorkerOnce(void)
{
    if (__sync_lock_test_and_set(&g_cth_started, 1) != 0) {
        return;
    }
    if (!cth_bridge_should_enable(getenv(HAKIOS_R957_NO_CTHERMES_BRIDGE_ENV))) {
        pkgd_log("CTHERMES_BRIDGE: disabled by %s", HAKIOS_R957_NO_CTHERMES_BRIDGE_ENV);
        return;
    }

    static int blankTok = 0;
    static int dispTok = 0;
    dispatch_queue_t q = dispatch_get_global_queue(QOS_CLASS_UTILITY, 0);
    uint32_t stBlank = notify_register_dispatch(
        "com.apple.springboard.hasBlankedScreen",
        &blankTok,
        q,
        ^(int t) {
            uint64_t state = 0ULL;
            (void)notify_get_state(t, &state);
            pthread_mutex_lock(&g_cth_lock);
            g_cth_sb_blanked = (state != 0ULL) ? 1 : 0;
            pthread_cond_signal(&g_cth_cond);
            pthread_mutex_unlock(&g_cth_lock);
        });
    uint32_t stDisp = notify_register_dispatch(
        "com.apple.iokit.hid.displayStatus",
        &dispTok,
        q,
        ^(int t) {
            uint64_t state = 1ULL;
            (void)notify_get_state(t, &state);
            pthread_mutex_lock(&g_cth_lock);
            if (state != 0ULL) {
                g_cth_sb_blanked = 0;
            }
            pthread_cond_signal(&g_cth_cond);
            pthread_mutex_unlock(&g_cth_lock);
        });

    pthread_mutex_lock(&g_cth_lock);
    g_cth_notify_ok = (stBlank == NOTIFY_STATUS_OK);
    if (stBlank == NOTIFY_STATUS_OK) {
        uint64_t curState = 0ULL;
        if (notify_get_state(blankTok, &curState) == NOTIFY_STATUS_OK) {
            g_cth_sb_blanked = (curState != 0ULL) ? 1 : 0;
        }
    }
    pthread_mutex_unlock(&g_cth_lock);

    pthread_t th;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    int rc = pthread_create(&th, &attr, cthermesBridgeThreadMain, NULL);
    pthread_attr_destroy(&attr);
    pkgd_log("CTHERMES_BRIDGE: armed rc=%d notify_blank=%u notify_disp=%u (lit=%ums dark=0-wakeup)",
             rc, (unsigned)stBlank, (unsigned)stDisp, (unsigned)CTH_LIT_POLL_MS);
}

int
main(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    signal(SIGPIPE, SIG_IGN);

    @autoreleasepool {
        (void)mkdir(kIdroidStateDir.fileSystemRepresentation, 0755);
        int logFd = open("/private/var/jb_pkgd.log", O_CREAT | O_WRONLY | O_APPEND | O_CLOEXEC, 0644);
        if (logFd >= 0) {
            (void)chmod("/private/var/jb_pkgd.log", 0644);
            close(logFd);
        }
        int lockFd = open(kLockPath, O_CREAT | O_RDWR | O_CLOEXEC, 0600);
        if (lockFd >= 0 && flock(lockFd, LOCK_EX | LOCK_NB) != 0) {
            pkgd_log("another hakios-jb-pkgd instance holds %s, exiting", kLockPath);
            close(lockFd);
            return 0;
        }

        pkgd_log("starting r958 (r957-cthermes-bridge+r958-respring-auth, pid=%d, uid=%u, iOS=%s)", (int)getpid(), (unsigned)getuid(),
                 detectIOSVersion().UTF8String);

        /* 启动 SpringBoard 完成通知监听 + 后台非阻塞初始化/刷新线程 + R957 CTHermes 状态桥接线程 */
        watchSpringBoardFinishedStartup();
        bootstrapBackgroundWorker();
        startCTHermesBridgeWorkerOnce();

        /* 监听 /private/var/idroid/jb-sync.wake FIFO（由 /var/jb/usr/bin/uicache 触发） */
        struct stat st;
        if (lstat(JB_WAKE_FIFO_PATH, &st) != 0 || !S_ISFIFO(st.st_mode)) {
            (void)unlink(JB_WAKE_FIFO_PATH);
            (void)mkfifo(JB_WAKE_FIFO_PATH, 0666);
        }
        (void)chmod(JB_WAKE_FIFO_PATH, 0666);
        int wakeFd = open(JB_WAKE_FIFO_PATH, O_RDWR | O_CLOEXEC);
        for (;;) {
            if (wakeFd < 0) {
                sleep(30);
                continue;
            }
            char buf[64];
            ssize_t n = read(wakeFd, buf, sizeof(buf));
            if (n < 0) {
                if (errno == EINTR) {
                    continue;
                }
                sleep(5);
                continue;
            }
            if (n > 0 && jb_is_initialized(kJbRoot.UTF8String)) {
                syncJailbreakAppsNow();
            }
        }
    }
    return 0;
}
