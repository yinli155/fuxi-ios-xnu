/* The 20F66 lock-screen appearance takes a synchronous mediaserverd round trip
 * while initializing its flashlight singleton. Construct that same singleton
 * once on a worker. All view, observer, and toggle operations stay on main. */
static Class sb_flash_controller;
static Ivar sb_flash_binding;
static id sb_flash_pending_view;
static dispatch_group_t sb_flash_group;
static bool sb_flash_posted;
static _Thread_local bool sb_flash_worker;
static uint64_t sb_flash_remote_begin, sb_flash_remote_end, sb_flash_remote_cpu;
static void (*sb_flash_disappear_original)(id, SEL, BOOL);
static void (*sb_flash_toggle_original)(id, SEL);
static uint64_t sb_flash_queued;
static unsigned sb_flash_made_binding, sb_flash_cancelled, sb_flash_tapped;

static void sb_flash_finish_view(bool replay)
{
    id view = sb_flash_pending_view;
    if (!view) return;
    sb_flash_pending_view = nil;
    if (replay) {
        ((void (*)(id, SEL))sb_spans[SB_FLASHLIGHT].original)(
            view, sel_registerName("_setupFlashlight"));
        sb_flash_made_binding = object_getIvar(view, sb_flash_binding) != nil;
    } else {
        ++sb_flash_cancelled;
    }
    ((void (*)(id, SEL))objc_msgSend)(view, sel_registerName("release"));
}

static void sb_flash_disappear(id self, SEL cmd, BOOL animated)
{
    if (pthread_main_np() && self == sb_flash_pending_view) sb_flash_finish_view(false);
    sb_flash_disappear_original(self, cmd, animated);
}

static void sb_flash_toggle(id self, SEL cmd)
{
    if (pthread_main_np() && self == sb_flash_pending_view) {
        ++sb_flash_tapped;
        sb_flash_finish_view(true);
    }
    sb_flash_toggle_original(self, cmd);
}

static void sb_span_flash_remote(id self, SEL cmd)
{
    bool foreground = sb_span_begin(SB_FLASH_REMOTE);
    bool owner = sb_flash_worker && !sb_flash_remote_begin;
    uint64_t cpu = 0;
    if (owner) {
        cpu = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID)/1000;
        sb_flash_remote_begin = az_boot_us();
    }
    ((void (*)(id, SEL))sb_spans[SB_FLASH_REMOTE].original)(self, cmd);
    if (owner) {
        sb_flash_remote_end = az_boot_us();
        sb_flash_remote_cpu = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID)/1000 - cpu;
    }
    sb_span_end(SB_FLASH_REMOTE, foreground);
}

static void sb_span_flashlight(id self, SEL cmd)
{
    bool first = sb_span_begin(SB_FLASHLIGHT);
    if (first && sb_flash_controller && !sb_flash_posted &&
        sb_spans[SB_COVER_APPEAR].begin && !sb_spans[SB_COVER_APPEAR].end &&
        (uintptr_t)__builtin_return_address(0) == slide + 0x1c4881f1cUL &&
        !object_getIvar(self, sb_flash_binding)) {
        sb_flash_group = dispatch_group_create();
    }
    if (first && sb_flash_group && !sb_flash_posted) {
        sb_flash_posted = true;
        sb_flash_pending_view = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("retain"));
        sb_flash_queued = az_boot_us();
        dispatch_group_async(sb_flash_group, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            sb_flash_worker = true;
            uint64_t start = az_boot_us();
            id fl = ((id (*)(id, SEL))objc_msgSend)((id)sb_flash_controller, sel_registerName("sharedInstance"));
            uint64_t end = az_boot_us();
            sb_flash_worker = false;
            say("az-flash-owner: queued=%llu begin=%llu end=%llu remote0=%llu remote1=%llu cpu=%llu object=%d main=%d\n",
                sb_flash_queued, start, end, sb_flash_remote_begin, sb_flash_remote_end,
                sb_flash_remote_cpu, fl != nil, pthread_main_np());
        });
        dispatch_group_notify(sb_flash_group, dispatch_get_main_queue(), ^{
            uint64_t start = az_boot_us();
            sb_flash_finish_view(true);
            say("az-flash-binding: begin=%llu end=%llu bound=%u cancelled=%u taps=%u main=%d\n",
                start, az_boot_us(), sb_flash_made_binding, sb_flash_cancelled, sb_flash_tapped, pthread_main_np());
            dispatch_release(sb_flash_group);
            sb_flash_group = NULL;
        });
    } else {
        ((void (*)(id, SEL))sb_spans[SB_FLASHLIGHT].original)(self, cmd);
    }
    sb_span_end(SB_FLASHLIGHT, first);
}

static void sb_flash_install(void)
{
    if (!sb_spans[SB_FLASHLIGHT].original || !sb_spans[SB_FLASH_REMOTE].original ||
        !sb_spans[SB_FLASH_SHARED].original) return;
    Class quick = objc_getClass("CSQuickActionsViewController");
    Method gone = class_getInstanceMethod(quick, sel_registerName("viewDidDisappear:"));
    Method tap = class_getInstanceMethod(quick, sel_registerName("_toggleFlashlight"));
    Ivar binding = class_getInstanceVariable(quick, "_flashlight");
    if (!gone || !tap || !binding || ivar_getTypeEncoding(binding)[0] != '@' ||
        (uintptr_t)method_getImplementation(gone) != slide + 0x1c4881f2cUL ||
        (uintptr_t)method_getImplementation(tap) != slide + 0x1c48823f0UL ||
        method_getNumberOfArguments(gone) != 3 || method_getNumberOfArguments(tap) != 2) return;
    char ret[8] = {0}, arg[8] = {0}, tap_ret[8] = {0};
    method_getReturnType(gone, ret, sizeof(ret));
    method_getArgumentType(gone, 2, arg, sizeof(arg));
    method_getReturnType(tap, tap_ret, sizeof(tap_ret));
    if (ret[0] != 'v' || arg[0] != 'B' || tap_ret[0] != 'v') return;
    sb_flash_binding = binding;
    sb_flash_disappear_original = (void *)method_setImplementation(gone, (IMP)sb_flash_disappear);
    sb_flash_toggle_original = (void *)method_setImplementation(tap, (IMP)sb_flash_toggle);
    sb_flash_controller = objc_getClass("SBUIFlashlightController");
}

static void sb_flash_when_ready(void (^verify)(void))
{
    if (sb_flash_group) dispatch_group_notify(sb_flash_group, dispatch_get_main_queue(), verify);
    else verify();
}
