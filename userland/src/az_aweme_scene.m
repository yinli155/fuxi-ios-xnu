/* Unmirrored launch/gesture timings. The comments experiment uses its own marked capture. */
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurfaceRef.h>
#include <dlfcn.h>
#include <mach/mach_time.h>
#include <spawn.h>
#include <notify.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include "hakios.input.h"
#include <sys/sysctl.h>
#include <sys/wait.h>
#include <unistd.h>

static const char *bundle = "com.ss.iphone.ugc.Aweme";
static const char *query_name, *reply_name;
static int query_token = -1, reply_token = -1;
static bool trace_front_query;
static CFStringRef (*copyFrontmost)(void);
extern char **environ;

static uint64_t now_us(void) {
    static mach_timebase_info_data_t tb;
    if (!tb.denom) mach_timebase_info(&tb);
    uint64_t ticks = mach_absolute_time();
    return ((ticks / tb.denom) * tb.numer + (ticks % tb.denom) * tb.numer / tb.denom) / 1000;
}

static void mark(const char *label) {
    printf("az-scene: mark %s at %llu\n", label, (unsigned long long)now_us());
}

static bool front(char *name, size_t cap) {
    name[0] = 0;
    CFStringRef idstr = copyFrontmost ? copyFrontmost() : NULL;
    if (!idstr) return false;
    bool ok = CFStringGetCString(idstr, name, cap, kCFStringEncodingUTF8);
    CFRelease(idstr);
    return ok;
}

static int run(char *const args[]) {
    pid_t child;
    int rc = posix_spawn(&child, args[0], NULL, NULL, args, environ);
    if (rc != 0) return rc;
    int status;
    while (waitpid(child, &status, 0) < 0) {
        if (errno != EINTR) return -1;
    }
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

#include "az_scroll_cost.h"
#include "az_scroll_power.h"
#include "az_scroll_threads.h"

static int run_focus_drag(char *begin, char *end, int query, int reply);

/* Issue the same timed drag on Settings, QQ and the Mall. The markers are
 * produced by the process that delivers the touches on the mach clock. */
static int run_scroll_gesture(char *begin, char *end, const char *app, int query, int reply) {
    char *drag[] = {"/redwood/bin/rwtouch", "mark", begin, "zigzag",
        "0.47", "0.38", "0.72", "550", "15", "8", "mark", end, NULL};
    open_task_counters();
    int pid = scene_process(app), bb = scene_process("backboardd");
    struct az_scroll_sample before[2] = {0}, after[2] = {0};
    mach_timebase_info_data_t tb = {0};
    mach_timebase_info(&tb);
    struct az_scroll_power power = {0};
    struct az_thread_sample *threads = calloc(4, sizeof(*threads));
    if (threads) {
        az_read_threads(pid, &threads[0]);
        az_read_threads(bb, &threads[1]);
    }
    az_start_scroll_power(&power);
    read_scroll_sample(pid, &before[0]);
    read_scroll_sample(bb, &before[1]);
    int rc = !strcmp(app, "Preferences") ? run(drag) : run_focus_drag(begin, end, query, reply);
    read_scroll_sample(bb, &after[1]);
    read_scroll_sample(pid, &after[0]);
    az_end_scroll_power(&power,begin);
    if (threads) {
        az_read_threads(bb, &threads[2]);
        az_read_threads(pid, &threads[3]);
        az_report_threads(begin, "app", pid, &threads[0], &threads[3]);
        az_report_threads(begin, "bb", bb, &threads[1], &threads[2]);
        free(threads);
    }
    printf("az-drag-clock: scene=%s app=%s numer=%u denom=%u rc=%d\n",
        begin, app, tb.numer, tb.denom, rc);
    print_scroll_sample(begin, "app", "before", &before[0]);
    print_scroll_sample(begin, "bb", "before", &before[1]);
    print_scroll_sample(begin, "bb", "after", &after[1]);
    print_scroll_sample(begin, "app", "after", &after[0]);
    return rc;
}

/* Read UIApplication state on the responding app's main queue. Discard a stale reply. */
static int query_state(void) {
    if (query_token < 0 || reply_token < 0) return -1;
    uint64_t nonce = now_us();
    if (!nonce || nonce >> 62 || notify_set_state(query_token, nonce) != NOTIFY_STATUS_OK ||
        notify_post(query_name) != NOTIFY_STATUS_OK) return -1;
    const uint64_t until = nonce + 320000;
    do {
        uint64_t value = 0;
        if (notify_get_state(reply_token, &value) == NOTIFY_STATUS_OK && value >> 2 == nonce) {
            if (trace_front_query) printf("az-mainq: sent=%llu recv=%llu state=%u\n",
                (unsigned long long)nonce, (unsigned long long)now_us(), (unsigned)(value & 3));
            return (int)(value & 3);
        }
        usleep(20000);
    } while (now_us() < until);
    if (trace_front_query) printf("az-mainq: sent=%llu timeout=%llu\n",
        (unsigned long long)nonce, (unsigned long long)now_us());
    return -1;
}

enum front_state { FRONT_UNKNOWN = -1, FRONT_BACKGROUND, FRONT_ACTIVE };

static enum front_state foreground(void) {
    int state = query_state();
    if (state == 1 || state == 3) return FRONT_ACTIVE;
    if (state == 0) return FRONT_BACKGROUND;
    char name[256];
    if (!front(name, sizeof(name)) || !name[0]) return FRONT_UNKNOWN;
    return strcmp(name, bundle) == 0 ? FRONT_ACTIVE : FRONT_BACKGROUND;
}

static bool await_front(enum front_state wanted, uint64_t budget, bool transitioning, const char *stage) {
    uint64_t until = now_us() + budget;
    enum front_state last;
    do {
        last = foreground();
        if (last == wanted) return true;
        if (last != FRONT_UNKNOWN && !transitioning) break;
        usleep(80000);
    } while (now_us() < until);
    printf("az-scene: target=%s stage=%s foreground=%d expected=%d\n", bundle, stage, last, wanted);
    return false;
}

static int read_int(const char *key, int *out) {
    size_t n = sizeof(*out);
    return sysctlbyname(key, out, &n, NULL, 0) == 0 && n == sizeof(*out) ? 0 : -1;
}
static int write_int(const char *key, int value) {
    return sysctlbyname(key, NULL, NULL, &value, sizeof(value));
}

static int comment_q = -1, comment_r = -1;
static bool comment_query(bool list, uint32_t *out) {
    static uint32_t serial;
    if (comment_q < 0 || comment_r < 0) return false;
    if (!serial) serial = (uint32_t)now_us() | 1u;
    uint64_t key = (uint64_t)++serial << 32;
    if (notify_set_state(comment_q, key | (list ? 1u : 0u)) != NOTIFY_STATUS_OK ||
        notify_post("com.hakios.az.aweme.comment.query") != NOTIFY_STATUS_OK) return false;
    uint64_t until = now_us() + 650000;
    do {
        uint64_t reply;
        if (notify_get_state(comment_r, &reply) == NOTIFY_STATUS_OK && (reply >> 32) == (key >> 32)) {
            *out = (uint32_t)reply;
            return true;
        }
        usleep(20000);
    } while (now_us() < until);
    return false;
}

static uint64_t comment_touch(int fd, uint32_t xy, uint32_t type) {
    struct hakios_touch t = { .type = type, .finger = HAKIOS_TOUCH_REPLAY_FINGER,
        .x = xy >> 16, .y = xy & 65535u };
    ssize_t n;
    do { n = write(fd, &t, sizeof(t)); } while (n < 0 && errno == EINTR);
    return n == (ssize_t)sizeof(t) ? now_us() : 0;
}

/* Estimate the top of a broad light sheet that is attached to the bottom of the display.
 * A dark video, a white flash or an already open list is not by itself a comment witness. */
static int sheet_height(IOSurfaceRef s) {
    size_t stride = IOSurfaceGetBytesPerRow(s);
    if (IOSurfaceGetWidth(s) != 1080 || IOSurfaceGetHeight(s) != 2400 ||
        stride < 4320 || stride > IOSurfaceGetAllocSize(s)/2400 ||
        IOSurfaceLock(s, kIOSurfaceLockReadOnly, NULL)) return -1;
    const uint8_t *p = IOSurfaceGetBaseAddress(s);
    int top = 2400, missing = 0;
    if (p) for (int y = 2280; y >= 240; y -= 24) {
        int light = 0;
        for (int x = 180; x <= 900; x += 60) {
            const uint8_t *c = p + (size_t)y * stride + 4*x;
            if (c[0] >= 195 && c[1] >= 195 && c[2] >= 195 &&
                abs((int)c[0]-c[1]) <= 20 && abs((int)c[1]-c[2]) <= 20) light++;
        }
        if (light >= 10) { top = y; missing = 0; }
        else if (++missing >= 2) break;
    }
    return IOSurfaceUnlock(s, kIOSurfaceLockReadOnly, NULL) || !p ? -1 : 2400-top;
}

struct comment_snapshot { int seq, height; uint64_t us; };
static int measure_comments(void) {
    const char *keys[2] = {"kern.hakios.fb_rec_sid0", "kern.hakios.fb_rec_sid1"};
    const char *seqkey = "kern.hakios.fb_rec_seq", *frontkey = "kern.hakios.fb_rec_front";
    uint32_t xy = 0, has_list = 0;
    for (int i = 0; i < 3 && !xy; i++) {
        if (!comment_query(false, &xy) || !xy) usleep(120000);
    }
    if (!xy || !comment_query(true, &has_list) || has_list) {
        printf("az-scene: comment_unverified target_xy=%08x prior_list=%u\n", xy, has_list);
        return 7;
    }
    IOSurfaceRef slots[2] = {NULL, NULL};
    int ids[2] = {0,0}, last = 0, armed = 0, samples = 0, baseline = -1;
    uint64_t down = 0, up = 0;
    struct comment_snapshot obs[256];
    int rc = 7, touch_fd = -1;
    mark("aweme_comment_capture_begin");
    if (read_int(seqkey, &last)) goto done;
    for (int i=0; i<2; i++) {
        int old;
        if (read_int(keys[i], &old) || old) goto done;
    }
    for (int i=0; i<2; i++) {
        NSDictionary *props = @{(id)kIOSurfaceWidth:@1080, (id)kIOSurfaceHeight:@2400,
            (id)kIOSurfaceBytesPerElement:@4, (id)kIOSurfaceBytesPerRow:@4320,
            (id)kIOSurfacePixelFormat:@(0x42475241)};
        slots[i] = IOSurfaceCreate((CFDictionaryRef)props);
        if (!slots[i] || !(ids[i] = (int)IOSurfaceGetID(slots[i])) || (i && ids[0] == ids[1])) goto done;
    }
    for (int i=0; i<2; i++) {
        if (write_int(keys[i],ids[i])) goto done;
        armed++;
    }
    touch_fd = open(HAKIOS_TOUCH_DEVICE,O_RDWR);
    if (touch_fd < 0) goto done;
    uint64_t limit = now_us() + 1600000;
    while (now_us() < limit && samples < 256) {
        if (down && !up && now_us()-down >= 60000) {
            up = comment_touch(touch_fd,xy,HAKIOS_TOUCH_UP);
            if (!up) break;
        }
        int seq, idx, sid, end_seq, end_idx;
        if (read_int(seqkey,&seq) || read_int(frontkey,&idx)) break;
        if (seq != last && (unsigned)idx < 2 && !read_int("kern.hakios.fb_surface",&sid) && sid == ids[idx]) {
            int h = sheet_height(slots[idx]);
            if (h >= 0 && !read_int(frontkey,&end_idx) && end_idx == idx &&
                !read_int(seqkey,&end_seq) && end_seq == seq) {
                last = seq;
                obs[samples++] = (struct comment_snapshot){seq,h,now_us()};
                if (!down && samples >= 2) {
                    baseline = h;
                    down = comment_touch(touch_fd,xy,HAKIOS_TOUCH_DOWN);
                    if (!down) break;
                    limit = down + 4200000;
                }
            }
        }
        usleep(4000);
    }
done:
    if (down && !up) up = comment_touch(touch_fd,xy,HAKIOS_TOUCH_UP);
    if (touch_fd >= 0) close(touch_fd);
    for (int i=0; i<armed; i++) {
        int live;
        if (!read_int(keys[i],&live) && live == ids[i]) write_int(keys[i],0);
    }
    for (int i=0;i<2;i++) if (slots[i]) CFRelease(slots[i]);
    if (down) printf("az-scene: mark aweme_comment_down at %llu\n",(unsigned long long)down);
    if (up) printf("az-scene: mark aweme_comment_up at %llu\n",(unsigned long long)up);
    for (int i=0;i<samples;i++) printf("az-comment: t=%llu seq=%d height=%d\n",
        (unsigned long long)obs[i].us, obs[i].seq, obs[i].height);
    /* UI tree query runs after disarming; its timestamp bounds when actual cells were present. */
    uint64_t deadline = now_us() + 1800000;
    uint32_t witnessed = 0;
    while (up && now_us() < deadline) {
        uint32_t state = 0;
        if (comment_query(true,&state)) {
            if ((state & 2u) && !(witnessed & 2u)) mark("aweme_comment_panel_confirmed");
            witnessed |= state;
            if (state & 1u) { mark("aweme_comment_cells_confirmed"); rc = 0; break; }
        }
        usleep(80000);
    }
    printf("az-scene: comment_witness bits=%u\n",witnessed);
    printf("az-scene: comment xy=%08x baseline=%d samples=%d cells=%u rc=%d\n",xy,baseline,samples,witnessed&1u,rc);
    mark("aweme_comment_capture_end");
    return rc;
}

enum { STRIP_PIXELS = 32, STRIPS = 4, MAX_SAMPLED_FRAMES = 32 };
struct strip_frame {
    int seq, sid;
    uint64_t us;
    uint32_t bgra[STRIPS][STRIP_PIXELS];
};
static struct strip_frame frames[MAX_SAMPLED_FRAMES];

/* Sparse hashes and black/white occupancy, limited to the central video rectangle.
 * Reject a buffer if its published sequence or front changed during the read. */
static bool read_roi(IOSurfaceRef s, uint32_t *hash, unsigned *black, unsigned *white, struct strip_frame *frame) {
    const size_t stride = IOSurfaceGetBytesPerRow(s);
    if (IOSurfaceGetWidth(s) != 1080 || IOSurfaceGetHeight(s) != 2400 ||
        stride < 4320 || stride > IOSurfaceGetAllocSize(s) / 2400) return false;
    if (IOSurfaceLock(s, kIOSurfaceLockReadOnly, NULL) != 0) return false;
    const uint8_t *p = IOSurfaceGetBaseAddress(s);
    uint32_t h = 2166136261u;
    *black = *white = 0;
    if (p) for (unsigned y = 540; y < 1740; y += 25) {
        for (unsigned x = 180; x < 900; x += 15) {
            const uint8_t *rgb = p + y * stride + 4 * x;
            for (int c = 0; c < 3; c++) h = (h ^ rgb[c]) * 16777619u;
            *black += rgb[0] < 12 && rgb[1] < 12 && rgb[2] < 12;
            *white += rgb[0] > 243 && rgb[1] > 243 && rgb[2] > 243;
        }
    }
    if (p) {
        const unsigned x[STRIPS] = {180, 540, 540, 900}, y[STRIPS] = {600, 1200, 1200, 1790};
        for (unsigned i = 0; i < STRIPS; i++) {
            for (unsigned j = 0; j < STRIP_PIXELS; j++) {
                size_t off = (y[i] + (i & 1u ? j : 0)) * stride + (x[i] + (i & 1u ? 0 : j)) * 4u;
                memcpy(&frame->bgra[i][j], p + off, 4u);
            }
        }
    }
    *hash = h;
    return IOSurfaceUnlock(s, kIOSurfaceLockReadOnly, NULL) == 0 && p != NULL;
}

static int sample_mirror(void) {
    const char *sidkey[2] = {"kern.hakios.fb_rec_sid0", "kern.hakios.fb_rec_sid1"};
    const char *seqkey = "kern.hakios.fb_rec_seq", *frontkey = "kern.hakios.fb_rec_front";
    int old[2], last;
    if (read_int(sidkey[0], &old[0]) || read_int(sidkey[1], &old[1]) || old[0] || old[1] || read_int(seqkey, &last)) return 1;
    NSDictionary *props = @{(id)kIOSurfaceWidth:@1080, (id)kIOSurfaceHeight:@2400,
        (id)kIOSurfaceBytesPerElement:@4, (id)kIOSurfaceBytesPerRow:@4320,
        (id)kIOSurfacePixelFormat:@(0x42475241)};
    IOSurfaceRef slots[2] = {NULL, NULL};
    int ids[2] = {0, 0}, armed = 0, count = 0;
    pid_t child = -1; int status = -1;
    for (int i = 0; i < 2; i++) {
        slots[i] = IOSurfaceCreate((CFDictionaryRef)props);
        if (!slots[i] || !(ids[i] = (int)IOSurfaceGetID(slots[i]))) goto done;
    }
    if (ids[0] == ids[1]) goto done;
    for (int i = 0; i < 2; i++) {
        if (write_int(sidkey[i], ids[i])) goto done;
        armed++;
    }
    mark("mirror_begin");
    char *launch[] = {"/redwood/bin/troll_ctl", "launch", (char *)bundle, NULL};
    if (posix_spawn(&child, launch[0], NULL, NULL, launch, environ)) { child = -1; goto done; }
    const uint64_t deadline = now_us() + 4000000;
    while (now_us() < deadline && count < MAX_SAMPLED_FRAMES) {
        int seq, idx, after, shown;
        if (read_int(seqkey, &seq) || read_int(frontkey, &idx)) break;
        if (seq != last && idx >= 0 && idx < 2) {
            uint32_t h; unsigned black, white;
            /* fb_surface is written after the kernel publishes this mirror's seq. */
            if (!read_int("kern.hakios.fb_surface", &shown) && shown == ids[idx] &&
                read_roi(slots[idx], &h, &black, &white, &frames[count]) && !read_int(frontkey, &after) && after == idx &&
                !read_int(seqkey, &after) && after == seq) {
                printf("az-scene: mirror t_us=%llu seq=%d front=%d sid=%d roi=%08x black=%u white=%u n=2304\n",
                       (unsigned long long)now_us(), seq, idx, shown, h, black, white);
                frames[count].seq = seq; frames[count].sid = shown; frames[count].us = now_us();
                last = seq; count++;
                usleep(45000);

            }
        }
        usleep(6000);
    }
done:
    for (int i = 0; i < armed; i++) {
        int live;
        if (!read_int(sidkey[i], &live) && live == ids[i]) write_int(sidkey[i], 0);
    }
    for (int i = 0; i < 2; i++) if (slots[i]) CFRelease(slots[i]);
    if (child > 0) while (waitpid(child, &status, 0) < 0 && errno == EINTR) {}
    /* Dump only after disarming. Format is a sequence of little-endian BGRA words. */
    for (int k = 0; k < count; k++) {
        for (unsigned j = 0; j < STRIPS; j++) {
            char buf[STRIP_PIXELS * 8 + 1];
            for (unsigned n = 0; n < STRIP_PIXELS; n++)
                snprintf(buf + n * 8, 9, "%08" PRIx32, frames[k].bgra[j][n]);
            printf("az-strip: t=%llu seq=%d sid=%d track=%u bgra=%s\n", (unsigned long long)frames[k].us,
                   frames[k].seq, frames[k].sid, j, buf);
        }
    }
    const bool active = await_front(FRONT_ACTIVE, 2200000, false, "mirror_end");
    printf("az-scene: mirror samples=%d active_verified=%d\n", count, active);
    mark("mirror_end");
    return child > 0 && WIFEXITED(status) && WEXITSTATUS(status) == 0 && count > 1 && active ? 0 : 1;
}

static void gesture_mark(bool settings, const char *aweme, const char *prefs) {
    mark(settings ? prefs : aweme);
}

static int exercise(bool settings) {
    char actual[256]; front(actual, sizeof(actual));
    printf("az-scene: target=%s before=%s main_queue=%d\n", bundle, actual[0] ? actual : "unknown", query_token >= 0 && reply_token >= 0);
    gesture_mark(settings, "aweme_launch", "settings_launch");
    char *launch[] = {"/redwood/bin/troll_ctl", "launch", (char *)bundle, NULL};
    int rc = run(launch);
    printf("az-scene: launch_rc=%d\n", rc);
    if (rc) return 1;
    gesture_mark(settings, "aweme_launch_return", "settings_launch_return");
    trace_front_query = true;
    if (!await_front(FRONT_ACTIVE, 18000000, true, "launch")) return 2;
    gesture_mark(settings, "aweme_foreground", "settings_foreground");
    if (settings) {
        mark("settings_feature_request");
        if (notify_post("com.hakios.prefs.open-notifications") != NOTIFY_STATUS_OK) return 5;
        uint64_t end = now_us() + 11000000;
        int state;
        do { state = query_state(); if (state == 3) break; usleep(100000); } while (now_us() < end);
        if (state == 3) mark("settings_feature_visible");
        else printf("az-scene: settings_feature_unverified state=%d\n", state);
        trace_front_query = false;
        mark("settings_idle_begin"); sleep(2); mark("settings_idle_end");
    } else { trace_front_query = false; sleep(3); }
    gesture_mark(settings, "aweme_scroll_begin", "settings_begin");
    for (unsigned i = 0; i < 10; i++) {
        if (!await_front(FRONT_ACTIVE, 2400000, false, "before_swipe")) return 3;
        char *y0 = i % 2 ? "0.24" : "0.76", *y1 = i % 2 ? "0.76" : "0.24";
        char start[48], end[48];
        snprintf(start,sizeof(start),"%s_swipe_%u_begin",settings?"settings":"aweme",i);
        snprintf(end,sizeof(end),"%s_swipe_%u_end",settings?"settings":"aweme",i);
        char *gesture[] = {"/redwood/bin/rwtouch", "mark", start, "swipe", "0.48", y0, "0.48", y1, "340", "mark", end, NULL};
        if (run(gesture) != 0) return 4;
        usleep(950000);
    }
    if (!await_front(FRONT_ACTIVE, 2400000, false, "after_swipes")) return 3;
    gesture_mark(settings, "aweme_scroll_end", "settings_end");
    if (settings) {
        if (run_scroll_gesture("settings_drag_begin", "settings_drag_end", "Preferences", -1, -1) ||
            !await_front(FRONT_ACTIVE,2400000,false,"after_continuous_drag")) return 4;
        return 0;
    }
    mark("aweme_play_begin"); sleep(10); mark("aweme_play_end");
    if (!await_front(FRONT_ACTIVE, 2400000, false, "play_end")) return 3;
    int comment_rc = measure_comments();
    char *home[] = {"/redwood/bin/rwtouch", "button", "home", "wait", "2", NULL};
    if (run(home) || !await_front(FRONT_BACKGROUND, 2600000, true, "home")) return 6;
    int mirror_rc = sample_mirror();
    return comment_rc ? comment_rc : mirror_rc;
}

#include "az_switch_scene.h"
#include "az_app_focus.h"

static void store_state(const char *stage) {
    char name[256];
    bool known = front(name, sizeof(name));
    printf("store-check: phase=%s at=%llu front=%s app=%d appstored=%d itunesstored=%d amsaccountsd=%d network=%d\n",
           stage, (unsigned long long)now_us(), known ? (!strcmp(name,"com.apple.AppStore") ? "store" : "other") : "unknown",
           scene_process("AppStore"), scene_process("appstored"), scene_process("itunesstored"),
           scene_process("amsaccountsd"), scene_process("nsurlsessiond"));
}

static int store_launch(void) {
    char *args[] = {"/redwood/bin/troll_ctl", "launch", "com.apple.AppStore", NULL};
    int rc = run(args);
    printf("store-check: action=launch rc=%d\n", rc);
    return rc;
}

static int exercise_store(void) {
    const char *sbsPath = "/System/Library/PrivateFrameworks/SpringBoardServices.framework/SpringBoardServices";
    void *sbs = dlopen(sbsPath, RTLD_NOW | RTLD_LOCAL);
    if (sbs) copyFrontmost = dlsym(sbs, "SBSCopyFrontmostApplicationDisplayIdentifier");
    int (*openURL)(CFURLRef, Boolean) = sbs ? dlsym(sbs, "SBSOpenSensitiveURLAndUnlock") : NULL;
    store_state("before");
    if (store_launch()) return 1;
    sleep(5);
    store_state("home_early");
    capture_action("store_home_early", no_focus_action);
    sleep(32);
    store_state("home_settled");
    capture_action("store_home_settled", no_focus_action);
    NSURL *product = [NSURL URLWithString:@"itms-apps://apps.apple.com/app/id640199958"];
    int accepted = openURL ? openURL((CFURLRef)product, false) : -1;
    printf("store-check: action=product id=640199958 accepted=%d\n", accepted);
    sleep(6);
    store_state("product_early");
    sleep(30);
    store_state("product_settled");
    capture_action("store_product", no_focus_action);
    return accepted > 0 ? 0 : 2;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        setvbuf(stdout, NULL, _IONBF, 0);
        if (argc == 2 && strcmp(argv[1], "store") == 0) return exercise_store();
        if (argc == 2 && strcmp(argv[1], "az_app_focus") == 0) return exercise_app_focus();
        if (argc == 2 && strcmp(argv[1], "az_ui_switch") == 0) return exercise_switcher();
        bool settings = argc == 2 && strcmp(argv[1], "settings") == 0;
        if (!settings && !(argc == 2 && strcmp(argv[1], "aweme") == 0)) return 64;
        if (settings) bundle = "com.apple.Preferences";
        query_name = settings ? "com.hakios.az.prefs.query" : "com.hakios.az.aweme.query";
        reply_name = settings ? "com.hakios.az.prefs.reply" : "com.hakios.az.aweme.reply";
        if (notify_register_check(query_name, &query_token) != NOTIFY_STATUS_OK) query_token = -1;
        if (notify_register_check(reply_name, &reply_token) != NOTIFY_STATUS_OK) reply_token = -1;
        if (!settings) {
            if (notify_register_check("com.hakios.az.aweme.comment.query", &comment_q) != NOTIFY_STATUS_OK) comment_q = -1;
            if (notify_register_check("com.hakios.az.aweme.comment.reply", &comment_r) != NOTIFY_STATUS_OK) comment_r = -1;
        }
        void *sbs = dlopen("/System/Library/PrivateFrameworks/SpringBoardServices.framework/SpringBoardServices", RTLD_LAZY | RTLD_LOCAL);
        copyFrontmost = sbs ? dlsym(sbs, "SBSCopyFrontmostApplicationDisplayIdentifier") : NULL;
        int rc = exercise(settings);
        if (query_token >= 0) notify_cancel(query_token);
        if (reply_token >= 0) notify_cancel(reply_token);
        if (comment_q >= 0) notify_cancel(comment_q);
        if (comment_r >= 0) notify_cancel(comment_r);
        printf("az-scene: end target=%s rc=%d\n", bundle, rc);
        return rc;
    }
}
