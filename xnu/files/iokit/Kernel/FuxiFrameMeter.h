/* Measured in mach_absolute_time ticks. No kernel or surface pointers. */
#ifndef FUXI_FRAME_METER_H
#define FUXI_FRAME_METER_H
#include <stdint.h>
#define FUXI_METER_SLOTS 128u
struct fuxi_frame_meter_v1 {
	uint32_t version, dark;
	uint64_t frames, contacts, dark_entries, vsync_completed, quiet_completed;
	uint64_t done[FUXI_METER_SLOTS];
};
#endif
