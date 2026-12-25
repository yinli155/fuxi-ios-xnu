/* On-device QQ transition replay and short, separately timed panel captures. */
#include <sys/time.h>
#include <zlib.h>
#include "az_scene_probe.h"

static void switch_clock(const char *event, unsigned cycle) {
    struct timeval tv;
    uint64_t before = now_us();
    if (gettimeofday(&tv, NULL) != 0) return;
    uint64_t after = now_us();
    printf("az-switch: event=%s cycle=%u mono=%llu wall=%llu span=%llu\n", event, cycle,
        (unsigned long long)before, (unsigned long long)tv.tv_sec * 1000000 + tv.tv_usec,
        (unsigned long long)(after - before));
}

static int open_qq(void) {
    char *args[] = {"/redwood/bin/troll_ctl", "launch", "com.tencent.mqq", NULL};
    return run(args);
}

static int open_weather(void) {
    char *args[] = {"/redwood/bin/troll_ctl", "launch", "com.apple.weather", NULL};
    return run(args);
}

static void cache_capture_window(bool enable) {
    int token;
    if (notify_register_check(AZ_CACHE_WINDOW, &token) != NOTIFY_STATUS_OK) return;
    uint64_t until = enable ? now_us() + 55000000 : 0;
    if (notify_set_state(token, until) == NOTIFY_STATUS_OK) notify_post(AZ_CACHE_WINDOW);
    notify_cancel(token);
    printf("az-cache-window-request: enabled=%d until=%llu\n", enable, (unsigned long long)until);
}

/* Require the expected foreground continuously across independent requests.
 * No polling runs during the rapid-switch or scrolling performance windows. */
static bool card_front_stable(enum az_card_front want, uint64_t stable_us) {
    int query, reply;
    if (notify_register_check(AZ_CARD_QUERY, &query) != NOTIFY_STATUS_OK) return false;
    if (notify_register_check(AZ_CARD_REPLY, &reply) != NOTIFY_STATUS_OK) {
        notify_cancel(query);
        return false;
    }
    uint64_t start = now_us(), first = 0;
    bool success = false;
    unsigned count = 0;
    while (now_us() - start < 2700000) {
        uint64_t stamp = now_us(), answer = 0;
        bool matched = false;
        if (notify_set_state(query, stamp) != NOTIFY_STATUS_OK || notify_post(AZ_CARD_QUERY) != NOTIFY_STATUS_OK) break;
        do {
            if (notify_get_state(reply, &answer) == NOTIFY_STATUS_OK && (answer >> 2) == stamp) {
                matched = (answer & 3) == (unsigned)want;
                break;
            }
            usleep(15000);
        } while (now_us() - stamp < 180000);
        if (matched) {
            if (!first) first = now_us();
            ++count;
            if (count >= 3 && now_us() - first >= stable_us) { success = true; break; }
        } else {
            first = 0;
            count = 0;
        }
        usleep(100000);
    }
    notify_cancel(reply);
    notify_cancel(query);
    printf("az-card-ready: target=%u ok=%d samples=%u begin=%llu end=%llu\n",
        (unsigned)want, success, count, (unsigned long long)start, (unsigned long long)now_us());
    return success;
}

static int press_home(void) {
    char *args[] = {"/redwood/bin/rwtouch", "button", "home", NULL};
    return run(args);
}

static int swipe_to_home(void) {
    char *args[] = {"/redwood/bin/rwtouch", "swipe", "0.50", "0.993", "0.50", "0.36", "140", NULL};
    return run(args);
}

static int preview_state(void) {
    static const char request[] = "com.hakios.az.pages.query";
    static const char response[] = "com.hakios.az.pages.reply";
    int query, reply, state = -1;
    if (notify_register_check(request, &query) != NOTIFY_STATUS_OK) return -1;
    if (notify_register_check(response, &reply) == NOTIFY_STATUS_OK) {
        uint64_t nonce = now_us(), value = 0;
        if (nonce && !(nonce >> 62) && notify_set_state(query, nonce) == NOTIFY_STATUS_OK &&
            notify_post(request) == NOTIFY_STATUS_OK) {
            do {
                if (notify_get_state(reply, &value) == NOTIFY_STATUS_OK && (value >> 2) == nonce) {
                    state = (int)(value & 3);
                    break;
                }
                usleep(20000);
            } while (now_us() < nonce + 400000);
        }
        notify_cancel(reply);
    }
    notify_cancel(query);
    return state;
}

static int open_switcher_from(int (*reopen)(void)) {
    char *drag[] = {"/redwood/bin/rwtouch", "drag", "0.5", "0.995", "0.5", "0.73", "650", "900", NULL};
    char *double_home[] = {"/redwood/bin/rwtouch", "button", "home", "65", "wait", "0.09", "button", "home", "65", NULL};
    for (unsigned attempt = 0; attempt < 2; ++attempt) {
        int seq;
        if (read_int("kern.hakios.fb_rec_seq", &seq)) return 1;
        if (attempt && reopen()) return 1;
        if (attempt) usleep(900000);
        /* Reading seq renews the kernel's five-second lease before each gesture. */
        if (read_int("kern.hakios.fb_rec_seq", &seq)) return 1;
        if (run(attempt ? double_home : drag)) return 1;
        usleep(480000);
        int state = preview_state();
        printf("az-preview: attempt=%u state=%d at=%llu\n", attempt, state, (unsigned long long)now_us());
        if (state == 2) return 0;
        if (state != 1) return 1;
    }
    return 1;
}

static int open_app_switcher(void) { return open_switcher_from(open_qq); }
static int open_switcher_from_weather(void) { return open_switcher_from(open_weather); }

static int show_recent_cards(void) {
    char *args[] = {"/redwood/bin/rwtouch", "button", "home", "65", "wait", "0.09", "button", "home", "65", NULL};
    if (run(args)) return 1;
    uint64_t begin = now_us();
    do {
        if (preview_state() == 2) return 0;
        usleep(30000);
    } while (now_us() - begin < 1000000);
    return 1;
}

static int still_in_switcher(void) { return preview_state() == 2 ? 0 : 1; }

static int show_library(void) {
    char *args[] = {"/redwood/bin/rwtouch", "swipe", "0.88", "0.50", "0.12", "0.50", "240", NULL};
    /* Home from the switcher can reopen the frontmost app. Go to the desktop
     * before paging and sample only a library the icon controller confirms. */
    if (swipe_to_home()) return 1;
    usleep(550000);
    for (unsigned i = 0; i < 7; ++i) {
        int seq;
        if (read_int("kern.hakios.fb_rec_seq", &seq)) return 1;
        if (preview_state() == 3) return 0;
        if (run(args)) return 1;
        usleep(360000);
    }
    return preview_state() == 3 ? 0 : 1;
}

enum { thumb_w = 90, thumb_h = 200 };
static uint8_t switch_rgb[thumb_w * thumb_h * 3];
#include "az_scene_baseline.h"
static struct az_drag_frame focus_last_frame;

static uint8_t store_rgb[270 * 600 * 3];

static bool copy_panel_rgb(IOSurfaceRef s, uint8_t *rgb, unsigned scale) {
    size_t stride = IOSurfaceGetBytesPerRow(s);
    if (IOSurfaceGetWidth(s) != 1080 || IOSurfaceGetHeight(s) != 2400 ||
        IOSurfaceGetPixelFormat(s) != 0x42475241 || stride < 4320 ||
        stride > IOSurfaceGetAllocSize(s) / 2400 || IOSurfaceLock(s, kIOSurfaceLockReadOnly, NULL)) return false;
    const uint8_t *base = IOSurfaceGetBaseAddress(s);
    unsigned width = 1080 / scale, height = 2400 / scale;
    if (base) for (unsigned y = 0; y < height; ++y) for (unsigned x = 0; x < width; ++x) {
        unsigned r = 0, g = 0, b = 0;
        for (unsigned j = 0; j < 4; ++j) for (unsigned i = 0; i < 4; ++i) {
            const uint8_t *p = base + (scale*y + (2*j+1)*scale/8)*stride + 4*(scale*x + (2*i+1)*scale/8);
            b += p[0]; g += p[1]; r += p[2];
        }
        uint8_t *dst = rgb + (y * width + x) * 3;
        dst[0] = (r+8)/16; dst[1] = (g+8)/16; dst[2] = (b+8)/16;
    }
    return IOSurfaceUnlock(s, kIOSurfaceLockReadOnly, NULL) == 0 && base != NULL;
}

static bool copy_thumb(IOSurfaceRef s) { return copy_panel_rgb(s, switch_rgb, 12); }

static bool print_thumb(const char *name, int seq, int sid, uint64_t read_us, uint64_t action_us,
                        const uint8_t *rgb, unsigned width, unsigned height) {
    const unsigned size = width * height * 3u;
    uLongf bytes = compressBound(size);
    NSMutableData *compressed = [NSMutableData dataWithLength:bytes];
    if (!compressed || compress2(compressed.mutableBytes, &bytes, rgb, size, Z_BEST_SPEED) != Z_OK) return false;
    compressed.length = bytes;
    const char *b64 = [compressed base64EncodedStringWithOptions:0].UTF8String;
    if (!b64) return false;
    size_t n = strlen(b64);
    printf("az-thumb: name=%s seq=%d sid=%d read=%llu action=%llu w=%u h=%u crc=%08lx bytes=%lu\n",
        name, seq, sid, (unsigned long long)read_us, (unsigned long long)action_us, width, height,
        (unsigned long)crc32(0L, rgb, size), bytes);
    for (size_t pos = 0; pos < n; pos += 224)
        printf("az-rgb: %s %zu %.*s\n", name, pos, (int)((n-pos < 224) ? n-pos : 224), b64+pos);
    return true;
}

static bool capture_action(const char *name, int (*action)(void)) {
    focus_last_frame = (struct az_drag_frame){0};
    const bool store = !strncmp(name, "store_", 6);
    const char *keys[] = {"kern.hakios.fb_rec_sid0","kern.hakios.fb_rec_sid1"};
    const char *seqkey = "kern.hakios.fb_rec_seq", *frontkey = "kern.hakios.fb_rec_front";
    IOSurfaceRef slots[2] = {NULL, NULL};
    int ids[2] = {0, 0}, old = 0, armed = 0, initial = 0, chosen = -1, selected_sid = 0;
    uint64_t at = 0, read_at = 0, read_end = 0, ready = 0;
    bool sampled = false, restored = true;
    NSDictionary *props = @{(id)kIOSurfaceWidth:@1080, (id)kIOSurfaceHeight:@2400,
        (id)kIOSurfaceBytesPerRow:@4320, (id)kIOSurfaceBytesPerElement:@4,
        (id)kIOSurfacePixelFormat:@(0x42475241)};
    for (int i = 0; i < 2; ++i) {
        if (read_int(keys[i], &old) || old) goto out;
        slots[i] = IOSurfaceCreate((CFDictionaryRef)props);
        if (!slots[i] || !(ids[i] = (int)IOSurfaceGetID(slots[i]))) goto out;
    }
    if (ids[0] == ids[1]) goto out;
    for (int i = 0; i < 2; ++i) {
        if (read_int(keys[i], &old) || old || write_int(keys[i], ids[i])) goto out;
        ++armed;
    }
    at = now_us();
    if (action()) goto out;
    if (read_int(seqkey, &initial)) goto out;
    bool fast_card = !strcmp(name,"qq_fast_switcher") || !strcmp(name,"qq_home_switcher");
    bool mall_position = !strcmp(name,"focus_mall_before") || !strcmp(name,"focus_mall_moved");
    ready = now_us() + (fast_card || mall_position ? 0 : 850000);
    /* Keep the kernel mirror lease alive. Accept only a completed publication since arming. */
    while (now_us() < ready) {
        if (read_int(seqkey, &old)) goto out;
        usleep(25000);
    }
    for (unsigned attempt = 0; attempt < 60 && !sampled; ++attempt) {
        int seq, idx, shown, final_idx, final_seq;
        read_at = now_us();
        if (!read_int(seqkey, &seq) && seq > initial && !read_int(frontkey, &idx) && (idx == 0 || idx == 1) &&
            !read_int("kern.hakios.fb_surface", &shown) && shown == ids[idx] &&
            (store ? copy_panel_rgb(slots[idx], store_rgb, 4) : copy_thumb(slots[idx])) &&
            !read_int(frontkey, &final_idx) && !read_int(seqkey, &final_seq) && final_idx == idx && final_seq == seq) {
            sampled = true; chosen = seq; selected_sid = shown;
            read_end = now_us();
        } else usleep(12000);
    }
out:
    for (int i = 0; i < armed; ++i) {
        if (read_int(keys[i], &old) || (old == ids[i] && write_int(keys[i], 0))) restored = false;
    }
    for (int i = 0; i < 2; ++i) if (slots[i]) CFRelease(slots[i]);
    bool correct_page = true;
    if (sampled && (!strcmp(name,"library") || !strcmp(name,"switcher") || !strcmp(name,"qq_fast_switcher") ||
            !strcmp(name,"qq_fast_settled") || !strcmp(name,"qq_home_switcher") ||
            !strcmp(name,"qq_home_settled") ||
            !strcmp(name,"weather_switcher") || !strcmp(name,"qq_switcher"))) {
        int state = preview_state();
        correct_page = state == (!strcmp(name,"library") ? 3 : 2);
        printf("az-page-witness: page=%s seq=%d state=%d read=%llu confirmed=%llu\n", name, chosen,
            state, (unsigned long long)read_at, (unsigned long long)now_us());
    }
    /* Focus tests inspect the completed display buffer in memory. Chat text
     * and contact names never go through the thumbnail encoder. */
    if (sampled && restored && !strncmp(name, "focus_", 6)) {
        focus_last_frame = (struct az_drag_frame){chosen, selected_sid, read_at, read_end};
        printf("az-focus-frame: name=%s seq=%d sid=%d read=%llu action=%llu\n",
            name, chosen, selected_sid, (unsigned long long)read_at, (unsigned long long)at);
        return true;
    }
    if (sampled && restored && correct_page)
        return print_thumb(name, chosen, selected_sid, read_at, at, store ? store_rgb : switch_rgb,
                           store ? 270u : thumb_w, store ? 600u : thumb_h);
    printf("az-switch: capture_missing=%s armed=%d restored=%d\n", name, armed, restored);
    return false;
}

static int exercise_switcher(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    switch_clock("warmup", 0);
    if (press_home() || open_qq()) return 1;
    usleep(1800000);
    if (press_home()) return 1;
    usleep(500000);
    mark("qq_rapid_begin");
    for (unsigned i = 0; i < 16; ++i) {
        switch_clock("open", i);
        if (open_qq()) return 2;
        usleep(365000);
        switch_clock("close", i);
        if (swipe_to_home()) return 3;
        usleep(300000);
    }
    switch_clock("rapid_end", 16);
    mark("qq_rapid_end");
    if (open_qq()) return 4;
    usleep(1200000);
    switch_clock("drag_start", 0);
    char *drag[] = {"/redwood/bin/rwtouch", "mark", "qq_drag_begin", "zigzag",
        "0.46", "0.73", "0.32", "550", "12", "8", "mark", "qq_drag_end", NULL};
    if (run(drag)) return 5;
    switch_clock("drag_stop", 0);
    cache_capture_window(true);
    unsigned shots = 0;
    mark("qq_capture_begin");
    shots += capture_action("home", press_home);
    shots += capture_action("qq", open_qq);
    shots += capture_action("switcher", open_app_switcher);
    if (press_home()) return 6;
    usleep(450000);
    shots += capture_action("library", show_library);
    shots += capture_action("returnhome", press_home);
    mark("qq_capture_end");
    printf("az-switch: finished cycles=16 shots=%u\n", shots);
    if (shots != 5) return 7;

    /* Collect a new Weather snapshot after every QQ timing and capture window.
     * Check its actual foreground transition against the two clock anchors. */
    switch_clock("weather_begin", 0);
    if (open_weather()) return 8;
    usleep(5000000);
    unsigned weather_screen = capture_action("weather", open_weather);
    usleep(1200000);
    switch_clock("weather_leave", 0);
    if (swipe_to_home()) return 8;
    usleep(1800000);
    if (open_qq()) return 8;
    usleep(900000);
    switch_clock("weather_switch", 0);
    unsigned weather_card = capture_action("weather_switcher", open_app_switcher);
    switch_clock("weather_end", 0);
    printf("az-weather-preview: foreground_panel=%u switcher_panel=%u\n", weather_screen, weather_card);
    printf("az-weather-fresh-card: weather_then_qq=1\n");
    if (press_home() || !weather_screen || !weather_card) return 8;

    /* From another foreground app, QQ must be a snapshot rather than the
     * rightmost live scene. Keep this after every measured performance window. */
    if (!card_front_stable(AZ_CARD_HOME, 450000) &&
        (press_home() || !card_front_stable(AZ_CARD_HOME, 450000))) return 9;
    switch_clock("qq_card_begin", 0);
    if (open_qq()) return 9;
    if (!card_front_stable(AZ_CARD_QQ, 850000)) return 9;
    switch_clock("qq_card_leave", 0);
    if (swipe_to_home()) return 9;
    if (!card_front_stable(AZ_CARD_HOME, 450000)) return 9;
    if (open_weather()) return 9;
    if (!card_front_stable(AZ_CARD_WEATHER, 650000)) return 9;
    switch_clock("qq_card_switch", 0);
    unsigned qq_card = capture_action("qq_switcher", open_switcher_from_weather);
    switch_clock("qq_card_end", 0);
    cache_capture_window(false);
    if (!qq_card || press_home()) return 9;

    /* Match the 365 ms opening used in the timed loop. Use the independent
     * scene-host records to measure the true foreground residence. Do not
     * wait for QQ to finish drawing before beginning the exit gesture. */
    if (!card_front_stable(AZ_CARD_HOME, 450000) &&
        (swipe_to_home() || !card_front_stable(AZ_CARD_HOME, 450000))) return 10;
    switch_clock("qq_fast_begin", 0);
    if (open_qq()) return 10;
    usleep(365000);
    switch_clock("qq_fast_leave", 0);
    if (swipe_to_home() || !card_front_stable(AZ_CARD_HOME, 400000)) return 10;
    if (open_weather() || !card_front_stable(AZ_CARD_WEATHER, 300000)) return 10;
    switch_clock("qq_fast_switch", 0);
    unsigned fast = capture_action("qq_fast_switcher", show_recent_cards);
    /* The outgoing Weather layer can cover QQ in the animation. Keep both
     * images from one gesture and the same visit, with no second navigation. */
    unsigned settled = fast && capture_action("qq_fast_settled", still_in_switcher);
    switch_clock("qq_fast_end", 0);
    int home_rc = press_home();
    if (!settled || home_rc) return 10;

    /* Replay a short QQ visit followed by the switcher directly from Home.
     * Keep both screenshots on the same gesture and outside the timed loop. */
    if (!card_front_stable(AZ_CARD_HOME, 400000) &&
        (swipe_to_home() || !card_front_stable(AZ_CARD_HOME, 400000))) return 11;
    switch_clock("qq_home_begin", 0);
    if (open_qq()) return 11;
    usleep(365000);
    switch_clock("qq_home_leave", 0);
    if (swipe_to_home() || !card_front_stable(AZ_CARD_HOME, 300000)) return 11;
    switch_clock("qq_home_switch", 0);
    unsigned from_home = capture_action("qq_home_switcher", show_recent_cards);
    unsigned from_home_settled = capture_action("qq_home_settled", still_in_switcher);
    switch_clock("qq_home_end", 0);
    home_rc = press_home();
    return from_home && from_home_settled && !home_rc ? 0 : 11;
}
