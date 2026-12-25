/* CPU-visible, single-plane screenshot pixels, not a DPU direct-slot reader.
 * Call only while the source IOSurface is locked for reading. */
#ifndef FUXI_SCREENSHOT_PIXELS_H
#define FUXI_SCREENSHOT_PIXELS_H
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>

struct hk_ss_layout {
    size_t w, h, source_row, output_row, output_bytes;
};

static inline bool
hk_ss_layout(const void *base, size_t w, size_t h, size_t pitch, size_t allocation,
             size_t planes, size_t bpe, uint32_t fourcc, struct hk_ss_layout *out)
{
    if (!out || !base || !w || !h || w > 16384 || h > 16384 ||
        planes || bpe != 4 || fourcc != UINT32_C(0x42475241)) return false; /* BGRA */
    const size_t row = w * 4;
    if (pitch < row || allocation < row || h - 1 > (allocation - row) / pitch)
        return false;
    /* The fuxi presenter recognizes this existing tag on the iPhone-X-size
     * render target. HK10 contains native panel pixels at top left. HKDP's
     * pixels live in another scanout slot: this is NOT a screenshot source. */
    if (w == 1125 && h == 2436) {
        uint32_t tag[5];
        memcpy(tag, (const uint8_t *)base + 2400 * pitch, sizeof(tag));
        if (tag[0] == UINT32_C(0x484b4450)) return false;
        if (tag[0] == UINT32_C(0x484b3130)) {
            if (tag[1] != 1080 || tag[2] != 2400 || tag[3] != UINT32_C(0xa7401080))
                return false;
            w = 1080; h = 2400;
        }
    }
    const size_t output_row = ((w * 4) + 63) & ~(size_t)63;
    if (h > ((size_t)64 * 1024 * 1024) / output_row) return false;
    *out = (struct hk_ss_layout){w, h, pitch, output_row, h * output_row};
    return true;
}

static inline void
hk_ss_copy_visible(void *dst, const void *src, const struct hk_ss_layout *p)
{
    const size_t visible_row = p->w * 4;
    if (p->source_row == p->output_row && p->output_row == visible_row) {
        memcpy(dst, src, p->output_bytes);
    } else {
        const size_t pad = p->output_row - visible_row;
        for (size_t y = 0; y < p->h; ++y) {
            uint8_t *d = (uint8_t *)dst + y * p->output_row;
            memcpy(d, (const uint8_t *)src + y * p->source_row, visible_row);
            if (pad) memset(d + visible_row, 0, pad);
        }
    }
}
#endif
