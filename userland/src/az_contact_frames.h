#ifndef AZ_CONTACT_FRAMES_H
#define AZ_CONTACT_FRAMES_H

#include "az_scene_baseline.h"
#include "az_chat_motion.h"

/* Only the two witnessed strokes use mirror buffers. The timed series runs
 * with the mirrors detached. Keep the same pre-down baseline for all reads. */
enum { AZ_CONTACT_READS = 3 };
static const unsigned az_contact_start_us[AZ_CONTACT_READS] = {48000, 80000, 112000};
static const unsigned az_contact_end_us[AZ_CONTACT_READS] = {78000, 110000, 142000};

struct az_contact_read {
    struct az_drag_frame frame;
    uint8_t body[118][66];
    struct az_chat_shift motion;
};

/* Pick the first unambiguous move in the requested direction. A confirmed
 * opposite move invalidates the chord, even if another read agrees. */
static inline int az_pick_contact_frame(const struct az_drag_frame *before,
        const uint8_t baseline[118][66], struct az_contact_read reads[AZ_CONTACT_READS],
        uint64_t down, uint64_t last_move, int direction, struct az_chat_shift *out)
{
    int first = -1, choice = -1;
    bool reversed = false;
    int seq = before->seq;
    uint64_t end = before->end;
    *out = (struct az_chat_shift){0};
    if (!down || last_move <= down || (direction != -1 && direction != 1) ||
        before->sid <= 0 || before->seq <= 0 || before->end > down) return -1;
    for (unsigned i = 0; i < AZ_CONTACT_READS; ++i) {
        const struct az_drag_frame *f = &reads[i].frame;
        reads[i].motion = (struct az_chat_shift){0};
        if (f->sid <= 0 || f->seq <= seq || f->begin <= end || f->begin > f->end ||
            f->begin < down + az_contact_start_us[i] || f->end > down + az_contact_end_us[i] ||
            f->end > last_move) continue;
        seq = f->seq;
        end = f->end;
        struct az_chat_shift shift = az_measure_chat_shift(baseline, reads[i].body);
        reads[i].motion = shift;
        if (first < 0) { first = (int)i; *out = shift; }
        if (!shift.confirmed) continue;
        if (direction * shift.dy <= 0) { reversed = true; continue; }
        if (choice < 0) { choice = (int)i; *out = shift; }
    }
    if (reversed) out->confirmed = false;
    return choice >= 0 ? choice : first;
}
#endif
