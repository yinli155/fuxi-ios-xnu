// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * idroid-pkgclient.c — 移植自 tiann/iDroid，适配 Fuxi iOS 16.5 (20F66) Rootless (/private/var/jb)
 *
 * 部署位置：
 *   - ramdisk 基准件：/redwood/bin/idroid-pkgclient
 *   - 运行期部署副本：
 *       * Sileo.app/giveMeRoot（容器版与 /private/var/jb/Applications/Sileo.app 版）
 *       * /private/var/jb/usr/bin/{sbreload,ldrestart,launchctl}
 *       * /private/var/jb/sbin/reboot
 *
 * 工作流：
 *   1) Sileo.app/Sileo 拉起 giveMeRoot 或上述重启辅助工具 -> 经 /private/var/idroid/pkgd.sock
 *      使用 IDPK 协议转发给 root 守护进程 hakios-jb-pkgd（服务端通过 LOCAL_PEERPID 独立二次鉴权），
 *      并完整透传 stdout/stderr/fd5 (APT::Status-Fd)/fd6 (APT::Keep-Fds)。
 *   2) root 进程（如 dpkg postinst）直接调用 sbreload/ldrestart/launchctl/reboot -> 直接执行重启。
 */
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <mach-o/dyld.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include "idroid_pkgclient_core.h"

extern int proc_pidpath(int pid, void *buffer, uint32_t buffersize);
extern int proc_listpids(uint32_t type, uint32_t typeinfo, void *buffer, int buffersize);

static int
write_all(int fd, const void *buf, size_t len)
{
    const uint8_t *p = (const uint8_t *)buf;
    while (len > 0) {
        ssize_t n = write(fd, p, len);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        p += (size_t)n;
        len -= (size_t)n;
    }
    return 0;
}

static int
read_all(int fd, void *buf, size_t len)
{
    uint8_t *p = (uint8_t *)buf;
    while (len > 0) {
        ssize_t n = read(fd, p, len);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        if (n == 0) {
            return -1;
        }
        p += (size_t)n;
        len -= (size_t)n;
    }
    return 0;
}

static void
kill_userspace_as_root(bool include_backboard)
{
    int bytes = proc_listpids(1 /* PROC_ALL_PIDS */, 0, NULL, 0);
    if (bytes <= 0) {
        return;
    }
    size_t count = (size_t)bytes / sizeof(int32_t) + 32u;
    int32_t *pids = (int32_t *)calloc(count, sizeof(int32_t));
    if (pids == NULL) {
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
    size_t limit = include_backboard ? 4u : 3u;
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

static int
run_direct_reboot_as_root(const char *self_real, int argc, char **argv)
{
    const char *base = strrchr(self_real, '/');
    base = base != NULL ? base + 1 : self_real;
    if (strcmp(base, "launchctl") == 0) {
        int mode = pkgclient_launchctl_restart_mode(argc, (const char *const *)argv);
        if (mode != 0) {
            kill_userspace_as_root(mode == 2);
        }
        return 0;
    }
    kill_userspace_as_root(
        pkgclient_direct_helper_include_backboard(base, argc, (const char *const *)argv));
    return 0;
}

static int
verify_caller(char *self_real, size_t self_cap, int *out_direct_helper)
{
    char self_raw[PATH_MAX];
    char resolved[PATH_MAX];
    char parent_raw[PATH_MAX];
    char parent_real[PATH_MAX];
    uint32_t sz = (uint32_t)sizeof(self_raw);
    bool have_parent;
    bool strict_auth = pkgclient_is_env_truthy(getenv("HAKIOS_R958_STRICT_SBRELOAD_AUTH"));

    *out_direct_helper = 0;
    if (_NSGetExecutablePath(self_raw, &sz) != 0) {
        return 0;
    }
    if (realpath(self_raw, resolved) == NULL) {
        return 0;
    }
    if (strlen(resolved) >= self_cap) {
        return 0;
    }
    strcpy(self_real, resolved);

    have_parent = (proc_pidpath(getppid(), parent_raw, (uint32_t)sizeof(parent_raw)) > 0 &&
                   realpath(parent_raw, parent_real) != NULL);

    return pkgclient_eval_caller_ex(
        self_real,
        have_parent ? parent_real : NULL,
        have_parent,
        (uint32_t)geteuid(),
        strict_auth,
        out_direct_helper);
}

int
main(int argc, char **argv)
{
    char self_real[PATH_MAX];
    int direct_helper = 0;
    int auth = verify_caller(self_real, sizeof(self_real), &direct_helper);

    if (auth == 0) {
        fprintf(stderr, "idroid-pkgclient: unauthorized caller\n");
        return 1;
    }
    if (auth == 2 && direct_helper) {
        return run_direct_reboot_as_root(self_real, argc, argv);
    }

    uint32_t send_argc = direct_helper ? (uint32_t)argc : (uint32_t)(argc > 0 ? argc - 1 : 0);
    if (send_argc == 0u || send_argc > HAKIOS_PKG_MAX_ARGS) {
        fprintf(stderr, "idroid-pkgclient: invalid arguments\n");
        return 1;
    }

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        perror("idroid-pkgclient: socket");
        return 1;
    }

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", HAKIOS_PKG_SOCK_PATH);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        perror("idroid-pkgclient: connect");
        close(fd);
        return 1;
    }

    uint32_t header[2] = { HAKIOS_PKG_MAGIC, send_argc };
    if (write_all(fd, header, sizeof(header)) != 0) {
        close(fd);
        return 1;
    }
    for (uint32_t i = 0; i < send_argc; ++i) {
        const char *arg = (direct_helper && i == 0u)
                              ? self_real
                              : argv[direct_helper ? (int)i : (int)(i + 1u)];
        size_t len = strlen(arg);
        if (len > HAKIOS_PKG_MAX_ARGLEN) {
            fprintf(stderr, "idroid-pkgclient: argument too long\n");
            close(fd);
            return 1;
        }
        uint32_t n = (uint32_t)len;
        if (write_all(fd, &n, sizeof(n)) != 0 || (n > 0u && write_all(fd, arg, n) != 0)) {
            close(fd);
            return 1;
        }
    }
    (void)shutdown(fd, SHUT_WR);

    int has_fd5 = (fcntl(5, F_GETFD) != -1);
    int has_fd6 = (fcntl(6, F_GETFD) != -1);

    int exit_code = 1;
    uint8_t buf[4096];
    for (;;) {
        uint8_t frame[5];
        if (read_all(fd, frame, sizeof(frame)) != 0) {
            break;
        }
        uint8_t tag = frame[0];
        uint32_t len = 0;
        memcpy(&len, frame + 1, sizeof(len));
        if (tag == 'X') {
            if (len == sizeof(int32_t)) {
                int32_t st = 1;
                if (read_all(fd, &st, sizeof(st)) == 0) {
                    exit_code = (int)st;
                }
            }
            break;
        }
        int out_fd = STDERR_FILENO;
        if (tag == 'O') {
            out_fd = STDOUT_FILENO;
        } else if (tag == '5') {
            out_fd = has_fd5 ? 5 : -1;
        } else if (tag == '6') {
            out_fd = has_fd6 ? 6 : -1;
        }
        uint32_t rem = len;
        while (rem > 0u) {
            uint32_t chunk = rem > (uint32_t)sizeof(buf) ? (uint32_t)sizeof(buf) : rem;
            if (read_all(fd, buf, chunk) != 0) {
                close(fd);
                return exit_code;
            }
            if (out_fd >= 0) {
                (void)write_all(out_fd, buf, chunk);
            }
            rem -= chunk;
        }
    }

    close(fd);
    return exit_code;
}
