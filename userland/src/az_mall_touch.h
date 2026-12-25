#ifndef AZ_MALL_TOUCH_H
#define AZ_MALL_TOUCH_H
#include "az_mall_gesture.h"
#include <stdatomic.h>

struct az_goods_contact {
    uint64_t checked, down, up, last_move, max_gap;
    uint32_t tag;
    unsigned ray, pan_up, list_advance, x, from, to, moves;
    int offset;
    _Atomic(uint64_t) *down_signal;
};

/* The scene and host regression both supply a monotonic clock, sleep, and
 * the existing touch writer. Record acknowledgements of actual device writes. */
static bool az_drag_until_release(int fd, struct az_goods_contact *c, unsigned x_pct,
                                  unsigned from_pct, unsigned to_pct, bool check_hit, bool header)
{
    enum { sample_us=8000 };
    const unsigned travel_us=header ? 240000u : 144000u;
    const unsigned hold_us=header ? 96000u : 4000u;
    if (fd < 0 || x_pct > 100 || from_pct > 100 || to_pct > 100 || from_pct == to_pct)
        return false;
    c->x=x_pct; c->from=from_pct; c->to=to_pct;
    uint32_t x = ((65535u*x_pct+50u)/100u) << 16;
    uint32_t from = (65535u*from_pct+50u)/100u, to = (65535u*to_pct+50u)/100u;
    uint64_t t = now_us();
    if (check_hit && (t < c->checked || t-c->checked > AZ_MALL_HIT_LIFETIME_US)) return false;
    c->down = comment_touch(fd, x | from, HAKIOS_TOUCH_DOWN);
    if (!c->down) {
        (void)comment_touch(fd, x | from, HAKIOS_TOUCH_UP);
        return false;
    }
    if (c->down_signal) atomic_store_explicit(c->down_signal,c->down,memory_order_release);
    bool ok = !check_hit || (c->down >= c->checked && c->down-c->checked <= AZ_MALL_HIT_LIFETIME_US);
    uint64_t prev = c->down;
    uint32_t last_y = from;
    for (unsigned elapsed=0; ok && elapsed<travel_us;) {
        uint64_t since_down = now_us()-c->down;
        if (since_down < travel_us) {
            unsigned next = ((unsigned)since_down/sample_us + 1u)*sample_us;
            az_goods_sleep_until(c->down + next);
        }
        uint64_t dt = now_us() - c->down;
        elapsed = dt < travel_us ? (unsigned)dt : travel_us;
        uint32_t distance = to > from ? to-from : from-to;
        uint32_t step = (uint32_t)(((uint64_t)distance*elapsed + travel_us/2)/travel_us);
        if (header) {
            /* Ease to zero velocity before holding the last position. */
            uint64_t duration2=(uint64_t)travel_us*travel_us;
            step=(uint32_t)(((uint64_t)distance*elapsed*(2u*travel_us-elapsed)+duration2/2)/duration2);
        }
        uint32_t y = to > from ? from+step : from-step;
        uint64_t ack = comment_touch(fd, x | y, HAKIOS_TOUCH_MOVE);
        if (!(ok = ack != 0)) break;
        if (ack-prev > c->max_gap) c->max_gap=ack-prev;
        c->last_move=prev=ack;
        last_y=y;
        ++c->moves;
    }
    if (ok) az_goods_sleep_until(c->last_move + hold_us);
    c->up = comment_touch(fd, x | last_y, HAKIOS_TOUCH_UP);
    if (!c->up) {
        /* Release once more on a short or failed write, and invalidate the stroke. */
        (void)comment_touch(fd, x | last_y, HAKIOS_TOUCH_UP);
        return false;
    }
    return ok && last_y==to && c->moves>=8 && c->max_gap<=48000u &&
        c->up-c->down<=travel_us+hold_us+32000u && c->up-c->last_move>=hold_us &&
        c->up-c->last_move<=hold_us+20000u;
}

static bool az_fast_drag(int fd, struct az_goods_contact *c, unsigned x_pct,
                         unsigned from_pct, unsigned to_pct, bool check_hit)
{
    return az_drag_until_release(fd,c,x_pct,from_pct,to_pct,check_hit,false);
}

static inline bool az_mall_header_drag(int fd, struct az_goods_contact *c, uint32_t plan)
{
    unsigned ray, pct;
    if (!c->tag || !az_mall_read_header(plan,&ray,&pct) || ray!=c->ray) return false;
    struct az_mall_ray path=az_mall_rays[ray];
    return az_drag_until_release(fd,c,path.x,path.down,path.down-pct,true,true);
}

static bool az_mall_drag(int fd, struct az_goods_contact *c)
{
    if (c->ray >= AZ_MALL_RAYS || !c->tag) return false;
    const struct az_mall_ray ray = az_mall_rays[c->ray];
    return az_fast_drag(fd,c,ray.x,ray.down,ray.up,true);
}

/* Before the first timed contact, leave room for the screenshot and for the
 * measured series. A fast release here can coast to the bottom during capture. */
static inline bool az_mall_setup_drag(int fd, struct az_goods_contact *c)
{
    if (c->ray >= AZ_MALL_RAYS || !c->tag) return false;
    const struct az_mall_ray ray = az_mall_rays[c->ray];
    return az_drag_until_release(fd,c,ray.x,ray.down,ray.down-18u,true,true);
}
#endif
