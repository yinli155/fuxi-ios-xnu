#ifndef AZ_SCENE_BASELINE_H
#define AZ_SCENE_BASELINE_H

#include <stdbool.h>
#include <stdint.h>

struct az_drag_frame {
    int seq, sid;
    uint64_t begin, end;
};

/* The navigation probe can start from the last checked, textured QQ body.
 * Timed panel witnesses always make their own pre-contact capture. */
static inline bool az_recent_chat_frame(const struct az_drag_frame *frame,
                                        int rec_seq, uint64_t now)
{
    return frame && frame->seq > 0 && frame->seq == rec_seq && frame->sid > 0 &&
           frame->begin > 0 && frame->begin <= frame->end && frame->end <= now &&
           now - frame->begin <= 600000u;
}

#endif
