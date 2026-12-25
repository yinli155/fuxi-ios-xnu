/* The same 20F66 preview size is used on each close. Table entries contain
 * pixel indices and weights in 1/256ths, with pixel-centre edge clamping. */
#include <stdint.h>
#include <stddef.h>
#include <string.h>

enum { SB_PREVIEW_W = 787, SB_PREVIEW_H = 1705 };
struct sb_preview_coord {
    uint16_t first, second, fraction;
};

/* Four output pixels span at most eight source pixels at this exact ratio.
 * Keep source loads contiguous and compute table indices once per width. */
struct sb_preview_quad {
    uint16_t first;
    uint8_t left[16], right[16], fraction[16];
};

static void sb_preview_quads(struct sb_preview_quad *groups, const struct sb_preview_coord *xs)
{
    for (unsigned g = 0; g < SB_PREVIEW_W/4; ++g) {
        struct sb_preview_quad *q = &groups[g];
        q->first = xs[4*g].first;
        if (q->first > 1125-8) q->first = 1125-8;
        for (unsigned pixel = 0; pixel < 4; ++pixel) {
            const struct sb_preview_coord *c = xs + 4*g + pixel;
            for (unsigned channel = 0; channel < 4; ++channel) {
                unsigned i = 4*pixel + channel;
                q->left[i] = 4*(c->first - q->first) + channel;
                q->right[i] = 4*(c->second - q->first) + channel;
                q->fraction[i] = c->fraction;
            }
        }
    }
}

static void sb_preview_axis(struct sb_preview_coord *out, unsigned src, unsigned dst)
{
    for (unsigned i = 0; i < dst; ++i) {
        int64_t num = ((int64_t)2*i + 1)*src - dst;
        int64_t fixed = (num * 256 + dst) / (2*dst);
        if (fixed < 0) fixed = 0;
        if (fixed > (int64_t)(src - 1)*256) fixed = (int64_t)(src - 1)*256;
        unsigned first = (unsigned)fixed >> 8;
        out[i].first = first;
        out[i].second = first + (first + 1 < src);
        out[i].fraction = (unsigned)fixed & 255u;
    }
}

/* Pack B,R and G,A into independent 16-bit lanes. Each weighted sum is at most
 * 255*256+128, so neither channel can carry into the neighbouring lane. */
static inline uint32_t sb_blend_bgra(uint32_t a, uint32_t b, unsigned fraction)
{
    const uint32_t mask = 0x00ff00ffu, half = 0x00800080u;
    unsigned inv = 256 - fraction;
    uint32_t br = ((a & mask)*inv + (b & mask)*fraction + half) >> 8;
    uint32_t ga = (((a >> 8) & mask)*inv + ((b >> 8) & mask)*fraction + half);
    return (br & mask) | (ga & (mask << 8));
}

#if defined(__aarch64__) && !defined(SB_PREVIEW_FORCE_SCALAR)
#include <arm_neon.h>

static inline uint8x16_t sb_lerp16(uint8x16_t a, uint8x16_t b, uint8x16_t f)
{
    /* (a<<8) + (b-a)*f is between 0 and 65280. The intermediate
     * subtract/add wrap modulo 65536 and the final numerator is exact. */
    uint16x8_t lo = vshll_n_u8(vget_low_u8(a), 8);
    uint16x8_t hi = vshll_n_u8(vget_high_u8(a), 8);
    lo = vmlal_u8(vmlsl_u8(lo, vget_low_u8(a), vget_low_u8(f)), vget_low_u8(b), vget_low_u8(f));
    hi = vmlal_u8(vmlsl_u8(hi, vget_high_u8(a), vget_high_u8(f)), vget_high_u8(b), vget_high_u8(f));
    return vcombine_u8(vrshrn_n_u16(lo, 8), vrshrn_n_u16(hi, 8));
}

/* A text/list background often spans many output pixels. Test both complete
 * source intervals before replacing thirty-two bilinear results with a fill.
 * The two rows may have different colours (e.g. a vertical gradient). */
static inline int sb_preview_flat32(const uint32_t *a, const uint32_t *b,
                                    unsigned first, unsigned last, unsigned fy, uint32_t *out)
{
    uint32_t ca = a[first], cb = b[first];
    unsigned mid = first + (last-first)/2;
    if (a[last] != ca || b[last] != cb || a[mid] != ca || b[mid] != cb) return 0;
    uint32x4_t av = vdupq_n_u32(ca), bv = vdupq_n_u32(cb);
    uint32x4_t mismatch = vdupq_n_u32(0);
    for (unsigned i = first; i + 3 <= last; i += 4) {
        mismatch = vorrq_u32(mismatch, veorq_u32(vld1q_u32(a+i), av));
        mismatch = vorrq_u32(mismatch, veorq_u32(vld1q_u32(b+i), bv));
    }
    mismatch = vorrq_u32(mismatch, veorq_u32(vld1q_u32(a+last-3), av));
    mismatch = vorrq_u32(mismatch, veorq_u32(vld1q_u32(b+last-3), bv));
    if (vmaxvq_u32(mismatch)) return 0;
    uint32x4_t color = vdupq_n_u32(ca == cb ? ca : sb_blend_bgra(ca, cb, fy));
    for (unsigned i = 0; i < 32; i += 4) vst1q_u32(out+i, color);
    return 1;
}
#endif

/* Check every active channel before reusing a filtered scanline. The three
 * probes only reject different rows early. Padding is outside the image. */
static inline int sb_preview_rows_equal(const uint32_t *a, const uint32_t *b)
{
    return a == b || (a[0] == b[0] && a[562] == b[562] && a[1124] == b[1124] &&
        memcmp(a, b, 1125 * sizeof(*a)) == 0);
}

static unsigned sb_resize_preview_bgra(const uint8_t *src, size_t src_row, uint8_t *dst, size_t dst_row,
                                  const struct sb_preview_coord *xs, const struct sb_preview_coord *ys,
                                  const struct sb_preview_quad *groups, unsigned *reused_rows)
{
    unsigned filled = 0;
    const uint32_t *previous_pure_row = NULL;
    *reused_rows = 0;
    for (unsigned y = 0; y < SB_PREVIEW_H; ++y) {
        const uint32_t *top = (const uint32_t *)(const void *)(src + ys[y].first * src_row);
        const uint32_t *bottom = (const uint32_t *)(const void *)(src + ys[y].second * src_row);
        uint32_t *output = (uint32_t *)(void *)(dst + y * dst_row);
        /* Equal input rows make the vertical weight irrelevant. The previous
         * output is reusable only if it came from that exact row as well.
         * All pointers live within this locked snapshot and this call. */
        if (ys[y].fraction == 0 || sb_preview_rows_equal(top, bottom)) {
            if (previous_pure_row && sb_preview_rows_equal(top, previous_pure_row)) {
                memcpy(output, dst + (y-1) * dst_row, SB_PREVIEW_W * sizeof(*output));
                previous_pure_row = ys[y].fraction ? bottom : top;
                ++*reused_rows;
                continue;
            }
            previous_pure_row = ys[y].fraction ? bottom : top;
        } else {
            previous_pure_row = NULL;
        }
        unsigned x = 0;
#if defined(__aarch64__) && !defined(SB_PREVIEW_FORCE_SCALAR)
        uint8x16_t fy = vdupq_n_u8((uint8_t)ys[y].fraction);
        for (unsigned g = 0; g < SB_PREVIEW_W/4; ++g, x += 4) {
            if (!(g & 7u) && x+32 <= SB_PREVIEW_W &&
                sb_preview_flat32(top, bottom, xs[x].first, xs[x+31].second,
                                  ys[y].fraction, output+x)) {
                filled += 32;
                g += 7;
                x += 28;
                continue;
            }
            const struct sb_preview_quad *q = &groups[g];
            const uint8_t *t = (const uint8_t *)(top + q->first);
            const uint8_t *b = (const uint8_t *)(bottom + q->first);
            uint8x16x2_t upper = {{vld1q_u8(t), vld1q_u8(t+16)}};
            uint8x16x2_t lower = {{vld1q_u8(b), vld1q_u8(b+16)}};
            uint8x16_t left = vld1q_u8(q->left), right = vld1q_u8(q->right);
            uint8x16_t fx = vld1q_u8(q->fraction);
            uint8x16_t a = sb_lerp16(vqtbl2q_u8(upper, left), vqtbl2q_u8(upper, right), fx);
            uint8x16_t c = sb_lerp16(vqtbl2q_u8(lower, left), vqtbl2q_u8(lower, right), fx);
            vst1q_u8((uint8_t *)(output + x), sb_lerp16(a, c, fy));
        }
#else
        (void)groups;
#endif
        for (; x < SB_PREVIEW_W; ++x) {
            const struct sb_preview_coord c = xs[x];
            uint32_t a = sb_blend_bgra(top[c.first], top[c.second], c.fraction);
            uint32_t b = sb_blend_bgra(bottom[c.first], bottom[c.second], c.fraction);
            output[x] = sb_blend_bgra(a, b, ys[y].fraction);
        }
    }
    return filled;
}
