/* One diagnostic launch in Aweme. Read only this process's counters.
 * Defer formatting and console I/O until after the launch measurements. */
#import <Foundation/Foundation.h>
#import <UIKit/UIKit.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <inttypes.h>
#include <mach/mach_time.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <sys/resource.h>
#include <unistd.h>

enum phase { lib_enter, lib_leave, observers_ready, main_queue, did_launch, scene_active, did_activate, phase_count };
static const char *const phase_name[phase_count] = {
    "lib_enter", "lib_leave", "observers_ready", "main_queue", "did_launch", "scene_active", "did_activate"
};
static struct {
    atomic_int state;
    uint64_t lo, hi;
    struct rusage_info_v2 counts;
    int ok;
} marks[phase_count];
static int enabled;
static int (*read_usage)(int, int, rusage_info_t *);
static mach_timebase_info_data_t tb;
extern void az_register_mall_probe(void);

static void mark_phase(enum phase p)
{
    int pending = 0;
    if (!atomic_compare_exchange_strong(&marks[p].state, &pending, 1)) return;
    marks[p].lo = mach_absolute_time();
    if (read_usage)
        marks[p].ok = read_usage(getpid(), RUSAGE_INFO_V2, (rusage_info_t *)(void *)&marks[p].counts) == 0;
    marks[p].hi = mach_absolute_time();
    atomic_store(&marks[p].state, 2);
}

__attribute__((visibility("hidden"))) void az_aweme_cost_enter(void)
{
    const char *name = getprogname();
    if (!name || strcmp(name, "Aweme") || access("/redwood/etc/az_aweme_cost", F_OK) ||
        mach_timebase_info(&tb) || !tb.denom) return;
    read_usage = dlsym(RTLD_DEFAULT, "proc_pid_rusage");
    enabled = 1;
    mark_phase(lib_enter);
}

static void flush_marks(void)
{
    int fd = open("/dev/console", O_WRONLY | O_CLOEXEC | O_NOCTTY);
    if (fd < 0) return;
    for (enum phase p = lib_enter; p < phase_count; ++p) {
        if (atomic_load(&marks[p].state) != 2) continue;
        const struct rusage_info_v2 *u = &marks[p].counts;
        dprintf(fd, "az-aweme-cost: phase=%s pid=%d lo=%" PRIu64 " hi=%" PRIu64
                " numer=%u denom=%u ok=%d start=%" PRIu64 " user=%" PRIu64
                " sys=%" PRIu64 " pageins=%" PRIu64 " read=%" PRIu64 "\n",
                phase_name[p],getpid(),marks[p].lo,marks[p].hi,tb.numer,tb.denom,marks[p].ok,
                u->ri_proc_start_abstime,u->ri_user_time,u->ri_system_time,u->ri_pageins,u->ri_diskio_bytesread);
    }
    close(fd);
}

__attribute__((visibility("hidden"))) void az_aweme_cost_leave(void)
{
    if (!enabled) return;
    mark_phase(lib_leave);
    NSNotificationCenter *center = [NSNotificationCenter defaultCenter];
    NSArray *names = @[UIApplicationDidFinishLaunchingNotification, UISceneDidActivateNotification,
                       UIApplicationDidBecomeActiveNotification];
    const enum phase targets[] = { did_launch, scene_active, did_activate };
    for (NSUInteger i = 0; i < names.count; ++i) {
        enum phase target = targets[i];
        [center addObserverForName:names[i] object:nil queue:nil usingBlock:^(__unused NSNotification *n) {
            mark_phase(target);
        }];
    }
    mark_phase(observers_ready);
    dispatch_async(dispatch_get_main_queue(), ^{
        mark_phase(main_queue);
        az_register_mall_probe();
    });
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 15 * NSEC_PER_SEC),
                   dispatch_get_global_queue(QOS_CLASS_UTILITY,0), ^{ flush_marks(); });
}
