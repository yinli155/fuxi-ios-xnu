/* On 20F66 one deferred boot call asks for the singleton and immediately
 * discards it. r527 caught this call waiting inside dispatch_once while a
 * different thread constructed the manager. Keep that thread's normal
 * creation, callbacks and publication. Only the discard site can skip joining
 * it. Every caller that consumes the result still calls the native getter. */
enum sb_wifi_state { SB_WIFI_COLD, SB_WIFI_CLAIMING, SB_WIFI_OFF_MAIN, SB_WIFI_ON_MAIN, SB_WIFI_PUBLISHED };
struct sb_wifi_interval { uint64_t start, end, cpu; };
static struct sb_wifi_interval sb_wifi_init_time, sb_wifi_spawn_time, sb_wifi_device_time;
static int sb_wifi_state, sb_wifi_skipped, sb_wifi_init_ok, sb_wifi_shared_ok;
static int sb_wifi_boot_posted;
static unsigned sb_wifi_tid;
static bool sb_wifi_armed;
static uint64_t sb_wifi_returned;
static _Thread_local bool sb_wifi_in_getter, sb_wifi_owner;
static Class sb_wifi_class;
static id (*sb_wifi_native_init)(id, SEL);
static void (*sb_wifi_native_spawn)(id, SEL), (*sb_wifi_native_device)(id, SEL);

static void sb_wifi_begin(struct sb_wifi_interval *t)
{
    t->cpu = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID)/1000;
    t->start = az_boot_us();
}

static void sb_wifi_end(struct sb_wifi_interval *t)
{
    t->end = az_boot_us();
    t->cpu = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID)/1000 - t->cpu;
}

static id sb_wifi_time_init(id self, SEL cmd)
{
    int expected = SB_WIFI_COLD;
    if (!sb_wifi_in_getter || object_getClass(self) != sb_wifi_class ||
        !__atomic_compare_exchange_n(&sb_wifi_state, &expected, SB_WIFI_CLAIMING, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
        return sb_wifi_native_init(self, cmd);
    sb_wifi_owner = true;
    sb_wifi_tid = pthread_mach_thread_np(pthread_self());
    sb_wifi_begin(&sb_wifi_init_time);
    __atomic_store_n(&sb_wifi_state, pthread_main_np() ? SB_WIFI_ON_MAIN : SB_WIFI_OFF_MAIN, __ATOMIC_RELEASE);
    id result = sb_wifi_native_init(self, cmd);
    sb_wifi_end(&sb_wifi_init_time);
    sb_wifi_init_ok = result != nil;
    return result;
}

static void sb_wifi_time_child(id self, SEL cmd, void (*original)(id, SEL), struct sb_wifi_interval *t)
{
    if (!sb_wifi_owner || t->start) {
        original(self, cmd);
        return;
    }
    sb_wifi_begin(t);
    original(self, cmd);
    sb_wifi_end(t);
}

static void sb_wifi_time_spawn(id self, SEL cmd)
{
    sb_wifi_time_child(self, cmd, sb_wifi_native_spawn, &sb_wifi_spawn_time);
}

static void sb_wifi_time_device(id self, SEL cmd)
{
    sb_wifi_time_child(self, cmd, sb_wifi_native_device, &sb_wifi_device_time);
}

static Method sb_wifi_method(const char *name, uintptr_t address, char ret)
{
    Method m = class_getInstanceMethod(sb_wifi_class, sel_registerName(name));
    if (!m || (uintptr_t)method_getImplementation(m) != slide + address || method_getNumberOfArguments(m) != 2)
        return NULL;
    char type[16] = {0};
    method_getReturnType(m, type, sizeof(type));
    return type[0] == ret ? m : NULL;
}

static void sb_wifi_install(void)
{
    if (!sb_spans[SB_WIFI_DEFERRED].original) return;
    sb_wifi_class = objc_getClass("SBWiFiManager");
    if (!sb_wifi_class) return;
    Method init = sb_wifi_method("init", 0x1c4bc6f80UL, '@');
    Method spawn = sb_wifi_method("_lock_spawnManagerCallbackThread", 0x1c4bc77f4UL, 'v');
    Method device = sb_wifi_method("_updateWiFiDevice", 0x1c4bc8bb4UL, 'v');
    /* LDR class, BL sharedInstance, MOV FP,FP, BL unsafeClaim, then
     * ADRP/LDR a different receiver into X0. No later use of the result. */
    static const uint32_t discard_site[] = {
        0x900ce868, 0xf9456100, 0x9428475c, 0xaa1d03fd, 0x9559e48e, 0x900ce868, 0xf9456500
    };
    if (!init || memcmp((const void *)(slide + 0x1c4abccc8UL), discard_site, sizeof(discard_site))) return;
    sb_wifi_native_init = (void *)method_getImplementation(init);
    if (spawn) {
        sb_wifi_native_spawn = (void *)method_getImplementation(spawn);
        method_setImplementation(spawn, (IMP)sb_wifi_time_spawn);
    }
    if (device) {
        sb_wifi_native_device = (void *)method_getImplementation(device);
        method_setImplementation(device, (IMP)sb_wifi_time_device);
    }
    method_setImplementation(init, (IMP)sb_wifi_time_init);
    __atomic_store_n(&sb_wifi_armed, true, __ATOMIC_RELEASE);
}

static id sb_wifi_request(id self, SEL cmd, bool discard)
{
    id (*original)(id, SEL) = (void *)sb_spans[SB_WIFI_DEFERRED].original;
    if (!__atomic_load_n(&sb_wifi_armed, __ATOMIC_ACQUIRE) || self != (id)sb_wifi_class)
        return original(self, cmd);
    int state = __atomic_load_n(&sb_wifi_state, __ATOMIC_ACQUIRE);
    /* This checked, unused-result boot call can itself become the first native
     * owner. r534: the UI then waited for the new callback thread for 912 ms.
     * Issue the very same request once off-main in this case. No consumer,
     * callback, runloop registration or publication is replaced. */
    if (discard && state == SB_WIFI_COLD && !sb_wifi_in_getter && pthread_main_np() &&
        !__atomic_exchange_n(&sb_wifi_boot_posted, 1, __ATOMIC_ACQ_REL)) {
        uint64_t posted = az_boot_us();
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            id (*send)(id, SEL) = (void *)objc_msgSend;
            id pool = send((id)objc_getClass("NSAutoreleasePool"), sel_registerName("new"));
            uint64_t begin = az_boot_us();
            id manager = sb_wifi_request(self, cmd, false);
            say("az-wifi-bootstrap: posted=%llu begin=%llu end=%llu worker=%d ready=%d\n",
                posted, begin, az_boot_us(), !pthread_main_np(), manager != nil);
            ((void (*)(id, SEL))objc_msgSend)(pool, sel_registerName("drain"));
        });
        return nil;
    }
    if (discard && state == SB_WIFI_OFF_MAIN) {
        sb_wifi_skipped = 1;
        return nil;
    }
    if (state != SB_WIFI_COLD || sb_wifi_in_getter) return original(self, cmd);
    sb_wifi_in_getter = true;
    id result = original(self, cmd);
    sb_wifi_in_getter = false;
    if (sb_wifi_owner) {
        sb_wifi_shared_ok = result != nil;
        sb_wifi_returned = az_boot_us();
        sb_wifi_owner = false;
        __atomic_store_n(&sb_wifi_state, SB_WIFI_PUBLISHED, __ATOMIC_RELEASE);
    }
    return result;
}

static void sb_wifi_report(void)
{
    int state = __atomic_load_n(&sb_wifi_state, __ATOMIC_ACQUIRE);
    say("az-wifi-boot: armed=%d state=%d skipped=%d spawn=%d device=%d\n",
        __atomic_load_n(&sb_wifi_armed, __ATOMIC_ACQUIRE), state, sb_wifi_skipped,
        sb_wifi_native_spawn != NULL, sb_wifi_native_device != NULL);
    if (state != SB_WIFI_PUBLISHED) return;
    say("az-wifi-owner: tid=%u init_ok=%d shared_ok=%d returned=%llu\n",
        sb_wifi_tid, sb_wifi_init_ok, sb_wifi_shared_ok, sb_wifi_returned);
    const struct sb_wifi_interval *intervals[] = {&sb_wifi_init_time,&sb_wifi_spawn_time,&sb_wifi_device_time};
    const char *names[] = {"init","callback_thread","update_device"};
    for (unsigned i=0; i<3; ++i)
        say("az-wifi-time: phase=%s begin=%llu end=%llu cpu=%llu\n",
            names[i], intervals[i]->start, intervals[i]->end, intervals[i]->cpu);
}
