/* Read cumulative task counters at the boundaries of a timed gesture. */
#ifndef AZ_SCROLL_COST_H
#define AZ_SCROLL_COST_H

#include <sys/resource.h>

typedef int (*focus_rusage_fn)(int, int, rusage_info_t *);
static focus_rusage_fn focus_pid_usage;

static void open_task_counters(void)
{
    static bool tried;
    if (tried) return;
    tried = true;
    void *libproc = dlopen("/usr/lib/libproc.dylib", RTLD_LAZY | RTLD_LOCAL);
    if (libproc) focus_pid_usage = (focus_rusage_fn)dlsym(libproc, "proc_pid_rusage");
}

static int scene_process(const char *name)
{
    int mib[] = {CTL_KERN, KERN_PROC, KERN_PROC_ALL, 0};
    size_t size = 0;
    if (sysctl(mib, 4, NULL, &size, NULL, 0) || !size || size > 16*1024*1024) return -1;
    size += 32*sizeof(struct kinfo_proc);
    struct kinfo_proc *rows = malloc(size);
    if (!rows) return -1;
    int found = -1;
    if (!sysctl(mib, 4, rows, &size, NULL, 0) && size >= sizeof(*rows) && size % sizeof(*rows) == 0) {
        found = 0;
        for (size_t i = 0; i < size/sizeof(*rows); ++i) {
            if (strncmp(rows[i].kp_proc.p_comm, name, sizeof(rows[i].kp_proc.p_comm))) continue;
            if (found) { found = -1; break; }
            found = rows[i].kp_proc.p_pid;
        }
    }
    free(rows);
    return found;
}

struct az_scroll_sample {
    uint64_t lo, hi;
    int pid;
    bool ok;
    struct rusage_info_v2 usage;
};

static void read_scroll_sample(int pid, struct az_scroll_sample *s)
{
    s->pid = pid;
    s->lo = now_us();
    s->ok = pid > 0 && focus_pid_usage &&
        focus_pid_usage(pid, RUSAGE_INFO_V2, (rusage_info_t *)(void *)&s->usage) == 0;
    s->hi = now_us();
}

static void print_scroll_sample(const char *scene, const char *role, const char *phase,
    const struct az_scroll_sample *s)
{
    printf("az-drag-task: scene=%s role=%s phase=%s pid=%d ok=%d lo=%llu hi=%llu start=%llu"
        " user=%llu sys=%llu intr=%llu idle=%llu\n", scene, role, phase, s->pid, s->ok,
        s->lo, s->hi, s->usage.ri_proc_start_abstime, s->usage.ri_user_time, s->usage.ri_system_time,
        s->usage.ri_interrupt_wkups, s->usage.ri_pkg_idle_wkups);
}

#endif
