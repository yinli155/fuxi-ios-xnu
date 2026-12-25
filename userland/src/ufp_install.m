#import <Foundation/Foundation.h>
#import <objc/runtime.h>
#import <objc/message.h>
#import <CommonCrypto/CommonDigest.h>
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

static const char *kUfpRoot = "/private/var/ufp";
static const char *kBinDir = "/private/var/ufp/bin";
static const char *kUnfairPlayBin = "/private/var/ufp/bin/unfairplay";
static const char *kUnfairPlaySha = "05d44e489400f513b83c652c0b2a4529039f90936d322eafba0d05068e433d4f";
static const char *kModelDir = "/private/var/ufp/model";
static const char *kTestDir = "/private/var/ufp/test";
static const char *kInboxDir = "/private/var/ufp/inbox";
static const char *kDoneDir = "/private/var/ufp/installed";

static double now_sec(void) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (double)tv.tv_sec + (double)tv.tv_usec * 1e-6;
}

static void say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void say(const char *fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    printf("[ufp-install] %s\n", buf);
    fflush(stdout);
}

static void secure_zero(void *ptr, size_t len) {
    if (!ptr || len == 0) return;
    volatile unsigned char *p = (volatile unsigned char *)ptr;
    while (len--) *p++ = 0;
}

static bool ensure_dir(const char *path, mode_t mode) {
    struct stat st;
    if (stat(path, &st) == 0 && S_ISDIR(st.st_mode)) {
        chmod(path, mode);
        return true;
    }
    if (mkdir(path, mode) == 0) {
        chmod(path, mode);
        return true;
    }
    return errno == EEXIST;
}

static NSString *read_harness_token(const char *path) {
    if (!path || !path[0]) return nil;
    FILE *f = fopen(path, "r");
    if (!f) return nil;
    char raw[128] = {0};
    char hex[65] = {0};
    size_t nr = fread(raw, 1, sizeof(raw) - 1, f);
    fclose(f);
    size_t len = 0;
    for (size_t i = 0; i < nr && len < 64; i++) {
        char c = raw[i];
        if ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F')) {
            hex[len++] = c;
        }
    }
    hex[len] = '\0';
    secure_zero(raw, sizeof(raw));
    NSString *res = (len == 64) ? [NSString stringWithUTF8String:hex] : nil;
    secure_zero(hex, sizeof(hex));
    return res;
}

static bool sha256_file_hex(const char *path, char out_hex[65], size_t *out_size) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return false;
    CC_SHA256_CTX ctx;
    CC_SHA256_Init(&ctx);
    unsigned char buf[65536];
    ssize_t n;
    size_t total = 0;
    while ((n = read(fd, buf, sizeof(buf))) > 0) {
        CC_SHA256_Update(&ctx, buf, (CC_LONG)n);
        total += (size_t)n;
    }
    close(fd);
    if (n < 0) return false;
    unsigned char dig[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256_Final(dig, &ctx);
    for (int i = 0; i < CC_SHA256_DIGEST_LENGTH; i++) {
        snprintf(out_hex + i * 2, 3, "%02x", dig[i]);
    }
    out_hex[64] = '\0';
    if (out_size) *out_size = total;
    return true;
}

static bool download_asset(const char *url_str, const char *dst_path, mode_t file_mode,
                           NSString *token, double timeout_s) {
    NSURL *url = [NSURL URLWithString:[NSString stringWithUTF8String:url_str]];
    if (!url) return false;
    NSURLSessionConfiguration *cfg = [NSURLSessionConfiguration ephemeralSessionConfiguration];
    cfg.timeoutIntervalForRequest = timeout_s;
    cfg.timeoutIntervalForResource = timeout_s * 2.0;
    cfg.requestCachePolicy = NSURLRequestReloadIgnoringLocalCacheData;
    NSURLSession *sess = [NSURLSession sessionWithConfiguration:cfg];

    NSMutableURLRequest *req = [NSMutableURLRequest requestWithURL:url];
    req.HTTPMethod = @"GET";
    if (token.length > 0) {
        [req setValue:token forHTTPHeaderField:@"X-Harness-Token"];
    }

    __block bool ok = false;
    __block int http_code = 0;
    dispatch_semaphore_t sem = dispatch_semaphore_create(0);
    NSURLSessionDownloadTask *task = [sess downloadTaskWithRequest:req
                                                 completionHandler:^(NSURL *loc, NSURLResponse *resp, NSError *err) {
        if ([resp isKindOfClass:[NSHTTPURLResponse class]]) {
            http_code = (int)((NSHTTPURLResponse *)resp).statusCode;
        }
        if (!err && http_code == 200 && loc) {
            NSString *dst = [NSString stringWithUTF8String:dst_path];
            NSString *tmp = [dst stringByAppendingString:@".tmp"];
            NSFileManager *fm = [NSFileManager defaultManager];
            [fm removeItemAtPath:tmp error:nil];
            NSError *mvErr = nil;
            if ([fm moveItemAtURL:loc toURL:[NSURL fileURLWithPath:tmp] error:&mvErr]) {
                chmod(tmp.UTF8String, file_mode);
                if (rename(tmp.UTF8String, dst_path) == 0) {
                    chmod(dst_path, file_mode);
                    ok = true;
                } else {
                    unlink(tmp.UTF8String);
                }
            }
        }
        dispatch_semaphore_signal(sem);
    }];
    [task resume];
    dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, (int64_t)((timeout_s * 2.0 + 5.0) * NSEC_PER_SEC)));
    [sess invalidateAndCancel];
    if (!ok) {
        say("download failed url=%s http=%d", url_str, http_code);
    }
    return ok;
}

static int run_cmd_capture(char *const argv[], char *const envp[],
                           char *out_buf, size_t out_cap,
                           char *err_buf, size_t err_cap) {
    int out_pipe[2] = {-1, -1};
    int err_pipe[2] = {-1, -1};
    if (pipe(out_pipe) != 0) return -1;
    if (pipe(err_pipe) != 0) {
        close(out_pipe[0]); close(out_pipe[1]);
        return -1;
    }

    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_adddup2(&fa, out_pipe[1], STDOUT_FILENO);
    posix_spawn_file_actions_adddup2(&fa, err_pipe[1], STDERR_FILENO);
    posix_spawn_file_actions_addclose(&fa, out_pipe[0]);
    posix_spawn_file_actions_addclose(&fa, out_pipe[1]);
    posix_spawn_file_actions_addclose(&fa, err_pipe[0]);
    posix_spawn_file_actions_addclose(&fa, err_pipe[1]);

    pid_t pid = -1;
    int sp = posix_spawn(&pid, argv[0], &fa, NULL, argv, envp ? envp : environ);
    posix_spawn_file_actions_destroy(&fa);
    close(out_pipe[1]);
    close(err_pipe[1]);

    if (sp != 0) {
        close(out_pipe[0]);
        close(err_pipe[0]);
        say("posix_spawn(%s) failed errno=%d (%s)", argv[0], sp, strerror(sp));
        return -sp;
    }

    // Drain stdout and stderr concurrently using select() to avoid pipe deadlocks
    size_t out_len = 0, err_len = 0;
    if (out_buf && out_cap > 0) out_buf[0] = '\0';
    if (err_buf && err_cap > 0) err_buf[0] = '\0';

    int open_fds = 2;
    while (open_fds > 0) {
        fd_set rfds;
        FD_ZERO(&rfds);
        int maxfd = -1;
        if (out_pipe[0] >= 0) { FD_SET(out_pipe[0], &rfds); if (out_pipe[0] > maxfd) maxfd = out_pipe[0]; }
        if (err_pipe[0] >= 0) { FD_SET(err_pipe[0], &rfds); if (err_pipe[0] > maxfd) maxfd = err_pipe[0]; }
        struct timeval tv = { .tv_sec = 60, .tv_usec = 0 };
        int sel = select(maxfd + 1, &rfds, NULL, NULL, &tv);
        if (sel <= 0) {
            if (sel < 0 && errno == EINTR) continue;
            break;
        }
        char tmp[4096];
        if (out_pipe[0] >= 0 && FD_ISSET(out_pipe[0], &rfds)) {
            ssize_t n = read(out_pipe[0], tmp, sizeof(tmp));
            if (n <= 0) { close(out_pipe[0]); out_pipe[0] = -1; open_fds--; }
            else if (out_buf && out_len + 1 < out_cap) {
                size_t take = (size_t)n;
                if (out_len + take >= out_cap) take = out_cap - 1 - out_len;
                memcpy(out_buf + out_len, tmp, take);
                out_len += take;
                out_buf[out_len] = '\0';
            }
        }
        if (err_pipe[0] >= 0 && FD_ISSET(err_pipe[0], &rfds)) {
            ssize_t n = read(err_pipe[0], tmp, sizeof(tmp));
            if (n <= 0) { close(err_pipe[0]); err_pipe[0] = -1; open_fds--; }
            else if (err_buf && err_len + 1 < err_cap) {
                size_t take = (size_t)n;
                if (err_len + take >= err_cap) take = err_cap - 1 - err_len;
                memcpy(err_buf + err_len, tmp, take);
                err_len += take;
                err_buf[err_len] = '\0';
            }
        }
    }
    if (out_pipe[0] >= 0) close(out_pipe[0]);
    if (err_pipe[0] >= 0) close(err_pipe[0]);

    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    if (WIFSIGNALED(status)) return 128 + WTERMSIG(status);
    return -1;
}

static bool find_trollstorehelper(char out_path[PATH_MAX]) {
    const char *base = "/private/var/containers/Bundle/Application";
    DIR *d = opendir(base);
    if (!d) return false;
    struct dirent *de;
    bool found = false;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] == '.') continue;
        char cand[PATH_MAX];
        snprintf(cand, sizeof(cand), "%s/%s/TrollStore.app/trollstorehelper", base, de->d_name);
        if (access(cand, X_OK) == 0) {
            strncpy(out_path, cand, PATH_MAX - 1);
            out_path[PATH_MAX - 1] = '\0';
            found = true;
            break;
        }
    }
    closedir(d);
    return found;
}

static uint32_t read_le32(const unsigned char *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint16_t read_le16(const unsigned char *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

// Inspects stored or deflated? For quick zero-dep verification on IPA, checks Mach-O buffer directly.
static int inspect_macho_cryptid(const unsigned char *buf, size_t len) {
    if (len < 32) return -1;
    uint32_t magic = read_le32(buf);
    if (magic != 0xFEEDFACFu) return -1; // MH_MAGIC_64
    uint32_t ncmds = read_le32(buf + 16);
    size_t off = 32;
    for (uint32_t i = 0; i < ncmds && off + 8 <= len; i++) {
        uint32_t cmd = read_le32(buf + off);
        uint32_t cmdsize = read_le32(buf + off + 4);
        if (cmdsize < 8 || off + cmdsize > len) break;
        if (cmd == 0x2Cu && cmdsize >= 20) { // LC_ENCRYPTION_INFO_64
            return (int)read_le32(buf + off + 16);
        }
        off += cmdsize;
    }
    return -1;
}

// Uses zlib (libz) to inspect main Mach-O cryptid directly inside an IPA zip without unzip binary
#include <zlib.h>

static int inspect_ipa_cryptid(const char *ipa_path, char out_entry[256]) {
    if (out_entry) out_entry[0] = '\0';
    NSData *zip = [NSData dataWithContentsOfFile:[NSString stringWithUTF8String:ipa_path]];
    if (!zip || zip.length < 30) return -1;
    const unsigned char *b = (const unsigned char *)zip.bytes;
    size_t n = zip.length;

    // Locate EOCD
    size_t eocd = 0;
    bool found_eocd = false;
    size_t min_off = (n > 65557) ? (n - 65557) : 0;
    for (size_t i = n - 22; ; i--) {
        if (read_le32(b + i) == 0x06054b50u) {
            eocd = i;
            found_eocd = true;
            break;
        }
        if (i == min_off) break;
    }
    if (!found_eocd) return -1;

    uint16_t entries = read_le16(b + eocd + 10);
    uint32_t cd_off = read_le32(b + eocd + 16);
    size_t pos = cd_off;
    for (uint16_t e = 0; e < entries && pos + 46 <= n; e++) {
        if (read_le32(b + pos) != 0x02014b50u) break;
        uint16_t method = read_le16(b + pos + 10);
        uint32_t csize = read_le32(b + pos + 20);
        uint32_t usize = read_le32(b + pos + 24);
        uint16_t nlen = read_le16(b + pos + 28);
        uint16_t xlen = read_le16(b + pos + 30);
        uint16_t clen = read_le16(b + pos + 32);
        uint32_t lhoff = read_le32(b + pos + 42);
        if (pos + 46 + nlen + xlen + clen > n) break;

        // Candidate: Payload/<App>.app/<Exec> (depth 2 slashes, no extension, usize >= 4096)
        char name[256];
        size_t copy_n = (nlen < sizeof(name) - 1) ? nlen : (sizeof(name) - 1);
        memcpy(name, b + pos + 46, copy_n);
        name[copy_n] = '\0';
        pos += 46 + nlen + xlen + clen;

        if (strncmp(name, "Payload/", 8) != 0 || usize < 4096) continue;
        const char *app_slash = strstr(name + 8, ".app/");
        if (!app_slash) continue;
        const char *leaf = app_slash + 5;
        if (!leaf[0] || strchr(leaf, '/') != NULL || strchr(leaf, '.') != NULL) continue;

        if (lhoff + 30 > n || read_le32(b + lhoff) != 0x04034b50u) continue;
        uint16_t lh_nlen = read_le16(b + lhoff + 26);
        uint16_t lh_xlen = read_le16(b + lhoff + 28);
        size_t data_off = (size_t)lhoff + 30 + lh_nlen + lh_xlen;
        if (data_off + csize > n) continue;

        unsigned char hdr[65536];
        size_t hdr_len = 0;
        if (method == 0) {
            hdr_len = (csize < sizeof(hdr)) ? csize : sizeof(hdr);
            memcpy(hdr, b + data_off, hdr_len);
        } else if (method == 8) {
            z_stream zs;
            memset(&zs, 0, sizeof(zs));
            if (inflateInit2(&zs, -MAX_WBITS) == Z_OK) {
                zs.next_in = (Bytef *)(b + data_off);
                zs.avail_in = (uInt)csize;
                zs.next_out = hdr;
                zs.avail_out = (uInt)sizeof(hdr);
                int zr = inflate(&zs, Z_SYNC_FLUSH);
                if (zr == Z_OK || zr == Z_STREAM_END) {
                    hdr_len = sizeof(hdr) - zs.avail_out;
                }
                inflateEnd(&zs);
            }
        }
        int cid = inspect_macho_cryptid(hdr, hdr_len);
        if (cid >= 0) {
            if (out_entry) {
                strncpy(out_entry, name, 255);
                out_entry[255] = '\0';
            }
            return cid;
        }
    }
    return -1;
}

static bool has_any_model(void) {
    DIR *d = opendir(kModelDir);
    if (!d) return false;
    struct dirent *de;
    bool ok = false;
    while ((de = readdir(d)) != NULL) {
        size_t l = strlen(de->d_name);
        if (l > 4 && strcmp(de->d_name + l - 4, ".bin") == 0) {
            ok = true;
            break;
        }
    }
    closedir(d);
    return ok;
}

static bool copy_file_owned(const char *src, const char *dst, uid_t uid, gid_t gid, mode_t mode) {
    if (!src || !dst || !src[0] || !dst[0]) return false;
    char tmp[PATH_MAX];
    snprintf(tmp, sizeof(tmp), "%s.tmp.%d", dst, (int)getpid());
    int in_fd = open(src, O_RDONLY);
    if (in_fd < 0) return false;
    int out_fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, mode);
    if (out_fd < 0) {
        close(in_fd);
        return false;
    }
    unsigned char buf[65536];
    bool ok = true;
    for (;;) {
        ssize_t r = read(in_fd, buf, sizeof(buf));
        if (r < 0) {
            if (errno == EINTR) continue;
            ok = false;
            break;
        }
        if (r == 0) break;
        ssize_t off = 0;
        while (off < r) {
            ssize_t w = write(out_fd, buf + off, (size_t)(r - off));
            if (w < 0) {
                if (errno == EINTR) continue;
                ok = false;
                break;
            }
            off += w;
        }
        if (!ok) break;
    }
    if (ok) {
        (void)fchown(out_fd, uid, gid);
        (void)fchmod(out_fd, mode);
    }
    close(out_fd);
    close(in_fd);
    if (!ok) {
        unlink(tmp);
        return false;
    }
    if (rename(tmp, dst) != 0) {
        unlink(tmp);
        return false;
    }
    (void)chown(dst, uid, gid);
    (void)chmod(dst, mode);
    return true;
}

static bool find_ldid_binary(char out[PATH_MAX]) {
    const char *base = "/private/var/containers/Bundle/Application";
    const char *apps[2] = { "TrollStore.app/ldid", "TrollFools.app/ldid" };
    DIR *d = opendir(base);
    if (!d) return false;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] == '.') continue;
        for (int k = 0; k < 2; k++) {
            char cand[PATH_MAX];
            snprintf(cand, sizeof(cand), "%s/%s/%s", base, de->d_name, apps[k]);
            if (access(cand, X_OK) == 0) {
                strlcpy(out, cand, PATH_MAX);
                closedir(d);
                return true;
            }
        }
    }
    closedir(d);
    return false;
}

static bool is_valid_model_filename(const char *name) {
    if (!name || !name[0]) return false;
    size_t len = strlen(name);
    if (len < 5 || len > 128) return false;
    if (strcmp(name + len - 4, ".bin") != 0) return false;
    if (strstr(name, "..") != NULL) return false;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)name[i];
        bool ok = ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                   (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-');
        if (!ok) return false;
    }
    return true;
}

static bool extract_expected_model_sha(const char *name, char out_hex[65]) {
    /* Expected unfairplay naming: <8hex>-<8hex>-<64hex>.bin (total 86 chars) */
    if (!name || strlen(name) != 86) return false;
    if (name[8] != '-' || name[17] != '-' || strcmp(name + 82, ".bin") != 0) return false;
    for (int i = 0; i < 64; i++) {
        char c = name[18 + i];
        bool hex = ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'));
        if (!hex) return false;
        out_hex[i] = c;
    }
    out_hex[64] = '\0';
    return true;
}

static int count_models_in_dir(const char *dir_path) {
    DIR *d = opendir(dir_path);
    if (!d) return 0;
    int cnt = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (!is_valid_model_filename(de->d_name)) continue;
        char full[PATH_MAX];
        snprintf(full, sizeof(full), "%s/%s", dir_path, de->d_name);
        struct stat st;
        if (stat(full, &st) == 0 && S_ISREG(st.st_mode) && st.st_size >= 128) {
            cnt++;
        }
    }
    closedir(d);
    return cnt;
}

static int sync_models_from_local_dir(const char *src_dir, const char *dst_dir, uid_t uid, gid_t gid,
                                      char *sel_summary, size_t sel_cap) {
    if (sel_summary && sel_cap > 0) sel_summary[0] = '\0';
    DIR *d = opendir(src_dir);
    if (!d) return 0;
    int ok_cnt = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (!is_valid_model_filename(de->d_name)) continue;
        char src_p[PATH_MAX], dst_p[PATH_MAX];
        snprintf(src_p, sizeof(src_p), "%s/%s", src_dir, de->d_name);
        snprintf(dst_p, sizeof(dst_p), "%s/%s", dst_dir, de->d_name);

        char src_hex[65] = {0}, dst_hex[65] = {0}, exp_hex[65] = {0};
        size_t src_sz = 0, dst_sz = 0;
        if (!sha256_file_hex(src_p, src_hex, &src_sz) || src_sz < 128) continue;
        if (extract_expected_model_sha(de->d_name, exp_hex) && strcasecmp(src_hex, exp_hex) != 0) {
            say("skip corrupt model %s (sha mismatch)", de->d_name);
            continue;
        }
        bool synced = false;
        if (sha256_file_hex(dst_p, dst_hex, &dst_sz) && strcasecmp(dst_hex, src_hex) == 0) {
            (void)chown(dst_p, uid, gid);
            chmod(dst_p, 0600);
            synced = true;
        } else if (copy_file_owned(src_p, dst_p, uid, gid, 0600)) {
            if (sha256_file_hex(dst_p, dst_hex, &dst_sz) && strcasecmp(dst_hex, src_hex) == 0) {
                synced = true;
            } else {
                unlink(dst_p);
            }
        }
        if (synced) {
            ok_cnt++;
            if (sel_summary && sel_cap > 0) {
                size_t used = strlen(sel_summary);
                char tag[12];
                size_t tlen = strlen(de->d_name);
                if (tlen > 8) tlen = 8;
                memcpy(tag, de->d_name, tlen);
                tag[tlen] = '\0';
                if (used + tlen + 4 < sel_cap) {
                    snprintf(sel_summary + used, sel_cap - used, "%s%s", used > 0 ? ", " : "", tag);
                }
            }
        }
    }
    closedir(d);
    return ok_cnt;
}

static NSData *download_asset_data(const char *url_str, NSString *token, double timeout_s, int *out_http) {
    if (out_http) *out_http = 0;
    NSURL *url = [NSURL URLWithString:[NSString stringWithUTF8String:url_str]];
    if (!url) return nil;
    NSMutableURLRequest *req = [NSMutableURLRequest requestWithURL:url];
    req.HTTPMethod = @"GET";
    req.timeoutInterval = timeout_s;
    if (token.length > 0) [req setValue:token forHTTPHeaderField:@"X-Harness-Token"];
    NSURLSessionConfiguration *cfg = [NSURLSessionConfiguration ephemeralSessionConfiguration];
    cfg.timeoutIntervalForRequest = timeout_s;
    cfg.timeoutIntervalForResource = timeout_s * 2.0;
    NSURLSession *sess = [NSURLSession sessionWithConfiguration:cfg];
    dispatch_semaphore_t sem = dispatch_semaphore_create(0);
    __block NSData *result = nil;
    __block int http_code = 0;
    NSURLSessionDataTask *task = [sess dataTaskWithRequest:req completionHandler:^(NSData *data, NSURLResponse *resp, NSError *err) {
        if ([resp isKindOfClass:[NSHTTPURLResponse class]]) {
            http_code = (int)((NSHTTPURLResponse *)resp).statusCode;
        }
        if (!err && http_code == 200 && data.length > 0) {
            result = data;
        }
        dispatch_semaphore_signal(sem);
    }];
    [task resume];
    dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, (int64_t)((timeout_s * 2.0 + 3.0) * NSEC_PER_SEC)));
    [sess invalidateAndCancel];
    if (out_http) *out_http = http_code;
    return result;
}

static int sync_remote_models(const char *base_url, NSString *tok) {
    if (!base_url || !base_url[0]) return 0;
    int synced = 0;
    char url[512];
    snprintf(url, sizeof(url), "%s/ufp_models.json", base_url);
    int http = 0;
    NSData *manifestData = download_asset_data(url, tok, 10.0, &http);
    if (manifestData && http == 200) {
        id parsed = [NSJSONSerialization JSONObjectWithData:manifestData options:0 error:nil];
        NSArray *models = [parsed isKindOfClass:[NSDictionary class]] ? ((NSDictionary *)parsed)[@"models"] : nil;
        if ([models isKindOfClass:[NSArray class]]) {
            for (id item in models) {
                if (![item isKindOfClass:[NSDictionary class]]) continue;
                NSString *nameObj = item[@"name"];
                NSString *shaObj = item[@"sha256"];
                if (![nameObj isKindOfClass:[NSString class]]) continue;
                const char *fname = nameObj.UTF8String;
                if (!is_valid_model_filename(fname)) continue;
                const char *want_sha = ([shaObj isKindOfClass:[NSString class]] && shaObj.length == 64) ? shaObj.UTF8String : NULL;
                char exp_from_name[65] = {0};
                if (!want_sha && extract_expected_model_sha(fname, exp_from_name)) want_sha = exp_from_name;

                char dst_p[PATH_MAX];
                snprintf(dst_p, sizeof(dst_p), "%s/%s", kModelDir, fname);
                char cur_hex[65] = {0};
                size_t cur_sz = 0;
                if (sha256_file_hex(dst_p, cur_hex, &cur_sz) && cur_sz >= 128 &&
                    (!want_sha || strcasecmp(cur_hex, want_sha) == 0)) {
                    (void)chown(dst_p, 0, 0);
                    chmod(dst_p, 0600);
                    synced++;
                    continue;
                }
                char murl[640];
                snprintf(murl, sizeof(murl), "%s/ufp_model/%s", base_url, fname);
                if (download_asset(murl, dst_p, 0600, tok, 20.0)) {
                    if (sha256_file_hex(dst_p, cur_hex, &cur_sz) && cur_sz >= 128 &&
                        (!want_sha || strcasecmp(cur_hex, want_sha) == 0)) {
                        (void)chown(dst_p, 0, 0);
                        chmod(dst_p, 0600);
                        synced++;
                        say("staged remote model -> %.8s (size=%zu mode=0600 root:wheel sha256=OK)", fname, cur_sz);
                    } else {
                        unlink(dst_p);
                        say("remote model %.8s sha256 mismatch -> removed", fname);
                    }
                }
            }
            return synced;
        }
    }
    /* Legacy fallback: single /asset/ufp_model only if no models exist locally yet */
    if (count_models_in_dir(kModelDir) == 0) {
        char tmp_dst[PATH_MAX];
        snprintf(tmp_dst, sizeof(tmp_dst), "%s/.legacy_model_download.tmp", kModelDir);
        snprintf(url, sizeof(url), "%s/ufp_model", base_url);
        if (download_asset(url, tmp_dst, 0600, tok, 20.0)) {
            char cur_hex[65] = {0};
            size_t cur_sz = 0;
            if (sha256_file_hex(tmp_dst, cur_hex, &cur_sz) && cur_sz >= 128) {
                char final_dst[PATH_MAX];
                snprintf(final_dst, sizeof(final_dst), "%s/legacy-00000000-%s.bin", kModelDir, cur_hex);
                if (rename(tmp_dst, final_dst) == 0) {
                    (void)chown(final_dst, 0, 0);
                    chmod(final_dst, 0600);
                    synced++;
                    say("staged legacy model -> legacy-00000000 (size=%zu mode=0600)", cur_sz);
                } else {
                    unlink(tmp_dst);
                }
            } else {
                unlink(tmp_dst);
            }
        }
    }
    return synced;
}

static void mirror_installd_ufp_assets(void) {
    /* _installd (uid=33, gid=33) owns /private/var/installd/Library/Caches.
     * Place dedicated uid=33 copies with strict 0700/0600 on all models so both:
     * 1) unfairplay's strict (mode & 0077 == 0) check passes inside installd for every account model, AND
     * 2) root's /private/var/ufp/model stays 0700/0600 root:wheel for ufp_install selftest. */
    const uid_t instUid = 33;
    const gid_t instGid = 33;
    const char *parents[] = {
        "/private/var/installd",
        "/private/var/installd/Library",
        "/private/var/installd/Library/Caches",
    };
    for (size_t i = 0; i < sizeof(parents) / sizeof(parents[0]); i++) {
        struct stat st;
        if (stat(parents[i], &st) != 0) {
            if (mkdir(parents[i], 0755) == 0) {
                (void)chown(parents[i], instUid, instGid);
                (void)chmod(parents[i], 0755);
            }
        }
    }
    const char *rootDir  = "/private/var/installd/Library/Caches/hakios_ufp";
    const char *binDir   = "/private/var/installd/Library/Caches/hakios_ufp/bin";
    const char *modelDir = "/private/var/installd/Library/Caches/hakios_ufp/model";
    const char *tmpDir   = "/private/var/installd/Library/Caches/hakios_ufp/tmp";
    const char *ufpDst   = "/private/var/installd/Library/Caches/hakios_ufp/bin/unfairplay";
    const char *ldidDst  = "/private/var/installd/Library/Caches/hakios_ufp/bin/ldid";

    ensure_dir(rootDir, 0700);
    (void)chown(rootDir, instUid, instGid);
    chmod(rootDir, 0700);

    ensure_dir(binDir, 0755);
    (void)chown(binDir, instUid, instGid);
    chmod(binDir, 0755);

    ensure_dir(modelDir, 0700);
    (void)chown(modelDir, instUid, instGid);
    chmod(modelDir, 0700);

    ensure_dir(tmpDir, 0700);
    (void)chown(tmpDir, instUid, instGid);
    chmod(tmpDir, 0700);

    char cur_hex[65] = {0};
    size_t cur_sz = 0;

    bool m_bin_ok = false;
    if (sha256_file_hex(ufpDst, cur_hex, &cur_sz) && strcasecmp(cur_hex, kUnfairPlaySha) == 0) {
        (void)chown(ufpDst, instUid, instGid);
        chmod(ufpDst, 0755);
        m_bin_ok = true;
    } else if (access(kUnfairPlayBin, R_OK) == 0 && copy_file_owned(kUnfairPlayBin, ufpDst, instUid, instGid, 0755)) {
        m_bin_ok = (sha256_file_hex(ufpDst, cur_hex, &cur_sz) && strcasecmp(cur_hex, kUnfairPlaySha) == 0);
    }

    char sel_list[256] = {0};
    int mirrored_models = sync_models_from_local_dir(kModelDir, modelDir, instUid, instGid, sel_list, sizeof(sel_list));

    bool m_ldid_ok = false;
    char ldidSrc[PATH_MAX] = {0};
    if (access(ldidDst, X_OK) == 0) {
        (void)chown(ldidDst, instUid, instGid);
        chmod(ldidDst, 0755);
        m_ldid_ok = true;
    } else if (find_ldid_binary(ldidSrc) && copy_file_owned(ldidSrc, ldidDst, instUid, instGid, 0755)) {
        m_ldid_ok = (access(ldidDst, X_OK) == 0);
    }

    say("installd_mirror(/var/installd/Library/Caches/hakios_ufp uid=33): bin=%d ldid=%d mirrored %d models: %s",
        m_bin_ok ? 1 : 0, m_ldid_ok ? 1 : 0, mirrored_models, sel_list[0] ? sel_list : "none");
}

static int cmd_stage(const char *base_url, const char *token_file) {
    ensure_dir(kUfpRoot, 0755);
    chmod(kUfpRoot, 0755);
    ensure_dir(kBinDir, 0755);
    chmod(kBinDir, 0755);
    ensure_dir(kModelDir, 0700);
    (void)chown(kModelDir, 0, 0);
    chmod(kModelDir, 0700);
    ensure_dir(kTestDir, 0700);
    (void)chown(kTestDir, 0, 0);
    chmod(kTestDir, 0700);
    ensure_dir(kInboxDir, 0755);
    ensure_dir(kDoneDir, 0755);

    NSString *tok = read_harness_token(token_file);
    const char *ipa_dst = "/private/var/ufp/test/Calculator_min.ipa";

    char cur_hex[65] = {0};
    size_t cur_sz = 0;

    bool bin_ok = false;
    if (sha256_file_hex(kUnfairPlayBin, cur_hex, &cur_sz) && strcasecmp(cur_hex, kUnfairPlaySha) == 0) {
        chmod(kUnfairPlayBin, 0755);
        bin_ok = true;
        say("unfairplay already staged persistently (size=%zu mode=0755)", cur_sz);
    } else if (base_url && base_url[0]) {
        char url[512];
        snprintf(url, sizeof(url), "%s/unfairplay", base_url);
        if (download_asset(url, kUnfairPlayBin, 0755, tok, 45.0)) {
            if (sha256_file_hex(kUnfairPlayBin, cur_hex, &cur_sz) && strcasecmp(cur_hex, kUnfairPlaySha) == 0) {
                chmod(kUnfairPlayBin, 0755);
                bin_ok = true;
                say("staged unfairplay -> %s (size=%zu mode=0755 sha256=OK)", kUnfairPlayBin, cur_sz);
            } else {
                unlink(kUnfairPlayBin);
                say("unfairplay sha256 mismatch (got %.16s) -> removed", cur_hex);
            }
        }
    }

    /* 1) Sync any bundled models from bootstrap /redwood/ufp/model/*.bin (additive, never deletes existing) */
    char boot_sels[256] = {0};
    int boot_synced = sync_models_from_local_dir("/redwood/ufp/model", kModelDir, 0, 0, boot_sels, sizeof(boot_sels));
    if (boot_synced > 0) {
        say("synced %d bootstrap models (/redwood/ufp/model -> %s): %s", boot_synced, kModelDir, boot_sels);
    }
    /* 2) Sync any models served by host harness 18120 (/asset/ufp_models.json, additive) */
    (void)sync_remote_models(base_url, tok);

    int total_models = count_models_in_dir(kModelDir);
    bool model_ok = (total_models > 0);
    say("persistent models in %s: count=%d", kModelDir, total_models);

    if (bin_ok && model_ok) {
        mirror_installd_ufp_assets();
    }

    bool ipa_ok = false;
    if (access(ipa_dst, R_OK) == 0 && sha256_file_hex(ipa_dst, cur_hex, &cur_sz) && cur_sz > 1000000) {
        ipa_ok = true;
        say("test ipa already present (size=%zu)", cur_sz);
    } else if (base_url && base_url[0]) {
        char url[512];
        snprintf(url, sizeof(url), "%s/ufp_test_ipa", base_url);
        if (download_asset(url, ipa_dst, 0644, tok, 30.0)) {
            if (sha256_file_hex(ipa_dst, cur_hex, &cur_sz) && cur_sz > 1000000) {
                ipa_ok = true;
                say("staged test ipa -> %s (size=%zu)", ipa_dst, cur_sz);
            }
        }
    }
    say("stage summary: bin_ok=%d model_ok=%d ipa_ok=%d", bin_ok ? 1 : 0, model_ok ? 1 : 0, ipa_ok ? 1 : 0);
    return (bin_ok && model_ok) ? 0 : 1;
}

static int run_unfairplay_decrypt(const char *in_ipa, const char *out_ipa, bool *out_verified) {
    if (out_verified) *out_verified = false;
    char *envp[] = {
        "HOME=/private/var/ufp",
        "TMPDIR=/private/var/ufp/test",
        "PATH=/redwood/bin:/usr/bin:/bin",
        NULL
    };
    char *argv[] = {
        (char *)kUnfairPlayBin,
        "decrypt",
        "--input", (char *)in_ipa,
        "--model", (char *)kModelDir,
        "--output", (char *)out_ipa,
        "--strip-account-data",
        "--force",
        NULL
    };
    char out_buf[8192];
    char err_buf[4096];
    int rc = run_cmd_capture(argv, envp, out_buf, sizeof(out_buf), err_buf, sizeof(err_buf));
    bool pv = (strstr(out_buf, "\"PlaintextVerified\": true") != NULL ||
               strstr(out_buf, "\"plaintext_verified\": true") != NULL);
    if (out_verified) *out_verified = pv;
    say("unfairplay decrypt rc=%d plaintext_verified=%d out_len=%zu err_len=%zu",
        rc, pv ? 1 : 0, strlen(out_buf), strlen(err_buf));
    if (rc != 0 && err_buf[0]) {
        say("unfairplay stderr: %.240s", err_buf);
    }
    return rc;
}

static int cmd_install_ipa(const char *in_ipa, bool do_troll_install) {
    char entry[256] = {0};
    int cid_before = inspect_ipa_cryptid(in_ipa, entry);
    say("inspect input=%s entry=%s cryptid=%d", in_ipa, entry[0] ? entry : "unknown", cid_before);

    char work_ipa[PATH_MAX];
    if (cid_before > 0) {
        if (!has_any_model()) {
            say("ERROR: encrypted IPA (cryptid=%d) but no model in %s", cid_before, kModelDir);
            return 2;
        }
        snprintf(work_ipa, sizeof(work_ipa), "%s/ufp_plain_%d.ipa", kTestDir, (int)getpid());
        bool pv = false;
        int rc = run_unfairplay_decrypt(in_ipa, work_ipa, &pv);
        if (rc != 0 || !pv) {
            say("ERROR: unfairplay decrypt failed rc=%d pv=%d", rc, pv ? 1 : 0);
            unlink(work_ipa);
            return 3;
        }
        int cid_after = inspect_ipa_cryptid(work_ipa, entry);
        say("post-decrypt cryptid=%d (expected 0)", cid_after);
        if (cid_after != 0) {
            say("ERROR: output cryptid=%d != 0", cid_after);
            unlink(work_ipa);
            return 4;
        }
    } else {
        strncpy(work_ipa, in_ipa, sizeof(work_ipa) - 1);
        work_ipa[sizeof(work_ipa) - 1] = '\0';
    }

    if (!do_troll_install) {
        say("converted plaintext IPA ready at %s", work_ipa);
        return 0;
    }

    char helper[PATH_MAX];
    if (!find_trollstorehelper(helper)) {
        say("ERROR: trollstorehelper not found");
        return 5;
    }
    char *argv[] = { helper, "install", "custom", work_ipa, NULL };
    char out_buf[4096], err_buf[4096];
    int rc = run_cmd_capture(argv, environ, out_buf, sizeof(out_buf), err_buf, sizeof(err_buf));
    say("trollstorehelper install rc=%d out=%.180s err=%.180s", rc, out_buf, err_buf);
    if (cid_before > 0) unlink(work_ipa);
    return rc;
}

static void write_le16(unsigned char *p, uint16_t v) {
    p[0] = (unsigned char)(v & 0xFFu);
    p[1] = (unsigned char)((v >> 8) & 0xFFu);
}

static void write_le32(unsigned char *p, uint32_t v) {
    p[0] = (unsigned char)(v & 0xFFu);
    p[1] = (unsigned char)((v >> 8) & 0xFFu);
    p[2] = (unsigned char)((v >> 16) & 0xFFu);
    p[3] = (unsigned char)((v >> 24) & 0xFFu);
}

// Appends Payload/<App>.app/SC_Info/<Exec>.sinf as an uncompressed store entry into a copy of in_ipa
static bool inject_sinf_into_ipa(const char *in_ipa, const char *sinf_path, const char *out_ipa) {
    NSData *zipData = [NSData dataWithContentsOfFile:[NSString stringWithUTF8String:in_ipa]];
    NSData *sinfData = [NSData dataWithContentsOfFile:[NSString stringWithUTF8String:sinf_path]];
    if (!zipData || zipData.length < 30 || !sinfData || sinfData.length == 0) {
        return false;
    }
    char execEntry[256] = {0};
    if (inspect_ipa_cryptid(in_ipa, execEntry) < 0 || execEntry[0] == '\0') {
        say("sinf-inject: failed to locate main Mach-O entry in %s", in_ipa);
        return false;
    }
    const char *appSlash = strstr(execEntry, ".app/");
    if (!appSlash) return false;
    size_t appDirLen = (size_t)((appSlash + 5) - execEntry);
    const char *execName = appSlash + 5;
    char sinfEntryName[320];
    snprintf(sinfEntryName, sizeof(sinfEntryName), "%.*sSC_Info/%s.sinf", (int)appDirLen, execEntry, execName);

    const unsigned char *b = (const unsigned char *)zipData.bytes;
    size_t n = zipData.length;
    size_t eocd = 0;
    bool found_eocd = false;
    size_t min_off = (n > 65557) ? (n - 65557) : 0;
    for (size_t i = n - 22; ; i--) {
        if (read_le32(b + i) == 0x06054b50u) {
            eocd = i;
            found_eocd = true;
            break;
        }
        if (i == min_off) break;
    }
    if (!found_eocd) return false;

    uint16_t entries = read_le16(b + eocd + 10);
    uint32_t cd_size = read_le32(b + eocd + 12);
    uint32_t cd_off = read_le32(b + eocd + 16);
    if ((size_t)cd_off + (size_t)cd_size > eocd) return false;

    // Check if entry already exists
    size_t pos = cd_off;
    size_t sinfNameLen = strlen(sinfEntryName);
    for (uint16_t e = 0; e < entries && pos + 46 <= (size_t)cd_off + (size_t)cd_size; e++) {
        if (read_le32(b + pos) != 0x02014b50u) break;
        uint16_t nlen = read_le16(b + pos + 28);
        uint16_t xlen = read_le16(b + pos + 30);
        uint16_t clen = read_le16(b + pos + 32);
        if (nlen == sinfNameLen && memcmp(b + pos + 46, sinfEntryName, sinfNameLen) == 0) {
            say("sinf-inject: %s already present in IPA", sinfEntryName);
            return [zipData writeToFile:[NSString stringWithUTF8String:out_ipa] atomically:YES];
        }
        pos += 46 + nlen + xlen + clen;
    }

    uint32_t crc = (uint32_t)crc32(0L, (const Bytef *)sinfData.bytes, (uInt)sinfData.length);
    uint32_t slen = (uint32_t)sinfData.length;
    uint32_t newLfhOff = cd_off;

    unsigned char lfh[30];
    memset(lfh, 0, sizeof(lfh));
    write_le32(lfh + 0, 0x04034b50u);
    write_le16(lfh + 4, 20);
    write_le32(lfh + 14, crc);
    write_le32(lfh + 18, slen);
    write_le32(lfh + 22, slen);
    write_le16(lfh + 26, (uint16_t)sinfNameLen);

    unsigned char cdh[46];
    memset(cdh, 0, sizeof(cdh));
    write_le32(cdh + 0, 0x02014b50u);
    write_le16(cdh + 4, 20);
    write_le16(cdh + 6, 20);
    write_le32(cdh + 16, crc);
    write_le32(cdh + 20, slen);
    write_le32(cdh + 24, slen);
    write_le16(cdh + 28, (uint16_t)sinfNameLen);
    write_le32(cdh + 42, newLfhOff);

    uint32_t newCdOff = cd_off + 30u + (uint32_t)sinfNameLen + slen;
    uint32_t newCdSize = cd_size + 46u + (uint32_t)sinfNameLen;
    unsigned char newEocd[22];
    memset(newEocd, 0, sizeof(newEocd));
    write_le32(newEocd + 0, 0x06054b50u);
    write_le16(newEocd + 8, (uint16_t)(entries + 1));
    write_le16(newEocd + 10, (uint16_t)(entries + 1));
    write_le32(newEocd + 12, newCdSize);
    write_le32(newEocd + 16, newCdOff);

    NSMutableData *outData = [NSMutableData dataWithCapacity:n + 76 + 2 * sinfNameLen + slen];
    [outData appendBytes:b length:cd_off];
    [outData appendBytes:lfh length:sizeof(lfh)];
    [outData appendBytes:sinfEntryName length:sinfNameLen];
    [outData appendData:sinfData];
    [outData appendBytes:b + cd_off length:cd_size];
    [outData appendBytes:cdh length:sizeof(cdh)];
    [outData appendBytes:sinfEntryName length:sinfNameLen];
    [outData appendBytes:newEocd length:sizeof(newEocd)];

    BOOL wr = [outData writeToFile:[NSString stringWithUTF8String:out_ipa] atomically:YES];
    if (wr) {
        say("sinf-inject: injected %s (%u B) -> %s", sinfEntryName, slen, out_ipa);
    }
    return wr ? true : false;
}

static pid_t find_pid_by_exec_name(const char *name) {
    if (!name || !name[0]) return -1;
    int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_ALL, 0 };
    size_t sz = 0;
    if (sysctl(mib, 4, NULL, &sz, NULL, 0) != 0 || sz == 0) return -1;
    struct kinfo_proc *procs = (struct kinfo_proc *)malloc(sz);
    if (!procs) return -1;
    pid_t found = -1;
    if (sysctl(mib, 4, procs, &sz, NULL, 0) == 0) {
        size_t cnt = sz / sizeof(struct kinfo_proc);
        for (size_t i = 0; i < cnt; i++) {
            if (strncmp(procs[i].kp_proc.p_comm, name, MAXCOMLEN) == 0) {
                found = procs[i].kp_proc.p_pid;
                break;
            }
        }
    }
    free(procs);
    return found;
}

static int cmd_install_staged(const char *manifest_path) {
    NSData *raw = [NSData dataWithContentsOfFile:[NSString stringWithUTF8String:manifest_path]];
    if (!raw || raw.length == 0) {
        say("install-staged: manifest not found (%s); nothing staged to install", manifest_path);
        return 0;
    }
    id obj = [NSJSONSerialization JSONObjectWithData:raw options:0 error:nil];
    if (![obj isKindOfClass:[NSDictionary class]]) {
        say("install-staged: invalid manifest JSON");
        return 1;
    }
    NSDictionary *m = (NSDictionary *)obj;
    NSString *ipaPath = [m[@"ipa_path"] isKindOfClass:[NSString class]] ? m[@"ipa_path"] : nil;
    NSString *sinfPath = [m[@"sinf_path"] isKindOfClass:[NSString class]] ? m[@"sinf_path"] : nil;
    NSString *bundleId = [m[@"bundle_id"] isKindOfClass:[NSString class]] ? m[@"bundle_id"] : nil;
    NSString *adamId = [m[@"adam_id"] isKindOfClass:[NSString class]] ? m[@"adam_id"] : @"unknown";
    if (ipaPath.length == 0 || access(ipaPath.UTF8String, R_OK) != 0) {
        say("install-staged: missing ipa_path for adam_id=%s", adamId.UTF8String);
        return 2;
    }

    char execEntry[256] = {0};
    (void)inspect_ipa_cryptid(ipaPath.UTF8String, execEntry);
    const char *execLeaf = strrchr(execEntry, '/');
    const char *execName = execLeaf ? (execLeaf + 1) : execEntry;

    char injectedIpa[PATH_MAX];
    const char *targetIpa = ipaPath.UTF8String;
    bool madeInjected = false;
    if (sinfPath.length > 0 && access(sinfPath.UTF8String, R_OK) == 0) {
        snprintf(injectedIpa, sizeof(injectedIpa), "%s/staged_sinf_%d.ipa", kTestDir, (int)getpid());
        if (inject_sinf_into_ipa(ipaPath.UTF8String, sinfPath.UTF8String, injectedIpa)) {
            targetIpa = injectedIpa;
            madeInjected = true;
        }
    }

    // Non-blocking doctor probe to immediately verify online .sinf selector compatibility with staged model
    if (has_any_model() && access(kUnfairPlayBin, X_OK) == 0) {
        char *docEnv[] = {
            "HOME=/private/var/ufp",
            "TMPDIR=/private/var/ufp/test",
            "PATH=/private/var/ufp/bin:/redwood/bin:/usr/bin:/bin",
            NULL
        };
        char *docAv[] = {
            (char *)kUnfairPlayBin, "doctor",
            "--model", (char *)kModelDir,
            "--ipa", (char *)targetIpa,
            NULL
        };
        char docOut[4096], docErr[2048];
        int docRc = run_cmd_capture(docAv, docEnv, docOut, sizeof(docOut), docErr, sizeof(docErr));
        for (char *p = docOut; *p; p++) if (*p == '\n' || *p == '\r') *p = ' ';
        for (char *p = docErr; *p; p++) if (*p == '\n' || *p == '\r') *p = ' ';
        bool docReady = (docRc == 0 && strstr(docOut, "\"ready\": true") != NULL);
        say("install-staged doctor rc=%d ready=%d out=%.240s err=%.160s",
            docRc, docReady ? 1 : 0, docOut, docErr);
    }

    int instRc = cmd_install_ipa(targetIpa, true);
    if (madeInjected) unlink(injectedIpa);

    int launchRc = -999;
    pid_t pidStart = -1, pidEnd = -1;
    bool survived = false;
    if (instRc == 0 && bundleId.length > 0) {
        void *sbs = dlopen("/System/Library/PrivateFrameworks/SpringBoardServices.framework/SpringBoardServices", RTLD_LAZY);
        typedef int (*sbs_launch_t)(CFStringRef, Boolean);
        sbs_launch_t fn = sbs ? (sbs_launch_t)dlsym(sbs, "SBSLaunchApplicationWithIdentifier") : NULL;
        if (fn != NULL) {
            sleep(1);
            launchRc = fn((__bridge CFStringRef)bundleId, false);
            for (int i = 0; i < 5; i++) {
                sleep(1);
                if (execName[0] != '\0') {
                    pid_t p = find_pid_by_exec_name(execName);
                    if (pidStart <= 0 && p > 0) pidStart = p;
                    pidEnd = p;
                }
            }
            survived = (launchRc == 0 && pidStart > 0 && pidEnd == pidStart);
        }
    }
    say("INSTALL_STAGED_RESULT: adam_id=%s bundle_id=%s exec=%s install_rc=%d launch_rc=%d pid_start=%d pid_end=%d survived=%d",
        adamId.UTF8String, bundleId.length ? bundleId.UTF8String : "none",
        execName[0] ? execName : "unknown", instRc, launchRc, (int)pidStart, (int)pidEnd, survived ? 1 : 0);
    return instRc;
}

static int cmd_selftest(void) {
    double t0 = now_sec();
    ensure_dir(kUfpRoot, 0700);
    ensure_dir(kModelDir, 0700);
    ensure_dir(kTestDir, 0700);
    ensure_dir(kInboxDir, 0755);
    ensure_dir(kDoneDir, 0755);

    char *envp[] = {
        "HOME=/private/var/ufp",
        "TMPDIR=/private/var/ufp/test",
        "PATH=/redwood/bin:/usr/bin:/bin",
        NULL
    };

    // 1. Check /redwood/bin/unfairplay --version
    char out1[1024], err1[1024];
    char *av_ver[] = { (char *)kUnfairPlayBin, "--version", NULL };
    int rc_ver = run_cmd_capture(av_ver, envp, out1, sizeof(out1), err1, sizeof(err1));
    for (char *p = out1; *p; p++) if (*p == '\n' || *p == '\r') *p = ' ';
    bool ver_ok = (rc_ver == 0 && strlen(out1) > 0);
    say("step1 version rc=%d out=%.120s", rc_ver, out1);

    // 2. Check doctor --model --ipa
    const char *in_ipa = "/private/var/ufp/test/Calculator_min.ipa";
    const char *out_ipa = "/private/var/ufp/test/Calculator_plain.ipa";
    bool doc_ok = false;
    if (has_any_model() && access(in_ipa, R_OK) == 0) {
        char out2[4096], err2[2048];
        char *av_doc[] = {
            (char *)kUnfairPlayBin, "doctor",
            "--model", (char *)kModelDir,
            "--ipa", (char *)in_ipa,
            NULL
        };
        int rc_doc = run_cmd_capture(av_doc, envp, out2, sizeof(out2), err2, sizeof(err2));
        doc_ok = (rc_doc == 0 && strstr(out2, "\"ready\": true") != NULL);
        say("step2 doctor rc=%d ready=%d out_len=%zu", rc_doc, doc_ok ? 1 : 0, strlen(out2));
        if (!doc_ok && err2[0]) say("step2 doctor stderr: %.200s", err2);
    } else {
        say("step2 doctor skipped: model=%d ipa=%d", has_any_model() ? 1 : 0, access(in_ipa, R_OK) == 0 ? 1 : 0);
    }

    // 3. On-device ARM64 decrypt Calculator_min.ipa -> Calculator_plain.ipa + verify cryptid 1 -> 0 + SHA-256
    char entry_before[256] = {0}, entry_after[256] = {0};
    int cid_before = -1, cid_after = -1;
    bool dec_ok = false;
    bool sha_match = false;
    char out_sha[65] = {0};
    size_t out_sz = 0;
    const char *expected_plain_sha = "54aeadfbfcee07e2ea224296ba4134cea8d02c79171caade96058bf581b539b4";

    if (has_any_model() && access(in_ipa, R_OK) == 0) {
        cid_before = inspect_ipa_cryptid(in_ipa, entry_before);
        unlink(out_ipa);
        bool pv = false;
        int rc_dec = run_unfairplay_decrypt(in_ipa, out_ipa, &pv);
        if (rc_dec == 0 && pv && access(out_ipa, R_OK) == 0) {
            cid_after = inspect_ipa_cryptid(out_ipa, entry_after);
            if (sha256_file_hex(out_ipa, out_sha, &out_sz)) {
                sha_match = (strcasecmp(out_sha, expected_plain_sha) == 0);
            }
            dec_ok = (cid_before == 1 && cid_after == 0);
        }
        say("step3 on-device decrypt entry=%s cryptid=%d->%d out_size=%zu sha16=%.16s sha_match=%d",
            entry_before, cid_before, cid_after, out_sz, out_sha, sha_match ? 1 : 0);
    }

    // 4. Verify trollstorehelper readiness & process any user-dropped encrypted IPAs in /private/var/ufp/inbox/
    char helper[PATH_MAX] = {0};
    bool troll_ok = find_trollstorehelper(helper);
    say("step4 trollstorehelper ok=%d path=%s", troll_ok ? 1 : 0, troll_ok ? helper : "missing");

    int inbox_installed = 0;
    DIR *id = opendir(kInboxDir);
    if (id) {
        struct dirent *de;
        while ((de = readdir(id)) != NULL) {
            size_t l = strlen(de->d_name);
            if (l > 4 && strcasecmp(de->d_name + l - 4, ".ipa") == 0) {
                char ipath[PATH_MAX], done_path[PATH_MAX];
                snprintf(ipath, sizeof(ipath), "%s/%s", kInboxDir, de->d_name);
                if (cmd_install_ipa(ipath, true) == 0) {
                    snprintf(done_path, sizeof(done_path), "%s/%s", kDoneDir, de->d_name);
                    rename(ipath, done_path);
                    inbox_installed++;
                }
            }
        }
        closedir(id);
    }

    double dt = now_sec() - t0;
    say("UFP_SELFTEST: version_ok=%d doctor_ok=%d decrypt_ok=%d cryptid_before=%d cryptid_after=%d sha256_match=%d troll_helper_ok=%d inbox_installed=%d elapsed=%.2fs",
        ver_ok ? 1 : 0, doc_ok ? 1 : 0, dec_ok ? 1 : 0,
        cid_before, cid_after, sha_match ? 1 : 0, troll_ok ? 1 : 0, inbox_installed, dt);
    return (ver_ok && doc_ok && dec_ok && troll_ok) ? 0 : 1;
}

static int cmd_prep_native(const char *bundle_id) {
    if (!bundle_id || !bundle_id[0]) {
        say("PREP_NATIVE: missing bundle_id");
        return 2;
    }
    int troll_rc = -1;
    char helper[PATH_MAX] = {0};
    if (find_trollstorehelper(helper)) {
        char out_buf[1024], err_buf[1024];
        char *argv[] = { helper, (char *)"uninstall", (char *)bundle_id, NULL };
        troll_rc = run_cmd_capture(argv, environ, out_buf, sizeof(out_buf), err_buf, sizeof(err_buf));
        say("prep-native: trollstorehelper uninstall %s rc=%d out=%.120s err=%.120s",
            bundle_id, troll_rc, out_buf, err_buf);
    } else {
        say("prep-native: trollstorehelper not found (skipping troll uninstall)");
    }
    (void)dlopen("/System/Library/Frameworks/CoreServices.framework/CoreServices", RTLD_NOW);
    (void)dlopen("/System/Library/Frameworks/MobileCoreServices.framework/MobileCoreServices", RTLD_NOW);
    (void)dlopen("/System/Library/PrivateFrameworks/InstallCoordination.framework/InstallCoordination", RTLD_NOW);
    BOOL pre_inst = NO;
    BOOL ls_ok = NO;
    BOOL ix_ok = NO;
    BOOL post_inst = NO;
    Class wsCls = objc_getClass("LSApplicationWorkspace");
    NSString *bid = [NSString stringWithUTF8String:bundle_id];
    id ws = (wsCls != Nil && [wsCls respondsToSelector:sel_registerName("defaultWorkspace")])
        ? ((id (*)(id, SEL))objc_msgSend)((id)wsCls, sel_registerName("defaultWorkspace"))
        : nil;
    if (ws != nil && bid.length > 0 && [ws respondsToSelector:sel_registerName("applicationIsInstalled:")]) {
        pre_inst = ((BOOL (*)(id, SEL, id))objc_msgSend)(ws, sel_registerName("applicationIsInstalled:"), bid);
        if (pre_inst && [ws respondsToSelector:sel_registerName("uninstallApplication:withOptions:")]) {
            ls_ok = ((BOOL (*)(id, SEL, id, id))objc_msgSend)(
                ws, sel_registerName("uninstallApplication:withOptions:"), bid, nil);
        }
        post_inst = ((BOOL (*)(id, SEL, id))objc_msgSend)(ws, sel_registerName("applicationIsInstalled:"), bid);
    }
    if (post_inst && bid.length > 0) {
        Class ixCls = objc_getClass("IXAppInstallCoordinator");
        SEL uninstSel = sel_registerName("uninstallAppWithBundleID:requestUserConfirmation:completion:");
        if (ixCls != Nil && [ixCls respondsToSelector:uninstSel]) {
            dispatch_semaphore_t sem = dispatch_semaphore_create(0);
            __block NSError *ixErr = nil;
            void (^cb)(NSError *) = ^(NSError *e) {
                ixErr = e;
                dispatch_semaphore_signal(sem);
            };
            ((void (*)(id, SEL, id, BOOL, id))objc_msgSend)((id)ixCls, uninstSel, bid, NO, cb);
            if (dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 15LL * NSEC_PER_SEC)) == 0 && ixErr == nil) {
                ix_ok = YES;
            }
            if (ws != nil && [ws respondsToSelector:sel_registerName("applicationIsInstalled:")]) {
                post_inst = ((BOOL (*)(id, SEL, id))objc_msgSend)(ws, sel_registerName("applicationIsInstalled:"), bid);
            }
        }
    }
    (void)unlink("/var/mobile/tmp/hakios_buy_ready.json");
    say("PREP_NATIVE: bundle_id=%s ls_cls=%d pre_inst=%d troll_uninst_rc=%d ls_uninst_ok=%d ix_uninst_ok=%d post_inst=%d",
        bundle_id, wsCls != Nil ? 1 : 0, pre_inst ? 1 : 0, troll_rc, ls_ok ? 1 : 0, ix_ok ? 1 : 0, post_inst ? 1 : 0);
    return 0;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc < 2) {
            say("usage: ufp_install <stage <asset_base_url> <token_file> | selftest | process <in.ipa> | install <in.ipa> | install-staged <manifest.json> | prep-native <bundle_id>>");
            return 2;
        }
        if (strcmp(argv[1], "prep-native") == 0) {
            const char *bid = (argc >= 3) ? argv[2] : "";
            return cmd_prep_native(bid);
        }
        if (strcmp(argv[1], "stage") == 0) {
            const char *url = (argc >= 3) ? argv[2] : "";
            const char *tok = (argc >= 4) ? argv[3] : "/redwood/etc/harness.key";
            return cmd_stage(url, tok);
        }
        if (strcmp(argv[1], "selftest") == 0) {
            return cmd_selftest();
        }
        if (strcmp(argv[1], "process") == 0 && argc >= 3) {
            return cmd_install_ipa(argv[2], false);
        }
        if (strcmp(argv[1], "install") == 0 && argc >= 3) {
            return cmd_install_ipa(argv[2], true);
        }
        if (strcmp(argv[1], "install-staged") == 0 && argc >= 3) {
            return cmd_install_staged(argv[2]);
        }
        say("unknown command: %s", argv[1]);
        return 2;
    }
}
