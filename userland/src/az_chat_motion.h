/* Compare only frame interiors. No text, identifiers or point coordinates
 * leave the foreground process. Scores are sums over identical pixel masks. */
#ifndef AZ_CHAT_MOTION_H
#define AZ_CHAT_MOTION_H
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <limits.h>

struct az_chat_shift {
    unsigned points, changed, unshifted, shifted, alternate;
    int dy;
    bool confirmed;
};

static bool az_chat_edge(const uint8_t body[118][66], int y, int x)
{
    return abs(body[y][x-1]-body[y][x+1]) + abs(body[y-1][x]-body[y+1][x]) >= 18;
}

static unsigned az_chat_texture_points(const uint8_t body[118][66])
{
    unsigned count = 0;
    for (int y=2; y<116; ++y)
        for (int x=1; x<65; ++x)
            count += az_chat_edge(body, y, x);
    return count;
}

static struct az_chat_shift az_measure_chat_shift(const uint8_t before[118][66],
                                                  const uint8_t after[118][66])
{
    enum { radius=42 };
    unsigned scores[2*radius+1] = {0}, reference[2*radius+1] = {0};
    unsigned points[2*radius+1] = {0}, changed[2*radius+1] = {0};
    for (int y=2; y<116; ++y) for (int x=1; x<65; ++x) {
        if (!az_chat_edge(before,y,x)) continue;
        unsigned baseline = (unsigned)abs(before[y][x]-after[y][x]);
        for (int dy=-radius; dy<=radius; ++dy) {
            if (y+dy < 2 || y+dy >= 116) continue;
            int i=dy+radius;
            ++points[i];
            changed[i] += baseline >= 16;
            reference[i] += baseline;
            scores[i] += (unsigned)abs(before[y][x]-after[y+dy][x]);
        }
    }
    struct az_chat_shift best = { .alternate=UINT_MAX };
    int pick = -1;
    for (int i=0; i<=2*radius; ++i) {
        if (abs(i-radius) < 2 || points[i] < 48 || points[i]*2 < points[radius] ||
            changed[i]*4 < points[i] || !reference[i]) continue;
        if (pick < 0 || (uint64_t)scores[i]*reference[pick] < (uint64_t)scores[pick]*reference[i])
            pick = i;
    }
    if (pick < 0) {
        best.points = points[radius];
        best.changed = changed[radius];
        best.unshifted = best.shifted = reference[radius];
        return best;
    }
    best.dy=pick-radius; best.points=points[pick]; best.changed=changed[pick];
    best.unshifted=reference[pick]; best.shifted=scores[pick];
    for (int i=0; i<=2*radius; ++i) {
        if (abs(i-pick)<=2 || points[i]<48 || points[i]*2<points[radius] ||
            !reference[i] || changed[i]*4<points[i]) continue;
        unsigned comparable=(unsigned)((uint64_t)scores[i]*reference[pick]/reference[i]);
        if (comparable < best.alternate) best.alternate=comparable;
    }
    best.confirmed = best.alternate != UINT_MAX && best.shifted*2 < best.unshifted &&
        (uint64_t)best.shifted*4+best.points < (uint64_t)best.alternate*3;
    return best;
}
#endif
