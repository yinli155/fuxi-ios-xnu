/* The first proactive Home Screen usage report walks the widget intents on
 * the main thread. At cold launch the descriptor service can still hold their
 * provider lock. The 20F66 delegate setter stores its weak reference first
 * and ignores this void report's result. Keep publishing the complete layout. */
static void (*sb_native_layout_report)(id, SEL);
static struct {
    id observer;
    dispatch_group_t descriptors;
    uint64_t queued;
} sb_layout_report;

static void sb_deliver_layout_report(bool live)
{
    id observer = sb_layout_report.observer;
    if (!observer) return;
    dispatch_group_t group = sb_layout_report.descriptors;
    sb_layout_report.observer = nil;
    sb_layout_report.descriptors = NULL;
    uint64_t begin = az_boot_us();
    sb_native_layout_report(observer, sel_registerName("pushCurrentHomeScreenConfiguration"));
    uint64_t end = az_boot_us();
    ((void (*)(id, SEL))objc_msgSend)(observer, sel_registerName("release"));
    dispatch_release(group);
    say("az-layout-report: queued=%llu launch_end=%llu begin=%llu end=%llu path=%s main=%d\n",
        sb_layout_report.queued, sb_spans[SB_LAUNCH].end, begin, end, live ? "live" : "idle", pthread_main_np());
}

static void sb_layout_idle(CFRunLoopObserverRef observer, CFRunLoopActivity activity, void *info)
{
    (void)observer;
    (void)activity;
    (void)info;
    sb_deliver_layout_report(false);
}

static void sb_schedule_layout_report(void)
{
    if (!sb_layout_report.observer) return;
    /* Let the measured logo animation finish. Register a single default-mode
     * idle callback, outside touch tracking and after the descriptor worker. */
    dispatch_time_t deadline = dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC);
    dispatch_group_notify(sb_layout_report.descriptors, dispatch_get_main_queue(), ^{
        if (!sb_layout_report.observer) return;
        dispatch_after(deadline, dispatch_get_main_queue(), ^{
            if (!sb_layout_report.observer) return;
            CFRunLoopObserverRef idle = CFRunLoopObserverCreate(NULL, kCFRunLoopBeforeWaiting,
                false, LONG_MAX, sb_layout_idle, NULL);
            if (!idle) { sb_deliver_layout_report(false); return; }
            CFRunLoopAddObserver(CFRunLoopGetMain(), idle, kCFRunLoopDefaultMode);
            CFRelease(idle);
        });
    });
}

static void sb_push_layout_report(id self, SEL cmd)
{
    if (pthread_main_np()) {
        if (self == sb_layout_report.observer) {
            /* A new request, including a changed delegate, publishes the
             * current state immediately and consumes the outstanding report. */
            sb_deliver_layout_report(true);
            return;
        }
        if (sb_in_icon_init && sb_widget_load && !sb_layout_report.queued &&
            sb_spans[SB_LAUNCH].begin && !sb_spans[SB_LAUNCH].end &&
            (uintptr_t)__builtin_return_address(0) == slide + 0x1c4d57e08UL &&
            dispatch_group_wait(sb_widget_load, DISPATCH_TIME_NOW) != 0) {
            sb_layout_report.observer = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("retain"));
            dispatch_retain(sb_widget_load);
            sb_layout_report.descriptors = sb_widget_load;
            sb_layout_report.queued = az_boot_us();
            return;
        }
    }
    sb_native_layout_report(self, cmd);
}

static void sb_install_layout_report(void)
{
    Class cls = objc_getClass("SBProactiveHomeScreenUsageObserver");
    Method push = class_getInstanceMethod(cls, sel_registerName("pushCurrentHomeScreenConfiguration"));
    Method setter = class_getInstanceMethod(cls, sel_registerName("setDelegate:"));
    if (!push || !setter || method_getNumberOfArguments(push) != 2 ||
        (uintptr_t)method_getImplementation(push) != slide + 0x1c4d57e20UL ||
        (uintptr_t)method_getImplementation(setter) != slide + 0x1c4d57db4UL) return;
    char ret[8] = {0};
    method_getReturnType(push, ret, sizeof(ret));
    if (ret[0] != 'v') return;
    sb_native_layout_report = (void *)method_getImplementation(push);
    method_setImplementation(push, (IMP)sb_push_layout_report);
}
