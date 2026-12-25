/* Focused on-screen measurements for the two user-reported app paths. */
#include "az_chat_motion.h"

static void launch_usage(unsigned visit, int pid, const char *phase)
{
    if (!focus_pid_usage || pid <= 0) return;
    struct rusage_info_v2 usage = {0};
    if (focus_pid_usage(pid, RUSAGE_INFO_V2, (rusage_info_t *)(void *)&usage)) return;
    printf("az-focus-usage: visit=%u phase=%s pid=%d at=%llu start=%llu user=%llu sys=%llu pageins=%llu read=%llu\n",
        visit, phase, pid, now_us(), usage.ri_proc_start_abstime, usage.ri_user_time, usage.ri_system_time,
        usage.ri_pageins, usage.ri_diskio_bytesread);
}

static bool measure_aweme_open(unsigned visit)
{
    if (!card_front_stable(AZ_CARD_HOME, 250000)) return false;
    char *args[] = {"/redwood/bin/troll_ctl", "launch", "com.ss.iphone.ugc.Aweme", NULL};
    int before_pid = scene_process("Aweme");
    launch_usage(visit,before_pid,"before");
    switch_clock("aweme_request", visit);
    uint64_t request = now_us();
    int rc = run(args);
    uint64_t returned = now_us(), first_reply = 0, active = 0, feed = 0;
    unsigned missed = 0;
    int pid = before_pid;
    uint64_t last_sample = 0;
    while (!rc && now_us()-request < 14000000 && !feed) {
        uint64_t stamp = now_us();
        if (stamp-last_sample >= 250000) {
            if (pid <= 0) pid = scene_process("Aweme");
            launch_usage(visit,pid,"opening");
            last_sample = stamp;
        }
        int state = query_state();
        uint64_t received = now_us();
        if (state >= 0 && !first_reply) first_reply = received;
        if ((state == 1 || state == 3) && !active) active = received;
        if (state < 0) ++missed;
        if (active && (state == 1 || state == 3)) {
            uint32_t xy = 0;
            if (comment_query(false, &xy) && (xy>>16) && (xy & 65535u)) feed = now_us();
        }
        if (!feed) usleep(70000);
    }
    int after_pid = scene_process("Aweme");
    launch_usage(visit,after_pid,"after");
    switch_clock("aweme_measured", visit);
    printf("az-focus-launch: visit=%u pid0=%d pid1=%d request=%llu returned=%llu first=%llu active=%llu feed=%llu missed=%u rc=%d\n",
        visit, before_pid, after_pid, request, returned, first_reply, active, feed, missed, rc);
    return !rc && active && feed;
}

static int no_focus_action(void) { return 0; }

static unsigned qq_list_nav_score(void)
{
    /* Same QQ message-tab glyphs on three published fuxi captures.
     * Badges, app title and list contents are excluded from the match. */
    static const int pins[][5] = {
        {9,181,12,159,255}, {10,181,3,156,255}, {11,181,3,156,255},
        {9,182,3,156,255}, {10,182,81,186,255}, {11,182,52,175,255},
        {32,181,90,90,92}
    };
    unsigned hits = 0;
    for (unsigned i=0; i<sizeof(pins)/sizeof(*pins); ++i) {
        const int *p = pins[i];
        const uint8_t *rgb = switch_rgb+3*(p[1]*thumb_w+p[0]);
        if (abs(rgb[0]-p[2])+abs(rgb[1]-p[3])+abs(rgb[2]-p[4]) < 75) ++hits;
    }
    return hits;
}

static uint8_t chat_body[2][118][66];

static void record_chat_body(unsigned index)
{
    for (unsigned y=0; y<118; ++y) for (unsigned x=0; x<66; ++x) {
        const uint8_t *rgb = switch_rgb + 3*((38+y)*thumb_w+12+x);
        chat_body[index][y][x] = (77u*rgb[0] + 150u*rgb[1] + 29u*rgb[2] + 128u)>>8;
    }
}

static void report_chat_motion(struct az_chat_shift motion)
{
    printf("az-focus-motion: points=%u changed=%u dy=%d unshifted=%u shifted=%u\n",
        motion.points, motion.changed, motion.dy, motion.unshifted, motion.shifted);
    printf("az-focus-motion-quality: alternate=%u confirmed=%d\n", motion.alternate, motion.confirmed);
}

static void report_chat_chrome(const char *phase)
{
    /* These two small regions contain the left navigation control and the
     * bottom toolbar. Mask status, title, the conversation and the input text. */
    for (unsigned y=0; y<thumb_h; ++y) for (unsigned x=0; x<thumb_w; ++x) {
        bool back = x<=8 && y>=10 && y<=20;
        bool toolbar = y>=182 && y<=193 && (x<=9 || x>=61);
        if (!back && !toolbar) memset(switch_rgb + 3*(y*thumb_w+x), 127, 3);
    }
    uLongf bytes = compressBound(sizeof(switch_rgb));
    NSMutableData *encoded = [NSMutableData dataWithLength:bytes];
    if (!encoded || compress2(encoded.mutableBytes, &bytes, switch_rgb, sizeof(switch_rgb), Z_BEST_SPEED) != Z_OK) return;
    encoded.length = bytes;
    const char *b64 = [encoded base64EncodedStringWithOptions:0].UTF8String;
    if (!b64) return;
    printf("az-focus-chrome: phase=%s bytes=%lu crc=%08lx\n", phase, bytes,
        (unsigned long)crc32(0, switch_rgb, sizeof(switch_rgb)));
    size_t n = strlen(b64);
    for (size_t off=0; off<n; off+=176)
        printf("az-focus-mask: %s %zu %.*s\n", phase, off, (int)(n-off<176?n-off:176), b64+off);
}

static int tap_message_row(void)
{
    char *args[] = {"/redwood/bin/rwtouch","tap","0.47","0.225",NULL};
    return run(args);
}

static bool witness_chat_flick(const struct az_drag_frame *ready);

static bool measure_qq_chat(void)
{
    if (open_qq() || !card_front_stable(AZ_CARD_QQ,550000)) return false;
    /* A published launch screen can precede QQ's very first submission. Wait
     * for its message-list toolbar before tapping the first conversation. */
    uint64_t begin = now_us();
    unsigned list = 0, attempt = 0;
    do {
        ++attempt;
        if (capture_action("focus_list",no_focus_action)) {
            list = qq_list_nav_score();
            if (list >= 5) break;
            if (attempt == 1 || attempt == 5) report_chat_chrome(attempt == 1 ? "loading" : "loading_later");
        }
        if (!card_front_stable(AZ_CARD_QQ,200000)) break;
        usleep(250000);
    } while (now_us()-begin < 16000000);
    printf("az-focus-list-ready: attempts=%u wait_us=%llu\n",attempt,now_us()-begin);
    printf("az-focus-nav: page=list score=%u\n",list);
    if (list < 5 || !capture_action("focus_chat_before",tap_message_row) ||
        !card_front_stable(AZ_CARD_QQ,250000)) return false;
    unsigned after = qq_list_nav_score();
    /* r543 still showed the message toolbar 1 s after the tap. Give the
     * original navigation time to commit. Do not tap a second UI element. */
    for (unsigned attempt = 0; after >= 3 && attempt < 3; ++attempt) {
        if (!card_front_stable(AZ_CARD_QQ,250000) ||
            !capture_action("focus_chat_settle",no_focus_action)) return false;
        after = qq_list_nav_score();
    }
    printf("az-focus-nav: page=entered score=%u\n",after);
    if (after >= 3) return false;
    /* The first post-tap frame can still be the app transition or an empty
     * chat placeholder. Check only the central body, with no text output. */
    uint64_t body_begin = now_us();
    unsigned body_points = 0;
    do {
        record_chat_body(0);
        body_points = az_chat_texture_points(chat_body[0]);
        if (body_points >= 48) break;
        if (now_us() - body_begin >= 8500000 || !card_front_stable(AZ_CARD_QQ, 150000) ||
            !capture_action("focus_chat_ready", no_focus_action)) break;
    } while (true);
    printf("az-focus-body-ready: points=%u wait_us=%llu\n", body_points, now_us()-body_begin);
    const bool is_chat = body_points >= 48 && qq_list_nav_score() < 3 && focus_last_frame.seq > 0;
    report_chat_chrome("entered");
    if (!is_chat || !card_front_stable(AZ_CARD_QQ,120000)) return false;
    if (!witness_chat_flick(&focus_last_frame)) return false;
    if (!card_front_stable(AZ_CARD_QQ,250000)) return false;
    switch_clock("chat_before",0);
    int rc = run_scroll_gesture("qq_chat_begin", "qq_chat_end", "QQ", -1, -1);
    switch_clock("chat_after",0);
    if (rc || !card_front_stable(AZ_CARD_QQ,250000) ||
        !capture_action("focus_chat_after",no_focus_action)) return false;
    after = qq_list_nav_score();
    printf("az-focus-nav: page=after score=%u\n",after);
    report_chat_chrome("after");
    return after < 3;
}

/* This route only taps a verified navigation tab. Inside the Mall it uses
 * drags and position queries on the originally bound list. */
static bool mall_request_until(int q, int r, unsigned mode, uint32_t *value,
                               uint32_t *tag, uint64_t deadline)
{
    static uint32_t serial;
    uint64_t now=now_us();
    if (now>=deadline) return false;
    if (!serial) serial=(uint32_t)now_us()|1u;
    if (++serial == 0) ++serial;
    if (tag) *tag = serial;
    uint64_t key=(uint64_t)serial << 32;
    if (notify_set_state(q,key|mode)!=NOTIFY_STATUS_OK ||
        notify_post("com.hakios.az.mall.query")!=NOTIFY_STATUS_OK) return false;
    uint64_t limit=now+650000u;
    if (limit>deadline) limit=deadline;
    do {
        uint64_t response;
        if (notify_get_state(r,&response)==NOTIFY_STATUS_OK && (response>>32)==(key>>32)) {
            *value=(uint32_t)response;
            return true;
        }
        now=now_us();
        if (now>=limit) break;
        uint64_t remaining=limit-now;
        usleep((useconds_t)(remaining<20000u ? remaining : 20000u));
    } while (now_us()<limit);
    return false;
}

static bool mall_request(int q, int r, unsigned mode, uint32_t *value, uint32_t *tag)
{
    return mall_request_until(q,r,mode,value,tag,UINT64_MAX);
}

static bool mall_query(int q, int r, unsigned mode, uint32_t *value)
{
    return mall_request(q,r,mode,value,NULL) && *value!=0;
}

#include "az_mall_gesture.h"

static void az_goods_sleep_until(uint64_t deadline)
{
    uint64_t t;
    while ((t = now_us()) < deadline) usleep((useconds_t)(deadline - t));
}

#include "az_mall_touch.h"
static int goods_query_token, goods_reply_token, goods_pan_token=-1, goods_hit_token=-1, goods_fd=-1;

static bool prepare_goods_before(struct az_goods_contact *c, uint64_t busy_budget_us, bool wait_layout)
{
    const uint64_t deadline=now_us()+busy_budget_us;
    unsigned stale=0;
    unsigned product_misses=0;
    unsigned missed_replies=0;
    while (stale<2) {
        uint64_t requested=now_us(), stamp=0;
        uint32_t path=0;
        if (!mall_request_until(goods_query_token,goods_reply_token,6,&path,&c->tag,deadline)) {
            /* Navigation and lazy layout can occupy the app main queue for
             * an entire RPC. Only untimed preparation can repeat the query.
             * The next request gets its own tag and clock before finger-down. */
            if (wait_layout && missed_replies++==0u && now_us()+32000u<deadline) {
                printf("az-mall-setup-requery: expired_tag=%u elapsed_us=%llu\n",c->tag,now_us()-requested);
                usleep(32000);
                continue;
            }
            printf("az-mall-path: tag=%u reply=0 elapsed_us=%llu\n",c->tag,now_us()-requested);
            printf("az-mall: stop=goods_path_query_timeout\n");
            return false;
        }
        if (!az_mall_read_path(path,&c->ray,&c->offset)) {
            /* Recheck after the previous touch releases UIKit's recognizer.
             * The new reply must still carry its own hit clock and owner. */
            const bool waiting_page = wait_layout && az_mall_wait_for_layout(path);
            const bool waiting_product = az_mall_wait_for_product(path);
            const uint64_t retry_delay = waiting_page ? 120000u : 32000u;
            if (waiting_product && ++product_misses==1u)
                printf("az-mall-rehit: tag=%u word=%08x\n",c->tag,path);
            if ((az_mall_wait_for_previous_pan(path) || waiting_page || waiting_product) &&
                now_us()+retry_delay<deadline) {
                usleep((useconds_t)retry_delay);
                continue;
            }
            printf("az-mall-path: tag=%u reply=1 word=%08x elapsed_us=%llu\n",c->tag,path,now_us()-requested);
            if (path & AZ_MALL_PAN_BUSY) {
                uint32_t detail=0, query_tag=0;
                if (mall_request(goods_query_token,goods_reply_token,AZ_MALL_BUSY_DETAIL,&detail,&query_tag) &&
                    (detail & (1u<<30)) && ((detail>>16)&0xfffu)==(c->tag & 0xfffu))
                    printf("az-mall-busy: tag=%u slot=%u tracking=%u dragging=%u decelerating=%u "
                           "state=%u touches=%u previous_ended=%u\n",c->tag,(detail>>13)&7u,
                           detail&1u,(detail>>1)&1u,(detail>>2)&1u,(detail>>3)&15u,
                           (detail>>7)&31u,(detail>>12)&1u);
            }
            const char *reason = "goods_path_rejected";
            if (path & UINT32_C(0x80000000)) reason = "goods_path_bad_word";
            else if (waiting_product) reason = "goods_product_hit_timeout";
            else if (az_mall_wait_for_previous_pan(path)) reason = "previous_pan_busy";
            else if (path & AZ_MALL_BINDING_GONE) reason = "goods_binding_lost";
            else if (path & AZ_MALL_NO_ROOM) reason = "goods_path_no_room";
            printf("az-mall: stop=%s\n",reason);
            return false;
        }
        if (notify_get_state(goods_hit_token,&stamp)==NOTIFY_STATUS_OK &&
            az_mall_hit_clock(stamp,c->tag,requested,now_us(),&c->checked)) return true;
        ++stale;
    }
    printf("az-mall: stop=goods_hit_expired\n");
    return false;
}

static bool prepare_goods_swipe(struct az_goods_contact *c)
{
    return prepare_goods_before(c,400000u,false);
}

static bool send_goods_swipe_checked(struct az_goods_contact *c, bool *short_entry, uint32_t header_plan, bool setup)
{
    bool sent;
    if (header_plan) sent = az_mall_header_drag(goods_fd,c,header_plan);
    else if (setup) sent = az_mall_setup_drag(goods_fd,c);
    else sent = az_mall_drag(goods_fd,c);
    if (!sent) {
        printf("az-mall: stop=contact_expired_or_write_failed\n");
        return false;
    }
    /* A checked route can be ready before the main queue processes the
     * recognizer's end callback. Keep the same contact and tag during the wait. */
    uint64_t until = c->up + 900000u;
    uint64_t last_value = 0;
    bool saw_value = false, terminal = false;
    do {
        if (notify_get_state(goods_pan_token,&last_value)==NOTIFY_STATUS_OK) {
            saw_value = true;
            if ((uint32_t)(last_value>>32)==c->tag) {
                if (az_mall_read_pan(last_value,c->tag,&c->pan_up,&c->list_advance)) return true;
                terminal = true;
                break;
            }
        }
        usleep(8000);
    } while (now_us()<until);
    uint32_t source=0;
    bool same_source = mall_query(goods_query_token,goods_reply_token,7,&source) && source==c->tag;
    uint32_t saved=0, confirmed_tag=0;
    if (same_source && mall_query(goods_query_token,goods_reply_token,AZ_MALL_SAVED_PAN,&saved) &&
        mall_query(goods_query_token,goods_reply_token,7,&confirmed_tag) &&
        az_mall_read_saved_pan(source,confirmed_tag,c->tag,saved,&c->pan_up,&c->list_advance)) {
        printf("az-mall-saved-pan: tag=%u up=%u advance=%u\n",source,c->pan_up,c->list_advance);
        return true;
    }
    printf("az-mall-pan-status: tag=%u state_read=%u terminal=%u same_source=%u last_tag=%u elapsed_us=%llu\n",
           c->tag, saw_value, terminal, same_source, (uint32_t)(last_value>>32), now_us()-c->up);
    printf("az-mall-pan-words: tag=%u transport=%08x saved=%08x\n",
           c->tag,(uint32_t)last_value,saved);
    bool short_only=false, header_untouched=false;
    unsigned active=0;
    if (same_source) {
        for (unsigned i=0; i<8; ++i) {
            uint32_t flags=0, distances=0;
            if (!mall_query(goods_query_token,goods_reply_token,8+2*i,&flags) || !flags) continue;
            bool got=mall_request(goods_query_token,goods_reply_token,9+2*i,&distances,NULL);
            ++active;
            if (active==1) short_only=got && az_mall_short_entry(flags,distances);
            if (active==1) header_untouched=header_plan && got && flags==0x80u && distances==0;
            printf("az-mall-receiver: tag=%u slot=%u states=%u refresh=%u up_points=%u offset_delta=%d\n",
                source,i,flags,!!(flags&0x200u),distances>>16,(int)(int16_t)distances);
        }
    }
    if (short_entry && active==1 && (short_only || header_untouched) && terminal &&
        mall_query(goods_query_token,goods_reply_token,7,&confirmed_tag) && confirmed_tag==c->tag) {
        printf("az-mall-entry-short: tag=%u ray=%u moves=%u down=%llu last=%llu up=%llu\n",
               c->tag,c->ray+1,c->moves,c->down,c->last_move,c->up);
        *short_entry=true;
        return false;
    }
    printf("az-mall: stop=goods_list_pan_missing\n");
    return false;
}

static bool send_goods_swipe(struct az_goods_contact *c)
{
    return send_goods_swipe_checked(c,NULL,0,false);
}

static bool read_mall_position(int q, int r, unsigned mode, int *position)
{
    uint32_t value=0;
    if (!mall_query(q,r,mode,&value) || !(value & 0x80000000u)) return false;
    *position=(int)(value & 0x7fffffffu)-1000000;
    return true;
}

#include "az_focus_drag_motion.h"

static int mall_scroll_sample(int captured_offset, int *start_offset)
{
    struct az_goods_contact c={0};
    if (!prepare_goods_before(&c,3500000u,true)) return -1;
    printf("az-mall-sample-origin: tag=%u captured=%d hit=%d\n",c.tag,captured_offset,c.offset);
    if (abs(c.offset-captured_offset) > 2) {
        printf("az-mall: stop=sample_origin_changed\n");
        return -1;
    }
    *start_offset=c.offset;
    bool moved=send_goods_swipe_checked(&c,NULL,0,true);
    printf("az-mall-sample: tag=%u ray=%u start_y=%d down=%llu last=%llu up=%llu moves=%u "
           "gap=%llu finger=%u content=%u accepted=%d\n",
           c.tag,c.ray+1,c.offset,c.down,c.last_move,c.up,c.moves,c.max_gap,
           c.pan_up,c.list_advance,moved);
    return moved ? 0 : -1;
}

static uint32_t check_entry_list(int query, int reply, bool initial, bool after_header)
{
    const unsigned attempts=after_header ? 8u : 3u;
    for (unsigned attempt=0; attempt<attempts; ++attempt) {
        uint32_t result=0, tag=0;
        if (mall_request(query,reply,initial ? AZ_MALL_INITIAL_RUNWAY : AZ_MALL_ENTRY_RUNWAY,&result,&tag)) {
            printf("az-mall-entry-room: tag=%u result=%u\n",tag,result);
            if (result==AZ_MALL_ENTRY_KEEP || result==AZ_MALL_ENTRY_REBOUND) return result;
            unsigned ray,pct;
            if (initial && az_mall_read_header(result,&ray,&pct)) return result;
        }
        if (attempt+1u<attempts) usleep(after_header ? 400000u : 200000u);
    }
    printf("az-mall: stop=entry_room_unavailable\n");
    return 0;
}

static bool measure_open_mall(int q, int r)
{
    goods_query_token=q;
    goods_reply_token=r;
    uint32_t target=0, first=0, moved=0, after=0;
    /* UIKit can still be publishing the foreground window or tab bar.
     * Keep lookup and input separate so retrying a missing reply never
     * produces a second tap on the selected tab. */
    unsigned tab_replies=0, tab_requests=0;
    uint32_t last_flags=0;
    for (unsigned attempt=0; attempt<4; ++attempt) {
        uint32_t binding=0, tag=0;
        bool got=mall_request(q,r,AZ_MALL_BIND_TRACE,&binding,&tag);
        if (got && (binding & UINT32_C(0x80000000))) { first=binding; break; }
        bool tab_reply=false;
        if (got) last_flags=binding;
        if (got && (binding & AZ_MALL_WINDOW)) {
            ++tab_requests;
            tab_reply=mall_request(q,r,0,&target,NULL);
            if (tab_reply) ++tab_replies;
        }
        printf("az-mall-tab-query: attempt=%u tag=%u bind_reply=%d flags=%08x tab_reply=%d target=%08x\n",
            attempt+1u,tag,got,binding,tab_reply,target);
        if (tab_reply && target) break;
        if (attempt+1u<4u) usleep(250000);
    }
    if (!first) {
        if (!target) {
            const char *why = tab_replies ? "tab_not_found" : tab_requests ? "tab_query_timeout" :
                last_flags ? "foreground_window_unavailable" : "mall_probe_timeout";
            printf("az-mall: stop=%s\n",why);
            return false;
        }
        if (target!=AZ_MALL_ALREADY_HERE) {
            char x[24],y[24];
            snprintf(x,sizeof(x),"%.6f",(double)(target>>16)/65535.0);
            snprintf(y,sizeof(y),"%.6f",(double)(target & 65535u)/65535.0);
            char *tap[]={"/redwood/bin/rwtouch","tap",x,y,NULL};
            if (run(tap)) return false;
        }
        printf("az-mall-nav: action=%s\n",target==AZ_MALL_ALREADY_HERE ? "await_goods" : "open_tab");
        uint64_t until=now_us()+7000000;
        uint32_t flags=0, last=0;
        unsigned replies=0, misses=0;
        do {
            first=0;
            if (mall_query(q,r,AZ_MALL_BIND_TRACE,&first)) {
                ++replies;
                if (first & UINT32_C(0x80000000)) break;
                last=first;
                flags|=first;
            } else ++misses;
            usleep(200000);
        } while (now_us()<until);
        printf("az-mall-bind: replies=%u misses=%u any=0x%x last=0x%x success=%u\n",
            replies,misses,flags,last,!!(first & UINT32_C(0x80000000)));
    }
    if (!(first & 0x80000000u)) { printf("az-mall: stop=list_unverified\n"); return false; }
    uint32_t choice=0;
    /* UIKit may be publishing its first layout when the bind replies. A
     * delayed ray reply and a lost window need different recovery. All
     * retries precede touch-down and the first measured list position. */
    for (unsigned attempt=0; attempt<3; ++attempt) {
        uint32_t tag=0;
        bool replied=mall_request(q,r,4,&choice,&tag);
        printf("az-mall-ray-query: attempt=%u tag=%u reply=%d id=%u\n",
               attempt+1u,tag,replied,choice);
        if (replied && choice>=1u && choice<=AZ_MALL_RAYS) break;
        choice=0;
        if (attempt==2) break;
        usleep(150000);
        if (!replied) continue;
        uint32_t bound=0;
        bool rebound=mall_request(q,r,AZ_MALL_BIND_TRACE,&bound,&tag);
        printf("az-mall-ray-rebind: tag=%u reply=%d result=%08x\n",tag,rebound,bound);
        if (!rebound || !(bound & UINT32_C(0x80000000))) break;
    }
    if (!choice) {
        printf("az-mall: stop=goods_ray_lost\n"); return false;
    }
    struct az_mall_ray ray=az_mall_rays[choice-1];
    printf("az-mall-ray: id=%u x=%u down=%u up=%u hits=3\n",choice,ray.x,ray.down,ray.up);
    int offset=0, depth=0;
    uint32_t entry=check_entry_list(q,r,true,false);
    if (!entry) return false;
    unsigned header_ray=0, header_pct=0;
    if (az_mall_read_header(entry,&header_ray,&header_pct)) {
        struct az_goods_contact lead={0};
        bool retry=false;
        bool goods_rebound=false;
        usleep(220000);
        if (!prepare_goods_before(&lead,3500000u,true)) return false;
        if (!send_goods_swipe_checked(&lead,&retry,entry,true)) {
            if (!retry) return false;
            usleep(220000);
            int parent_delta=0, parent_depth=0;
            if (!read_mall_position(q,r,2,&parent_delta) || parent_delta!=lead.offset ||
                !read_mall_position(q,r,3,&parent_depth) || parent_depth<0 || parent_depth>=AZ_MALL_MIN_ADVANCE) {
                /* A layout change can detach the outer header before it reports a pan.
                 * Only the originally identified inner product list may take over.
                 * Its entry baseline and all measured contacts start from scratch. */
                for (unsigned attempt=0; attempt<5u; ++attempt) {
                    uint32_t kind=0, tag=0;
                    if (mall_request(q,r,AZ_MALL_ENTRY_RUNWAY,&kind,&tag) && kind==AZ_MALL_ENTRY_REBOUND) {
                        printf("az-mall-header-rebind: source=%u tag=%u ray=%u\n",lead.tag,tag,header_ray+1u);
                        printf("az-mall-entry-room: tag=%u result=%u\n",tag,kind);
                        goods_rebound=true;
                        break;
                    }
                    if (attempt+1u<5u) usleep(200000);
                }
                if (!goods_rebound) { printf("az-mall: stop=header_geometry_changed\n"); return false; }
            } else {
                memset(&lead,0,sizeof(lead));
                if (!prepare_goods_before(&lead,3500000u,true) ||
                    !send_goods_swipe_checked(&lead,NULL,entry,true)) return false;
            }
        }
        if (!goods_rebound) {
            printf("az-mall-header: tag=%u ray=%u pan_up=%u advance=%u travel_pct=%u hold_us=%llu\n",
                   lead.tag,header_ray+1,lead.pan_up,lead.list_advance,header_pct,lead.up-lead.last_move);
            usleep(220000);
            if (check_entry_list(q,r,false,true)!=AZ_MALL_ENTRY_REBOUND) return false;
        }
    }
    if (!mall_query(q,r,4,&choice) || choice<1 || choice>AZ_MALL_RAYS) return false;
    printf("az-mall-entry-bound: ray=%u\n",choice);
    for (unsigned i=0; i<3 && depth<AZ_MALL_MIN_DEPTH; ++i) {
        struct az_goods_contact c={0};
        bool short_entry=false;
        if (!prepare_goods_before(&c,3500000u,true)) return false;
        if (!send_goods_swipe_checked(&c,i==0 ? &short_entry : NULL,0,true)) {
            if (!short_entry) return false;
            /* The first finger was released before UIKit reported a Changed
             * callback. Let layout settle, then hit-test a fresh contact.
             * This retry is outside the measured series. */
            usleep(220000);
            memset(&c,0,sizeof(c));
            if (!check_entry_list(q,r,false,false)) return false;
            if (!prepare_goods_swipe(&c) || !send_goods_swipe_checked(&c,NULL,0,true)) return false;
        }
        usleep(80000);
        if (!read_mall_position(q,r,2,&offset)) { printf("az-mall: stop=entry_list_lost\n"); return false; }
        if (!read_mall_position(q,r,3,&depth)) depth=0;
        const struct az_mall_ray actual=az_mall_rays[c.ray];
        printf("az-mall-entry: stroke=%u x=0.%02u down_y=0.%02u up_y=0.%02u delta=%d depth=%d\n",
               i,actual.x,c.from,c.to,offset,depth);
        if (offset-c.offset<AZ_MALL_MIN_ADVANCE) { printf("az-mall: stop=entry_stationary\n"); return false; }
        uint32_t ready=check_entry_list(q,r,false,false);
        if (!ready) return false;
        /* Start a new baseline on the replacement before either picture or
         * the timed sequence. No distance from the previous list carries over. */
        if (ready==AZ_MALL_ENTRY_REBOUND) {
            offset=0;
            depth=0;
            if (!mall_query(q,r,4,&choice) || choice<1 || choice>AZ_MALL_RAYS) return false;
            printf("az-mall-entry-bound: ray=%u\n",choice);
        }
    }
    if (depth<AZ_MALL_MIN_DEPTH || offset<AZ_MALL_MIN_ADVANCE || !mall_query(q,r,2,&first)) {
        printf("az-mall: stop=goods_not_advancing\n");
        return false;
    }
    if (!mall_query(q,r,4,&choice) || choice<1 || choice>AZ_MALL_RAYS) return false;
    printf("az-mall-timed-bound: ray=%u\n",choice);
    if (!capture_action("focus_mall_before",no_focus_action)) return false;
    record_chat_body(0);
    int captured_offset=0, start_offset=0;
    if (!read_mall_position(q,r,2,&captured_offset)) return false;
    /* Run the contact with the panel mirror released, as in normal use.
     * Both images still require their own completed panel publication. */
    if (mall_scroll_sample(captured_offset,&start_offset) || !capture_action("focus_mall_moved",no_focus_action) ||
        !mall_query(q,r,2,&moved) ||
        !(moved & 0x80000000u)) return false;
    record_chat_body(1);
    struct az_chat_shift shift=az_measure_chat_shift(chat_body[0],chat_body[1]);
    int delta=(int)(moved & 0x7fffffffu)-1000000-start_offset;
    printf("az-mall: offset_delta=%d dy=%d points=%u changed=%u unique=%d\n",
        delta,shift.dy,shift.points,shift.changed,shift.confirmed);
    if (delta<AZ_MALL_MIN_ADVANCE) { printf("az-mall: stop=stationary_goods\n"); return false; }
    if (!shift.confirmed || shift.dy>=0) { printf("az-mall: stop=sample_body_unverified\n"); return false; }
    if (run_scroll_gesture("mall_scroll_begin", "mall_scroll_end", "Aweme", q, r)) return false;
    bool same=mall_query(q,r,2,&after) && (after & 0x80000000u);
    printf("az-mall: same_after=%d\n",same);
    return same;
}

static bool measure_mall(int q, int r)
{
    if (notify_register_check(AZ_MALL_PAN_CHANNEL,&goods_pan_token)!=NOTIFY_STATUS_OK) return false;
    if (notify_register_check(AZ_MALL_HIT_CHANNEL,&goods_hit_token)!=NOTIFY_STATUS_OK) {
        notify_cancel(goods_pan_token);
        goods_pan_token=-1;
        return false;
    }
    goods_fd=open(HAKIOS_TOUCH_DEVICE,O_RDWR|O_CLOEXEC);
    bool ok = goods_fd>=0 && measure_open_mall(q,r);
    if (goods_fd>=0) close(goods_fd);
    notify_cancel(goods_pan_token);
    notify_cancel(goods_hit_token);
    goods_fd=goods_pan_token=goods_hit_token=-1;
    return ok;
}

static int exercise_app_focus(void)
{
    open_task_counters();
    mach_timebase_info_data_t tb;
    if (!mach_timebase_info(&tb))
        printf("az-focus-timebase: numer=%u denom=%u usage=%d\n",tb.numer,tb.denom,focus_pid_usage!=NULL);
    query_name = "com.hakios.az.aweme.query";
    reply_name = "com.hakios.az.aweme.reply";
    if (notify_register_check(query_name,&query_token) != NOTIFY_STATUS_OK ||
        notify_register_check(reply_name,&reply_token) != NOTIFY_STATUS_OK ||
        notify_register_check("com.hakios.az.aweme.comment.query",&comment_q) != NOTIFY_STATUS_OK ||
        notify_register_check("com.hakios.az.aweme.comment.reply",&comment_r) != NOTIFY_STATUS_OK) return 12;
    bool first = measure_aweme_open(1);
    swipe_to_home();
    bool second = measure_aweme_open(2);
    int mq=-1,mr=-1;
    bool mall=false;
    if (second && notify_register_check("com.hakios.az.mall.query",&mq)==NOTIFY_STATUS_OK &&
        notify_register_check("com.hakios.az.mall.reply",&mr)==NOTIFY_STATUS_OK)
        mall=measure_mall(mq,mr);
    if (mr>=0) notify_cancel(mr);
    if (mq>=0) notify_cancel(mq);
    printf("az-mall: verified=%d\n",mall);
    swipe_to_home();
    bool chat = measure_qq_chat();
    swipe_to_home();
    notify_cancel(query_token); notify_cancel(reply_token);
    notify_cancel(comment_q); notify_cancel(comment_r);
    printf("az-focus-end: first=%d second=%d chat=%d\n",first,second,chat);
    return first && second && chat && mall ? 0 : 13;
}
