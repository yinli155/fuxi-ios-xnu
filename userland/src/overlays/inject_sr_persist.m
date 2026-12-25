// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * inject_sr_persist_r956.m — r956 Shadowrocket / PacketTunnel 订阅与节点配置跨重启持久化根治 (v2)
 *
 * 仅注入 Shadowrocket 与 PacketTunnel 两进程（HAKIOS_R956_NO_SR_PERSIST=1 或
 * HAKIOS_R953_NO_SR_PERSIST=1 一键回滚）：
 *   层 1：NSFileManager -containerURLForSecurityApplicationGroupIdentifier:
 *         对 group.com.liguangming.* 始终确定性重定向至 containermanagerd 免疫目录
 *         /private/var/mobile/Library/HakiosPersist/Shadowrocket，彻底避开
 *         rebootContainerManagerCleanupWithCompletion: 重启孤儿目录递归删除；
 *         首次启动自动从旧 TrollStore UUID / 旧 AppGroup 路径执行一次性无损不覆盖迁移。
 *   层 2：NSUserDefaults -initWithSuiteName:（group.com.liguangming.*）影子 plist：
 *         主盘（HakiosPersist）+ 备盘（<Home>/Library）真双写 + F_FULLFSYNC + 父目录 fsync，
 *         读取缺失主盘时从备盘/旧路径自动自愈。
 *   层 3：SecItemAdd/Update/Delete/CopyMatching GOT/lazy 重绑定 + 属性归一化 + 影子 Keychain：
 *         主备真双写 + 修复 kSecAttrSynchronizableAny ("syna") 通配符匹配 +
 *         完整实现 kSecReturnPersistentRef ("r_Persistent") 与 kSecValuePersistentRef 反查。
 */
#import <Foundation/Foundation.h>
#import <CoreFoundation/CoreFoundation.h>
#import <objc/runtime.h>
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <mach-o/nlist.h>
#include <mach/mach.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include "hakios_app_r956_sr_persist.h"

static const char *const kSrSecurityPath = "/System/Library/Frameworks/Security.framework/Security";

static int g_sr_console_fd = -1;
static unsigned g_sr_log_used = 0u;
static int g_sr_fm_logged = 0;
static int g_sr_kc_shadow_logged = 0;
static int g_sr_migrated_once = 0;
static _Thread_local int t_sr_busy = 0;

static pthread_mutex_t g_sr_ud_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_sr_kc_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_sr_mig_lock = PTHREAD_MUTEX_INITIALIZER;

static NSURL *(*g_orig_fm_container)(id, SEL, NSString *) = NULL;

static char kSrSuiteAssocKey;
static id (*g_orig_ud_init_suite)(id, SEL, NSString *) = NULL;
static void (*g_orig_ud_set_obj)(id, SEL, id, NSString *) = NULL;
static id (*g_orig_ud_object)(id, SEL, NSString *) = NULL;
static void (*g_orig_ud_remove)(id, SEL, NSString *) = NULL;
static id (*g_orig_ud_string)(id, SEL, NSString *) = NULL;
static id (*g_orig_ud_array)(id, SEL, NSString *) = NULL;
static id (*g_orig_ud_dict)(id, SEL, NSString *) = NULL;
static id (*g_orig_ud_data)(id, SEL, NSString *) = NULL;
static BOOL (*g_orig_ud_bool)(id, SEL, NSString *) = NULL;
static NSInteger (*g_orig_ud_integer)(id, SEL, NSString *) = NULL;
static NSDictionary *(*g_orig_ud_dictrep)(id, SEL) = NULL;
static BOOL (*g_orig_ud_sync)(id, SEL) = NULL;

typedef int32_t (*sr_secitem_add_fn)(CFDictionaryRef, CFTypeRef *);
typedef int32_t (*sr_secitem_update_fn)(CFDictionaryRef, CFDictionaryRef);
typedef int32_t (*sr_secitem_delete_fn)(CFDictionaryRef);
typedef int32_t (*sr_secitem_copy_fn)(CFDictionaryRef, CFTypeRef *);

static sr_secitem_add_fn g_orig_secitem_add = NULL;
static sr_secitem_update_fn g_orig_secitem_update = NULL;
static sr_secitem_delete_fn g_orig_secitem_delete = NULL;
static sr_secitem_copy_fn g_orig_secitem_copy = NULL;

static void
sr_log_line(const char *fmt, ...)
{
    char line[512];
    va_list ap;
    int n;

    va_start(ap, fmt);
    n = vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    if (n <= 0) {
        return;
    }
    if (n >= (int)sizeof(line)) {
        n = (int)sizeof(line) - 1;
    }
    int fd = __atomic_load_n(&g_sr_console_fd, __ATOMIC_ACQUIRE);
    if (fd < 0) {
        fd = open("/dev/console", O_WRONLY | O_NOCTTY | O_CLOEXEC);
        if (fd >= 0) {
            int expected = -1;
            if (!__atomic_compare_exchange_n(&g_sr_console_fd, &expected, fd, false,
                __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                (void)close(fd);
                fd = expected;
            }
        }
    }
    if (fd >= 0) {
        ssize_t wr = write(fd, line, (size_t)n);
        (void)wr;
    }
}

static NSString *
sr_ns_str(const char *s)
{
    if (s == NULL) {
        return nil;
    }
    return [NSString stringWithUTF8String:s];
}

static void
sr_mkdir_p(const char *path)
{
    if (path == NULL || path[0] == '\0') {
        return;
    }
    char buf[HAKIOS_R956_SR_MAX_PATH];
    size_t len = strlen(path);
    if (len >= sizeof(buf)) {
        return;
    }
    memcpy(buf, path, len + 1);
    for (size_t i = 1; i < len; ++i) {
        if (buf[i] == '/') {
            buf[i] = '\0';
            (void)mkdir(buf, 0755);
            buf[i] = '/';
        }
    }
    (void)mkdir(buf, 0755);
}

static void
sr_ensure_tree_at(const char *root)
{
    if (root == NULL || root[0] == '\0') {
        return;
    }
    sr_mkdir_p(root);
    for (size_t i = 0; i < hakios_r956_sr_subdir_count(); ++i) {
        char full[HAKIOS_R956_SR_MAX_PATH];
        int n = snprintf(full, sizeof(full), "%s%s", root, kHakiosR956SrSubdirs[i]);
        if (n > 0 && (size_t)n < sizeof(full)) {
            sr_mkdir_p(full);
        }
    }
}

static void
sr_ensure_dirs(void)
{
    sr_mkdir_p(HAKIOS_R956_SR_PERSIST_PARENT);
    sr_ensure_tree_at(HAKIOS_R956_SR_PERSIST_ROOT);
}

static NSString *
sr_persist_root_ns(void)
{
    return sr_ns_str(HAKIOS_R956_SR_PERSIST_ROOT);
}

static NSString *
sr_legacy_root_ns(void)
{
    return sr_ns_str(HAKIOS_R956_SR_LEGACY_APPGROUP_PATH);
}

static NSString *
sr_home_lib_path_ns(void)
{
    NSArray<NSString *> *arr = NSSearchPathForDirectoriesInDomains(NSLibraryDirectory, NSUserDomainMask, YES);
    if (arr.count > 0 && [arr[0] isKindOfClass:[NSString class]]) {
        return arr[0];
    }
    return [NSHomeDirectory() stringByAppendingPathComponent:@"Library"];
}

static void
sr_fsync_parent_dir(const char *dst_path)
{
    if (dst_path == NULL || dst_path[0] == '\0') {
        return;
    }
    const char *sl = strrchr(dst_path, '/');
    if (sl == NULL || sl == dst_path) {
        return;
    }
    char dir_buf[HAKIOS_R956_SR_MAX_PATH];
    size_t dlen = (size_t)(sl - dst_path);
    if (dlen == 0u || dlen >= sizeof(dir_buf)) {
        return;
    }
    memcpy(dir_buf, dst_path, dlen);
    dir_buf[dlen] = '\0';
    int dfd = open(dir_buf, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dfd >= 0) {
        (void)fsync(dfd);
        (void)close(dfd);
    }
}

static BOOL
sr_write_data_atomic(NSData *data, NSString *path)
{
    if (data == nil || path == nil || path.length == 0) {
        return NO;
    }
    NSString *dir = [path stringByDeletingLastPathComponent];
    if (dir.length > 0 && dir.UTF8String != NULL) {
        sr_mkdir_p(dir.UTF8String);
    }
    NSString *tmp = [NSString stringWithFormat:@"%@.tmp.%d.%u", path, (int)getpid(), (unsigned int)arc4random()];
    const char *tmp_c = tmp.UTF8String;
    const char *dst_c = path.UTF8String;
    if (tmp_c == NULL || dst_c == NULL) {
        return NO;
    }
    int fd = open(tmp_c, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) {
        return NO;
    }
    const uint8_t *bytes = (const uint8_t *)data.bytes;
    size_t total = (size_t)data.length;
    size_t off = 0;
    while (off < total) {
        ssize_t w = write(fd, bytes + off, total - off);
        if (w < 0) {
            if (errno == EINTR) {
                continue;
            }
            (void)close(fd);
            (void)unlink(tmp_c);
            return NO;
        }
        if (w == 0) {
            (void)close(fd);
            (void)unlink(tmp_c);
            return NO;
        }
        off += (size_t)w;
    }
#ifdef F_FULLFSYNC
    if (fcntl(fd, F_FULLFSYNC) != 0) {
        (void)fsync(fd);
    }
#else
    (void)fsync(fd);
#endif
    (void)close(fd);
    if (rename(tmp_c, dst_c) != 0) {
        (void)unlink(tmp_c);
        return NO;
    }
    sr_fsync_parent_dir(dst_c);
    return YES;
}

/* 一次性无损不覆盖迁移：仅把旧目录中目标缺失的普通文件安全落盘至新权威目录 */
static unsigned
sr_migrate_dir_non_clobber(const char *src_dir, const char *dst_dir, unsigned depth)
{
    if (src_dir == NULL || dst_dir == NULL || depth > HAKIOS_R956_SR_MIGRATE_MAX_DEPTH) {
        return 0u;
    }
    if (strcmp(src_dir, dst_dir) == 0) {
        return 0u;
    }
    DIR *d = opendir(src_dir);
    if (d == NULL) {
        return 0u;
    }
    sr_mkdir_p(dst_dir);
    unsigned copied = 0u;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) {
            continue;
        }
        /* 跳过 containermanagerd 元数据 plist 与临时文件 */
        if (strncmp(ent->d_name, ".com.apple.mobile_container_manager", 35) == 0 ||
            strstr(ent->d_name, ".tmp.") != NULL) {
            continue;
        }
        char sp[HAKIOS_R956_SR_MAX_PATH];
        char dp[HAKIOS_R956_SR_MAX_PATH];
        int sn = snprintf(sp, sizeof(sp), "%s/%s", src_dir, ent->d_name);
        int dn = snprintf(dp, sizeof(dp), "%s/%s", dst_dir, ent->d_name);
        if (sn <= 0 || (size_t)sn >= sizeof(sp) || dn <= 0 || (size_t)dn >= sizeof(dp)) {
            continue;
        }
        struct stat sst;
        if (lstat(sp, &sst) != 0) {
            continue;
        }
        if (S_ISDIR(sst.st_mode)) {
            copied += sr_migrate_dir_non_clobber(sp, dp, depth + 1u);
        } else if (S_ISREG(sst.st_mode) && sst.st_size > 0 && sst.st_size <= (off_t)(32 * 1024 * 1024)) {
            struct stat dst_st;
            if (lstat(dp, &dst_st) == 0) {
                continue; /* 目标已存在，绝不覆盖更新后的数据 */
            }
            NSData *raw = [NSData dataWithContentsOfFile:sr_ns_str(sp)];
            if (raw != nil && raw.length > 0 && sr_write_data_atomic(raw, sr_ns_str(dp))) {
                copied++;
            }
        }
    }
    closedir(d);
    return copied;
}

static id
sr_read_plist_at(NSString *path)
{
    if (path == nil || path.length == 0) {
        return nil;
    }
    NSData *d = [NSData dataWithContentsOfFile:path];
    if (d == nil || d.length == 0) {
        return nil;
    }
    NSError *err = nil;
    return [NSPropertyListSerialization propertyListWithData:d
                                                     options:NSPropertyListImmutable
                                                      format:NULL
                                                       error:&err];
}

/*
 * r956 真双写：遍历全部可写候选路径（主盘 HakiosPersist + 备盘 <Home>/Library），
 * 绝不在写入 p1 后提前 return，确保任一盘可用且主备始终同步。
 */
static BOOL
sr_write_plist_all(id plist, NSArray<NSString *> *paths)
{
    if (plist == nil || paths == nil || paths.count == 0) {
        return NO;
    }
    if (![NSPropertyListSerialization propertyList:plist isValidForFormat:NSPropertyListBinaryFormat_v1_0]) {
        return NO;
    }
    NSError *err = nil;
    NSData *d = [NSPropertyListSerialization dataWithPropertyList:plist
                                                          format:NSPropertyListBinaryFormat_v1_0
                                                         options:0
                                                           error:&err];
    if (d == nil) {
        return NO;
    }
    NSUInteger ok_cnt = 0;
    for (NSString *path in paths) {
        if (sr_write_data_atomic(d, path)) {
            ok_cnt++;
        }
    }
    return ok_cnt > 0;
}

/*
 * 按优先级读取（主盘 -> 备盘 -> 旧路径救援）；若主盘缺失但备盘/旧路径命中，自动回写自愈主盘。
 */
static id
sr_read_plist_with_heal(NSArray<NSString *> *write_paths, NSArray<NSString *> *rescue_paths)
{
    if (write_paths != nil) {
        for (NSUInteger i = 0; i < write_paths.count; ++i) {
            id pl = sr_read_plist_at(write_paths[i]);
            if (pl != nil) {
                if (i > 0) {
                    (void)sr_write_plist_all(pl, write_paths);
                }
                return pl;
            }
        }
    }
    if (rescue_paths != nil) {
        for (NSString *rp in rescue_paths) {
            id pl = sr_read_plist_at(rp);
            if (pl != nil) {
                (void)sr_write_plist_all(pl, write_paths);
                return pl;
            }
        }
    }
    return nil;
}

/* ------------------------------------------------------------------ */
/* 层 1：NSFileManager AppGroup 确定性重定向（containermanagerd 免疫）  */
/* ------------------------------------------------------------------ */

static NSURL *
sr_fm_container_url(id self, SEL _cmd, NSString *group_id)
{
    if (group_id == nil || ![group_id isKindOfClass:[NSString class]]) {
        return (g_orig_fm_container != NULL) ? g_orig_fm_container(self, _cmd, group_id) : nil;
    }
    char canon_path[HAKIOS_R956_SR_MAX_PATH];
    if (!hakios_r956_sr_appgroup_persist_path(group_id.UTF8String, canon_path, sizeof(canon_path))) {
        return (g_orig_fm_container != NULL) ? g_orig_fm_container(self, _cmd, group_id) : nil;
    }
    unsigned migrated = 0u;
    if (!t_sr_busy) {
        t_sr_busy = 1;
        sr_mkdir_p(HAKIOS_R956_SR_PERSIST_PARENT);
        sr_ensure_tree_at(canon_path);

        if (__atomic_load_n(&g_sr_migrated_once, __ATOMIC_ACQUIRE) == 0) {
            pthread_mutex_lock(&g_sr_mig_lock);
            if (__atomic_load_n(&g_sr_migrated_once, __ATOMIC_RELAXED) == 0) {
                /* 1. 尝试从原系统返回路径（TrollStore UUID 等）无损迁移 */
                NSURL *orig_url = (g_orig_fm_container != NULL) ? g_orig_fm_container(self, _cmd, group_id) : nil;
                if (orig_url != nil && orig_url.path != nil && orig_url.path.UTF8String != NULL &&
                    strcmp(orig_url.path.UTF8String, canon_path) != 0) {
                    migrated += sr_migrate_dir_non_clobber(orig_url.path.UTF8String, canon_path, 0u);
                }
                /* 2. 尝试从旧版 r953 AppGroup 路径无损迁移 */
                char legacy_path[HAKIOS_R956_SR_MAX_PATH];
                if (hakios_r956_sr_appgroup_legacy_path(group_id.UTF8String, legacy_path, sizeof(legacy_path))) {
                    migrated += sr_migrate_dir_non_clobber(legacy_path, canon_path, 0u);
                }
                __atomic_store_n(&g_sr_migrated_once, 1, __ATOMIC_RELEASE);
            }
            pthread_mutex_unlock(&g_sr_mig_lock);
        }
        t_sr_busy = 0;
    }
    if (__atomic_exchange_n(&g_sr_fm_logged, 1, __ATOMIC_ACQ_REL) == 0 &&
        hakios_r956_sr_log_quota_ok(&g_sr_log_used, HAKIOS_R956_SR_LOG_QUOTA)) {
        sr_log_line("hakios: sr-persist-v2: appgroup -> %s (migrated=%u)\n", canon_path, migrated);
    }
    return [NSURL fileURLWithPath:[NSString stringWithUTF8String:canon_path] isDirectory:YES];
}

/* ------------------------------------------------------------------ */
/* 层 2：NSUserDefaults suite 影子 plist 真双写持久化                   */
/* ------------------------------------------------------------------ */

static NSString *
sr_ud_associated_suite(id self)
{
    id v = objc_getAssociatedObject(self, &kSrSuiteAssocKey);
    if ([v isKindOfClass:[NSString class]]) {
        return (NSString *)v;
    }
    return nil;
}

static NSArray<NSString *> *
sr_ud_write_paths(NSString *suite)
{
    if (suite == nil || suite.length == 0) {
        return @[];
    }
    NSString *p1 = [[[sr_persist_root_ns() stringByAppendingPathComponent:@"Library"]
                     stringByAppendingPathComponent:@"Preferences"]
                    stringByAppendingPathComponent:[suite stringByAppendingString:@".plist"]];
    NSString *p2 = [[sr_home_lib_path_ns() stringByAppendingPathComponent:@"Preferences"]
                    stringByAppendingPathComponent:[suite stringByAppendingString:@".hakios.plist"]];
    return @[p1, p2];
}

static NSArray<NSString *> *
sr_ud_rescue_paths(NSString *suite)
{
    if (suite == nil || suite.length == 0) {
        return @[];
    }
    NSString *leg = [[[sr_legacy_root_ns() stringByAppendingPathComponent:@"Library"]
                      stringByAppendingPathComponent:@"Preferences"]
                     stringByAppendingPathComponent:[suite stringByAppendingString:@".plist"]];
    return @[leg];
}

static NSMutableDictionary *
sr_ud_load_shadow(NSString *suite)
{
    id pl = sr_read_plist_with_heal(sr_ud_write_paths(suite), sr_ud_rescue_paths(suite));
    if ([pl isKindOfClass:[NSDictionary class]]) {
        return [NSMutableDictionary dictionaryWithDictionary:(NSDictionary *)pl];
    }
    return [NSMutableDictionary dictionary];
}

static BOOL
sr_ud_save_shadow(NSString *suite, NSDictionary *dict)
{
    return sr_write_plist_all(dict, sr_ud_write_paths(suite));
}

static id
sr_ud_shadow_value(NSString *suite, NSString *key)
{
    if (suite == nil || key == nil) {
        return nil;
    }
    NSMutableDictionary *d = sr_ud_load_shadow(suite);
    return d[key];
}

static id
sr_ud_init_with_suite(id self, SEL _cmd, NSString *suite_name)
{
    if (g_orig_ud_init_suite == NULL) {
        return self;
    }
    if (t_sr_busy) {
        return g_orig_ud_init_suite(self, _cmd, suite_name);
    }
    t_sr_busy = 1;
    id ret = g_orig_ud_init_suite(self, _cmd, suite_name);
    BOOL allowed = (suite_name != nil && hakios_r956_sr_appgroup_allowed(suite_name.UTF8String));
    if (ret == nil && allowed) {
        ret = [[NSUserDefaults alloc] init];
    }
    if (ret != nil && allowed) {
        objc_setAssociatedObject(ret, &kSrSuiteAssocKey, suite_name, OBJC_ASSOCIATION_COPY_NONATOMIC);
    }
    t_sr_busy = 0;
    return ret;
}

static void
sr_ud_set_object(id self, SEL _cmd, id value, NSString *key)
{
    if (g_orig_ud_set_obj == NULL) {
        return;
    }
    if (t_sr_busy) {
        g_orig_ud_set_obj(self, _cmd, value, key);
        return;
    }
    t_sr_busy = 1;
    g_orig_ud_set_obj(self, _cmd, value, key);
    NSString *suite = sr_ud_associated_suite(self);
    if (suite != nil && key != nil) {
        pthread_mutex_lock(&g_sr_ud_lock);
        NSMutableDictionary *d = sr_ud_load_shadow(suite);
        if (value == nil) {
            if (d[key] != nil) {
                [d removeObjectForKey:key];
                (void)sr_ud_save_shadow(suite, d);
            }
        } else if ([NSPropertyListSerialization propertyList:value
                                            isValidForFormat:NSPropertyListBinaryFormat_v1_0]) {
            d[key] = value;
            (void)sr_ud_save_shadow(suite, d);
        }
        pthread_mutex_unlock(&g_sr_ud_lock);
    }
    t_sr_busy = 0;
}

static void
sr_ud_remove(id self, SEL _cmd, NSString *key)
{
    if (g_orig_ud_remove == NULL) {
        return;
    }
    if (t_sr_busy) {
        g_orig_ud_remove(self, _cmd, key);
        return;
    }
    t_sr_busy = 1;
    g_orig_ud_remove(self, _cmd, key);
    NSString *suite = sr_ud_associated_suite(self);
    if (suite != nil && key != nil) {
        pthread_mutex_lock(&g_sr_ud_lock);
        NSMutableDictionary *d = sr_ud_load_shadow(suite);
        if (d[key] != nil) {
            [d removeObjectForKey:key];
            (void)sr_ud_save_shadow(suite, d);
        }
        pthread_mutex_unlock(&g_sr_ud_lock);
    }
    t_sr_busy = 0;
}

static id
sr_ud_object(id self, SEL _cmd, NSString *key)
{
    if (g_orig_ud_object == NULL) {
        return nil;
    }
    if (t_sr_busy) {
        return g_orig_ud_object(self, _cmd, key);
    }
    t_sr_busy = 1;
    id orig = g_orig_ud_object(self, _cmd, key);
    id res = orig;
    NSString *suite = sr_ud_associated_suite(self);
    if (suite != nil && key != nil) {
        pthread_mutex_lock(&g_sr_ud_lock);
        id sh = sr_ud_shadow_value(suite, key);
        pthread_mutex_unlock(&g_sr_ud_lock);
        if (sh != nil) {
            res = sh;
        }
    }
    t_sr_busy = 0;
    return res;
}

static id
sr_ud_string(id self, SEL _cmd, NSString *key)
{
    if (g_orig_ud_string == NULL) {
        return nil;
    }
    if (t_sr_busy) {
        return g_orig_ud_string(self, _cmd, key);
    }
    t_sr_busy = 1;
    id orig = g_orig_ud_string(self, _cmd, key);
    id res = orig;
    NSString *suite = sr_ud_associated_suite(self);
    if (suite != nil && key != nil) {
        pthread_mutex_lock(&g_sr_ud_lock);
        id sh = sr_ud_shadow_value(suite, key);
        pthread_mutex_unlock(&g_sr_ud_lock);
        if ([sh isKindOfClass:[NSString class]]) {
            res = sh;
        }
    }
    t_sr_busy = 0;
    return res;
}

static id
sr_ud_array(id self, SEL _cmd, NSString *key)
{
    if (g_orig_ud_array == NULL) {
        return nil;
    }
    if (t_sr_busy) {
        return g_orig_ud_array(self, _cmd, key);
    }
    t_sr_busy = 1;
    id orig = g_orig_ud_array(self, _cmd, key);
    id res = orig;
    NSString *suite = sr_ud_associated_suite(self);
    if (suite != nil && key != nil) {
        pthread_mutex_lock(&g_sr_ud_lock);
        id sh = sr_ud_shadow_value(suite, key);
        pthread_mutex_unlock(&g_sr_ud_lock);
        if ([sh isKindOfClass:[NSArray class]]) {
            res = sh;
        }
    }
    t_sr_busy = 0;
    return res;
}

static id
sr_ud_dict(id self, SEL _cmd, NSString *key)
{
    if (g_orig_ud_dict == NULL) {
        return nil;
    }
    if (t_sr_busy) {
        return g_orig_ud_dict(self, _cmd, key);
    }
    t_sr_busy = 1;
    id orig = g_orig_ud_dict(self, _cmd, key);
    id res = orig;
    NSString *suite = sr_ud_associated_suite(self);
    if (suite != nil && key != nil) {
        pthread_mutex_lock(&g_sr_ud_lock);
        id sh = sr_ud_shadow_value(suite, key);
        pthread_mutex_unlock(&g_sr_ud_lock);
        if ([sh isKindOfClass:[NSDictionary class]]) {
            res = sh;
        }
    }
    t_sr_busy = 0;
    return res;
}

static id
sr_ud_data(id self, SEL _cmd, NSString *key)
{
    if (g_orig_ud_data == NULL) {
        return nil;
    }
    if (t_sr_busy) {
        return g_orig_ud_data(self, _cmd, key);
    }
    t_sr_busy = 1;
    id orig = g_orig_ud_data(self, _cmd, key);
    id res = orig;
    NSString *suite = sr_ud_associated_suite(self);
    if (suite != nil && key != nil) {
        pthread_mutex_lock(&g_sr_ud_lock);
        id sh = sr_ud_shadow_value(suite, key);
        pthread_mutex_unlock(&g_sr_ud_lock);
        if ([sh isKindOfClass:[NSData class]]) {
            res = sh;
        }
    }
    t_sr_busy = 0;
    return res;
}

static BOOL
sr_ud_bool(id self, SEL _cmd, NSString *key)
{
    if (g_orig_ud_bool == NULL) {
        return NO;
    }
    if (t_sr_busy) {
        return g_orig_ud_bool(self, _cmd, key);
    }
    t_sr_busy = 1;
    BOOL orig = g_orig_ud_bool(self, _cmd, key);
    BOOL res = orig;
    NSString *suite = sr_ud_associated_suite(self);
    if (suite != nil && key != nil) {
        pthread_mutex_lock(&g_sr_ud_lock);
        id sh = sr_ud_shadow_value(suite, key);
        pthread_mutex_unlock(&g_sr_ud_lock);
        if ([sh isKindOfClass:[NSNumber class]] || [sh isKindOfClass:[NSString class]]) {
            res = [sh boolValue] ? YES : NO;
        }
    }
    t_sr_busy = 0;
    return res;
}

static NSInteger
sr_ud_integer(id self, SEL _cmd, NSString *key)
{
    if (g_orig_ud_integer == NULL) {
        return 0;
    }
    if (t_sr_busy) {
        return g_orig_ud_integer(self, _cmd, key);
    }
    t_sr_busy = 1;
    NSInteger orig = g_orig_ud_integer(self, _cmd, key);
    NSInteger res = orig;
    NSString *suite = sr_ud_associated_suite(self);
    if (suite != nil && key != nil) {
        pthread_mutex_lock(&g_sr_ud_lock);
        id sh = sr_ud_shadow_value(suite, key);
        pthread_mutex_unlock(&g_sr_ud_lock);
        if ([sh isKindOfClass:[NSNumber class]] || [sh isKindOfClass:[NSString class]]) {
            res = [sh integerValue];
        }
    }
    t_sr_busy = 0;
    return res;
}

static NSDictionary *
sr_ud_dictrep(id self, SEL _cmd)
{
    if (g_orig_ud_dictrep == NULL) {
        return @{};
    }
    if (t_sr_busy) {
        return g_orig_ud_dictrep(self, _cmd);
    }
    t_sr_busy = 1;
    NSDictionary *orig = g_orig_ud_dictrep(self, _cmd);
    NSDictionary *res = orig;
    NSString *suite = sr_ud_associated_suite(self);
    if (suite != nil) {
        pthread_mutex_lock(&g_sr_ud_lock);
        NSMutableDictionary *sh = sr_ud_load_shadow(suite);
        pthread_mutex_unlock(&g_sr_ud_lock);
        if (sh.count > 0) {
            NSMutableDictionary *m = [NSMutableDictionary dictionary];
            if (orig != nil) {
                [m addEntriesFromDictionary:orig];
            }
            [m addEntriesFromDictionary:sh];
            res = [m copy];
        }
    }
    t_sr_busy = 0;
    return res;
}

static BOOL
sr_ud_sync(id self, SEL _cmd)
{
    if (g_orig_ud_sync == NULL) {
        return YES;
    }
    if (t_sr_busy) {
        return g_orig_ud_sync(self, _cmd);
    }
    t_sr_busy = 1;
    BOOL orig = g_orig_ud_sync(self, _cmd);
    BOOL ok = orig;
    NSString *suite = sr_ud_associated_suite(self);
    if (suite != nil) {
        pthread_mutex_lock(&g_sr_ud_lock);
        NSMutableDictionary *d = sr_ud_load_shadow(suite);
        BOOL wrote = sr_ud_save_shadow(suite, d);
        pthread_mutex_unlock(&g_sr_ud_lock);
        if (wrote) {
            ok = YES;
        }
    }
    t_sr_busy = 0;
    return ok;
}

/* ------------------------------------------------------------------ */
/* 层 3：Keychain 归一化 + 真双写影子存储 + syna / r_Persistent 修复   */
/* ------------------------------------------------------------------ */

static NSString *
sr_kc_key_pdmn(void)
{
    return sr_ns_str(HAKIOS_R956_SR_KC_ATTR_PDMN);
}

static NSString *
sr_kc_key_accc(void)
{
    return sr_ns_str(HAKIOS_R956_SR_KC_ATTR_ACCC);
}

static NSString *
sr_kc_key_agrp(void)
{
    return sr_ns_str(HAKIOS_R956_SR_KC_ATTR_AGRP);
}

static NSString *
sr_kc_key_sync(void)
{
    return sr_ns_str(HAKIOS_R956_SR_KC_ATTR_SYNC);
}

static BOOL
sr_kc_is_control_key(NSString *key)
{
    if (key == nil || ![key isKindOfClass:[NSString class]]) {
        return YES;
    }
    const char *s = key.UTF8String;
    if (s == NULL || s[0] == '\0' || s[1] == '\0') {
        return NO;
    }
    if (s[1] == '_' && (s[0] == 'r' || s[0] == 'm' || s[0] == 'u' || s[0] == 'v')) {
        return YES;
    }
    return NO;
}

static NSMutableDictionary *
sr_kc_norm_attrs(NSDictionary *in, BOOL is_add_values)
{
    NSMutableDictionary *out = [NSMutableDictionary dictionary];
    if (in == nil) {
        return out;
    }
    NSString *k_pdmn = sr_kc_key_pdmn();
    NSString *k_accc = sr_kc_key_accc();
    NSString *k_agrp = sr_kc_key_agrp();
    for (id obj in in) {
        if (![obj isKindOfClass:[NSString class]]) {
            continue;
        }
        NSString *key = (NSString *)obj;
        id val = in[key];
        if (val == nil) {
            continue;
        }
        if ([key isEqualToString:k_accc]) {
            if (hakios_r956_sr_should_strip_accc()) {
                continue;
            }
        }
        if ([key isEqualToString:k_agrp]) {
            const char *ag = [val isKindOfClass:[NSString class]] ? ((NSString *)val).UTF8String : NULL;
            if (hakios_r956_sr_should_strip_agrp(ag)) {
                continue;
            }
        }
        if ([key isEqualToString:k_pdmn] && [val isKindOfClass:[NSString class]]) {
            const char *p = ((NSString *)val).UTF8String;
            if (hakios_r956_sr_pdmn_needs_rewrite(p)) {
                out[key] = sr_ns_str(hakios_r956_sr_pdmn_target());
                continue;
            }
        }
        out[key] = val;
    }
    if (is_add_values && out[k_pdmn] == nil) {
        out[k_pdmn] = sr_ns_str(hakios_r956_sr_pdmn_target());
    }
    return out;
}

static NSMutableDictionary *
sr_kc_stored_attrs_from(NSDictionary *norm)
{
    NSMutableDictionary *out = [NSMutableDictionary dictionary];
    if (norm == nil) {
        return out;
    }
    NSString *k_sync = sr_kc_key_sync();
    for (id obj in norm) {
        if (![obj isKindOfClass:[NSString class]]) {
            continue;
        }
        NSString *key = (NSString *)obj;
        if (sr_kc_is_control_key(key)) {
            continue;
        }
        id val = norm[key];
        if (val == nil || [val isKindOfClass:[NSNull class]]) {
            continue;
        }
        if ([key isEqualToString:k_sync] && [val isKindOfClass:[NSString class]] &&
            hakios_r956_sr_kc_sync_is_any(((NSString *)val).UTF8String)) {
            continue;
        }
        if (![NSPropertyListSerialization propertyList:val isValidForFormat:NSPropertyListBinaryFormat_v1_0]) {
            continue;
        }
        out[key] = val;
    }
    NSString *k_pdmn = sr_kc_key_pdmn();
    if (out[k_pdmn] == nil) {
        out[k_pdmn] = sr_ns_str(hakios_r956_sr_pdmn_target());
    }
    return out;
}

static BOOL
sr_kc_val_equal(id a, id b)
{
    if (a == b) {
        return YES;
    }
    if (a == nil || b == nil) {
        return NO;
    }
    if ([a isKindOfClass:[NSData class]] && [b isKindOfClass:[NSData class]]) {
        return [(NSData *)a isEqualToData:(NSData *)b];
    }
    if ([a isKindOfClass:[NSString class]] && [b isKindOfClass:[NSString class]]) {
        return [(NSString *)a isEqualToString:(NSString *)b];
    }
    if ([a isKindOfClass:[NSNumber class]] && [b isKindOfClass:[NSNumber class]]) {
        return [(NSNumber *)a isEqual:(NSNumber *)b];
    }
    return [a isEqual:b];
}

static NSData *
sr_kc_encode_pref_data(NSString *rec_id)
{
    if (rec_id == nil || rec_id.UTF8String == NULL) {
        return nil;
    }
    uint8_t buf[HAKIOS_R956_SR_KC_PREF_PREFIX_LEN + HAKIOS_R956_SR_KC_MAX_ID_LEN];
    size_t len = 0u;
    if (!hakios_r956_sr_kc_pref_encode(rec_id.UTF8String, buf, sizeof(buf), &len)) {
        return nil;
    }
    return [NSData dataWithBytes:buf length:len];
}

static BOOL
sr_kc_record_matches(NSDictionary *query, NSDictionary *rec)
{
    if (query == nil || rec == nil) {
        return NO;
    }
    /* 支持 kSecValuePersistentRef ("v_PersistentRef") 精确反查 */
    id q_pref = query[@"v_PersistentRef"];
    if (q_pref != nil) {
        if (![q_pref isKindOfClass:[NSData class]]) {
            return NO;
        }
        NSData *pd = (NSData *)q_pref;
        char want_id[HAKIOS_R956_SR_KC_MAX_ID_LEN + 1u];
        if (!hakios_r956_sr_kc_pref_decode((const uint8_t *)pd.bytes, (size_t)pd.length,
                                           want_id, sizeof(want_id))) {
            return NO;
        }
        id rid = rec[@"id"];
        if (![rid isKindOfClass:[NSString class]] ||
            ![(NSString *)rid isEqualToString:sr_ns_str(want_id)]) {
            return NO;
        }
    }

    NSDictionary *attrs = [rec[@"attrs"] isKindOfClass:[NSDictionary class]]
        ? (NSDictionary *)rec[@"attrs"] : nil;
    if (attrs == nil) {
        return NO;
    }
    NSString *k_sync = sr_kc_key_sync();
    for (id obj in query) {
        if (![obj isKindOfClass:[NSString class]]) {
            continue;
        }
        NSString *key = (NSString *)obj;
        if (sr_kc_is_control_key(key)) {
            continue;
        }
        id qv = query[key];
        if (qv == nil || [qv isKindOfClass:[NSNull class]]) {
            continue;
        }
        id av = attrs[key];
        if ([key isEqualToString:k_sync]) {
            bool q_is_bool = [qv isKindOfClass:[NSNumber class]];
            bool q_bool = q_is_bool ? ([qv boolValue] != NO) : false;
            const char *q_str = (!q_is_bool && [qv isKindOfClass:[NSString class]])
                ? ((NSString *)qv).UTF8String : NULL;
            bool a_present = (av != nil && ![av isKindOfClass:[NSNull class]]);
            bool a_is_bool = (a_present && [av isKindOfClass:[NSNumber class]]);
            bool a_bool = a_is_bool ? ([av boolValue] != NO) : false;
            const char *a_str = (a_present && !a_is_bool && [av isKindOfClass:[NSString class]])
                ? ((NSString *)av).UTF8String : NULL;
            if (!hakios_r956_sr_kc_sync_matches(q_is_bool, q_bool, q_str,
                                                a_present, a_is_bool, a_bool, a_str)) {
                return NO;
            }
            continue;
        }
        if (av == nil || !sr_kc_val_equal(qv, av)) {
            return NO;
        }
    }
    return YES;
}

static NSString *
sr_kc_persist_store_path(void)
{
    char buf[HAKIOS_R956_SR_MAX_PATH];
    int n = snprintf(buf, sizeof(buf), "%s%s", HAKIOS_R956_SR_PERSIST_ROOT, HAKIOS_R956_SR_KC_STORE);
    if (n <= 0 || (size_t)n >= sizeof(buf)) {
        return nil;
    }
    return [NSString stringWithUTF8String:buf];
}

static NSString *
sr_kc_home_store_path(void)
{
    return [[sr_home_lib_path_ns() stringByAppendingPathComponent:@"Keychains"]
            stringByAppendingPathComponent:@"sr_kc_v1.plist"];
}

static NSString *
sr_kc_legacy_store_path(void)
{
    char buf[HAKIOS_R956_SR_MAX_PATH];
    int n = snprintf(buf, sizeof(buf), "%s%s", HAKIOS_R956_SR_LEGACY_APPGROUP_PATH, HAKIOS_R956_SR_KC_STORE);
    if (n <= 0 || (size_t)n >= sizeof(buf)) {
        return nil;
    }
    return [NSString stringWithUTF8String:buf];
}

static NSArray<NSString *> *
sr_kc_write_paths(void)
{
    NSMutableArray<NSString *> *arr = [NSMutableArray arrayWithCapacity:2];
    NSString *p1 = sr_kc_persist_store_path();
    NSString *p2 = sr_kc_home_store_path();
    if (p1 != nil) {
        [arr addObject:p1];
    }
    if (p2 != nil) {
        [arr addObject:p2];
    }
    return arr;
}

static NSArray<NSString *> *
sr_kc_rescue_paths(void)
{
    NSString *leg = sr_kc_legacy_store_path();
    return (leg != nil) ? @[leg] : @[];
}

static BOOL
sr_kc_save_records_locked(NSArray *records)
{
    return sr_write_plist_all(records, sr_kc_write_paths());
}

static NSMutableArray *
sr_kc_load_records_locked(void)
{
    NSMutableArray *out = [NSMutableArray array];
    BOOL backfilled_id = NO;
    id pl = sr_read_plist_with_heal(sr_kc_write_paths(), sr_kc_rescue_paths());
    if ([pl isKindOfClass:[NSArray class]]) {
        for (id obj in (NSArray *)pl) {
            if ([obj isKindOfClass:[NSDictionary class]]) {
                NSMutableDictionary *rec = [NSMutableDictionary dictionaryWithDictionary:(NSDictionary *)obj];
                id ra = rec[@"attrs"];
                if ([ra isKindOfClass:[NSDictionary class]]) {
                    rec[@"attrs"] = [NSMutableDictionary dictionaryWithDictionary:(NSDictionary *)ra];
                }
                id rid = rec[@"id"];
                if (![rid isKindOfClass:[NSString class]] || ((NSString *)rid).length == 0) {
                    rec[@"id"] = [[NSUUID UUID] UUIDString];
                    backfilled_id = YES;
                }
                [out addObject:rec];
            }
        }
    }
    if (backfilled_id && out.count > 0) {
        (void)sr_kc_save_records_locked(out);
    }
    return out;
}

static CFTypeRef
sr_kc_make_one_result(NSDictionary *rec, BOOL want_data, BOOL want_attrs, BOOL want_ref, BOOL want_pref)
{
    NSDictionary *attrs = ([rec[@"attrs"] isKindOfClass:[NSDictionary class]])
        ? (NSDictionary *)rec[@"attrs"] : @{};
    NSData *data = ([rec[@"val"] isKindOfClass:[NSData class]])
        ? (NSData *)rec[@"val"] : [NSData data];
    NSString *rid = ([rec[@"id"] isKindOfClass:[NSString class]])
        ? (NSString *)rec[@"id"] : nil;
    NSData *pref_data = sr_kc_encode_pref_data(rid);
    NSString *k_pdmn = sr_kc_key_pdmn();

    /* 单独请求 kSecReturnPersistentRef -> 返回标准 CFDataRef */
    if (want_pref && !want_data && !want_attrs && !want_ref) {
        return (pref_data != nil) ? CFBridgingRetain(pref_data) : NULL;
    }
    /* 单独请求 kSecReturnData -> 返回标准 CFDataRef */
    if (want_data && !want_attrs && !want_ref && !want_pref) {
        return CFBridgingRetain(data);
    }
    /* 复合请求或属性/引用请求 -> 返回字典并按需附带 v_Data / v_PersistentRef */
    if (want_data || want_attrs || want_ref || want_pref) {
        NSMutableDictionary *d = [NSMutableDictionary dictionaryWithDictionary:attrs];
        if (want_data) {
            d[@"v_Data"] = data;
        }
        if (want_pref && pref_data != nil) {
            d[@"v_PersistentRef"] = pref_data;
        }
        if (d[k_pdmn] == nil) {
            d[k_pdmn] = sr_ns_str(hakios_r956_sr_pdmn_target());
        }
        return CFBridgingRetain([d copy]);
    }
    return NULL;
}

static void *
sr_resolve_security_sym(const char *name)
{
    if (name == NULL) {
        return NULL;
    }
    void *p = dlsym(RTLD_DEFAULT, name);
    if (p != NULL) {
        return p;
    }
    static void *s_sec_handle = NULL;
    if (s_sec_handle == NULL) {
        s_sec_handle = dlopen(kSrSecurityPath, RTLD_LAZY | RTLD_GLOBAL);
    }
    if (s_sec_handle != NULL) {
        p = dlsym(s_sec_handle, name);
    }
    return p;
}

static void
sr_kc_prime_one(const char *name, void *out_fnptr, size_t out_size)
{
    void *existing = NULL;
    memcpy(&existing, out_fnptr, out_size);
    if (existing != NULL) {
        return;
    }
    void *resolved = sr_resolve_security_sym(name);
    if (resolved != NULL) {
        memcpy(out_fnptr, &resolved, out_size);
    }
}

static void
sr_prime_orig_syms(void)
{
    sr_kc_prime_one("SecItemAdd", (void *)&g_orig_secitem_add, sizeof(g_orig_secitem_add));
    sr_kc_prime_one("SecItemUpdate", (void *)&g_orig_secitem_update, sizeof(g_orig_secitem_update));
    sr_kc_prime_one("SecItemDelete", (void *)&g_orig_secitem_delete, sizeof(g_orig_secitem_delete));
    sr_kc_prime_one("SecItemCopyMatching", (void *)&g_orig_secitem_copy, sizeof(g_orig_secitem_copy));
}

static int32_t
sr_secitem_add(CFDictionaryRef cf_attrs, CFTypeRef *result)
{
    if (result != NULL) {
        *result = NULL;
    }
    if (cf_attrs == NULL || CFGetTypeID(cf_attrs) != CFDictionaryGetTypeID() || t_sr_busy) {
        if (g_orig_secitem_add == NULL) {
            sr_prime_orig_syms();
        }
        return (g_orig_secitem_add != NULL) ? g_orig_secitem_add(cf_attrs, result) : (int32_t)-50;
    }
    t_sr_busy = 1;
    if (g_orig_secitem_add == NULL) {
        sr_prime_orig_syms();
    }
    NSMutableDictionary *attrs = sr_kc_norm_attrs((__bridge NSDictionary *)cf_attrs, YES);
    int32_t orig_rc = (g_orig_secitem_add != NULL)
        ? g_orig_secitem_add((__bridge CFDictionaryRef)attrs, NULL)
        : (int32_t)-25300;
    NSData *val = ([attrs[@"v_Data"] isKindOfClass:[NSData class]])
        ? (NSData *)attrs[@"v_Data"] : [NSData data];
    NSMutableDictionary *stored = sr_kc_stored_attrs_from(attrs);
    int32_t rc = orig_rc;
    NSInteger hit_index = -1;
    CFTypeRef out_ref = NULL;

    pthread_mutex_lock(&g_sr_kc_lock);
    NSMutableArray *records = sr_kc_load_records_locked();
    for (NSUInteger i = 0; i < records.count; ++i) {
        id rec = records[i];
        if ([rec isKindOfClass:[NSDictionary class]] &&
            sr_kc_record_matches(stored, (NSDictionary *)rec)) {
            hit_index = (NSInteger)i;
            break;
        }
    }
    NSString *rec_id = (hit_index >= 0 && [records[(NSUInteger)hit_index][@"id"] isKindOfClass:[NSString class]])
        ? (NSString *)records[(NSUInteger)hit_index][@"id"]
        : [[NSUUID UUID] UUIDString];
    NSMutableDictionary *new_rec = [NSMutableDictionary dictionary];
    new_rec[@"id"] = rec_id;
    new_rec[@"attrs"] = [stored copy];
    new_rec[@"val"] = val;

    if (orig_rc == 0) {
        if (hit_index >= 0) {
            records[(NSUInteger)hit_index] = new_rec;
        } else {
            [records addObject:new_rec];
            hit_index = (NSInteger)(records.count - 1);
        }
        (void)sr_kc_save_records_locked(records);
        rc = 0;
    } else if (hit_index >= 0) {
        rc = (int32_t)-25299;
    } else {
        [records addObject:new_rec];
        hit_index = (NSInteger)(records.count - 1);
        if (sr_kc_save_records_locked(records)) {
            if (__atomic_exchange_n(&g_sr_kc_shadow_logged, 1, __ATOMIC_ACQ_REL) == 0 &&
                hakios_r956_sr_log_quota_ok(&g_sr_log_used, HAKIOS_R956_SR_LOG_QUOTA)) {
                sr_log_line("hakios: sr-persist-v2: kc shadow add orig=%d -> 0\n", (int)orig_rc);
            }
            rc = 0;
        } else {
            rc = orig_rc;
        }
    }
    if (rc == 0 && result != NULL && hit_index >= 0 && (NSUInteger)hit_index < records.count) {
        id rd = attrs[@"r_Data"];
        id ra = attrs[@"r_Attributes"];
        id rr = attrs[@"r_Ref"];
        id rp = attrs[@"r_Persistent"];
        BOOL want_data = [rd isKindOfClass:[NSNumber class]] ? [rd boolValue] : NO;
        BOOL want_attrs = [ra isKindOfClass:[NSNumber class]] ? [ra boolValue] : NO;
        BOOL want_ref = [rr isKindOfClass:[NSNumber class]] ? [rr boolValue] : NO;
        BOOL want_pref = [rp isKindOfClass:[NSNumber class]] ? [rp boolValue] : NO;
        if (want_data || want_attrs || want_ref || want_pref) {
            out_ref = sr_kc_make_one_result(records[(NSUInteger)hit_index],
                                            want_data, want_attrs, want_ref, want_pref);
        }
    }
    pthread_mutex_unlock(&g_sr_kc_lock);
    if (result != NULL) {
        *result = out_ref;
    }
    t_sr_busy = 0;
    return rc;
}

static int32_t
sr_secitem_update(CFDictionaryRef cf_query, CFDictionaryRef cf_attrs)
{
    if (cf_query == NULL || CFGetTypeID(cf_query) != CFDictionaryGetTypeID() || t_sr_busy) {
        if (g_orig_secitem_update == NULL) {
            sr_prime_orig_syms();
        }
        return (g_orig_secitem_update != NULL) ? g_orig_secitem_update(cf_query, cf_attrs) : (int32_t)-50;
    }
    t_sr_busy = 1;
    if (g_orig_secitem_update == NULL) {
        sr_prime_orig_syms();
    }
    NSMutableDictionary *query = sr_kc_norm_attrs((__bridge NSDictionary *)cf_query, NO);
    NSMutableDictionary *upd = (cf_attrs != NULL && CFGetTypeID(cf_attrs) == CFDictionaryGetTypeID())
        ? sr_kc_norm_attrs((__bridge NSDictionary *)cf_attrs, NO)
        : [NSMutableDictionary dictionary];
    int32_t orig_rc = (g_orig_secitem_update != NULL)
        ? g_orig_secitem_update((__bridge CFDictionaryRef)query, (__bridge CFDictionaryRef)upd)
        : (int32_t)-25300;
    NSUInteger updated = 0;
    BOOL saved = NO;
    if (query[@"class"] != nil || query[@"v_PersistentRef"] != nil) {
        pthread_mutex_lock(&g_sr_kc_lock);
        NSMutableArray *records = sr_kc_load_records_locked();
        for (NSUInteger i = 0; i < records.count; ++i) {
            id obj = records[i];
            if (![obj isKindOfClass:[NSDictionary class]]) {
                continue;
            }
            if (!sr_kc_record_matches(query, (NSDictionary *)obj)) {
                continue;
            }
            id ra_obj = ((NSDictionary *)obj)[@"attrs"];
            NSMutableDictionary *r_attrs = [ra_obj isKindOfClass:[NSDictionary class]]
                ? [NSMutableDictionary dictionaryWithDictionary:(NSDictionary *)ra_obj]
                : [NSMutableDictionary dictionary];
            NSMutableDictionary *rec = [NSMutableDictionary dictionaryWithDictionary:(NSDictionary *)obj];
            for (id kobj in upd) {
                if (![kobj isKindOfClass:[NSString class]]) {
                    continue;
                }
                NSString *key = (NSString *)kobj;
                id val = upd[key];
                if ([key isEqualToString:@"v_Data"]) {
                    if ([val isKindOfClass:[NSData class]]) {
                        rec[@"val"] = val;
                    }
                    continue;
                }
                if (sr_kc_is_control_key(key)) {
                    continue;
                }
                if (val == nil || [val isKindOfClass:[NSNull class]]) {
                    [r_attrs removeObjectForKey:key];
                } else if ([NSPropertyListSerialization propertyList:val
                                              isValidForFormat:NSPropertyListBinaryFormat_v1_0]) {
                    r_attrs[key] = val;
                }
            }
            NSString *k_pdmn = sr_kc_key_pdmn();
            if (r_attrs[k_pdmn] == nil) {
                r_attrs[k_pdmn] = sr_ns_str(hakios_r956_sr_pdmn_target());
            }
            rec[@"attrs"] = [r_attrs copy];
            records[i] = [rec copy];
            updated++;
        }
        if (updated > 0) {
            saved = sr_kc_save_records_locked(records);
        }
        pthread_mutex_unlock(&g_sr_kc_lock);
    }
    int32_t rc = orig_rc;
    if (orig_rc != 0 && updated > 0 && saved) {
        rc = 0;
    }
    t_sr_busy = 0;
    return rc;
}

static int32_t
sr_secitem_delete(CFDictionaryRef cf_query)
{
    if (cf_query == NULL || CFGetTypeID(cf_query) != CFDictionaryGetTypeID() || t_sr_busy) {
        if (g_orig_secitem_delete == NULL) {
            sr_prime_orig_syms();
        }
        return (g_orig_secitem_delete != NULL) ? g_orig_secitem_delete(cf_query) : (int32_t)-50;
    }
    t_sr_busy = 1;
    if (g_orig_secitem_delete == NULL) {
        sr_prime_orig_syms();
    }
    NSMutableDictionary *query = sr_kc_norm_attrs((__bridge NSDictionary *)cf_query, NO);
    int32_t orig_rc = (g_orig_secitem_delete != NULL)
        ? g_orig_secitem_delete((__bridge CFDictionaryRef)query)
        : (int32_t)-25300;
    BOOL removed_any = NO;
    BOOL saved = NO;
    if (query[@"class"] != nil || query[@"v_PersistentRef"] != nil) {
        pthread_mutex_lock(&g_sr_kc_lock);
        NSMutableArray *records = sr_kc_load_records_locked();
        NSMutableArray *keep = [NSMutableArray arrayWithCapacity:records.count];
        for (id obj in records) {
            if (![obj isKindOfClass:[NSDictionary class]]) {
                continue;
            }
            if (sr_kc_record_matches(query, (NSDictionary *)obj)) {
                removed_any = YES;
                continue;
            }
            [keep addObject:obj];
        }
        if (removed_any) {
            saved = sr_kc_save_records_locked(keep);
        }
        pthread_mutex_unlock(&g_sr_kc_lock);
    }
    int32_t rc = orig_rc;
    if (orig_rc != 0 && removed_any && saved) {
        rc = 0;
    }
    t_sr_busy = 0;
    return rc;
}

static int32_t
sr_secitem_copy(CFDictionaryRef cf_query, CFTypeRef *result)
{
    if (result != NULL) {
        *result = NULL;
    }
    if (cf_query == NULL || CFGetTypeID(cf_query) != CFDictionaryGetTypeID() || t_sr_busy) {
        if (g_orig_secitem_copy == NULL) {
            sr_prime_orig_syms();
        }
        return (g_orig_secitem_copy != NULL) ? g_orig_secitem_copy(cf_query, result) : (int32_t)-50;
    }
    t_sr_busy = 1;
    if (g_orig_secitem_copy == NULL) {
        sr_prime_orig_syms();
    }
    NSMutableDictionary *query = sr_kc_norm_attrs((__bridge NSDictionary *)cf_query, NO);
    NSMutableArray *matches = [NSMutableArray array];
    if (query[@"class"] != nil || query[@"v_PersistentRef"] != nil) {
        pthread_mutex_lock(&g_sr_kc_lock);
        NSMutableArray *records = sr_kc_load_records_locked();
        for (id obj in records) {
            if (![obj isKindOfClass:[NSDictionary class]]) {
                continue;
            }
            if (sr_kc_record_matches(query, (NSDictionary *)obj)) {
                [matches addObject:obj];
            }
        }
        pthread_mutex_unlock(&g_sr_kc_lock);
    }
    if (matches.count > 0) {
        BOOL want_all = sr_kc_val_equal(query[@"m_Limit"], @"m_LimitAll");
        id rd_obj = query[@"r_Data"];
        id ra_obj = query[@"r_Attributes"];
        id rr_obj = query[@"r_Ref"];
        id rp_obj = query[@"r_Persistent"];
        BOOL want_data = [rd_obj isKindOfClass:[NSNumber class]] ? [rd_obj boolValue] : NO;
        BOOL want_attrs = [ra_obj isKindOfClass:[NSNumber class]] ? [ra_obj boolValue] : NO;
        BOOL want_ref = [rr_obj isKindOfClass:[NSNumber class]] ? [rr_obj boolValue] : NO;
        BOOL want_pref = [rp_obj isKindOfClass:[NSNumber class]] ? [rp_obj boolValue] : NO;
        if (result != NULL && (want_data || want_attrs || want_ref || want_pref)) {
            if (want_all) {
                NSMutableArray *out = [NSMutableArray arrayWithCapacity:matches.count];
                for (id rec in matches) {
                    CFTypeRef one = sr_kc_make_one_result((NSDictionary *)rec,
                                                          want_data, want_attrs, want_ref, want_pref);
                    if (one != NULL) {
                        id obj = CFBridgingRelease(one);
                        if (obj != nil) {
                            [out addObject:obj];
                        }
                    }
                }
                *result = CFBridgingRetain([out copy]);
            } else {
                *result = sr_kc_make_one_result((NSDictionary *)matches.firstObject,
                                                want_data, want_attrs, want_ref, want_pref);
            }
        }
        t_sr_busy = 0;
        return 0;
    }
    int32_t orig_rc = (g_orig_secitem_copy != NULL)
        ? g_orig_secitem_copy((__bridge CFDictionaryRef)query, result)
        : (int32_t)-25300;
    t_sr_busy = 0;
    return orig_rc;
}

/* ------------------------------------------------------------------ */
/* GOT / Lazy 符号重绑定（仅 Shadowrocket / PacketTunnel 进程内）       */
/* ------------------------------------------------------------------ */

typedef struct {
    const char *sym_name;
    void *replacement;
} sr_rebind_entry_t;

static uint32_t
sr_rebind_table_section(const struct section_64 *sect, intptr_t slide,
                        const struct nlist_64 *symtab, uint32_t nsyms,
                        const char *strtab, size_t strsize,
                        const uint32_t *indirect_symtab, uint32_t nindirect,
                        const sr_rebind_entry_t *entries, size_t nentries)
{
    if (sect->size < sizeof(void *) || sect->reserved1 >= nindirect) {
        return 0;
    }
    uint32_t count = (uint32_t)(sect->size / sizeof(void *));
    if (sect->reserved1 + count > nindirect) {
        count = nindirect - sect->reserved1;
    }
    uintptr_t *ptrs = (uintptr_t *)(sect->addr + slide);
    const uint32_t *indices = indirect_symtab + sect->reserved1;
    bool writable = false;
    vm_address_t page_start = 0;
    vm_size_t page_len = 0;
    uint32_t rebound = 0;

    for (uint32_t i = 0; i < count; ++i) {
        uint32_t symidx = indices[i];
        if ((symidx & (INDIRECT_SYMBOL_ABS | INDIRECT_SYMBOL_LOCAL)) || symidx >= nsyms) {
            continue;
        }
        uint32_t strx = symtab[symidx].n_un.n_strx;
        if (strx >= strsize) {
            continue;
        }
        const char *sname = strtab + strx;
        if (sname[0] != '_' || sname[1] != 'S' || sname[2] != 'e' || sname[3] != 'c') {
            continue;
        }
        for (size_t e = 0; e < nentries; ++e) {
            if (strcmp(sname, entries[e].sym_name) != 0) {
                continue;
            }
            if (ptrs[i] == (uintptr_t)entries[e].replacement) {
                break;
            }
            if (!writable) {
                page_start = ((vm_address_t)ptrs) & ~(vm_address_t)(vm_page_size - 1);
                page_len = (vm_size_t)((uintptr_t)(ptrs + count) - page_start);
                kern_return_t kr = vm_protect(mach_task_self(), page_start, page_len, FALSE,
                                              VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY);
                if (kr != KERN_SUCCESS) {
                    return rebound;
                }
                writable = true;
            }
            ptrs[i] = (uintptr_t)entries[e].replacement;
            rebound++;
            break;
        }
    }
    if (writable && strncmp(sect->segname, "__DATA_CONST", 16) == 0) {
        (void)vm_protect(mach_task_self(), page_start, page_len, FALSE, VM_PROT_READ);
    }
    return rebound;
}

static void
sr_rebind_in_image(const struct mach_header *mh, intptr_t slide)
{
    if (mh == NULL || mh->magic != MH_MAGIC_64) {
        return;
    }
#ifdef MH_DYLIB_IN_CACHE
    if (mh->flags & MH_DYLIB_IN_CACHE) {
        return;
    }
#endif
    const struct mach_header_64 *mh64 = (const struct mach_header_64 *)mh;
    const uint8_t *cur = (const uint8_t *)(mh64 + 1);
    const struct segment_command_64 *linkedit_seg = NULL;
    const struct symtab_command *symtab_cmd = NULL;
    const struct dysymtab_command *dysym_cmd = NULL;

    for (uint32_t i = 0; i < mh64->ncmds; ++i) {
        const struct load_command *lc = (const struct load_command *)cur;
        if (lc->cmd == LC_SEGMENT_64) {
            const struct segment_command_64 *seg = (const struct segment_command_64 *)cur;
            if (strcmp(seg->segname, SEG_LINKEDIT) == 0) {
                linkedit_seg = seg;
            }
        } else if (lc->cmd == LC_SYMTAB) {
            symtab_cmd = (const struct symtab_command *)cur;
        } else if (lc->cmd == LC_DYSYMTAB) {
            dysym_cmd = (const struct dysymtab_command *)cur;
        }
        cur += lc->cmdsize;
    }
    if (linkedit_seg == NULL || symtab_cmd == NULL || dysym_cmd == NULL ||
        dysym_cmd->nindirectsyms == 0) {
        return;
    }
    uintptr_t linkedit_base = (uintptr_t)slide + linkedit_seg->vmaddr - linkedit_seg->fileoff;
    const struct nlist_64 *symtab = (const struct nlist_64 *)(linkedit_base + symtab_cmd->symoff);
    const char *strtab = (const char *)(linkedit_base + symtab_cmd->stroff);
    const uint32_t *ind = (const uint32_t *)(linkedit_base + dysym_cmd->indirectsymoff);
    const sr_rebind_entry_t entries[] = {
        { "_SecItemAdd", (void *)sr_secitem_add },
        { "_SecItemUpdate", (void *)sr_secitem_update },
        { "_SecItemDelete", (void *)sr_secitem_delete },
        { "_SecItemCopyMatching", (void *)sr_secitem_copy },
    };
    const size_t nentries = sizeof(entries) / sizeof(entries[0]);
    uint32_t total = 0;

    cur = (const uint8_t *)(mh64 + 1);
    for (uint32_t i = 0; i < mh64->ncmds; ++i) {
        const struct load_command *lc = (const struct load_command *)cur;
        if (lc->cmd == LC_SEGMENT_64) {
            const struct segment_command_64 *seg = (const struct segment_command_64 *)cur;
            const struct section_64 *sects = (const struct section_64 *)(seg + 1);
            for (uint32_t s = 0; s < seg->nsects; ++s) {
                uint32_t stype = sects[s].flags & SECTION_TYPE;
                if (stype == S_LAZY_SYMBOL_POINTERS || stype == S_NON_LAZY_SYMBOL_POINTERS) {
                    total += sr_rebind_table_section(&sects[s], slide, symtab, symtab_cmd->nsyms,
                                                    strtab, symtab_cmd->strsize, ind,
                                                    dysym_cmd->nindirectsyms, entries, nentries);
                }
            }
        }
        cur += lc->cmdsize;
    }
    if (total > 0 && hakios_r956_sr_log_quota_ok(&g_sr_log_used, HAKIOS_R956_SR_LOG_QUOTA)) {
        Dl_info info;
        const char *img = "?";
        if (dladdr(mh, &info) != 0 && info.dli_fname != NULL) {
            const char *sl = strrchr(info.dli_fname, '/');
            img = sl ? sl + 1 : info.dli_fname;
        }
        sr_log_line("hakios: sr-persist-v2: kc rebind %u sym(s) in %s\n", total, img);
    }
}

static void
sr_image_added(const struct mach_header *mh, intptr_t slide)
{
    sr_rebind_in_image(mh, slide);
}

/* ------------------------------------------------------------------ */
/* 方法替换与构造入口                                                  */
/* ------------------------------------------------------------------ */

static IMP
sr_replace_method(Class cls, const char *sel_name, IMP replacement)
{
    if (cls == Nil || sel_name == NULL || replacement == NULL) {
        return NULL;
    }
    SEL sel = sel_registerName(sel_name);
    Method m = class_getInstanceMethod(cls, sel);
    if (m == NULL) {
        return NULL;
    }
    return method_setImplementation(m, replacement);
}

static void
sr_install_fm_hook(void)
{
    Class fm_cls = objc_getClass("NSFileManager");
    if (fm_cls == Nil) {
        return;
    }
    IMP prev = sr_replace_method(fm_cls, "containerURLForSecurityApplicationGroupIdentifier:",
                                 (IMP)sr_fm_container_url);
    if (prev != NULL) {
        memcpy(&g_orig_fm_container, &prev, sizeof(prev));
    }
}

static void
sr_install_ud_hooks(void)
{
    Class ud_cls = objc_getClass("NSUserDefaults");
    if (ud_cls == Nil) {
        return;
    }
    IMP prev = NULL;
    prev = sr_replace_method(ud_cls, "initWithSuiteName:", (IMP)sr_ud_init_with_suite);
    if (prev != NULL) memcpy(&g_orig_ud_init_suite, &prev, sizeof(prev));
    prev = sr_replace_method(ud_cls, "setObject:forKey:", (IMP)sr_ud_set_object);
    if (prev != NULL) memcpy(&g_orig_ud_set_obj, &prev, sizeof(prev));
    prev = sr_replace_method(ud_cls, "objectForKey:", (IMP)sr_ud_object);
    if (prev != NULL) memcpy(&g_orig_ud_object, &prev, sizeof(prev));
    prev = sr_replace_method(ud_cls, "removeObjectForKey:", (IMP)sr_ud_remove);
    if (prev != NULL) memcpy(&g_orig_ud_remove, &prev, sizeof(prev));
    prev = sr_replace_method(ud_cls, "stringForKey:", (IMP)sr_ud_string);
    if (prev != NULL) memcpy(&g_orig_ud_string, &prev, sizeof(prev));
    prev = sr_replace_method(ud_cls, "arrayForKey:", (IMP)sr_ud_array);
    if (prev != NULL) memcpy(&g_orig_ud_array, &prev, sizeof(prev));
    prev = sr_replace_method(ud_cls, "dictionaryForKey:", (IMP)sr_ud_dict);
    if (prev != NULL) memcpy(&g_orig_ud_dict, &prev, sizeof(prev));
    prev = sr_replace_method(ud_cls, "dataForKey:", (IMP)sr_ud_data);
    if (prev != NULL) memcpy(&g_orig_ud_data, &prev, sizeof(prev));
    prev = sr_replace_method(ud_cls, "boolForKey:", (IMP)sr_ud_bool);
    if (prev != NULL) memcpy(&g_orig_ud_bool, &prev, sizeof(prev));
    prev = sr_replace_method(ud_cls, "integerForKey:", (IMP)sr_ud_integer);
    if (prev != NULL) memcpy(&g_orig_ud_integer, &prev, sizeof(prev));
    prev = sr_replace_method(ud_cls, "dictionaryRepresentation", (IMP)sr_ud_dictrep);
    if (prev != NULL) memcpy(&g_orig_ud_dictrep, &prev, sizeof(prev));
    prev = sr_replace_method(ud_cls, "synchronize", (IMP)sr_ud_sync);
    if (prev != NULL) memcpy(&g_orig_ud_sync, &prev, sizeof(prev));
}

__attribute__((constructor))
static void
hakios_r956_sr_init(void)
{
    static volatile int s_armed = 0;
    if (__atomic_exchange_n(&s_armed, 1, __ATOMIC_SEQ_CST) != 0) {
        return;
    }
    const char *prog = getprogname();
    if (!hakios_r956_sr_process_allowed(prog)) {
        return;
    }
    if (hakios_r956_sr_kill_switch_any(getenv(HAKIOS_R956_SR_KILL_ENV),
                                       getenv(HAKIOS_R956_SR_KILL_ENV_LEGACY))) {
        (void)hakios_r956_sr_log_quota_ok(&g_sr_log_used, HAKIOS_R956_SR_LOG_QUOTA);
        sr_log_line("hakios: sr-persist-v2: r956 disabled proc=%s\n", prog ? prog : "?");
        return;
    }
    sr_ensure_dirs();
    sr_prime_orig_syms();
    sr_install_fm_hook();
    sr_install_ud_hooks();
    _dyld_register_func_for_add_image(sr_image_added);
    const struct mach_header *mh0 = _dyld_get_image_header(0);
    if (mh0 != NULL) {
        sr_rebind_in_image(mh0, _dyld_get_image_vmaddr_slide(0));
    }
    (void)hakios_r956_sr_log_quota_ok(&g_sr_log_used, HAKIOS_R956_SR_LOG_QUOTA);
    sr_log_line("hakios: sr-persist-v2: r956 armed proc=%s root=%s pdmn=%s dual=1 syna=1 pref=1\n",
                prog ? prog : "?", HAKIOS_R956_SR_PERSIST_ROOT, hakios_r956_sr_pdmn_target());
}
