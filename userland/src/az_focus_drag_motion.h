/* Two witnessed strokes bracket an unmirrored series of independent swipes.
 * Only aggregate motion scores, list positions and clocks are logged. */
#include <pthread.h>
#include "az_contact_frames.h"
struct az_drag_burst {
    uint64_t arm, off;
    uint64_t action_begin, action_end;
    struct az_drag_frame frame[2], release, coast;
    struct az_goods_contact contact;
    struct az_chat_shift shift, coast_shift;
    bool cleared;
    bool can_retry_navigation;
    bool can_retry_edge;
};

static bool drag_frame_before(IOSurfaceRef slots[2], const int ids[2], int baseline,
                              struct az_drag_frame *frame, unsigned body_index, uint64_t until)
{
    do {
        int seq, idx, shown, final_idx, final_seq;
        uint64_t begin = now_us();
        if (!read_int("kern.hakios.fb_rec_seq", &seq) && seq > baseline &&
            !read_int("kern.hakios.fb_rec_front", &idx) && (idx == 0 || idx == 1) &&
            !read_int("kern.hakios.fb_surface", &shown) && shown == ids[idx] &&
            copy_thumb(slots[idx]) &&
            !read_int("kern.hakios.fb_rec_front", &final_idx) && final_idx == idx &&
            !read_int("kern.hakios.fb_rec_seq", &final_seq) && final_seq == seq) {
            *frame = (struct az_drag_frame){seq, shown, begin, now_us()};
            if (body_index < 2) record_chat_body(body_index);
            return true;
        }
        usleep(6000);
    } while (now_us() < until);
    return false;
}

static bool drag_frame(IOSurfaceRef slots[2], const int ids[2], int baseline,
                       struct az_drag_frame *frame, unsigned body_index)
{
    return drag_frame_before(slots, ids, baseline, frame, body_index, now_us()+320000);
}

static void read_contact_frames(IOSurfaceRef slots[2], const int ids[2], int floor,
                                uint64_t down, struct az_contact_read reads[AZ_CONTACT_READS])
{
    for (unsigned i = 0; i < AZ_CONTACT_READS; ++i) {
        uint64_t limit = down + az_contact_end_us[i];
        az_goods_sleep_until(down + az_contact_start_us[i]);
        if (now_us() >= limit) continue;
        struct az_drag_frame frame;
        if (!drag_frame_before(slots, ids, floor, &frame, 1, limit)) continue;
        floor = frame.seq;
        if (frame.end > limit) continue;
        reads[i].frame = frame;
        memcpy(reads[i].body, chat_body[1], sizeof(reads[i].body));
    }
}

struct az_edge_swipe {
    _Atomic(uint64_t) started;
    struct az_goods_contact *contact;
    bool mall, ok;
    unsigned from, to;
    int fd;
};

static void *edge_swipe_thread(void *arg)
{
    struct az_edge_swipe *job = arg;
    struct az_goods_contact *contact = job->contact;
    contact->down_signal = &job->started;
    job->ok = job->mall ? prepare_goods_swipe(contact) && send_goods_swipe(contact)
                        : az_fast_drag(job->fd,contact,47,job->from,job->to,false);
    contact->down_signal = NULL;
    return NULL;
}

static void report_fast_contact(const char *scene, const char *phase, unsigned i,
                                const struct az_goods_contact *c)
{
    printf("az-fast-touch: scene=%s phase=%s i=%u x=%u from=%u to=%u down=%llu last=%llu up=%llu moves=%u gap=%llu\n",
           scene,phase,i,c->x,c->from,c->to,c->down,c->last_move,c->up,c->moves,c->max_gap);
}

/* A readiness query does not send a finger. The mode-6 contact query would
 * arm a new observer, consuming the preceding same-list Ended receipt.
 * Mode 2 reads the current bound position without changing that observer. */
static bool wait_goods_position(uint64_t budget_us, int minimum, uint32_t *tag, int *offset)
{
    const uint64_t deadline = now_us()+budget_us;
    for (;;) {
        uint32_t word = 0;
        if (mall_request_until(goods_query_token, goods_reply_token, 2u, &word, tag, deadline) &&
            (word & UINT32_C(0x80000000)) && (word & UINT32_C(0x7fffffff)) <= 2000000u) {
            *offset = (int)(word & UINT32_C(0x7fffffff)) - 1000000;
            if (*offset >= minimum) return true;
        }
        if (now_us()+32000u >= deadline) return false;
        usleep(32000);
    }
}

/* Registering mirror slots does not make an idle page present. One short
 * setup swipe produces a real panel publication on the bound goods list.
 * The scored contact still acquires its own receiver and both of its frames. */
static bool mall_edge_baseline(IOSurfaceRef slots[2], const int ids[2], int sequence,
                               struct az_drag_frame *frame)
{
    if (drag_frame_before(slots, ids, sequence, frame, 0, now_us()+120000u)) return true;
    struct az_goods_contact setup = {0};
    uint32_t position_tag = 0;
    int offset = 0;
    if (!prepare_goods_before(&setup,3500000u,true) ||
        read_int("kern.hakios.fb_rec_seq",&sequence)) return false;
    bool moved = send_goods_swipe_checked(&setup,NULL,0,true);
    bool bound = moved && wait_goods_position(3500000u, setup.offset+(int)AZ_MALL_MIN_ADVANCE,
                                              &position_tag, &offset);
    bool captured = bound && drag_frame_before(slots,ids,sequence,frame,0,now_us()+320000u);
    printf("az-mall-edge-prime: tag=%u down=%llu up=%llu advance=%u ready=%u "
           "old_seq=%d frame=%d read=%llu ok=%d\n", setup.tag,setup.down,setup.up,
           setup.list_advance,position_tag,sequence,frame->seq,frame->begin,captured);
    return captured;
}

/* The precheck and the two test strokes use the same reader and input writer. */
static void drag_burst(struct az_drag_burst *burst, bool mall, int fd,
                       unsigned from, unsigned to, bool precheck,
                       const struct az_drag_frame *ready)
{
    const char *keys[2] = {"kern.hakios.fb_rec_sid0", "kern.hakios.fb_rec_sid1"};
    IOSurfaceRef slots[2] = {NULL, NULL};
    int ids[2] = {0, 0}, armed = 0, current, sequence;
    bool pair = false, cleared = true, missing_first = false;
    struct az_drag_frame late = {0};
    struct az_contact_read reads[AZ_CONTACT_READS] = {0};
    uint8_t first_body[sizeof(chat_body[1]) / sizeof(chat_body[1][0])][sizeof(chat_body[1][0])];
    bool have_late = false;
    if (mall) {
        uint32_t position_tag = 0;
        int offset = 0;
        uint64_t waiting = now_us();
        bool ready_now = wait_goods_position(3500000u, INT32_MIN, &position_tag, &offset);
        printf("az-mall-edge-ready: elapsed_us=%llu ok=%d tag=%u mode=position\n",
               now_us()-waiting,ready_now,position_tag);
        if (!ready_now) return;
    }
    burst->arm = now_us();
    NSDictionary *props = @{(id)kIOSurfaceWidth:@1080, (id)kIOSurfaceHeight:@2400,
        (id)kIOSurfaceBytesPerRow:@4320, (id)kIOSurfaceBytesPerElement:@4,
        (id)kIOSurfacePixelFormat:@(0x42475241)};
    for (int i = 0; i < 2; ++i) {
        if (read_int(keys[i], &current) || current) goto out;
        slots[i] = IOSurfaceCreate((CFDictionaryRef)props);
        if (!slots[i] || !(ids[i] = (int)IOSurfaceGetID(slots[i]))) goto out;
    }
    if (ids[0] == ids[1]) goto out;
    /* A quiet app may publish once while the slots are being registered.
     * Such a frame is fresh if its sequence advanced and its front is ours. */
    if (read_int("kern.hakios.fb_rec_seq", &sequence)) goto out;
    for (int i = 0; i < 2; ++i) {
        if (read_int(keys[i], &current) || current || write_int(keys[i], ids[i])) goto out;
        ++armed;
    }
    if (!precheck && !mall) {
        /* Both witnesses are upward flicks. Start away from the newest-message
         * edge and brake the preceding downward movement before taking its
         * baseline. The interior 195 flicks still run with recording off. */
        struct az_goods_contact setup = {0};
        if (!az_drag_until_release(fd,&setup,47,37,65,false,true)) goto out;
        az_goods_sleep_until(setup.up + 200000u);
        printf("az-chat-edge-position: down=%llu last=%llu up=%llu from=%u to=%u\n",
               setup.down,setup.last_move,setup.up,setup.from,setup.to);
    }
    int armed_seq = -1;
    bool can_seed = precheck && !mall && ready &&
        !read_int("kern.hakios.fb_rec_seq",&armed_seq) && sequence == armed_seq &&
        az_recent_chat_frame(ready,armed_seq,now_us());
    if (precheck && ready)
        printf("az-chat-baseline: seq=%d arm_seq=%d current=%d accepted=%d\n",
               ready->seq,sequence,armed_seq,can_seed);
    if (can_seed) {
        /* measure_qq_chat saved chat_body[0] before masking its UI thumbnail. */
        burst->frame[0] = *ready;
    } else if (mall ? !mall_edge_baseline(slots, ids, sequence, &burst->frame[0]) :
               !drag_frame_before(slots, ids, sequence, &burst->frame[0], 0, now_us()+850000u)) {
        missing_first = true;
        if (!precheck || mall) goto out;
    }
    /* Read the moving body before a flick carries it past the overlap of the
     * two thumbnails. Check a third, fresh publication after finger-up. */
    struct az_edge_swipe job={.contact=&burst->contact,.mall=mall,.fd=fd,.from=from,.to=to};
    atomic_init(&job.started,0);
    pthread_t worker;
    if (pthread_create(&worker,NULL,edge_swipe_thread,&job)) goto out;
    uint64_t limit=now_us()+1400000u, down=0;
    while (!(down=atomic_load_explicit(&job.started,memory_order_acquire)) && now_us()<limit) usleep(2000);
    if (down) {
        /* Take the sequence floor at touch-down. Reading the floor after
         * sleeping can discard the only new publication during contact. */
        int down_seq = 0;
        bool have_down_seq = !read_int("kern.hakios.fb_rec_seq",&down_seq);
        /* A quiet chat without a reusable baseline can still prove navigation
         * with two new body reads during this one contact. */
        bool have_first = !missing_first ||
            (!read_int("kern.hakios.fb_rec_seq",&sequence) &&
             drag_frame_before(slots,ids,sequence,&burst->frame[0],0,down+84000u));
        if (!precheck && have_first && have_down_seq) {
            int floor = down_seq > burst->frame[0].seq ? down_seq : burst->frame[0].seq;
            read_contact_frames(slots, ids, floor, down, reads);
        } else if (precheck && have_first) {
            uint64_t next = down + 48000u;
            if (missing_first && next < burst->frame[0].end+20000u) next = burst->frame[0].end+20000u;
            az_goods_sleep_until(next);
            if (have_down_seq) {
                int floor = down_seq > burst->frame[0].seq ? down_seq : burst->frame[0].seq;
                pair=drag_frame_before(slots,ids,floor,&burst->frame[1],1,down+143000u);
            }
        }
        /* A slow first scroll update may still display the touch-down frame.
         * Record a second predetermined in-contact frame in the QQ edge probe.
         * Keep all matching work off the input path and out of the timed series. */
        if (precheck && !mall && pair && now_us() < down+130000u) {
            memcpy(first_body, chat_body[1], sizeof(first_body));
            az_goods_sleep_until(down+88000u);
            if (now_us() < down+130000u)
                have_late=drag_frame_before(slots,ids,burst->frame[1].seq,&late,1,down+130000u);
        }
    }
    pthread_join(worker,NULL);
    burst->action_begin=burst->contact.down;
    burst->action_end=burst->contact.up;
    if (!precheck && job.ok) {
        int pick = az_pick_contact_frame(&burst->frame[0], chat_body[0], reads,
            burst->contact.down, burst->contact.last_move,
            burst->contact.from < burst->contact.to ? 1 : -1, &burst->shift);
        pair = pick >= 0;
        if (pair) burst->frame[1] = reads[pick].frame;
        printf("az-contact-frames: mall=%d down=%llu last=%llu base=%d seq=%d,%d,%d pick=%d dy=%d ok=%d\n",
            mall,burst->contact.down,burst->contact.last_move,burst->frame[0].seq,
            reads[0].frame.seq,reads[1].frame.seq,reads[2].frame.seq,pick,burst->shift.dy,burst->shift.confirmed);
        if (!burst->shift.confirmed && !mall)
            printf("az-contact-detail: down=%llu d0=%d,%d d1=%d,%d d2=%d,%d\n",
                burst->contact.down,reads[0].motion.dy,reads[0].motion.confirmed,
                reads[1].motion.dy,reads[1].motion.confirmed,reads[2].motion.dy,reads[2].motion.confirmed);
    } else {
        pair = pair && job.ok && burst->frame[1].end <= burst->contact.last_move;
    }
    if (pair) {
        if (precheck)
            burst->shift = az_measure_chat_shift(chat_body[0],have_late ? first_body : chat_body[1]);
        bool want_down = from < to;
        if (have_late && late.seq > burst->frame[1].seq && late.begin > burst->frame[1].end &&
            late.end <= burst->contact.last_move &&
            (!burst->shift.confirmed || (want_down ? burst->shift.dy <= 0 : burst->shift.dy >= 0))) {
            struct az_chat_shift second = az_measure_chat_shift(chat_body[0],chat_body[1]);
            if (second.confirmed && (want_down ? second.dy > 0 : second.dy < 0)) {
                burst->shift = second;
                burst->frame[1] = late;
            } else if (precheck && burst->frame[1].begin >= burst->contact.down) {
                /* A navigation baseline may still contain a moving transition.
                 * Use two independently published body frames inside the same
                 * acknowledged finger contact, with the same direction test. */
                struct az_chat_shift in_contact = az_measure_chat_shift(first_body,chat_body[1]);
                if (in_contact.confirmed && (want_down ? in_contact.dy > 0 : in_contact.dy < 0)) {
                    burst->shift = in_contact;
                    burst->frame[0] = burst->frame[1];
                    burst->frame[1] = late;
                    printf("az-chat-pre-in-contact: a=%d b=%d down=%llu last=%llu dy=%d\n",
                           burst->frame[0].seq,late.seq,burst->contact.down,burst->contact.last_move,
                           in_contact.dy);
                }
            }
        }
        pair = !read_int("kern.hakios.fb_rec_seq",&sequence) &&
               drag_frame(slots,ids,sequence,&burst->release,0);
        if (pair) {
            az_goods_sleep_until(burst->release.end+32000u);
            if (!read_int("kern.hakios.fb_rec_seq",&sequence) &&
                drag_frame(slots,ids,sequence,&burst->coast,1))
                burst->coast_shift = az_measure_chat_shift(chat_body[0],chat_body[1]);
        }
    }
out:
    for (int i = 0; i < armed; ++i) {
        if (read_int(keys[i], &current) || current != ids[i] || write_int(keys[i], 0)) cleared = false;
    }
    for (int i = 0; i < 2; ++i) {
        if (read_int(keys[i], &current) || current != 0) cleared = false;
        if (slots[i]) CFRelease(slots[i]);
    }
    /* Wait for a subsequent publication outside our recording buffers. */
    if (cleared && (pair || missing_first || (!precheck && !mall && burst->contact.down))) {
        uint64_t until = now_us() + 350000;
        cleared = false;
        do {
            if (!read_int("kern.hakios.fb_surface", &current) && current > 0 &&
                current != ids[0] && current != ids[1]) { cleared = true; break; }
            usleep(8000);
        } while (now_us() < until);
    }
    /* Only the navigation precheck may witness post-release scrolling. The
     * two strokes surrounding the scored series still need in-contact frames. */
    if (precheck && pair && cleared &&
        !(burst->shift.confirmed && (from < to ? burst->shift.dy > 0 : burst->shift.dy < 0)) &&
        burst->coast_shift.confirmed && (from < to ? burst->coast_shift.dy > 0 : burst->coast_shift.dy < 0) &&
        burst->frame[1].seq < burst->release.seq && burst->contact.up <= burst->release.begin &&
        burst->release.seq < burst->coast.seq && burst->release.end < burst->coast.begin &&
        burst->coast.end - burst->contact.up <= 240000u) {
        printf("az-chat-pre-release: up=%llu first=%d,%d,%llu,%llu second=%d,%d,%llu,%llu dy=%d\n",
               burst->contact.up,burst->release.seq,burst->release.sid,burst->release.begin,burst->release.end,
               burst->coast.seq,burst->coast.sid,burst->coast.begin,burst->coast.end,burst->coast_shift.dy);
        burst->shift = burst->coast_shift;
        burst->frame[1] = burst->coast;
    }
    if (precheck && pair && cleared && burst->shift.confirmed &&
        (from < to ? burst->shift.dy > 0 : burst->shift.dy < 0)) {
        printf("az-focus-frame: name=focus_chat_moved seq=%d sid=%d read=%llu action=%llu\n",
            burst->frame[1].seq,burst->frame[1].sid,burst->frame[1].begin,burst->contact.down);
        /* The navigation chrome is sampled after release. Body pixels never leave this process. */
        report_chat_chrome("moved");
    }
    memset(chat_body, 0, sizeof(chat_body));
    memset(first_body, 0, sizeof(first_body));
    memset(reads, 0, sizeof(reads));
    memset(switch_rgb, 0, sizeof(switch_rgb));
    burst->cleared = cleared && armed == 2 && pair;
    burst->can_retry_navigation = precheck && cleared && armed == 2 &&
        ((missing_first && !burst->contact.down) || (burst->contact.up && burst->contact.up > burst->contact.down));
    burst->can_retry_edge = !precheck && !mall && !pair && cleared && armed == 2 &&
        (!burst->contact.down || burst->contact.up > burst->contact.down);
    burst->off = now_us();
}

static void report_flick(const char *scene, unsigned i, const struct az_drag_burst *b)
{
    const struct az_drag_frame *a=&b->release, *z=&b->coast;
    const struct az_chat_shift *s=&b->coast_shift;
    printf("az-flick-coast: scene=%s i=%u up=%llu a=%d,%d,%llu,%llu b=%d,%d,%llu,%llu "
           "dy=%d points=%u changed=%u raw=%u shifted=%u alt=%u confirmed=%d\n",
           scene,i,b->contact.up,a->seq,a->sid,a->begin,a->end,z->seq,z->sid,z->begin,z->end,
           s->dy,s->points,s->changed,s->unshifted,s->shifted,s->alternate,s->confirmed);
}

static bool witness_chat_flick(const struct az_drag_frame *ready)
{
    int fd=open(HAKIOS_TOUCH_DEVICE,O_RDWR|O_CLOEXEC);
    if (fd<0) return false;
    struct az_drag_burst b={0};
    bool ok=false;
    for (unsigned attempt=0; attempt<3; ++attempt) {
        if (attempt) {
            /* Give the opening transition and the previous fling time to finish.
             * Re-arm against a new body before choosing a direction again. */
            if (!card_front_stable(AZ_CARD_QQ,650000)) break;
        }
        memset(&b,0,sizeof(b));
        unsigned from=attempt==1u ? 75:31, to=attempt==1u ? 31:75;
        drag_burst(&b,false,fd,from,to,true,attempt == 0 ? ready : NULL);
        ok=b.cleared && b.shift.confirmed && (from<to ? b.shift.dy>0 : b.shift.dy<0);
        report_fast_contact("qq_chat_pre","edge",attempt,&b.contact);
        report_flick("qq_chat_pre",attempt,&b);
        printf("az-chat-pre: i=%u down=%llu mid=%llu up=%llu dy=%d confirmed=%d ok=%d\n",
               attempt,b.contact.down,b.frame[1].begin,b.contact.up,b.shift.dy,b.shift.confirmed,ok);
        if (ok || (!b.cleared && !b.can_retry_navigation)) break;
    }
    close(fd);
    report_chat_motion(b.shift);
    return ok;
}

static int run_goods_series(int query, int reply, unsigned *done)
{
    char *begin[] = {"/redwood/bin/rwtouch","mark","mall_series_in",NULL};
    char *end[] = {begin[0],"mark","mall_series_out",NULL};
    struct { uint64_t begin, end; int offset; bool valid; } pos[AZ_MALL_STROKES+1] = {0};
    struct az_goods_contact contact[AZ_MALL_STROKES] = {0};
    unsigned n=0;
    int depth=0;
    if (!read_mall_position(query,reply,3,&depth) || depth<AZ_MALL_MIN_DEPTH) return -1;
    uint32_t position_tag = 0;
    int offset = 0;
    uint64_t waiting = now_us();
    bool ready = wait_goods_position(2500000u, INT32_MIN, &position_tag, &offset);
    printf("az-mall-series-ready: elapsed_us=%llu ok=%d tag=%u\n",
           now_us()-waiting,ready,position_tag);
    if (!ready || run(begin)) return -1;
    /* The marker may outlive the hit clock. Each scored contact binds again. */
    int rc=0;
    for (; n<=AZ_MALL_STROKES; ++n) {
        pos[n].begin=now_us();
        if (n == AZ_MALL_STROKES) {
            pos[n].valid = read_mall_position(query,reply,2,&pos[n].offset);
        } else {
            /* A genuine upward fling can leave the recognizer busy beyond
             * 400 ms. Only the confirmed same-list busy state may wait.
             * Every new finger still needs a fresh tagged hit and offset. */
            pos[n].valid = prepare_goods_before(&contact[n],1800000u,false);
            pos[n].offset = contact[n].offset;
        }
        pos[n].end=now_us();
        if (!pos[n].valid || (n && pos[n].offset-pos[n-1].offset<AZ_MALL_MIN_ADVANCE)) {
            ++n;
            rc=-1;
            break;
        }
        if (n<AZ_MALL_STROKES) {
            if (!send_goods_swipe(&contact[n])) { ++n; rc=-1; break; }
            ++*done;
            az_goods_sleep_until(contact[n].up+220000u);
        }
    }
    int end_rc=run(end);
    for (unsigned i=0; i<n; ++i)
        printf("az-drag-position: scene=mall_scroll_begin i=%u begin=%llu end=%llu valid=%d y=%d\n",
               i,pos[i].begin,pos[i].end,pos[i].valid,pos[i].offset);
    for (unsigned i=0; i<*done; ++i) {
        const struct az_goods_contact *c=&contact[i];
        report_fast_contact("mall_scroll_begin","series",i,c);
        printf("az-mall-contact: i=%u ray=%u begin=%llu end=%llu\n",
               i,c->ray+1u,c->down,c->up);
        printf("az-mall-pan: i=%u tag=%u ray=%u checked=%llu down=%llu up=%llu pan_up=%u list_advance=%u\n",
               i,c->tag,c->ray+1u,c->checked,c->down,c->up,c->pan_up,c->list_advance);
    }
    const struct az_mall_ray row = az_mall_rays[contact[0].ray];
    printf("az-mall-series: down_y=0.%02u up_y=0.%02u depth=%d strokes=%u rc=%d\n",
           row.down,row.up,depth,*done,rc ? rc : end_rc);
    return rc ? rc : end_rc;
}

static void record_focus_edge(struct az_drag_burst *edge, bool mall, int fd, unsigned index)
{
    drag_burst(edge,mall,fd,75,31,false,NULL);
    if (!edge->can_retry_edge) return;
    /* Capture loss is logged even on retry. Each attempt must release the
     * contact and detach its recording slots before an independent stroke. */
    printf("az-edge-capture-miss: i=%u down=%llu up=%llu baseline=%d moving=%d release=%d\n",
           index,edge->contact.down,edge->contact.up,edge->frame[0].seq,edge->frame[1].seq,edge->release.seq);
    if (!card_front_stable(AZ_CARD_QQ,250000)) return;
    memset(edge,0,sizeof(*edge));
    drag_burst(edge,false,fd,75,31,false,NULL);
}

static int run_focus_drag(char *scene, char *end, int query, int reply)
{
    const bool mall = query >= 0;
    char *path = "/redwood/bin/rwtouch";
    char *start_mark[] = {path, "mark", scene, NULL}, *end_mark[] = {path,"mark",end,NULL};
    /* 195 alternating flicks keep the same start and finish directions
     * and span more than two 30-second battery publication periods. */
    enum { strokes = 195 };
    struct az_goods_contact contacts[strokes]={0};
    char *series_in[]={path,"mark","chat_series_in",NULL};
    char *series_out[]={path,"mark","chat_series_out",NULL};
    struct az_drag_burst bursts[2] = {0};
    unsigned completed=0;
    int fd=mall ? goods_fd : open(HAKIOS_TOUCH_DEVICE,O_RDWR|O_CLOEXEC);
    if (fd < 0) return -1;
    int rc=run(start_mark);
    if (rc) { if (!mall) close(fd); return rc; }
    record_focus_edge(&bursts[0],mall,fd,0);
    if (mall) rc=bursts[0].shift.confirmed ? run_goods_series(query,reply,&completed) : -1;
    else if (!(rc=run(series_in))) {
        for (unsigned i=0;i<strokes;i++) {
            if (!az_fast_drag(fd,&contacts[i],47,i%2 ? 75:31,i%2 ? 31:75,false)) { rc=-1; break; }
            ++completed;
            az_goods_sleep_until(contacts[i].up+220000u);
        }
        int mark_rc=run(series_out);
        if (!rc) rc=mark_rc;
    }
    if (!rc) record_focus_edge(&bursts[1],mall,fd,1);
    int end_rc=run(end_mark);
    if (!mall) {
        close(fd);
        for (unsigned i=0;i<completed;i++) report_fast_contact(scene,"series",i,&contacts[i]);
    }
    for (unsigned i = 0; i < 2; ++i) {
        const struct az_drag_burst *b = &bursts[i];
        report_fast_contact(scene,"edge",i,&b->contact);
        report_flick(scene,i,b);
        printf("az-fast-release: scene=%s i=%u seq=%d sid=%d lo=%llu hi=%llu\n",
               scene,i,b->release.seq,b->release.sid,b->release.begin,b->release.end);
        const struct az_drag_frame *a = &b->frame[0], *z = &b->frame[1];
        printf("az-drag-motion: scene=%s burst=%u arm=%llu off=%llu cleared=%d "
               "a=%d,%d,%llu,%llu b=%d,%d,%llu,%llu dy=%d points=%u changed=%u "
               "raw=%u shifted=%u alt=%u confirmed=%d\n", scene, i, b->arm, b->off, b->cleared,
               a->seq, a->sid, a->begin, a->end, z->seq, z->sid, z->begin, z->end,
               b->shift.dy, b->shift.points, b->shift.changed, b->shift.unshifted,
               b->shift.shifted, b->shift.alternate, b->shift.confirmed);
        printf("az-drag-stroke: scene=%s burst=%u begin=%llu end=%llu direction=%d series=%u\n",
               scene, i, b->action_begin, b->action_end, -1, completed);
    }
    return rc ? rc : end_rc;
}
