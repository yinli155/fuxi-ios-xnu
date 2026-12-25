/* Timings for 20F66 startup calls identified in the main-thread stacks.
 * Record before/after values on the main thread. Emit once, outside launch. */
#include <time.h>
#include "az_sb_attention_startup.h"

enum az_sb_phase {
    SB_LAUNCH, SB_STATUS, SB_BACKLIGHT, SB_HUD, SB_TELEPHONY, SB_AUDIO,
    SB_MAIN_SCENE, SB_RESTART_TRANSITION, SB_STARTUP_TRANSITION, SB_BULLETINS,
    SB_DEFERRED_LAUNCH, SB_ICON_VIEW, SB_HOME_VIEW, SB_ROOT_FOLDER, SB_SPOTLIGHT,
    SB_ATTENTION, SB_LOCK_UI, SB_PREPARE_LOCK, SB_EMERGENCY, SB_COVER_APPEAR,
    SB_FLASHLIGHT, SB_KEYBOARD_DOCK, SB_WORKSPACE_START, SB_WORKSPACE_MAIN,
    SB_ICON_INIT, SB_STATUS_INIT, SB_MODEL_STORE, SB_MODEL_SET, SB_MODEL_LAYOUT,
    SB_DID_LAYOUT, SB_ROOT_PRECACHE, SB_RESET_LISTS, SB_CONNECTION_CACHE,
    SB_COVER_LOAD, SB_LOCK_LOAD, SB_PRE_BUDDY,
    SB_FLASH_SHARED, SB_FLASH_AV, SB_FLASH_REMOTE, SB_WIFI_DEFERRED,
    SB_RESET_CREATE, SB_RESET_CONFIGURE, SB_RESET_DELEGATE, SB_RESET_CONTROLLER, SB_RESET_SHEET,
    SB_BL_PROVIDER, SB_BL_START, SB_BL_COMPLETE, SB_BL_SETUP, SB_BL_CLOUD, SB_PHASES
};
static struct {
    uint64_t begin, end, cpu_begin, cpu_end;
    IMP original;
} sb_spans[SB_PHASES];
static int sb_span_closed;

/* Attribute only the foreground launch caller. The same profile connection
 * is also used from a background worker and later by other clients. */
static bool sb_inside_boot_backlight(void)
{
    return pthread_main_np() && sb_spans[SB_BACKLIGHT].begin && !sb_spans[SB_BACKLIGHT].end;
}

struct sb_bl_wait {
    uint64_t begin, end, cpu;
    unsigned req_seq;
    bool post_restore, synchronous;
};
static struct sb_bl_wait sb_bl_waits[16];
static unsigned sb_bl_wait_count;
static unsigned sb_profile_req_seq;
static inline unsigned sb_next_profile_req_seq(void)
{
    return __atomic_add_fetch(&sb_profile_req_seq, 1u, __ATOMIC_RELAXED);
}
static void (*sb_original_bl_wait)(id, SEL, BOOL, BOOL, id);

static void sb_time_bl_wait(id self, SEL cmd, BOOL post_restore, BOOL synchronous, id completion)
{
    struct sb_bl_wait *entry = NULL;
    uint64_t cpu = 0;
    if (sb_inside_boot_backlight()) {
        unsigned index = sb_bl_wait_count++;
        if (index < sizeof(sb_bl_waits)/sizeof(sb_bl_waits[0])) {
            entry = &sb_bl_waits[index];
            entry->req_seq = sb_next_profile_req_seq();
            entry->post_restore = post_restore;
            entry->synchronous = synchronous;
            cpu = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID) / 1000;
            entry->begin = az_boot_us();
        }
    }
    sb_original_bl_wait(self, cmd, post_restore, synchronous, completion);
    if (entry) {
        entry->end = az_boot_us();
        entry->cpu = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID) / 1000 - cpu;
    }
}

static void sb_install_bl_wait(void)
{
    Method m = class_getInstanceMethod(objc_getClass("MCProfileConnection"), sel_registerName(
        "waitForMigrationIncludingPostRestoreMigration:waitUntilCompleted:completion:"));
    if (!m || (uintptr_t)method_getImplementation(m) != slide + 0x19efa0df0UL ||
        method_getNumberOfArguments(m) != 5) return;
    char ret[8]={0}, post[8]={0}, sync[8]={0}, block[16]={0};
    method_getReturnType(m, ret, sizeof(ret));
    method_getArgumentType(m, 2, post, sizeof(post));
    method_getArgumentType(m, 3, sync, sizeof(sync));
    method_getArgumentType(m, 4, block, sizeof(block));
    if (ret[0] != 'v' || post[0] != 'B' || sync[0] != 'B' || strncmp(block, "@?", 2)) return;
    sb_original_bl_wait = (void *)method_getImplementation(m);
    method_setImplementation(m, (IMP)sb_time_bl_wait);
}

/* On 20F66, ActivityKit's subscribeWithOptions:error: stub sends through
 * BoardServices on the caller's thread. During icon setup record the elapsed
 * time of each native send and only the code addresses of the longest one. */
static id (*sb_native_icon_rpc)(id, SEL, id *);
static _Thread_local bool sb_in_icon_init;
static unsigned sb_icon_rpc_count;
static uint64_t sb_icon_rpc_total, sb_icon_rpc_max, sb_icon_rpc_at, sb_icon_rpc_cpu;
static void *sb_icon_rpc_stack[56];
static int sb_icon_rpc_depth;
static void (*sb_native_descriptor_load)(id, SEL);
static unsigned sb_descriptor_calls;
static uint64_t sb_descriptor_total, sb_descriptor_max, sb_descriptor_at, sb_descriptor_cpu;

/* The 20F66 icon manager has already registered its observer at the end of
 * init. Start its normal, lock-taking cache getter now, while the main thread
 * is still constructing the icon model. The native cache handles invalidation
 * and later foreground requests; no descriptors are retained here. */
static id (*sb_original_icon_manager_init)(id, SEL);
static id (*sb_original_personality)(id, SEL, id);
static id sb_launch_widget_provider;
static unsigned sb_personality_calls, sb_personality_same;
static uint64_t sb_personality_total, sb_personality_longest, sb_personality_longest_cpu;
static uint64_t sb_widget_posted, sb_personality_longest_start;
static uintptr_t sb_personality_caller;
static dispatch_group_t sb_widget_load;
static id sb_widget_manager;
static void (*sb_native_default_intent)(id, SEL, id, id, id);
static id (*sb_native_precache_intent)(id, SEL, id, id, BOOL);
static struct { id manager, item, icon; bool precache; } sb_pending_intents[64];
static unsigned sb_pending_count;

/* Compare the foreground call with the worker on the same provider. Keep
 * request/return times even if the worker finishes while main is asleep. */
static id (*sb_native_descriptor_map)(id, SEL);
static void (*sb_native_descriptor_observer)(id, SEL, id);
static struct sb_provider_wait {
    const char *op;
    uintptr_t caller;
    uint64_t begin, end, cpu;
    bool pending;
} sb_provider_waits[16];
static unsigned sb_provider_wait_count;

/* The foreground and the prefetch worker may both enter the same native
 * loader. Only the one background getter owns these clocks. */
struct sb_prime_call {
    uint64_t begin, end, cpu;
    unsigned count;
};
struct sb_prime_sample {
    struct sb_prime_call load, connection;
};
static _Thread_local struct sb_prime_sample *sb_worker_sample;
static _Thread_local id sb_worker_provider;
static id (*sb_native_connection_descriptors)(id, SEL, id *);

static bool sb_prime_call_begin(struct sb_prime_call *call)
{
    if (++call->count != 1) return false;
    call->begin = az_boot_us();
    call->cpu = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID) / 1000;
    return true;
}

static void sb_prime_call_end(struct sb_prime_call *call)
{
    call->cpu = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID) / 1000 - call->cpu;
    call->end = az_boot_us();
}

static id sb_time_connection_descriptors(id self, SEL cmd, id *error)
{
    struct sb_prime_sample *s = sb_worker_sample;
    if (!s || !s->load.begin || s->load.end ||
        (uintptr_t)__builtin_return_address(0) != slide + 0x1921080c4UL ||
        !sb_prime_call_begin(&s->connection))
        return sb_native_connection_descriptors(self, cmd, error);
    id result = sb_native_connection_descriptors(self, cmd, error);
    sb_prime_call_end(&s->connection);
    return result;
}

static struct sb_provider_wait *sb_track_reset_provider(id self, const char *op, uintptr_t pc)
{
    if (!sb_in_icon_init || self != sb_launch_widget_provider ||
        !sb_spans[SB_RESET_LISTS].begin || sb_spans[SB_RESET_LISTS].end ||
        sb_provider_wait_count >= sizeof(sb_provider_waits)/sizeof(sb_provider_waits[0])) return NULL;
    struct sb_provider_wait *w = &sb_provider_waits[sb_provider_wait_count++];
    w->op = op;
    w->caller = pc - slide;
    w->pending = sb_widget_load && dispatch_group_wait(sb_widget_load, DISPATCH_TIME_NOW) != 0;
    w->cpu = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID)/1000;
    w->begin = az_boot_us();
    return w;
}

static void sb_end_reset_provider(struct sb_provider_wait *w)
{
    if (w) {
        w->end = az_boot_us();
        w->cpu = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID)/1000 - w->cpu;
    }
}

static id sb_reset_provider_map(id self, SEL cmd)
{
    struct sb_provider_wait *w = sb_track_reset_provider(self, "map", (uintptr_t)__builtin_return_address(0));
    id result = sb_native_descriptor_map(self, cmd);
    sb_end_reset_provider(w);
    return result;
}

static void sb_reset_provider_observer(id self, SEL cmd, id observer)
{
    struct sb_provider_wait *w = sb_track_reset_provider(self, "observe", (uintptr_t)__builtin_return_address(0));
    sb_native_descriptor_observer(self, cmd, observer);
    sb_end_reset_provider(w);
}

static void sb_install_reset_provider_timing(void)
{
    Class cls = objc_getClass("CHSWidgetDescriptorProvider");
    Method map = class_getInstanceMethod(cls, sel_registerName("descriptorsByExtensionIdentifier"));
    Method observe = class_getInstanceMethod(cls, sel_registerName("addObserver:"));
    char type[8] = {0};
    if (map && (uintptr_t)method_getImplementation(map) == slide + 0x1921074f0UL &&
        method_getNumberOfArguments(map) == 2) {
        method_getReturnType(map, type, sizeof(type));
        if (type[0] == '@') {
            sb_native_descriptor_map = (void *)method_getImplementation(map);
            method_setImplementation(map, (IMP)sb_reset_provider_map);
        }
    }
    if (observe && (uintptr_t)method_getImplementation(observe) == slide + 0x192107810UL &&
        method_getNumberOfArguments(observe) == 3) {
        method_getReturnType(observe, type, sizeof(type));
        if (type[0] != 'v') return;
        method_getArgumentType(observe, 2, type, sizeof(type));
        if (type[0] != '@') return;
        sb_native_descriptor_observer = (void *)method_getImplementation(observe);
        method_setImplementation(observe, (IMP)sb_reset_provider_observer);
    }
}

static bool sb_defer_boot_intent(id manager, id item, id icon, bool precache)
{
    if (!sb_in_icon_init || manager != sb_widget_manager || !item || !icon || !sb_widget_load ||
        sb_pending_count == sizeof(sb_pending_intents)/sizeof(sb_pending_intents[0]) ||
        (!sb_pending_count && dispatch_group_wait(sb_widget_load, DISPATCH_TIME_NOW) == 0)) return false;
    unsigned i = sb_pending_count++;
    id (*send)(id, SEL) = (void *)objc_msgSend;
    SEL retain = sel_registerName("retain");
    sb_pending_intents[i].manager = send(manager, retain);
    sb_pending_intents[i].item = send(item, retain);
    sb_pending_intents[i].icon = send(icon, retain);
    sb_pending_intents[i].precache = precache;
    return true;
}

/* 20F66 iconModel:didAddIcon: makes this void call with a nil view controller
 * for every widget while rebuilding the icon model. Preserve live edits,
 * observers and the native save path. Only defer the boot-time call that
 * would otherwise wait for the descriptor worker holding the provider lock. */
static void sb_queue_default_intent(id self, SEL cmd, id widget, id icon, id controller)
{
    if (!controller && (uintptr_t)__builtin_return_address(0) == slide + 0x1c4519128UL &&
        sb_defer_boot_intent(self, widget, icon, false)) return;
    sb_native_default_intent(self, cmd, widget, icon, controller);
}

/* The root-folder pre-cache enumerator discards this return value on 20F66.
 * Keep the native read and cache fill on the main thread after the provider
 * has populated its cache. Callers consuming an intent always run inline. */
static id sb_queue_precache_intent(id self, SEL cmd, id source, id icon, BOOL create)
{
    if (create && (uintptr_t)__builtin_return_address(0) == slide + 0x1c453b57cUL &&
        sb_in_icon_init && sb_spans[SB_ROOT_PRECACHE].begin && !sb_spans[SB_ROOT_PRECACHE].end &&
        sb_defer_boot_intent(self, source, icon, true)) return nil;
    return sb_native_precache_intent(self, cmd, source, icon, create);
}

static void sb_finish_boot_intents(void)
{
    dispatch_group_t group = sb_widget_load;
    if (!group) return;
    sb_widget_load = NULL;
    if (sb_pending_count) dispatch_group_notify(group, dispatch_get_main_queue(), ^{
        uint64_t start = az_boot_us();
        unsigned queued = sb_pending_count, replayed = 0, cached = 0, requested = 0;
        SEL native = sel_registerName("_loadAndSaveDefaultIntentIfNecessaryForWidget:ofIcon:viewController:");
        SEL fill = sel_registerName("_intentForDataSource:inIcon:creatingIfNecessary:");
        SEL contains = sel_registerName("containsObject:");
        SEL release = sel_registerName("release");
        id (*get)(id, SEL) = (void *)objc_msgSend;
        BOOL (*has)(id, SEL, id) = (void *)objc_msgSend;
        void (*drop)(id, SEL) = (void *)objc_msgSend;
        for (unsigned i = 0; i < queued; ++i) {
            id manager = sb_pending_intents[i].manager, item = sb_pending_intents[i].item;
            id icon = sb_pending_intents[i].icon;
            bool precache = sb_pending_intents[i].precache;
            requested += precache;
            id icons = get(get(manager, sel_registerName("iconModel")), sel_registerName("widgetIcons"));
            SEL members = sel_registerName(precache ? "iconDataSources" : "widgets");
            if (has(icons, contains, icon) && has(get(icon, members), contains, item)) {
                if (precache) {
                    (void)sb_native_precache_intent(manager, fill, item, icon, YES);
                    ++cached;
                } else {
                    sb_native_default_intent(manager, native, item, icon, nil);
                }
                ++replayed;
            }
            memset(&sb_pending_intents[i], 0, sizeof(sb_pending_intents[i]));
            drop(icon, release);
            drop(item, release);
            drop(manager, release);
        }
        sb_pending_count = 0;
        say("az-widget-intents: queued=%u replayed=%u stale=%u main=%d begin=%llu end=%llu\n",
            queued, replayed, queued-replayed, pthread_main_np(), start, az_boot_us());
        say("az-widget-precache: requested=%u replayed=%u\n", requested, cached);
    });
    dispatch_release(group);
}

static id sb_prime_icon_manager(id self, SEL cmd)
{
    /* The provider and its observers must finish native initialization on the
     * main thread before a background getter can use the connection queue. */
    id manager = sb_original_icon_manager_init(self, cmd);
    if (!manager || !pthread_main_np() || __atomic_load_n(&sb_span_closed, __ATOMIC_RELAXED) ||
        sb_widget_posted) return manager;
    SEL getter = sel_registerName("widgetDescriptorProvider");
    Method provider_get = class_getInstanceMethod(object_getClass(manager), getter);
    if (!provider_get || (uintptr_t)method_getImplementation(provider_get) != slide + 0x1c460abe0UL)
        return manager;
    id provider = ((id (*)(id, SEL))objc_msgSend)(manager, getter);
    SEL descriptors = sel_registerName("descriptorsByExtensionIdentifier");
    Method load = provider ? class_getInstanceMethod(object_getClass(provider), descriptors) : NULL;
    if (!load) return manager;
    IMP current = method_getImplementation(load);
    if ((uintptr_t)current != slide + 0x1921074f0UL &&
        !(current == (IMP)sb_reset_provider_map && (uintptr_t)sb_native_descriptor_map == slide + 0x1921074f0UL))
        return manager;
    sb_widget_load = dispatch_group_create();
    if (!sb_widget_load) return manager;
    sb_widget_manager = manager;
    sb_launch_widget_provider = provider;
    uint64_t posted = az_boot_us();
    sb_widget_posted = posted;
    /* This source is compiled as C with blocks. Own the provider explicitly
     * across the asynchronous call, even if the manager is destroyed early. */
    ((id (*)(id, SEL))objc_msgSend)(provider, sel_registerName("retain"));
    dispatch_group_t group = sb_widget_load;
    dispatch_group_async(group, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        id pool = ((id (*)(id, SEL))objc_msgSend)((id)objc_getClass("NSAutoreleasePool"), sel_registerName("new"));
        struct sb_prime_sample sample = {0};
        sb_worker_sample = &sample;
        sb_worker_provider = provider;
        uint64_t begin = az_boot_us();
        uint64_t cpu = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID) / 1000;
        id result = ((id (*)(id, SEL))objc_msgSend)(provider, descriptors);
        cpu = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID) / 1000 - cpu;
        uint64_t end = az_boot_us();
        sb_worker_sample = NULL;
        sb_worker_provider = nil;
        /* Copy values into the reporting block. Do no I/O under the provider
         * lock, or on the critical path of the group's completion. */
        int armed = sb_native_connection_descriptors != NULL;
        dispatch_group_notify(group, dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
            say("az-widget-worker: posted=%llu begin=%llu end=%llu cpu=%llu connection_hook=%d\n",
                posted, begin, end, cpu, armed);
            say("az-widget-child: posted=%llu kind=load count=%u begin=%llu end=%llu cpu=%llu\n",
                posted, sample.load.count, sample.load.begin, sample.load.end, sample.load.cpu);
            say("az-widget-child: posted=%llu kind=connection count=%u begin=%llu end=%llu cpu=%llu\n",
                posted, sample.connection.count, sample.connection.begin, sample.connection.end, sample.connection.cpu);
        });
        say("az-widget-prime: posted=%llu begin=%llu end=%llu worker=%d result=%d\n",
            posted, begin, end, !pthread_main_np(), result != nil);
        ((void (*)(id, SEL))objc_msgSend)(provider, sel_registerName("release"));
        ((void (*)(id, SEL))objc_msgSend)(pool, sel_registerName("drain"));
    });
    return manager;
}

/* Include waiting to acquire the provider's lock in the foreground duration. */
static id sb_time_widget_personality(id self, SEL cmd, id personality)
{
    if (!sb_in_icon_init) return sb_original_personality(self, cmd, personality);
    uint64_t cpu = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID) / 1000;
    uint64_t begin = az_boot_us();
    id result = sb_original_personality(self, cmd, personality);
    uint64_t elapsed = az_boot_us() - begin;
    ++sb_personality_calls;
    sb_personality_same += self == sb_launch_widget_provider;
    sb_personality_total += elapsed;
    if (elapsed > sb_personality_longest) {
        sb_personality_longest = elapsed;
        sb_personality_longest_start = begin;
        sb_personality_longest_cpu = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID) / 1000 - cpu;
        sb_personality_caller = (uintptr_t)__builtin_return_address(0) - slide;
    }
    return result;
}

static void sb_install_widget_prime(void)
{
    Method init = class_getInstanceMethod(objc_getClass("SBHIconManager"), sel_registerName("init"));
    Method fetch = class_getInstanceMethod(objc_getClass("CHSWidgetDescriptorProvider"),
        sel_registerName("descriptorForPersonality:"));
    if (!init || !fetch || method_getNumberOfArguments(init) != 2 || method_getNumberOfArguments(fetch) != 3 ||
        (uintptr_t)method_getImplementation(init) != slide + 0x1c45f0594UL ||
        (uintptr_t)method_getImplementation(fetch) != slide + 0x1921076dcUL) return;
    char ret[8] = {0}, fetch_ret[8] = {0}, arg[8] = {0};
    method_getReturnType(init, ret, sizeof(ret));
    method_getReturnType(fetch, fetch_ret, sizeof(fetch_ret));
    method_getArgumentType(fetch, 2, arg, sizeof(arg));
    if (ret[0] != '@' || fetch_ret[0] != '@' || arg[0] != '@') return;
    sb_original_icon_manager_init = (void *)method_getImplementation(init);
    sb_original_personality = (void *)method_getImplementation(fetch);
    method_setImplementation(fetch, (IMP)sb_time_widget_personality);
    method_setImplementation(init, (IMP)sb_prime_icon_manager);
    Class cls = objc_getClass("SBHIconManager");
    Method call = class_getInstanceMethod(cls, sel_registerName(
        "_loadAndSaveDefaultIntentIfNecessaryForWidget:ofIcon:viewController:"));
    if (!call || method_getNumberOfArguments(call) != 5 ||
        (uintptr_t)method_getImplementation(call) != slide + 0x1c45124d4UL) return;
    char type[16] = {0};
    method_getReturnType(call, type, sizeof(type));
    if (type[0] != 'v') return;
    for (unsigned i = 2; i < 5; ++i) {
        method_getArgumentType(call, i, type, sizeof(type));
        if (type[0] != '@') return;
    }
    sb_native_default_intent = (void *)method_getImplementation(call);
    method_setImplementation(call, (IMP)sb_queue_default_intent);
    Method precache = class_getInstanceMethod(cls, sel_registerName("_intentForDataSource:inIcon:creatingIfNecessary:"));
    if (!precache || method_getNumberOfArguments(precache) != 5 ||
        (uintptr_t)method_getImplementation(precache) != slide + 0x1c450692cUL) return;
    method_getReturnType(precache, type, sizeof(type));
    if (type[0] != '@') return;
    for (unsigned i = 2; i < 5; ++i) {
        method_getArgumentType(precache, i, type, sizeof(type));
        if (type[0] != (i == 4 ? 'B' : '@')) return;
    }
    sb_native_precache_intent = (void *)method_getImplementation(precache);
    method_setImplementation(precache, (IMP)sb_queue_precache_intent);
}

/* Record this exact cold load even if a different service is slowest next boot. */
static void sb_time_descriptor_load(id self, SEL cmd)
{
    struct sb_prime_sample *worker = sb_worker_sample;
    if (worker && self == sb_worker_provider) {
        bool first = sb_prime_call_begin(&worker->load);
        sb_native_descriptor_load(self, cmd);
        if (first) sb_prime_call_end(&worker->load);
        return;
    }
    if (!sb_in_icon_init) {
        sb_native_descriptor_load(self, cmd);
        return;
    }
    uint64_t cpu = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID) / 1000;
    uint64_t at = az_boot_us();
    sb_native_descriptor_load(self, cmd);
    uint64_t elapsed = az_boot_us() - at;
    ++sb_descriptor_calls;
    sb_descriptor_total += elapsed;
    if (elapsed > sb_descriptor_max) {
        sb_descriptor_at = at;
        sb_descriptor_max = elapsed;
        sb_descriptor_cpu = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID) / 1000 - cpu;
    }
}

static id sb_time_icon_rpc(id self, SEL cmd, id *error)
{
    if (!sb_in_icon_init) return sb_native_icon_rpc(self, cmd, error);
    uint64_t cpu = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID) / 1000;
    uint64_t begin = az_boot_us();
    id result = sb_native_icon_rpc(self, cmd, error);
    uint64_t elapsed = az_boot_us() - begin;
    uint64_t cpu_used = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID) / 1000 - cpu;
    ++sb_icon_rpc_count;
    sb_icon_rpc_total += elapsed;
    if (elapsed > sb_icon_rpc_max) {
        sb_icon_rpc_at = begin;
        sb_icon_rpc_cpu = cpu_used;
        sb_icon_rpc_max = elapsed;
        if (elapsed >= 15000) sb_icon_rpc_depth = backtrace(sb_icon_rpc_stack, 56);
    }
    return result;
}

static void sb_install_icon_rpc_timer(void)
{
    Method connection = class_getInstanceMethod(objc_getClass("CHSChronoServicesConnection"),
        sel_registerName("descriptors:"));
    if (connection && method_getNumberOfArguments(connection) == 3 &&
        (uintptr_t)method_getImplementation(connection) == slide + 0x1921156b4UL) {
        char ret[16] = {0}, arg[16] = {0};
        method_getReturnType(connection, ret, sizeof(ret));
        method_getArgumentType(connection, 2, arg, sizeof(arg));
        if (ret[0] == '@' && strstr(arg, "^@")) {
            sb_native_connection_descriptors = (void *)method_getImplementation(connection);
            method_setImplementation(connection, (IMP)sb_time_connection_descriptors);
        }
    }
    Method loader = class_getInstanceMethod(objc_getClass("CHSWidgetDescriptorProvider"),
        sel_registerName("_lock_loadContentInitiallySynchronouslyIfNecessary"));
    if (loader && method_getNumberOfArguments(loader) == 2 &&
        (uintptr_t)method_getImplementation(loader) == slide + 0x192108000UL) {
        char result[8] = {0};
        method_getReturnType(loader, result, sizeof(result));
        if (result[0] == 'v') {
            sb_native_descriptor_load = (void *)method_getImplementation(loader);
            method_setImplementation(loader, (IMP)sb_time_descriptor_load);
        }
    }
    Class cls = objc_getClass("BSXPCServiceConnectionMessage");
    Method method = cls ? class_getInstanceMethod(cls, sel_registerName("sendSynchronouslyWithError:")) : NULL;
    if (!method || method_getNumberOfArguments(method) != 3 ||
        (uintptr_t)method_getImplementation(method) != slide + 0x19b98cdc8UL) return;
    char result[32] = {0}, error[32] = {0};
    method_getReturnType(method, result, sizeof(result));
    method_getArgumentType(method, 2, error, sizeof(error));
    if (result[0] != '@' || !strstr(error, "^@")) return;
    sb_native_icon_rpc = (void *)method_getImplementation(method);
    method_setImplementation(method, (IMP)sb_time_icon_rpc);
}

static void sb_report_icon_rpc(void)
{
    say("az-widget-lookup: armed=%d posted=%llu count=%u same=%u total=%llu max=%llu at=%llu cpu=%llu\n",
        sb_original_personality != NULL, sb_widget_posted, sb_personality_calls, sb_personality_same,
        sb_personality_total, sb_personality_longest, sb_personality_longest_start, sb_personality_longest_cpu);
    say("az-widget-origin: caller=%llx\n", (unsigned long long)sb_personality_caller);
    say("az-widget-descriptors: armed=%d count=%u total=%llu max=%llu at=%llu cpu=%llu\n",
        sb_native_descriptor_load != NULL, sb_descriptor_calls, sb_descriptor_total,
        sb_descriptor_max, sb_descriptor_at, sb_descriptor_cpu);
    say("az-icon-rpc: armed=%d count=%u total=%llu max=%llu at=%llu cpu=%llu depth=%d\n",
        sb_native_icon_rpc != NULL, sb_icon_rpc_count, sb_icon_rpc_total, sb_icon_rpc_max,
        sb_icon_rpc_at, sb_icon_rpc_cpu, sb_icon_rpc_depth);
    for (int i = 0; i < sb_icon_rpc_depth; ++i) {
        Dl_info info = {0};
        uintptr_t pc = (uintptr_t)sb_icon_rpc_stack[i] & 0x0000ffffffffffffULL;
        if (!dladdr((void *)pc, &info) || !info.dli_fbase || !info.dli_fname) continue;
        const char *slash = strrchr(info.dli_fname, '/');
        say("az-icon-rpc-frame: i=%d pc=%.55s+%lx\n", i, slash ? slash + 1 : info.dli_fname,
            (unsigned long)(pc - (uintptr_t)info.dli_fbase));
    }
}

static bool sb_span_begin(enum az_sb_phase phase)
{
    if (__atomic_load_n(&sb_span_closed, __ATOMIC_RELAXED) || !pthread_main_np() || sb_spans[phase].begin)
        return false;
    if (phase >= SB_BL_PROVIDER && !sb_inside_boot_backlight()) return false;
    if (phase >= SB_RESET_CREATE && phase <= SB_RESET_SHEET &&
        (!sb_spans[SB_RESET_LISTS].begin || sb_spans[SB_RESET_LISTS].end)) return false;
    if ((phase == SB_ROOT_PRECACHE || phase == SB_RESET_LISTS) &&
        (!sb_spans[SB_DID_LAYOUT].begin || sb_spans[SB_DID_LAYOUT].end)) return false;
    if (phase >= SB_FLASH_SHARED && phase <= SB_FLASH_REMOTE &&
        (!sb_spans[SB_FLASHLIGHT].begin || sb_spans[SB_FLASHLIGHT].end)) return false;
    sb_spans[phase].cpu_begin = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID) / 1000;
    sb_spans[phase].begin = az_boot_us();
    return true;
}

static void sb_span_end(enum az_sb_phase phase, bool owned)
{
    if (!owned) return;
    sb_spans[phase].end = az_boot_us();
    sb_spans[phase].cpu_end = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID) / 1000;
}

/* On 20F66 the boot-only call in initWithConfiguration: warms the add-widget
 * editor's image cache. It returns void. Do not delay provider installation,
 * actual icon layout, or a later interactive cache update. Main-thread only. */
static struct sb_sheet_job {
    id owner, controller;
    dispatch_group_t group;
    SEL selector;
    uint64_t queued;
    bool worker_pending;
} sb_sheet;

static void sb_finish_sheet(bool live_call)
{
    struct sb_sheet_job job = sb_sheet;
    if (!job.controller) return;
    memset(&sb_sheet, 0, sizeof(sb_sheet));
    id (*get)(id, SEL) = (void *)objc_msgSend;
    void (*drop)(id, SEL) = (void *)objc_msgSend;
    bool current = live_call || get(job.owner, sel_registerName("rootFolderController")) == job.controller;
    uint64_t begin = az_boot_us();
    if (current)
        ((void (*)(id, SEL))sb_spans[SB_RESET_SHEET].original)(job.controller, job.selector);
    uint64_t end = az_boot_us();
    drop(job.controller, sel_registerName("release"));
    drop(job.owner, sel_registerName("release"));
    dispatch_release(job.group);
    say("az-widget-sheet: queued=%llu pending=%d launch_end=%llu begin=%llu end=%llu path=%s main=%d\n",
        job.queued, job.worker_pending, sb_spans[SB_LAUNCH].end, begin, end,
        live_call ? "live" : current ? "idle" : "replaced", pthread_main_np());
}

static void sb_sheet_idle(CFRunLoopObserverRef observer, CFRunLoopActivity activity, void *info)
{
    (void)observer;
    (void)activity;
    (void)info;
    sb_finish_sheet(false);
}

static void sb_schedule_sheet_after_launch(void)
{
    if (!sb_sheet.controller) return;
    /* r543's first swaps began ~407 ms after the delegate returned; its logo
     * fade is 750 ms. Leave this interval to first presentation. Default-mode
     * idle also excludes the touch tracking run loop. No frame polling. */
    dispatch_time_t deadline = dispatch_time(DISPATCH_TIME_NOW, 1500 * NSEC_PER_MSEC);
    dispatch_group_notify(sb_sheet.group, dispatch_get_main_queue(), ^{
        if (!sb_sheet.controller) return;
        dispatch_after(deadline, dispatch_get_main_queue(), ^{
            if (!sb_sheet.controller) return;
            CFRunLoopObserverRef idle = CFRunLoopObserverCreate(NULL, kCFRunLoopBeforeWaiting,
                false, LONG_MAX, sb_sheet_idle, NULL);
            if (!idle) { sb_finish_sheet(false); return; }
            CFRunLoopAddObserver(CFRunLoopGetMain(), idle, kCFRunLoopDefaultMode);
            CFRelease(idle);
        });
    });
}

static void sb_span_reset_sheet(id self, SEL cmd)
{
    bool first = sb_span_begin(SB_RESET_SHEET);
    id (*get)(id, SEL) = (void *)objc_msgSend;
    if (first && sb_in_icon_init && sb_widget_load && sb_widget_manager &&
        sb_spans[SB_LAUNCH].begin && !sb_spans[SB_LAUNCH].end &&
        (uintptr_t)__builtin_return_address(0) == slide + 0x1c45bc02cUL &&
        class_getInstanceMethod(object_getClass(sb_widget_manager), sel_registerName("rootFolderController"))) {
        SEL retain = sel_registerName("retain");
        sb_sheet.owner = get(sb_widget_manager, retain);
        sb_sheet.controller = get(self, retain);
        sb_sheet.selector = cmd;
        sb_sheet.queued = az_boot_us();
        dispatch_retain(sb_widget_load);
        sb_sheet.group = sb_widget_load;
        sb_sheet.worker_pending = dispatch_group_wait(sb_sheet.group, DISPATCH_TIME_NOW) != 0;
    } else if (pthread_main_np() && self == sb_sheet.controller) {
        sb_finish_sheet(true);
    } else {
        ((void (*)(id, SEL))sb_spans[SB_RESET_SHEET].original)(self, cmd);
    }
    sb_span_end(SB_RESET_SHEET, first);
}

#include "az_sb_layout_report.h"

static void sb_span_launch(id self, SEL cmd, id arg)
{
    bool first = sb_span_begin(SB_LAUNCH);
    ((void (*)(id, SEL, id))sb_spans[SB_LAUNCH].original)(self, cmd, arg);
    sb_span_end(SB_LAUNCH, first);
    if (first) {
        sb_schedule_sheet_after_launch();
        sb_schedule_layout_report();
    }
}

#define SB_VOID_SPAN(name, phase) \
    static void name(id self, SEL cmd) { \
        bool first = sb_span_begin(phase); \
        ((void (*)(id, SEL))sb_spans[phase].original)(self, cmd); \
        sb_span_end(phase, first); \
    }
SB_VOID_SPAN(sb_span_status, SB_STATUS)
SB_VOID_SPAN(sb_span_backlight, SB_BACKLIGHT)
SB_VOID_SPAN(sb_span_hud, SB_HUD)
SB_VOID_SPAN(sb_span_bulletins, SB_BULLETINS)
SB_VOID_SPAN(sb_span_deferred, SB_DEFERRED_LAUNCH)
SB_VOID_SPAN(sb_span_icons, SB_ICON_VIEW)
SB_VOID_SPAN(sb_span_home, SB_HOME_VIEW)
SB_VOID_SPAN(sb_span_spotlight, SB_SPOTLIGHT)
SB_VOID_SPAN(sb_span_lock, SB_LOCK_UI)
SB_VOID_SPAN(sb_span_prepare_lock, SB_PREPARE_LOCK)
SB_VOID_SPAN(sb_span_keyboard, SB_KEYBOARD_DOCK)
SB_VOID_SPAN(sb_span_model_store, SB_MODEL_STORE)
SB_VOID_SPAN(sb_span_model_layout, SB_MODEL_LAYOUT)
SB_VOID_SPAN(sb_span_root_precache, SB_ROOT_PRECACHE)
SB_VOID_SPAN(sb_span_reset_lists, SB_RESET_LISTS)
SB_VOID_SPAN(sb_span_cover_load, SB_COVER_LOAD)
SB_VOID_SPAN(sb_span_lock_load, SB_LOCK_LOAD)
SB_VOID_SPAN(sb_span_pre_buddy, SB_PRE_BUDDY)
SB_VOID_SPAN(sb_span_bl_complete, SB_BL_COMPLETE)
#undef SB_VOID_SPAN

#include "az_sb_flash_startup.h"

#define SB_OBJECT_ARG_SPAN(name, phase) \
    static void name(id self, SEL cmd, id arg) { \
        bool first = sb_span_begin(phase); \
        ((void (*)(id, SEL, id))sb_spans[phase].original)(self, cmd, arg); \
        sb_span_end(phase, first); \
    }
SB_OBJECT_ARG_SPAN(sb_span_main_scene, SB_MAIN_SCENE)
SB_OBJECT_ARG_SPAN(sb_span_restart, SB_RESTART_TRANSITION)
SB_OBJECT_ARG_SPAN(sb_span_transition, SB_STARTUP_TRANSITION)
SB_OBJECT_ARG_SPAN(sb_span_workspace_main, SB_WORKSPACE_MAIN)
SB_OBJECT_ARG_SPAN(sb_span_model_set, SB_MODEL_SET)
SB_OBJECT_ARG_SPAN(sb_span_did_layout, SB_DID_LAYOUT)
SB_OBJECT_ARG_SPAN(sb_span_reset_configure, SB_RESET_CONFIGURE)
#undef SB_OBJECT_ARG_SPAN

static void sb_span_reset_delegate(id self, SEL cmd, id manager, id config)
{
    bool first = sb_span_begin(SB_RESET_DELEGATE);
    ((void (*)(id, SEL, id, id))sb_spans[SB_RESET_DELEGATE].original)(self, cmd, manager, config);
    sb_span_end(SB_RESET_DELEGATE, first);
}

static id sb_span_folder(id self, SEL cmd, id config)
{
    bool first = sb_span_begin(SB_ROOT_FOLDER);
    id result = ((id (*)(id, SEL, id))sb_spans[SB_ROOT_FOLDER].original)(self, cmd, config);
    sb_span_end(SB_ROOT_FOLDER, first);
    return result;
}

static id sb_span_attention(id self, SEL cmd)
{
    bool first = sb_span_begin(SB_ATTENTION);
    id result = ((id (*)(id, SEL))sb_spans[SB_ATTENTION].original)(self, cmd);
    sb_span_end(SB_ATTENTION, first);
    return result;
}

static id sb_span_connection_cache(id self, SEL cmd)
{
    bool first = sb_span_begin(SB_CONNECTION_CACHE);
    id result = ((id (*)(id, SEL))sb_spans[SB_CONNECTION_CACHE].original)(self, cmd);
    sb_span_end(SB_CONNECTION_CACHE, first);
    return result;
}

static BOOL sb_span_emergency(id self, SEL cmd)
{
    bool first = sb_span_begin(SB_EMERGENCY);
    BOOL result = ((BOOL (*)(id, SEL))sb_spans[SB_EMERGENCY].original)(self, cmd);
    sb_span_end(SB_EMERGENCY, first);
    return result;
}

static void sb_span_cover(id self, SEL cmd, BOOL animated)
{
    bool first = sb_span_begin(SB_COVER_APPEAR);
    ((void (*)(id, SEL, BOOL))sb_spans[SB_COVER_APPEAR].original)(self, cmd, animated);
    sb_span_end(SB_COVER_APPEAR, first);
}

/* 20F66 has just installed its observers on the default main-runloop center.
 * Overlap the read-only CommCenter request with icon loading. Discard its result;
 * the later lock-screen request still reads the current state and handles errors. */
static void sb_prime_telephony_service(void)
{
    void *(*center_get)(void) = dlsym(RTLD_DEFAULT, "CTTelephonyCenterGetDefault");
    uint64_t (*query)(void *, uint8_t *) = dlsym(RTLD_DEFAULT, "_CTServerConnectionGetEmergencyCallBackMode");
    if ((uintptr_t)center_get != slide + 0x1881500d4UL ||
        (uintptr_t)query != slide + 0x1881cc240UL) return;
    void *center = center_get();
    if (!center) return;
    uint64_t posted = az_boot_us();
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        uint8_t unused = 0;
        uint64_t begin = az_boot_us();
        uint64_t status = query(center, &unused);
        say("az-radio-prime: queued=%llu begin=%llu end=%llu worker=%d error=%u\n",
            posted, begin, az_boot_us(), !pthread_main_np(), (unsigned)(status >> 32));
    });
}

static id sb_span_telephony(id self, SEL cmd, id provider, id wifi, id bluetooth)
{
    bool first = sb_span_begin(SB_TELEPHONY);
    id result = ((id (*)(id, SEL, id, id, id))sb_spans[SB_TELEPHONY].original)(self, cmd, provider, wifi, bluetooth);
    sb_span_end(SB_TELEPHONY, first);
    if (first && result) sb_prime_telephony_service();
    return result;
}

static id sb_span_audio(id self, SEL cmd)
{
    bool first = sb_span_begin(SB_AUDIO);
    id result = ((id (*)(id, SEL))sb_spans[SB_AUDIO].original)(self, cmd);
    sb_span_end(SB_AUDIO, first);
    return result;
}

static id sb_span_workspace_start(id self, SEL cmd)
{
    bool first = sb_span_begin(SB_WORKSPACE_START);
    id result = ((id (*)(id, SEL))sb_spans[SB_WORKSPACE_START].original)(self, cmd);
    sb_span_end(SB_WORKSPACE_START, first);
    return result;
}

#define SB_INIT_SCENE_SPAN(name, phase) \
    static id name(id self, SEL cmd, id scene) { \
        bool first = sb_span_begin(phase); \
        id result = ((id (*)(id, SEL, id))sb_spans[phase].original)(self, cmd, scene); \
        sb_span_end(phase, first); \
        return result; \
    }
SB_INIT_SCENE_SPAN(sb_span_status_init, SB_STATUS_INIT)
SB_INIT_SCENE_SPAN(sb_span_reset_create, SB_RESET_CREATE)
SB_INIT_SCENE_SPAN(sb_span_reset_controller, SB_RESET_CONTROLLER)
SB_INIT_SCENE_SPAN(sb_span_bl_provider, SB_BL_PROVIDER)
SB_INIT_SCENE_SPAN(sb_span_bl_start, SB_BL_START)
#undef SB_INIT_SCENE_SPAN

static id sb_span_bl_setup(id self, SEL cmd)
{
    bool first = sb_span_begin(SB_BL_SETUP);
    id result = ((id (*)(id, SEL))sb_spans[SB_BL_SETUP].original)(self, cmd);
    sb_span_end(SB_BL_SETUP, first);
    return result;
}

static id sb_span_flash_shared(id self, SEL cmd)
{
    bool first = sb_span_begin(SB_FLASH_SHARED);
    id result = ((id (*)(id, SEL))sb_spans[SB_FLASH_SHARED].original)(self, cmd);
    sb_span_end(SB_FLASH_SHARED, first);
    return result;
}

static id sb_span_flash_av(id self, SEL cmd)
{
    bool first = sb_span_begin(SB_FLASH_AV);
    id result = ((id (*)(id, SEL))sb_spans[SB_FLASH_AV].original)(self, cmd);
    sb_span_end(SB_FLASH_AV, first);
    return result;
}

#include "az_sb_wifi_startup.h"

static id sb_span_wifi_deferred(id self, SEL cmd)
{
    bool first = (uintptr_t)__builtin_return_address(0) == slide + 0x1c4abccd4UL &&
        sb_span_begin(SB_WIFI_DEFERRED);
    id result = sb_wifi_request(self, cmd, first);
    sb_span_end(SB_WIFI_DEFERRED, first);
    return result;
}

static BOOL sb_span_bl_cloud(id self, SEL cmd)
{
    bool first = sb_span_begin(SB_BL_CLOUD);
    BOOL result = ((BOOL (*)(id, SEL))sb_spans[SB_BL_CLOUD].original)(self, cmd);
    sb_span_end(SB_BL_CLOUD, first);
    return result;
}

static id sb_span_icon_init(id self, SEL cmd, id scene)
{
    bool first = sb_span_begin(SB_ICON_INIT);
    if (first) sb_in_icon_init = true;
    id result = ((id (*)(id, SEL, id))sb_spans[SB_ICON_INIT].original)(self, cmd, scene);
    if (first) sb_in_icon_init = false;
    sb_span_end(SB_ICON_INIT, first);
    if (first) sb_finish_boot_intents();
    return result;
}

static const struct {
    const char *name, *cls, *selector;
    uintptr_t address;
    IMP wrapper;
    char ret;
    unsigned arguments;
} sb_span_specs[SB_PHASES] = {
    [SB_LAUNCH] = {"delegate", "SpringBoard", "applicationDidFinishLaunching:",
        0x1c4ab7ca0UL, (IMP)sb_span_launch, 'v', 3},
    [SB_STATUS] = {"status", "SpringBoard", "_startSystemStatusServerAndFriends",
        0x1c4ab82acUL, (IMP)sb_span_status, 'v', 2},
    [SB_BACKLIGHT] = {"backlight", "SpringBoard", "_prepareBacklightServices",
        0x1c4abd198UL, (IMP)sb_span_backlight, 'v', 2},
    [SB_HUD] = {"hud", "SpringBoard", "_setUpHUDControllerAndFriends",
        0x1c4ab862cUL, (IMP)sb_span_hud, 'v', 2},
    [SB_TELEPHONY] = {"telephony", "SBTelephonyManager", "initWithStateProvider:wifiDomain:bluetoothController:",
        0x1c4b2611cUL, (IMP)sb_span_telephony, '@', 5},
    [SB_AUDIO] = {"audio", "AVSystemController", "sharedInstance",
        0x195a5f800UL, (IMP)sb_span_audio, '@', 2},
    [SB_MAIN_SCENE] = {"main_scene", "SpringBoard", "_completeStartupAfterMainSceneConnect:",
        0x1c4ab87c8UL, (IMP)sb_span_main_scene, 'v', 3},
    [SB_RESTART_TRANSITION] = {"restart_transition", "SBRestartManager", "initializeAndRunStartupTransition:",
        0x1c4fc79d4UL, (IMP)sb_span_restart, 'v', 3},
    [SB_STARTUP_TRANSITION] = {"startup_transition", "SBStartupTransitionController", "initializeAndRunStartupTransition:",
        0x1c4d1f260UL, (IMP)sb_span_transition, 'v', 3},
    [SB_BULLETINS] = {"bulletin_server", "SpringBoard", "_startBulletinBoardServer",
        0x1c4ab78f0UL, (IMP)sb_span_bulletins, 'v', 2},
    [SB_DEFERRED_LAUNCH] = {"deferred_launch", "SpringBoard", "_performDeferredLaunchWork",
        0x1c4ab7c10UL, (IMP)sb_span_deferred, 'v', 2},
    [SB_ICON_VIEW] = {"icons", "SBIconController", "loadView",
        0x1c4be6d20UL, (IMP)sb_span_icons, 'v', 2},
    [SB_HOME_VIEW] = {"home_view", "SBHomeScreenViewController", "loadView",
        0x1c4f3f0d0UL, (IMP)sb_span_home, 'v', 2},
    [SB_ROOT_FOLDER] = {"root_folder", "SBRootFolderView", "initWithConfiguration:",
        0x1c45d3e90UL, (IMP)sb_span_folder, '@', 3},
    [SB_SPOTLIGHT] = {"spotlight", "SBSpotlightPresentableViewController", "viewDidLoad",
        0x1c4fdff34UL, (IMP)sb_span_spotlight, 'v', 2},
    [SB_ATTENTION] = {"attention", "SBAttentionAwarenessClient", "init",
        0x1c4e81d84UL, (IMP)sb_span_attention, '@', 2},
    [SB_LOCK_UI] = {"lock_ui", "SBLockScreenManager", "_lockUI",
        0x1c4a6b934UL, (IMP)sb_span_lock, 'v', 2},
    [SB_PREPARE_LOCK] = {"prepare_lock", "SBDashBoardLockScreenEnvironment", "prepareForUILock",
        0x1c5000fa0UL, (IMP)sb_span_prepare_lock, 'v', 2},
    [SB_EMERGENCY] = {"telephony_emergency", "SBTelephonyManager", "isInEmergencyCallbackMode",
        0x1c4a2c610UL, (IMP)sb_span_emergency, 'B', 2},
    [SB_COVER_APPEAR] = {"cover_appear", "CSCoverSheetViewController", "viewWillAppear:",
        0x1c485a0ccUL, (IMP)sb_span_cover, 'v', 3},
    [SB_FLASHLIGHT] = {"cover_flashlight", "CSQuickActionsViewController", "_setupFlashlight",
        0x1c488256cUL, (IMP)sb_span_flashlight, 'v', 2},
    [SB_KEYBOARD_DOCK] = {"keyboard_dock", "UISystemKeyboardDockController", "loadView",
        0x188d93f50UL, (IMP)sb_span_keyboard, 'v', 2},
    [SB_WORKSPACE_START] = {"workspace_start", "SBMainWorkspace", "start",
        0x1c4adab7cUL, (IMP)sb_span_workspace_start, '@', 2},
    [SB_WORKSPACE_MAIN] = {"workspace_main", "SBMainWorkspace", "setMainWindowScene:",
        0x1c4aeadfcUL, (IMP)sb_span_workspace_main, 'v', 3},
    [SB_ICON_INIT] = {"icon_controller", "SBIconController", "initWithMainDisplayWindowScene:",
        0x1c4be519cUL, (IMP)sb_span_icon_init, '@', 3},
    [SB_STATUS_INIT] = {"status_aggregator", "SBStatusBarStateAggregator", "initWithMainDisplayWindowScene:",
        0x1c50403bcUL, (IMP)sb_span_status_init, '@', 3},
    [SB_MODEL_STORE] = {"model_store", "SBIconController", "_updateIconModelStore",
        0x1c4bed0d0UL, (IMP)sb_span_model_store, 'v', 2},
    [SB_MODEL_SET] = {"set_icon_model", "SBHIconManager", "setIconModel:",
        0x1c45f0c44UL, (IMP)sb_span_model_set, 'v', 3},
    [SB_MODEL_LAYOUT] = {"icon_layout", "SBHIconModel", "layout",
        0x1c44faf78UL, (IMP)sb_span_model_layout, 'v', 2},
    [SB_DID_LAYOUT] = {"icon_did_layout", "SBHIconManager", "_iconModelDidLayout:",
        0x1c453fbf4UL, (IMP)sb_span_did_layout, 'v', 3},
    [SB_ROOT_PRECACHE] = {"root_icon_precache", "SBHIconManager", "_precacheDataForRootIcons",
        0x1c4533518UL, (IMP)sb_span_root_precache, 'v', 2},
    [SB_RESET_LISTS] = {"root_reset_lists", "SBHIconManager", "_finishResetRootIconLists",
        0x1c454dbc0UL, (IMP)sb_span_reset_lists, 'v', 2},
    [SB_CONNECTION_CACHE] = {"widget_connection_cache", "CHSChronoServicesConnection", "cachedDescriptorsByIdentifier",
        0x192114a24UL, (IMP)sb_span_connection_cache, '@', 2},
    [SB_COVER_LOAD] = {"load_cover_views", "SBCoverSheetPresentationManager", "loadViewsIfNeeded",
        0x1c4d70cfcUL, (IMP)sb_span_cover_load, 'v', 2},
    [SB_LOCK_LOAD] = {"load_lock_views", "SBLockScreenManager", "loadViewsIfNeeded",
        0x1c50a7130UL, (IMP)sb_span_lock_load, 'v', 2},
    [SB_PRE_BUDDY] = {"pre_setup_work", "SBGreenController", "performPreBuddyWork",
        0x1c4b68a48UL, (IMP)sb_span_pre_buddy, 'v', 2},
    [SB_FLASH_SHARED] = {"cover_flash_shared", "SBUIFlashlightController", "sharedInstance",
        0x1f0324dfcUL, (IMP)sb_span_flash_shared, '@', 2},
    [SB_FLASH_AV] = {"cover_flash_av", "AVFlashlight", "init",
        0x19f0825acUL, (IMP)sb_span_flash_av, '@', 2},
    [SB_FLASH_REMOTE] = {"cover_flash_remote", "AVFlashlight", "_setupFlashlight",
        0x19f08235cUL, (IMP)sb_span_flash_remote, 'v', 2},
    [SB_WIFI_DEFERRED] = {"wifi_deferred_shared", "SBWiFiManager", "sharedInstance",
        0x1c4a07e70UL, (IMP)sb_span_wifi_deferred, '@', 2},
    [SB_RESET_CREATE] = {"reset_create", "SBHIconManager", "_createRootFolderControllerForRootFolder:",
        0x1c45f1b04UL, (IMP)sb_span_reset_create, '@', 3},
    [SB_RESET_CONFIGURE] = {"reset_configure", "SBHIconManager", "_configureRootFolderConfiguration:",
        0x1c45f1914UL, (IMP)sb_span_reset_configure, 'v', 3},
    [SB_RESET_DELEGATE] = {"reset_delegate", "SBIconController", "iconManager:willUseRootFolderControllerConfiguration:",
        0x1c4bf7118UL, (IMP)sb_span_reset_delegate, 'v', 4},
    [SB_RESET_CONTROLLER] = {"reset_controller", "SBRootFolderController", "initWithConfiguration:",
        0x1c45bbd48UL, (IMP)sb_span_reset_controller, '@', 3},
    [SB_RESET_SHEET] = {"reset_widget_sheet", "SBRootFolderController", "_updateAddWidgetSheetIconCache",
        0x1c45bcadcUL, (IMP)sb_span_reset_sheet, 'v', 2},
    [SB_BL_PROVIDER] = {"bl_provider", "SBBacklightPlatformProvider", "initWithBacklightEnvironmentSessionProvider:",
        0x1c4fb0dd0UL, (IMP)sb_span_bl_provider, '@', 3},
    [SB_BL_START] = {"bl_start", "BLSHService", "startServiceWithPlatformProvider:",
        0x1eebd8ffcUL, (IMP)sb_span_bl_start, '@', 3},
    [SB_BL_COMPLETE] = {"bl_complete", "SBBacklightPlatformProvider", "completeInitializationAfterBLSStartup",
        0x1c4fb1174UL, (IMP)sb_span_bl_complete, 'v', 2},
    [SB_BL_SETUP] = {"bl_setup", "SBSetupManager", "init",
        0x1c4cdcedcUL, (IMP)sb_span_bl_setup, '@', 2},
    [SB_BL_CLOUD] = {"bl_cloud", "MCProfileConnection", "shouldShowCloudConfigurationUI",
        0x19efd19e4UL, (IMP)sb_span_bl_cloud, 'B', 2},
};

static void install_sb_startup_spans(void)
{
    if (!az_boot_on) return;
    sb_install_attention_start();
    sb_install_icon_rpc_timer();
    sb_install_widget_prime();
    sb_install_layout_report();
    sb_install_reset_provider_timing();
    sb_install_bl_wait();
    for (unsigned i = 0; i < SB_PHASES; ++i) {
        Class cls = objc_getClass(sb_span_specs[i].cls);
        SEL cmd = sel_registerName(sb_span_specs[i].selector);
        Method method = (i == SB_AUDIO || i == SB_WORKSPACE_START || i == SB_BL_START ||
                         i == SB_FLASH_SHARED || i == SB_WIFI_DEFERRED) ?
            class_getClassMethod(cls, cmd) : class_getInstanceMethod(cls, cmd);
        if (!method || method_getNumberOfArguments(method) != sb_span_specs[i].arguments) continue;
        char type[32] = {0};
        method_getReturnType(method, type, sizeof(type));
        if (type[0] != sb_span_specs[i].ret) continue;
        bool args_match = true;
        for (unsigned arg = 2; arg < sb_span_specs[i].arguments; ++arg) {
            method_getArgumentType(method, arg, type, sizeof(type));
            if (type[0] != (i == SB_COVER_APPEAR ? 'B' : '@')) args_match = false;
        }
        IMP original = method_getImplementation(method);
        if (!args_match || (uintptr_t)original != slide + sb_span_specs[i].address) continue;
        sb_spans[i].original = original;
        method_setImplementation(method, sb_span_specs[i].wrapper);
    }
    sb_wifi_install();
    sb_flash_install();
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 12 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
        __atomic_store_n(&sb_span_closed, 1, __ATOMIC_RELEASE);
        sb_report_attention_start();
        sb_wifi_report();
        sb_report_icon_rpc();
        for (unsigned i = 0; i < sb_provider_wait_count; ++i) {
            struct sb_provider_wait *w = &sb_provider_waits[i];
            say("az-reset-provider: op=%s caller=%lx pending=%d begin=%llu end=%llu cpu=%llu\n",
                w->op, (unsigned long)w->caller, w->pending, w->begin, w->end, w->cpu);
        }
        say("az-backlight-profile: armed=%d count=%u\n", sb_original_bl_wait != NULL, sb_bl_wait_count);
        for (unsigned i = 0; i < sb_bl_wait_count && i < sizeof(sb_bl_waits)/sizeof(sb_bl_waits[0]); ++i) {
            struct sb_bl_wait *w = &sb_bl_waits[i];
            say("az-backlight-wait: i=%u begin=%llu end=%llu cpu=%llu post=%d sync=%d req_seq=%u kind=wait pid=%d\n",
                i, w->begin, w->end, w->cpu, w->post_restore, w->synchronous, w->req_seq, (int)getpid());
        }
        for (unsigned i = 0; i < SB_PHASES; ++i) {
            say("az-startup-span: phase=%s armed=%d begin=%llu end=%llu cpu0=%llu cpu1=%llu\n",
                sb_span_specs[i].name, sb_spans[i].original != NULL, sb_spans[i].begin, sb_spans[i].end,
                sb_spans[i].cpu_begin, sb_spans[i].cpu_end);
        }
    });
}
