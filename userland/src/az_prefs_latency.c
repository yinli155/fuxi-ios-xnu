/* Sample the calling process's own main thread. Build one diagnostic object
 * for the window server's startup and one for Settings navigation. */
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <notify.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <unistd.h>

#ifdef AZ_PROFILE_BACKBOARD
#define PROBE_NAME "az-bkhid"
#else
#define PROBE_NAME "az-prefs"
#endif
#ifdef AZ_PROFILE_BACKBOARD
enum { depth_limit = 40 };
#else
enum { depth_limit = 24 };
#endif
static mach_port_t main_thread;
static mach_timebase_info_data_t clock_scale;
static uintptr_t stack_low, stack_high;
static int console_fd = -1;

static void probe_log(const char *format, ...) __attribute__((format(printf, 1, 2)));
static void probe_log(const char *format, ...)
{
    char line[768];
    va_list args;
    va_start(args, format);
    int length = vsnprintf(line, sizeof(line), format, args);
    va_end(args);
    if (length <= 0 || (size_t)length >= sizeof(line)) return;
    for (int done = 0; done < length;) {
        ssize_t n = write(console_fd, line + done, (size_t)(length - done));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return;
        done += (int)n;
    }
}

static uint64_t monotonic_us(void)
{
    uint64_t ticks = mach_absolute_time();
    return (ticks / clock_scale.denom * clock_scale.numer +
            ticks % clock_scale.denom * clock_scale.numer / clock_scale.denom) / 1000;
}

struct sample {
    uint64_t at, cpu;
#ifdef AZ_PROFILE_BACKBOARD
    uint64_t wall_us;
    uintptr_t owner_slot;
#endif
    int state;
    unsigned depth;
    uintptr_t frames[depth_limit];
};

static uintptr_t address_bits(uintptr_t ptr)
{
    return ptr & UINT64_C(0x0000ffffffffffff);
}

#ifdef AZ_PROFILE_BACKBOARD
static uintptr_t quartz_base, pthread_base;
#endif

static void sample_thread(thread_t thread, uintptr_t low, uintptr_t high, struct sample *s)
{
    memset(s, 0, sizeof(*s));
    s->at = monotonic_us();
#ifdef AZ_PROFILE_BACKBOARD
    struct timeval tv;
    if (gettimeofday(&tv, NULL) == 0)
        s->wall_us = (uint64_t)tv.tv_sec * 1000000 + tv.tv_usec;
#endif
    thread_basic_info_data_t info;
    mach_msg_type_number_t size = THREAD_BASIC_INFO_COUNT;
    if (thread_info(thread, THREAD_BASIC_INFO, (thread_info_t)&info, &size) != KERN_SUCCESS)
        return;
    s->state = info.run_state;
    s->cpu = ((uint64_t)info.user_time.seconds + info.system_time.seconds) * 1000000 +
             info.user_time.microseconds + info.system_time.microseconds;
    arm_thread_state64_t regs;
    size = ARM_THREAD_STATE64_COUNT;
    if (thread_get_state(thread, ARM_THREAD_STATE64, (thread_state_t)&regs, &size) != KERN_SUCCESS)
        return;
    uintptr_t fp = address_bits((uintptr_t)arm_thread_state64_get_fp(regs));
    uintptr_t sp = address_bits((uintptr_t)arm_thread_state64_get_sp(regs));
    s->frames[s->depth++] = address_bits((uintptr_t)arm_thread_state64_get_pc(regs));
    uintptr_t lr = address_bits((uintptr_t)arm_thread_state64_get_lr(regs));
    if (lr && s->frames[0] != lr)
        s->frames[s->depth++] = lr;
    if (!high) {
        /* Only read saved FP/LR pairs, never dereference target addresses in C. */
        if (!sp || sp > UINTPTR_MAX-512*1024) return;
        low = sp;
        high = sp + 512*1024;
    }
    if (sp < low || sp >= high)
        return;
    while (s->depth < depth_limit && fp >= sp && fp <= high - 2*sizeof(uintptr_t) && !(fp & 15)) {
        uintptr_t pair[2];
        vm_size_t got = 0;
        if (vm_read_overwrite(mach_task_self(), fp, sizeof(pair), (vm_address_t)pair, &got) != KERN_SUCCESS ||
            got != sizeof(pair))
            break;
        uintptr_t ret = address_bits(pair[1]);
        if (!ret) break;
        if (ret != s->frames[s->depth-1])
            s->frames[s->depth++] = ret;
        uintptr_t next = address_bits(pair[0]);
        if (next <= fp) break;
        fp = next;
    }
#ifdef AZ_PROFILE_BACKBOARD
    /* These two 20F66 stacks stop inside the first-fit wait syscall. The
     * caller preserved its mutex in x19 and its aligned owner slot in x22. */
    if (s->depth >= 4 && s->state == TH_STATE_WAITING && quartz_base && pthread_base &&
        s->frames[1] == pthread_base+0xc620 &&
        (s->frames[3]==quartz_base+0x260664 || s->frames[3]==quartz_base+0xe9d9c)) {
        uintptr_t lock = address_bits(regs.__x[19]);
        uintptr_t slot = address_bits(regs.__x[22]);
        if (lock && slot == ((lock+31) & ~(uintptr_t)7))
            s->owner_slot = slot;
    }
#endif
}

static void emit_sample(const char *probe, unsigned index, const struct sample *s)
{
#ifdef AZ_PROFILE_BACKBOARD
    probe_log("%s: clock i=%u us=%" PRIu64 " wall_us=%" PRIu64 "\n",
              probe, index, s->at, s->wall_us);
#endif
    for (unsigned first=0; first<s->depth || first==0; first+=6) {
        char frames[550] = {0};
        size_t length = 0;
        for (unsigned j=first; j<s->depth && j<first+6; ++j) {
            Dl_info image;
            const char *name = "?";
            uintptr_t offset = 0;
            if (s->frames[j] && dladdr((void *)s->frames[j], &image) && image.dli_fname && image.dli_fbase) {
                const char *last = strrchr(image.dli_fname, '/');
                name = last ? last+1 : image.dli_fname;
                offset = s->frames[j] - (uintptr_t)image.dli_fbase;
            }
            int n = snprintf(frames+length, sizeof(frames)-length, " %.56s+%" PRIxPTR, name, offset);
            if (n < 0 || (size_t)n >= sizeof(frames)-length) break;
            length += (size_t)n;
        }
        probe_log("%s: pid=%d i=%u us=%" PRIu64 " cpu=%" PRIu64 " run=%d n=%u from=%u%s\n",
                probe, getpid(), index, s->at, s->cpu, s->state, s->depth, first, frames);
    }
}

#ifdef AZ_PROFILE_BACKBOARD
struct owner_record {
    struct sample stack;
    uint64_t owner;
    uintptr_t slot;
    unsigned waiter;
};

static bool copy_owner(uintptr_t slot, uint64_t *owner)
{
    vm_size_t got = 0;
    return slot && vm_read_overwrite(mach_task_self(), slot, sizeof(*owner),
        (vm_address_t)owner,&got)==KERN_SUCCESS && got==sizeof(*owner) && *owner && *owner!=UINT64_MAX;
}

static void sample_owner(const struct sample *waiter, unsigned index, struct owner_record *record,
                         const thread_t *threads, unsigned count)
{
    uint64_t before = 0, after = 0;
    if (!copy_owner(waiter->owner_slot, &before)) return;
    for (unsigned j=0; j<count; ++j) {
        thread_identifier_info_data_t info;
        mach_msg_type_number_t size = THREAD_IDENTIFIER_INFO_COUNT;
        if (thread_info(threads[j], THREAD_IDENTIFIER_INFO, (thread_info_t)&info, &size)!=KERN_SUCCESS ||
            info.thread_id!=before) continue;
        sample_thread(threads[j], 0, 0, &record->stack);
        if (record->stack.depth && copy_owner(waiter->owner_slot,&after) && before==after) {
            record->owner=before;
            record->waiter=index;
            record->slot=waiter->owner_slot;
        }
        return;
    }
}

static void release_threads(thread_act_array_t threads, mach_msg_type_number_t count)
{
    for (unsigned j=0; j<count; ++j) mach_port_deallocate(mach_task_self(),threads[j]);
    vm_deallocate(mach_task_self(), (vm_address_t)threads, (vm_size_t)count*sizeof(*threads));
}

static uintptr_t startup_lock_slot;

static void emit_owner(const char *probe, unsigned index, const struct owner_record *record)
{
    if (!record->owner) return;
    if (!startup_lock_slot && !strcmp(probe,"az-own-boot"))
        startup_lock_slot=record->slot;
    int same=startup_lock_slot ? (record->slot==startup_lock_slot) : -1;
    probe_log("%s: verified i=%u waiter=%u tid=%" PRIu64 " same_boot_lock=%d\n",
              probe,index,record->waiter,record->owner,same);
    emit_sample(probe,index,&record->stack);
}

static void arm_server_capture(void)
{
    Dl_info image;
    void *entry = dlsym(RTLD_DEFAULT, "CARenderServerSnapshot");
    if (!entry || !dladdr(entry, &image) || !image.dli_fbase) return;
    uintptr_t base = (uintptr_t)image.dli_fbase;
    static int token;
    dispatch_queue_t queue = dispatch_queue_create("com.hakios.observe-render-request", DISPATCH_QUEUE_SERIAL);
    uint32_t result = notify_register_dispatch("com.hakios.prefs.open-notifications", &token, queue, ^(int t) {
        (void)t;
        static int used;
        if (used++) return;
        static struct sample kept[48];
        static struct owner_record owners[48];
        unsigned count = 0, ticks = 0, scans = 0;
        uint64_t begin = monotonic_us();
        do {
            thread_act_array_t threads = NULL;
            mach_msg_type_number_t n = 0;
            if (task_threads(mach_task_self(), &threads, &n) != KERN_SUCCESS) break;
            for (unsigned i=0; i<n; ++i) {
                if (count < sizeof(kept)/sizeof(kept[0])) {
                    struct sample row;
                    sample_thread(threads[i], 0, 0, &row);
                    ++scans;
                    for (unsigned j=0; j<row.depth; ++j) {
                        uintptr_t p = row.frames[j]-base;
                        if ((p>=0xd1178 && p<0xd12e8) || (p>=0xd16ac && p<0xd17d0)) {
                            kept[count]=row;
                            sample_owner(&row,count,&owners[count],threads,n);
                            ++count;
                            break;
                        }
                    }
                }
            }
            release_threads(threads,n);
            ++ticks;
            usleep(300000);
        } while (ticks<20 && monotonic_us()-begin<UINT64_C(5800000));
        for (unsigned i=0; i<count; ++i) {
            emit_sample("az-bksnap", i, &kept[i]);
            emit_owner("az-own-app",i,&owners[i]);
        }
        probe_log("az-bksnap: end begin=%" PRIu64 " ticks=%u scans=%u matched=%u\n",begin,ticks,scans,count);
    });
    probe_log("az-bksnap: arm rc=%u\n",result);
}

static void *collect_startup(void *unused)
{
    (void)unused;
    static struct sample rows[96];
    static struct owner_record owners[96];
    uint64_t begin = monotonic_us();
    unsigned count = 0;
    do {
        sample_thread(main_thread, stack_low, stack_high, &rows[count]);
        if (rows[count].owner_slot) {
            thread_act_array_t threads=NULL;
            mach_msg_type_number_t n=0;
            if (task_threads(mach_task_self(),&threads,&n)==KERN_SUCCESS) {
                sample_owner(&rows[count],count,&owners[count],threads,n);
                release_threads(threads,n);
            }
        }
        ++count;
        usleep(60000);
    } while (count < sizeof(rows)/sizeof(rows[0]) && monotonic_us()-begin < UINT64_C(5500000));
    mach_port_deallocate(mach_task_self(), main_thread);
    /* Delay dyld name lookup and console output until after logo dismissal. */
    sleep(8);
    for (unsigned i=0; i<count; ++i) {
        emit_sample(PROBE_NAME, i, &rows[i]);
        emit_owner("az-own-boot",i,&owners[i]);
    }
    probe_log(PROBE_NAME ": end pid=%d count=%u\n", getpid(), count);
    if (access("/redwood/etc/az_settings_profile", F_OK) == 0) arm_server_capture();
    return NULL;
}
#endif

static void register_probe(void)
{
    if (!pthread_main_np() || mach_timebase_info(&clock_scale) != KERN_SUCCESS || !clock_scale.denom)
        return;
    pthread_t main = pthread_self();
    stack_high = (uintptr_t)pthread_get_stackaddr_np(main);
    size_t size = pthread_get_stacksize_np(main);
    if (size < 16 || stack_high < size) return;
    stack_low = stack_high - size;
    main_thread = mach_thread_self();
#ifdef AZ_PROFILE_BACKBOARD
    Dl_info dl;
    if (dladdr(dlsym(RTLD_DEFAULT,"CARenderServerSnapshot"), &dl))
        quartz_base=(uintptr_t)dl.dli_fbase;
    if (dladdr((void *)&pthread_mutex_lock, &dl))
        pthread_base=(uintptr_t)dl.dli_fbase;
    pthread_t worker;
    if (pthread_create(&worker, NULL, collect_startup, NULL) == 0)
        pthread_detach(worker);
    else
        mach_port_deallocate(mach_task_self(), main_thread);
#else
    static int token;
    dispatch_queue_t queue = dispatch_queue_create("com.hakios.prefs-latency", DISPATCH_QUEUE_SERIAL);
    uint32_t rc = notify_register_dispatch("com.hakios.prefs.open-notifications", &token, queue, ^(int received) {
        (void)received;
        static int used;
        if (used++) return;
        uint64_t begin = monotonic_us();
        probe_log("az-prefs: begin pid=%d us=%" PRIu64 "\n", getpid(), begin);
        struct sample row;
        unsigned count = 0;
        do {
            sample_thread(main_thread, stack_low, stack_high, &row);
            emit_sample(PROBE_NAME, count++, &row);
            usleep(250000);
        } while (count < 44 && monotonic_us()-begin < UINT64_C(11000000));
        uint64_t finish = monotonic_us();
        probe_log("az-prefs: end pid=%d us=%" PRIu64 " count=%u\n", getpid(), finish, count);
        mach_port_deallocate(mach_task_self(), main_thread);
    });
    probe_log("az-prefs: arm pid=%d rc=%u us=%" PRIu64 "\n", getpid(), rc, monotonic_us());
#endif
}

__attribute__((constructor))
static void start_latency_probe(void)
{
    const char *name = getprogname();
#ifdef AZ_PROFILE_BACKBOARD
    if (!name || strcmp(name, "backboardd") || access("/redwood/etc/az_boot_profile", F_OK)) return;
#else
    if (!name || strcmp(name, "Preferences") || access("/redwood/etc/az_settings_profile", F_OK)) return;
#endif
    console_fd = open("/dev/console", O_WRONLY | O_CLOEXEC | O_NOCTTY);
    if (console_fd < 0) return;
    probe_log(PROBE_NAME ": constructor pid=%d main=%d\n", getpid(), pthread_main_np());
    if (pthread_main_np()) register_probe();
    else dispatch_async(dispatch_get_main_queue(), ^{ register_probe(); });
}
