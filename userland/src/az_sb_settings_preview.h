/* Observe one system app's normal snapshot path. The raw surface getter is
 * observed only inside the matching provider call, on that same thread. */
#include "az_scene_probe.h"
static id (*sb_native_preview_surface)(id, SEL, long);
static id (*sb_native_scene_surface)(id, SEL);
static void (*sb_native_cache_image)(id, SEL, id);
static _Thread_local unsigned sb_preview_ticket;
static unsigned sb_preview_calls, sb_cache_calls;
static unsigned sb_weather_preview_calls, sb_weather_cache_calls, sb_weather_fresh_cache_calls;
static uint64_t sb_cache_probe_until;

static id sb_preview_property(id receiver, const char *name)
{
    SEL selector = sel_registerName(name);
    if (!receiver || !class_getInstanceMethod(object_getClass(receiver), selector)) return nil;
    return ((id (*)(id, SEL))objc_msgSend)(receiver, selector);
}

static bool sb_is_settings_id(id value, bool scene)
{
    if (!value) return false;
    SEL eq = sel_registerName("isEqual:");
    BOOL (*equals)(id, SEL, id) = (void *)objc_msgSend;
    if (!scene) return equals(value, eq, (id)CFSTR("com.apple.Preferences"));
    return equals(value, eq, (id)CFSTR("com.apple.Preferences-default")) ||
           equals(value, eq, (id)CFSTR("sceneID:com.apple.Preferences-default"));
}

static bool sb_is_weather_id(id value, bool scene)
{
    if (!value) return false;
    BOOL (*equals)(id, SEL, id) = (void *)objc_msgSend;
    SEL eq = sel_registerName("isEqual:");
    if (!scene) return equals(value, eq, (id)CFSTR("com.apple.weather"));
    return equals(value, eq, (id)CFSTR("com.apple.weather-default")) ||
           equals(value, eq, (id)CFSTR("sceneID:com.apple.weather-default"));
}

static bool sb_preview_unprotected(id receiver, uintptr_t getter)
{
    SEL key = sel_registerName("hasProtectedContent");
    Method m = receiver ? class_getInstanceMethod(object_getClass(receiver), key) : NULL;
    return m && (uintptr_t)method_getImplementation(m) == slide + getter &&
        !((BOOL (*)(id, SEL))objc_msgSend)(receiver, key);
}

#include "az_sb_preview_scale.h"

static void sb_preview_surface_stats(const char *prefix, unsigned ticket, const char *stage, id value)
{
    const unsigned nx = 12, ny = 16;
    IOSurfaceRef surface = (IOSurfaceRef)value;
    if (!surface || CFGetTypeID((CFTypeRef)surface) != IOSurfaceGetTypeID()) {
        say("%s: n=%u stage=%s surface=0 at=%llu\n", prefix, ticket, stage, az_boot_us());
        return;
    }
    size_t w = IOSurfaceGetWidth(surface), h = IOSurfaceGetHeight(surface);
    size_t row = IOSurfaceGetBytesPerRow(surface), size = IOSurfaceGetAllocSize(surface);
    uint32_t fmt = IOSurfaceGetPixelFormat(surface), sid = IOSurfaceGetID(surface);
    unsigned count = 0, black = 0, dark = 0, opaque = 0, alpha0 = 0;
    kern_return_t lock = KERN_INVALID_ARGUMENT, unlock = KERN_INVALID_ARGUMENT;
    if (w >= nx && h >= ny && w <= 8192 && h <= 8192 && row >= 4*w && row <= size/h &&
        (fmt == 0x42475241 || fmt == 0x52474241) && IOSurfaceGetPlaneCount(surface) == 0) {
        const IOSurfaceLockOptions options = kIOSurfaceLockReadOnly | kIOSurfaceLockAvoidSync;
        lock = IOSurfaceLock(surface, options, NULL);
        if (lock == KERN_SUCCESS) {
            const uint8_t *base = IOSurfaceGetBaseAddress(surface);
            if (base) {
                for (unsigned y = 0; y < ny; ++y) {
                    size_t py = (2*y+1)*h/(2*ny);
                    for (unsigned x = 0; x < nx; ++x) {
                        const uint8_t *pixel = base + py*row + ((2*x+1)*w/(2*nx))*4;
                        black += (pixel[0] | pixel[1] | pixel[2]) == 0;
                        dark += pixel[0] < 12 && pixel[1] < 12 && pixel[2] < 12;
                        opaque += pixel[3] == 255;
                        alpha0 += pixel[3] == 0;
                        ++count;
                    }
                }
            }
            unlock = IOSurfaceUnlock(surface, options, NULL);
        }
    }
    say("%s: n=%u stage=%s sid=%u wh=%zux%zu fmt=%08x lock=%x unlock=%x samples=%u black=%u dark=%u opaque=%u alpha0=%u at=%llu\n",
        prefix, ticket, stage, sid, w, h, fmt, lock, unlock, count, black, dark, opaque, alpha0, az_boot_us());
}

static id sb_observe_scene_surface(id self, SEL cmd)
{
    id image = sb_native_scene_surface(self, cmd);
    if (sb_preview_ticket && sb_preview_unprotected(self, 0x1a25fa4f4UL))
        sb_preview_surface_stats("az-settings-preview", sb_preview_ticket, "raw", image);
    return image;
}

static id sb_observe_preview_surface(id self, SEL cmd, long fmt)
{
    unsigned saved = sb_preview_ticket, current = 0;
    id scene = sb_preview_property(sb_preview_property(self, "context"), "sceneID");
    bool settings = sb_is_settings_id(scene, true);
    if (__atomic_load_n(&sb_preview_calls, __ATOMIC_RELAXED) < 12 && settings &&
        sb_preview_unprotected(self, 0x1c4a53338UL)) {
        unsigned next = __atomic_add_fetch(&sb_preview_calls, 1u, __ATOMIC_RELAXED);
        if (next <= 12) current = next;
    }
    sb_preview_ticket = current;
    if (settings) sb_fill_preview_if_needed(self, fmt, SB_PREVIEW_SETTINGS, current);
    else if (sb_preview_qq(scene)) sb_fill_preview_if_needed(self, fmt, SB_PREVIEW_QQ, 0);
    bool weather_scene = sb_is_weather_id(scene, true);
    unsigned weather = 0;
    id weather_snapshot = nil;
    if (__atomic_load_n(&sb_weather_preview_calls, __ATOMIC_RELAXED) < 8 &&
        sb_snapshot_ivar && weather_scene && sb_preview_unprotected(self, 0x1c4a53338UL)) {
        id snapshot = object_getIvar(self, sb_snapshot_ivar);
        if (sb_preview_unprotected(snapshot, 0x1a25fa4f4UL)) {
            unsigned seq = __atomic_add_fetch(&sb_weather_preview_calls, 1u, __ATOMIC_RELAXED);
            if (seq <= 8) {
                weather = seq;
                weather_snapshot = ((id (*)(id, SEL))objc_msgSend)(snapshot, sel_registerName("retain"));
                id raw = sb_native_scene_surface(snapshot, sel_registerName("IOSurface"));
                sb_preview_surface_stats("az-weather-preview", weather, "raw", raw);
            }
        }
    }
    if (weather_scene) sb_fill_preview_if_needed(self, fmt, SB_PREVIEW_WEATHER, weather);
    id surface = sb_native_preview_surface(self, cmd, fmt);
    sb_preview_ticket = saved;
    if (current && sb_preview_unprotected(self, 0x1c4a53338UL))
        sb_preview_surface_stats("az-settings-preview", current, "output", surface);
    if (weather && object_getIvar(self, sb_snapshot_ivar) == weather_snapshot &&
        sb_preview_unprotected(self, 0x1c4a53338UL) && sb_preview_unprotected(weather_snapshot, 0x1a25fa4f4UL))
        sb_preview_surface_stats("az-weather-preview", weather, "output", surface);
    if (weather_snapshot)
        ((void (*)(id, SEL))objc_msgSend)(weather_snapshot, sel_registerName("release"));
    return surface;
}

static void sb_observe_cache_image(id self, SEL cmd, id image)
{
    sb_native_cache_image(self, cmd, image);
    /* A CGImage may decode lazily. Drawing it just to log 192 samples used to
     * run in the switcher's setter, including timed gestures and normal use. */
    uint64_t until = __atomic_load_n(&sb_cache_probe_until, __ATOMIC_ACQUIRE);
    if (!until || az_boot_us() >= until) return;
    /* Early cache reads can all refer to a previous boot. Retain a fresh
     * sample budget once this boot has supplied a real Weather preview. */
    bool fresh = __atomic_load_n(&sb_weather_scaled, __ATOMIC_ACQUIRE) != 0;
    unsigned *weather_counter = fresh ? &sb_weather_fresh_cache_calls : &sb_weather_cache_calls;
    if (__atomic_load_n(&sb_cache_calls, __ATOMIC_RELAXED) >= 12 &&
        __atomic_load_n(weather_counter, __ATOMIC_RELAXED) >= 12) return;
    id bundle = sb_preview_property(sb_preview_property(self, "displayItem"), "bundleIdentifier");
    bool weather = sb_is_weather_id(bundle, false);
    if (!weather && !sb_is_settings_id(bundle, false)) return;
    unsigned *counter = weather ? weather_counter : &sb_cache_calls;
    if (__atomic_load_n(counter, __ATOMIC_RELAXED) >= 12) return;
    unsigned seq = __atomic_add_fetch(counter, 1u, __ATOMIC_RELAXED);
    if (seq > 12) return;
    uint64_t start = az_boot_us();
    id snapshot = sb_preview_property(self, "snapshot");
    bool readable = sb_preview_unprotected(snapshot, 0x1f1c916ecUL);
    CGImageRef cg = NULL;
    if (readable && image && class_getInstanceMethod(object_getClass(image), sel_registerName("CGImage")))
        cg = ((CGImageRef (*)(id, SEL))objc_msgSend)(image, sel_registerName("CGImage"));
    size_t w = cg ? CGImageGetWidth(cg) : 0, h = cg ? CGImageGetHeight(cg) : 0;
    unsigned samples = 0, black = 0, opaque = 0;
    if (w && h && w <= 8192 && h <= 8192) {
        uint8_t rgba[12*16*4] = {0};
        CGColorSpaceRef space = CGColorSpaceCreateDeviceRGB();
        CGContextRef c = space ? CGBitmapContextCreate(rgba, 12, 16, 8, 48, space,
            kCGBitmapByteOrder32Big | kCGImageAlphaPremultipliedLast) : NULL;
        if (c) {
            CGContextSetBlendMode(c, kCGBlendModeCopy);
            CGContextSetInterpolationQuality(c, kCGInterpolationNone);
            CGContextDrawImage(c, CGRectMake(0,0,12,16), cg);
            for (size_t i = 0; i < sizeof(rgba); i += 4) {
                black += (rgba[i] | rgba[i+1] | rgba[i+2]) == 0;
                opaque += rgba[i+3] == 255;
                ++samples;
            }
            CGContextRelease(c);
        }
        if (space) CGColorSpaceRelease(space);
    }
    say("%s: n=%u image=%d snapshot=%d readable=%d cg=%d wh=%zux%zu samples=%u black=%u opaque=%u at=%llu\n",
        weather ? "az-weather-cache" : "az-settings-cache", seq, image != nil, snapshot != nil,
        readable, cg != NULL, w, h, samples, black, opaque, az_boot_us());
    say("az-cache-read-cost: app=%s seq=%u us=%llu main=%d\n",
        weather ? "weather" : "settings", seq, az_boot_us()-start, pthread_main_np());
}

static void sb_register_preview_windows(void)
{
    int window;
    notify_register_dispatch(AZ_CACHE_WINDOW, &window, dispatch_get_main_queue(), ^(int token) {
        uint64_t end = 0, now = az_boot_us();
        if (notify_get_state(token, &end) != NOTIFY_STATUS_OK ||
            end <= now || end-now > 60ULL*1000000) end = 0;
        __atomic_store_n(&sb_cache_probe_until, end, __ATOMIC_RELEASE);
        say("az-cache-window: at=%llu until=%llu\n", now, end);
    });
    Class shell = objc_getClass("SpringBoard");
    SEL home = sel_registerName("isShowingHomescreen");
    SEL front = sel_registerName("_accessibilityFrontMostApplication");
    Method home_m = class_getInstanceMethod(shell, home);
    Method front_m = class_getInstanceMethod(shell, front);
    Class switcher = objc_getClass("SBMainSwitcherControllerCoordinator");
    SEL visible = sel_registerName("isAnySwitcherVisible");
    Method switch_m = class_getInstanceMethod(switcher, visible);
    if (!home_m || !front_m || !switch_m ||
        (uintptr_t)method_getImplementation(home_m) != slide + 0x1c4a32fe0UL ||
        (uintptr_t)method_getImplementation(front_m) != slide + 0x1c4acc514UL ||
        (uintptr_t)method_getImplementation(switch_m) != slide + 0x1c4e00e18UL) return;
    int query, reply;
    if (notify_register_check(AZ_CARD_REPLY, &reply) != NOTIFY_STATUS_OK) return;
    if (notify_register_dispatch(AZ_CARD_QUERY, &query, dispatch_get_main_queue(), ^(int token) {
        uint64_t nonce = 0;
        if (notify_get_state(token, &nonce) != NOTIFY_STATUS_OK || !nonce || nonce >> 62) return;
        id (*get)(id, SEL) = (void *)objc_msgSend;
        BOOL (*flag)(id, SEL) = (void *)objc_msgSend;
        BOOL (*eq)(id, SEL, id) = (void *)objc_msgSend;
        id application = get((id)shell, sel_registerName("sharedApplication"));
        id coordinator = get((id)switcher, sel_registerName("sharedInstance"));
        enum az_card_front state = AZ_CARD_UNKNOWN;
        if (application && coordinator && !flag(coordinator, visible)) {
            if (flag(application, home)) state = AZ_CARD_HOME;
            else {
                id bundle = sb_preview_property(get(application, front), "bundleIdentifier");
                if (eq(bundle, sel_registerName("isEqual:"), (id)CFSTR("com.tencent.mqq"))) state = AZ_CARD_QQ;
                else if (sb_is_weather_id(bundle, false)) state = AZ_CARD_WEATHER;
            }
        }
        notify_set_state(reply, nonce << 2 | state);
    }) != NOTIFY_STATUS_OK) notify_cancel(reply);
}

static void sb_install_preview_probes(void)
{
    if (!az_boot_on) return;
    sb_register_preview_windows();
    Method provider = class_getInstanceMethod(objc_getClass("SBSceneSnapshotDataProvider"), sel_registerName("IOSurfaceForFormat:"));
    Method raw = class_getInstanceMethod(objc_getClass("FBSceneSnapshot"), sel_registerName("IOSurface"));
    Method cache = class_getInstanceMethod(objc_getClass("SBAppSwitcherSnapshotCacheEntry"), sel_registerName("setSnapshotImage:"));
    if (provider && raw && (uintptr_t)method_getImplementation(provider) == slide + 0x1c4db5880UL &&
        (uintptr_t)method_getImplementation(raw) == slide + 0x1a25fa4ecUL) {
        sb_bind_preview_layout(objc_getClass("SBSceneSnapshotDataProvider"));
        sb_native_scene_surface = (void *)method_getImplementation(raw);
        sb_native_preview_surface = (void *)method_getImplementation(provider);
        method_setImplementation(raw, (IMP)sb_observe_scene_surface);
        method_setImplementation(provider, (IMP)sb_observe_preview_surface);
    }
    if (cache && (uintptr_t)method_getImplementation(cache) == slide + 0x1c4a380dcUL) {
        sb_native_cache_image = (void *)method_getImplementation(cache);
        method_setImplementation(cache, (IMP)sb_observe_cache_image);
    }
    say("az-settings-preview: armed=%d cache=%d\n", sb_native_preview_surface != NULL, sb_native_cache_image != NULL);
    say("az-preview-scale: layout=%d\n", sb_processed_ivar != NULL);
}
