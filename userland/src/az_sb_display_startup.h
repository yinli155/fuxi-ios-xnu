/* 20F66 routes the initial always-on setup-state query through MCProfileConnection
 * -flush. Let the native service start handling the same request while SpringBoard
 * initializes. Its own synchronous request and return value still decide the policy. */
static void
sb_prime_profile_migration(void)
{
    if (!az_boot_on) return;
    Class profile = objc_getClass("MCProfileConnection");
    SEL share = sel_registerName("sharedConnection");
    SEL flush = sel_registerName("flush");
    Method share_method = profile ? class_getClassMethod(profile, share) : NULL;
    Method flush_method = profile ? class_getInstanceMethod(profile, flush) : NULL;
    if (!share_method || !flush_method ||
        (uintptr_t)method_getImplementation(share_method) != slide + 0x19ef2e7a0UL ||
        (uintptr_t)method_getImplementation(flush_method) != slide + 0x19efa0fc0UL) return;
    uint64_t posted = az_boot_us();
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        unsigned req_seq = sb_next_profile_req_seq();
        uint64_t begin = az_boot_us();
        id connection = ((id (*)(id, SEL))objc_msgSend)((id)profile, share);
        if (connection) ((void (*)(id, SEL))objc_msgSend)(connection, flush);
        say("az-migration-prime: queued=%llu start=%llu end=%llu worker=%d connection=%d req_seq=%u kind=prime pid=%d\n",
            posted, begin, az_boot_us(), !pthread_main_np(), connection != nil, req_seq, (int)getpid());
    });
}

/* The settled App Library asks for a still of the blurred wallpaper. Its
 * transition already uses a live MTMaterialView. Keep that same view live
 * for this one requester on 20F66. All other overlays keep their own tokens. */
static id (*sb_native_background_claim)(id, SEL, id);
static unsigned sb_library_live_requests;

static id sb_library_background_claim(id self, SEL cmd, id reason)
{
    uintptr_t caller = (uintptr_t)__builtin_return_address(0);
    if (caller != slide + 0x1c4f6f894UL || !pthread_main_np())
        return sb_native_background_claim(self, cmd, reason);
    unsigned n = ++sb_library_live_requests;
    if (n <= 4) say("az-library-material: live-request=%u at=%llu\n", n, az_boot_us());
    return nil;
}

static void sb_install_library_background(void)
{
    Method library = class_getInstanceMethod(objc_getClass("SBLibraryViewController"),
        sel_registerName("_acquireUseSnapshotAsBackgroundViewAssertionIfNecessary"));
    Method acquire = class_getInstanceMethod(objc_getClass("SBHomeScreenOverlayViewController"),
        sel_registerName("acquireUseSnapshotAsBackgroundViewAssertionForReason:"));
    if (!library || !acquire || method_getNumberOfArguments(acquire) != 3 ||
        (uintptr_t)method_getImplementation(library) != slide + 0x1c4f6f7e8UL ||
        (uintptr_t)method_getImplementation(acquire) != slide + 0x1c50c1644UL) return;
    sb_native_background_claim = (void *)method_getImplementation(acquire);
    method_setImplementation(acquire, (IMP)sb_library_background_claim);
}

/* Read only the settled switcher's own view geometry and application identifiers.
 * No snapshot pixels or application view hierarchies are requested here. */
struct sb_card_scan {
    Class card_class;
    unsigned visited, cards;
    uint64_t query;
};

static id sb_card_get(id obj, const char *key)
{
    SEL sel = sel_registerName(key);
    return obj && class_respondsToSelector(object_getClass(obj), sel) ?
        ((id (*)(id, SEL))objc_msgSend)(obj, sel) : nil;
}

static void sb_card_view(struct sb_card_scan *scan, id view, unsigned depth)
{
    if (!view || depth > 40 || scan->visited >= 3000) return;
    ++scan->visited;
    if (((BOOL (*)(id, SEL))objc_msgSend)(view, sel_registerName("isHidden")) ||
        ((CGFloat (*)(id, SEL))objc_msgSend)(view, sel_registerName("alpha")) < 0.01) return;
    if (((BOOL (*)(id, SEL, Class))objc_msgSend)(view, sel_registerName("isKindOfClass:"), scan->card_class)) {
        id ancestor = view, layout = nil, items = nil, item = nil, bundle = nil;
        for (unsigned level = 0; ancestor && !bundle && level < 16; ++level) {
            layout = sb_card_get(ancestor, "appLayout");
            item = sb_card_get(ancestor, "displayItem");
            if (!item) item = sb_card_get(layout, "centerItem");
            items = sb_card_get(layout, "allItems");
            if (!item) item = sb_card_get(items, "firstObject");
            if (!item) item = sb_card_get(items, "anyObject");
            bundle = sb_card_get(item, "bundleIdentifier");
            if (!bundle) ancestor = sb_card_get(ancestor, "superview");
        }
        char name[128] = {0};
        if (bundle && ((BOOL (*)(id, SEL, Class))objc_msgSend)(bundle, sel_registerName("isKindOfClass:"),
                objc_getClass("NSString")))
            CFStringGetCString((CFStringRef)bundle, name, sizeof(name), kCFStringEncodingUTF8);
        CGRect bounds = ((CGRect (*)(id, SEL))objc_msgSend)(view, sel_registerName("bounds"));
        CGRect rect = ((CGRect (*)(id, SEL, CGRect, id))objc_msgSend)(view,
            sel_registerName("convertRect:toView:"), bounds, nil);
        say("az-switcher-card: query=%llu i=%u app=%s rect=%.1f,%.1f,%.1f,%.1f at=%llu\n",
            scan->query, scan->cards++, name[0] ? name : "unknown", (double)rect.origin.x,
            (double)rect.origin.y, (double)rect.size.width, (double)rect.size.height, az_boot_us());
        say("az-switcher-item: query=%llu i=%u layout=%s items=%s item=%s owner=%s\n",
            scan->query, scan->cards-1, layout ? object_getClassName(layout) : "-",
            items ? object_getClassName(items) : "-", item ? object_getClassName(item) : "-",
            ancestor ? object_getClassName(ancestor) : "-");
        return;
    }
    CFArrayRef children = (CFArrayRef)sb_card_get(view, "subviews");
    CFIndex count = children ? CFArrayGetCount(children) : 0;
    for (CFIndex i = 0; i < count && scan->visited < 3000; ++i)
        sb_card_view(scan, (id)CFArrayGetValueAtIndex(children, i), depth+1);
}

static void sb_report_switcher_cards(uint64_t query)
{
    static unsigned reports;
    if (reports++ >= 10) return;
    struct sb_card_scan scan = {.card_class = objc_getClass("SBAppSwitcherReusableSnapshotView"), .query = query};
    Method m = class_getInstanceMethod(scan.card_class, sel_registerName("appLayout"));
    Class window = objc_getClass("UIWindow");
    SEL all = sel_registerName("allWindowsIncludingInternalWindows:onlyVisibleWindows:");
    if (!m || (uintptr_t)method_getImplementation(m) != slide + 0x1c4a2025cUL ||
        !class_getClassMethod(window, all)) return;
    CFArrayRef windows = ((CFArrayRef (*)(Class, SEL, BOOL, BOOL))objc_msgSend)(window, all, YES, YES);
    CFIndex count = windows ? CFArrayGetCount(windows) : 0;
    for (CFIndex i = 0; i < count && scan.visited < 3000; ++i)
        sb_card_view(&scan, (id)CFArrayGetValueAtIndex(windows, i), 0);
    say("az-switcher-cards: query=%llu views=%u cards=%u windows=%ld at=%llu\n",
        query, scan.visited, scan.cards, (long)count, az_boot_us());
}

/* Reply to the diagnostic scene tool only on request, after its timing interval. */
static void
sb_register_switcher_state(void)
{
    if (!az_boot_on) return;
    sb_install_library_background();
    Class coordinator = objc_getClass("SBMainSwitcherControllerCoordinator");
    SEL shared = sel_registerName("sharedInstance");
    SEL visible = sel_registerName("isAnySwitcherVisible");
    Class icons = objc_getClass("SBIconController");
    SEL library = sel_registerName("isMainDisplayLibraryViewVisible");
    Method icon_getter = icons ? class_getClassMethod(icons, shared) : NULL;
    Method library_check = icons ? class_getInstanceMethod(icons, library) : NULL;
    bool can_check_library = icon_getter && library_check &&
        (uintptr_t)method_getImplementation(icon_getter) == slide + 0x1c4a0b76cUL &&
        (uintptr_t)method_getImplementation(library_check) == slide + 0x1c4bfc2bcUL;
    Method check = coordinator ? class_getInstanceMethod(coordinator, visible) : NULL;
    if (!check || !class_getClassMethod(coordinator, shared) ||
        (uintptr_t)method_getImplementation(check) != slide + 0x1c4e00e18UL) return;
    int reply, registration;
    if (notify_register_check("com.hakios.az.pages.reply", &reply) != NOTIFY_STATUS_OK) return;
    uint32_t status = notify_register_dispatch("com.hakios.az.pages.query", &registration,
        dispatch_get_main_queue(), ^(int query) {
            uint64_t nonce = 0;
            if (notify_get_state(query, &nonce) != NOTIFY_STATUS_OK || !nonce || nonce >> 62) return;
            id instance = ((id (*)(id, SEL))objc_msgSend)((id)coordinator, shared);
            unsigned state = instance ? (((BOOL (*)(id, SEL))objc_msgSend)(instance, visible) ? 2u : 1u) : 0u;
            if (state == 1 && can_check_library) {
                id controller = ((id (*)(id, SEL))objc_msgSend)((id)icons, shared);
                if (controller && ((BOOL (*)(id, SEL))objc_msgSend)(controller, library)) {
                    state = 3;
                    say("az-library-material: page-query=%llu installed=%d requests=%u\n", nonce,
                        sb_native_background_claim != NULL, sb_library_live_requests);
                }
            }
            notify_set_state(reply, (nonce << 2) | state);
            if (state == 2) sb_report_switcher_cards(nonce);
        });
    if (status != NOTIFY_STATUS_OK) notify_cancel(reply);
}
