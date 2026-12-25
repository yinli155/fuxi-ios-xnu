#ifndef AZ_MALL_GESTURE_H
#define AZ_MALL_GESTURE_H
/* Both programs use the same candidate index. Probe product columns before
 * the gutter, from the lower rows upward. Never send a search gesture. */
#include <stdint.h>
#include <stdbool.h>
#include <math.h>
#define AZ_MALL_ALREADY_HERE UINT32_MAX
/* The success encoding is shared with the existing position query. Only the
 * diagnostic query returns these low-order flags on an unsuccessful bind. */
#define AZ_MALL_BIND_TRACE 24u
#define AZ_MALL_SAVED_PAN 25u
#define AZ_MALL_ENTRY_RUNWAY 26u
#define AZ_MALL_INITIAL_RUNWAY 27u
#define AZ_MALL_BUSY_DETAIL 28u
enum { AZ_MALL_ENTRY_KEEP=1u, AZ_MALL_ENTRY_REBOUND=2u, AZ_MALL_ENTRY_HEADER=3u };
enum az_mall_probe_flag {
    AZ_MALL_REPLY=1u, AZ_MALL_ACTIVE=2u, AZ_MALL_WINDOW=4u,
    AZ_MALL_PAGE=8u, AZ_MALL_BOTH_ENDS=16u, AZ_MALL_SCROLL=32u,
    AZ_MALL_VISIBLE=64u, AZ_MALL_RANGE=128u, AZ_MALL_ON_LIST=256u,
    AZ_MALL_ITEM=512u, AZ_MALL_REFRESH=1024u, AZ_MALL_CAROUSEL=2048u,
    AZ_MALL_CONTROL=4096u, AZ_MALL_SAME_OWNER=8192u, AZ_MALL_GESTURE_ENABLED=16384u,
    AZ_MALL_DOWN_OK=1u<<15, AZ_MALL_MIDDLE_OK=1u<<16, AZ_MALL_UP_OK=1u<<17,
    AZ_MALL_OUTSIDE_GOODS=1u<<18, AZ_MALL_OTHER_PAGE=1u<<19,
    AZ_MALL_NO_DOWN_ITEM=1u<<20, AZ_MALL_LIFT_ABOVE=1u<<21,
    AZ_MALL_BINDING_GONE=1u<<22, AZ_MALL_PAN_BUSY=1u<<23,
    AZ_MALL_BAD_OFFSET=1u<<24, AZ_MALL_NO_RECEIVER=1u<<25, AZ_MALL_NO_ROOM=1u<<26
};

static inline bool az_mall_wait_for_previous_pan(uint32_t flags)
{
    const uint32_t required = AZ_MALL_REPLY | AZ_MALL_ACTIVE | AZ_MALL_WINDOW |
        AZ_MALL_SAME_OWNER | AZ_MALL_PAN_BUSY | AZ_MALL_ITEM | AZ_MALL_RANGE |
        AZ_MALL_GESTURE_ENABLED | AZ_MALL_DOWN_OK | AZ_MALL_MIDDLE_OK | AZ_MALL_UP_OK;
    const uint32_t forbidden = AZ_MALL_REFRESH | AZ_MALL_CAROUSEL | AZ_MALL_CONTROL |
        AZ_MALL_OTHER_PAGE | AZ_MALL_BAD_OFFSET | AZ_MALL_BINDING_GONE | AZ_MALL_NO_RECEIVER |
        AZ_MALL_NO_ROOM | UINT32_C(0x80000000);
    return (flags & required) == required && !(flags & forbidden);
}

/* A fling can outlive its released finger. Only re-arm a coasting/ended
 * recognizer after proving the preceding pan ended on this same list. */
static inline bool az_mall_can_arm(unsigned state, unsigned touches, bool tracking,
                                   bool dragging, bool coasting, bool previous_ended)
{
    if (tracking || touches != 0u) return false;
    if (state == 0u && !dragging) return true;
    return previous_ended && (state == 0u || state == 3u) && (!dragging || coasting);
}
struct az_mall_ray { unsigned x, down, up; }; /* Percent of the portrait display. */
/* During pagination the bound list can momentarily expose no scrollable
 * extent before its next layout. This word only permits another query. */
static inline bool az_mall_wait_for_layout(uint32_t flags)
{
    return flags == (AZ_MALL_REPLY | AZ_MALL_ACTIVE | AZ_MALL_WINDOW |
                     AZ_MALL_GESTURE_ENABLED | AZ_MALL_NO_ROOM);
}

/* The bound list still has room, but a decorating view or a gap between
 * product cells can occupy all three down points for this layout. Only a
 * new complete path reply may authorize a contact. */
static inline bool az_mall_wait_for_product(uint32_t flags)
{
    return flags == (AZ_MALL_REPLY | AZ_MALL_ACTIVE | AZ_MALL_WINDOW | AZ_MALL_RANGE |
                     AZ_MALL_ON_LIST | AZ_MALL_SAME_OWNER | AZ_MALL_GESTURE_ENABLED |
                     AZ_MALL_NO_DOWN_ITEM);
}
static const struct az_mall_ray az_mall_rays[] = {
    {32,85,41}, {68,85,41}, {52,85,41},
    {32,83,39}, {68,83,39}, {52,83,39},
    {32,81,37}, {68,81,37}, {52,81,37}
};
#define AZ_MALL_RAYS (sizeof(az_mall_rays)/sizeof(az_mall_rays[0]))
#define AZ_MALL_STROKES 24
#define AZ_MALL_MIN_ADVANCE 12
#define AZ_MALL_MIN_DEPTH 48

/* A fresh entry contact needs room for its physical travel. Both viewport
 * clipping and content insets are in points. A bounce never supplies room. */
static inline bool az_mall_has_runway(double visible, double bounds, double content,
                                     double top_inset, double bottom_inset, double y, double travel)
{
    if (!isfinite(visible) || !isfinite(bounds) || !isfinite(content) || !isfinite(y) ||
        !isfinite(top_inset) || !isfinite(bottom_inset) || !isfinite(travel) ||
        visible <= 0 || bounds <= 0 || content <= 0 || travel <= 0 || y < -top_inset) return false;
    double room = content - bounds + bottom_inset - y;
    return isfinite(room) && room >= travel + AZ_MALL_MIN_ADVANCE;
}

/* An outer scroll view can consume the first stroke to collapse a header.
 * This only admits an untimed lead-in. The next stroke must bind a product
 * list with a full runway and a new offset baseline. */
static inline bool az_mall_header_leadin(double room, double depth, double travel)
{
    return isfinite(room) && isfinite(depth) && isfinite(travel) &&
        depth >= 0 && depth < AZ_MALL_MIN_ADVANCE && travel > 0 &&
        room >= AZ_MALL_MIN_DEPTH && room < travel + AZ_MALL_MIN_ADVANCE;
}

/* Encode the distance in display percent on the same hit-tested ray. Allow
 * a small recognition threshold beyond the remaining outer content. */
static inline uint32_t az_mall_header_reply(unsigned ray, double room, double depth, double travel)
{
    if (ray >= AZ_MALL_RAYS || !az_mall_header_leadin(room,depth,travel)) return 0;
    unsigned full = az_mall_rays[ray].down - az_mall_rays[ray].up;
    double fraction = (room + AZ_MALL_MIN_ADVANCE) / travel;
    unsigned pct = fraction >= 1.0 ? full : (unsigned)ceil(fraction * full);
    return UINT32_C(0x40000000) | ((ray+1u)<<8) | pct;
}

static inline bool az_mall_read_header(uint32_t word, unsigned *ray, unsigned *pct)
{
    unsigned id = (word>>8)&255u, travel = word&255u;
    if ((word & UINT32_C(0xffff0000)) != UINT32_C(0x40000000) || !id || id>AZ_MALL_RAYS ||
        !travel || travel > az_mall_rays[id-1].down-az_mall_rays[id-1].up) return false;
    *ray=id-1;
    *pct=travel;
    return true;
}

/* UIKit began and ended a short entry contact with no Changed callback.
 * A fresh entry may be attempted. This observation never qualifies as motion. */
static inline bool az_mall_short_entry(uint32_t states, uint32_t distances)
{
    const uint32_t began_ended_below_range = 0x80u | (1u<<1) | (1u<<3) | 0x800u;
    return states == began_ended_below_range && (distances >> 16) == 0 &&
        (int)(int16_t)distances >= 0 && (unsigned)(uint16_t)distances < AZ_MALL_MIN_ADVANCE;
}

/* Both positions must be real content in the bounds shared by the two
 * observations. A bounce or a change of inset cannot create a distance. */
static inline unsigned az_mall_in_range_advance(double start, double first_top, double first_bottom,
                                                double now, double top, double bottom)
{
    if (!isfinite(start) || !isfinite(first_top) || !isfinite(first_bottom) ||
        !isfinite(now) || !isfinite(top) || !isfinite(bottom)) return 0;
    double common_top = first_top > top ? first_top : top;
    double common_bottom = first_bottom < bottom ? first_bottom : bottom;
    double delta = now-start;
    if (start < common_top || now > common_bottom || delta < AZ_MALL_MIN_ADVANCE || delta > 65535)
        return 0;
    return (unsigned)(delta+0.5);
}

/* Called only after the selected recognizer delivered Ended and moved its
 * content in range. UIKit's dragging flag can persist into deceleration. */
enum az_mall_settle_result {
    AZ_SETTLE_WAIT, AZ_SETTLE_ADVANCED, AZ_SETTLE_NEW_CONTACT, AZ_SETTLE_REFRESH,
    AZ_SETTLE_GEOMETRY, AZ_SETTLE_TIMEOUT
};

static inline enum az_mall_settle_result
az_mall_settle_sample(double y, double top, double bottom, unsigned advance,
                     bool tracking, bool dragging, bool decelerating, unsigned touches,
                     unsigned state, bool refreshing, bool expired)
{
    if (touches || tracking || (state != 0u && state != 3u)) return AZ_SETTLE_NEW_CONTACT;
    if (!isfinite(y) || !isfinite(top) || !isfinite(bottom) || top > bottom) return AZ_SETTLE_GEOMETRY;
    if (refreshing || y < top) return AZ_SETTLE_REFRESH;
    if (expired) return AZ_SETTLE_TIMEOUT;
    if (advance && y <= bottom && (!dragging || decelerating)) return AZ_SETTLE_ADVANCED;
    return AZ_SETTLE_WAIT;
}
#define AZ_MALL_PAN_CHANNEL "com.hakios.az.mall.pan"
#define AZ_MALL_HIT_CHANNEL "com.hakios.az.mall.hitclock"
#define AZ_MALL_HIT_LIFETIME_US 50000u

/* Bind on a product at finger-down. Check the same goods viewport for travel.
 * The per-stroke pan receipt measures which list actually handled the touch. */
static inline bool az_mall_route_sample(unsigned sample, bool item, bool within_goods, uint32_t obstacles)
{
    return !(obstacles & (AZ_MALL_REFRESH | AZ_MALL_CAROUSEL | AZ_MALL_CONTROL)) &&
        (item || (sample != 0 && within_goods));
}

/* An upward finger can pass the top of the clipped list after starting on
 * a real product. Require the midpoint inside the same visible column. */
static inline bool az_mall_lift_above(unsigned sample, bool goods_at_mid, double x,
                                     double mid_y, double lift_y, double left, double top,
                                     double right, double bottom)
{
    return sample == 2 && goods_at_mid && left <= x && x < right &&
        top <= mid_y && mid_y < bottom && lift_y < top;
}

static inline bool az_mall_hit_clock(uint64_t value, uint32_t tag, uint64_t requested,
                                     uint64_t received, uint64_t *checked)
{
    if (!tag || (uint32_t)(value >> 32) != tag || requested > received) return false;
    uint32_t age = (uint32_t)received - (uint32_t)value;
    if (age > AZ_MALL_HIT_LIFETIME_US || age > received-requested) return false;
    *checked = received-age;
    return true;
}

/* The upper word identifies the particular hit test that armed this pan. */
static inline uint32_t az_mall_completed_pan(unsigned up, unsigned advance)
{
    if (up < AZ_MALL_MIN_ADVANCE || advance < AZ_MALL_MIN_ADVANCE ||
        up > 0x7fffu || advance > 0xffffu) return 0;
    return UINT32_C(0x80000000) | (up << 16) | advance;
}

static inline bool az_mall_read_pan(uint64_t receipt, uint32_t tag, unsigned *up, unsigned *advance)
{
    uint32_t value = (uint32_t)receipt;
    unsigned travel = (value >> 16) & 0x7fffu, distance = value & 0xffffu;
    if (!tag || (uint32_t)(receipt >> 32) != tag ||
        !value || az_mall_completed_pan(travel, distance) != value) return false;
    *up = travel;
    *advance = distance;
    return true;
}

static inline bool az_mall_read_saved_pan(uint32_t source_before, uint32_t source_after,
                                          uint32_t tag, uint32_t word, unsigned *up, unsigned *advance)
{
    if (source_before != tag || source_after != tag) return false;
    return az_mall_read_pan(((uint64_t)source_after << 32) | word, tag, up, advance);
}

/* One notification reply binds the measured offset to the checked column.
 * The high bit marks success. Bits 21..24 carry the one-based ray number. */
static inline uint32_t az_mall_path_reply(unsigned ray, int offset)
{
    if (ray >= AZ_MALL_RAYS || offset < -1000000 || offset > 1000000) return 0;
    return UINT32_C(0x80000000) | ((ray+1u)<<21) | (uint32_t)(offset+1000000);
}

static inline bool az_mall_read_path(uint32_t reply, unsigned *ray, int *offset)
{
    unsigned id = (reply >> 21) & 15u;
    unsigned value = reply & UINT32_C(0x1fffff);
    if ((reply & UINT32_C(0xfe000000)) != UINT32_C(0x80000000) ||
        id == 0 || id > AZ_MALL_RAYS || value > 2000000u) return false;
    *ray = id-1u;
    *offset = (int)value-1000000;
    return true;
}
#endif
