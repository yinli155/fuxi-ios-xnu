/* Prime the actual class Spotlight allocates. r526 completed the preferences
 * read 2.398 s before Spotlight but still waited 2.780 s to enter the client
 * initializer. A normal class message enters ObjC's once-only initialization
 * and the same native preferences read without creating a client or a sensor. */
enum sb_aw_phase { SB_AW_PREFS, SB_AW_CLIENT, SB_AW_SERVICE, SB_AW_WARM, SB_AW_PHASES };
struct sb_aw_time {
    int state, main, warmer;
    unsigned thread;
    uint64_t start, end, cpu;
};
static struct sb_aw_time sb_aw_times[SB_AW_PHASES];
static _Thread_local bool sb_aw_warmer;
static Class sb_aw_preferences, sb_aw_client;
static void (*sb_aw_native_prefs)(id, SEL), (*sb_aw_native_client)(id, SEL);
static id (*sb_aw_native_service)(id, SEL, id);
static uint64_t sb_aw_posted;

static bool sb_aw_begin(enum sb_aw_phase phase)
{
    struct sb_aw_time *t = &sb_aw_times[phase];
    int expected = 0;
    if (!__atomic_compare_exchange_n(&t->state, &expected, 1, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) return false;
    t->thread = pthread_mach_thread_np(pthread_self());
    t->main = pthread_main_np();
    t->warmer = sb_aw_warmer;
    t->cpu = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID) / 1000;
    t->start = az_boot_us();
    return true;
}

static void sb_aw_end(enum sb_aw_phase phase)
{
    struct sb_aw_time *t = &sb_aw_times[phase];
    t->end = az_boot_us();
    t->cpu = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID) / 1000 - t->cpu;
    __atomic_store_n(&t->state, 2, __ATOMIC_RELEASE);
}

static void sb_aw_time_prefs(id self, SEL cmd)
{
    bool first = self == (id)sb_aw_preferences && sb_aw_begin(SB_AW_PREFS);
    sb_aw_native_prefs(self, cmd);
    if (first) sb_aw_end(SB_AW_PREFS);
}

static void sb_aw_time_client(id self, SEL cmd)
{
    bool first = self == (id)sb_aw_client && sb_aw_begin(SB_AW_CLIENT);
    sb_aw_native_client(self, cmd);
    if (first) sb_aw_end(SB_AW_CLIENT);
}

static id sb_aw_time_service(id self, SEL cmd, id block)
{
    bool first = (uintptr_t)__builtin_return_address(0) == slide + 0x1ab0e5ef8UL &&
        sb_aw_begin(SB_AW_SERVICE);
    id result = sb_aw_native_service(self, cmd, block);
    if (first) sb_aw_end(SB_AW_SERVICE);
    return result;
}

/* Enumerate the class methods directly while both classes are still cold. */
static Method sb_aw_method(Class cls, SEL sel, unsigned argc, char ret, uintptr_t address)
{
    if (!cls) return NULL;
    unsigned count = 0;
    Method result = NULL;
    Method *methods = class_copyMethodList(object_getClass((id)cls), &count);
    for (unsigned i = 0; i < count; ++i) {
        Method m = methods[i];
        if (method_getName(m) != sel || method_getNumberOfArguments(m) != argc ||
            (uintptr_t)method_getImplementation(m) != slide + address) continue;
        char type[16] = {0};
        method_getReturnType(m, type, sizeof(type));
        if (type[0] != ret) break;
        if (argc == 3) {
            method_getArgumentType(m, 2, type, sizeof(type));
            if (strncmp(type, "@?", 2)) break;
        }
        result = m;
        break;
    }
    free(methods);
    return result;
}

static void sb_install_attention_start(void)
{
    sb_aw_preferences = objc_getClass("AWClientPreferences");
    sb_aw_client = objc_getClass("AWAttentionAwarenessClient");
    SEL init = sel_registerName("initialize"), prime = sel_registerName("class");
    Method prefs = sb_aw_method(sb_aw_preferences, init, 2, 'v', 0x1ab0e5b34UL);
    Method client = sb_aw_method(sb_aw_client, init, 2, 'v', 0x1ab0f6cc0UL);
    Method service = sb_aw_method(objc_getClass("AWServiceManager"), sel_registerName("invokeWithService:"),
                                  3, '@', 0x1ab0e7394UL);
    if (!prefs || !client || !service) return;
    sb_aw_native_prefs = (void *)method_getImplementation(prefs);
    sb_aw_native_client = (void *)method_getImplementation(client);
    sb_aw_native_service = (void *)method_getImplementation(service);
    method_setImplementation(service, (IMP)sb_aw_time_service);
    method_setImplementation(prefs, (IMP)sb_aw_time_prefs);
    method_setImplementation(client, (IMP)sb_aw_time_client);
    sb_aw_posted = az_boot_us();
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        sb_aw_warmer = true;
        if (sb_aw_begin(SB_AW_WARM)) {
            ((id (*)(id, SEL))objc_msgSend)((id)sb_aw_client, prime);
            sb_aw_end(SB_AW_WARM);
        }
        sb_aw_warmer = false;
    });
}

static void sb_report_attention_start(void)
{
    static const char *const names[] = {"prefs", "client", "service", "warm"};
    say("az-attention-start: queued=%llu\n", sb_aw_posted);
    say("az-attention-prime: target=AWAttentionAwarenessClient message=class\n");
    for (unsigned i = 0; i < SB_AW_PHASES; ++i) {
        const struct sb_aw_time *t = &sb_aw_times[i];
        if (__atomic_load_n(&t->state, __ATOMIC_ACQUIRE) != 2) continue;
        say("az-attention-time: phase=%s start=%llu end=%llu cpu=%llu tid=%u main=%d warmer=%d\n",
            names[i], t->start, t->end, t->cpu, t->thread, t->main, t->warmer);
    }
}
