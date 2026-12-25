#ifndef AZ_SCREEN_SAMPLE_H
#define AZ_SCREEN_SAMPLE_H

#include <stdbool.h>
#include <stdint.h>

/* One capture of the draw list before tile replay. A scissor bounds a draw,
 * but does not imply its primitives cover that area. All boxes are half-open. */
enum az_sample_shape { AZ_SS_FULL, AZ_SS_BAND, AZ_SS_COLUMN, AZ_SS_BOX,
    AZ_SS_EMPTY, AZ_SS_MULTI, AZ_SS_SHAPES };
typedef struct { uint32_t left, top, right, bottom; } az_sample_box_t;
typedef struct {
	uint32_t shapes[AZ_SS_SHAPES], reads[4], writes[4], full_write[2];
	uint32_t waits, disjoint_waits, tiles;
	az_sample_box_t first_partial;
} az_screen_sample_t;

static inline uint32_t az_sample_edge(uint32_t origin, uint32_t size, uint32_t limit)
{
	if (origin >= limit || size >= limit - origin) return limit;
	return origin + size;
}

static inline bool az_sample_empty(az_sample_box_t b)
{
	return b.left >= b.right || b.top >= b.bottom;
}

static inline bool az_sample_overlap(az_sample_box_t a, az_sample_box_t b)
{
	return !az_sample_empty(a) && !az_sample_empty(b) &&
	    a.left < b.right && b.left < a.right && a.top < b.bottom && b.top < a.bottom;
}

static inline void az_sample_union(az_sample_box_t *a, az_sample_box_t b)
{
	if (az_sample_empty(b)) return;
	if (az_sample_empty(*a)) { *a = b; return; }
	if (a->left > b.left) a->left = b.left;
	if (a->top > b.top) a->top = b.top;
	if (a->right < b.right) a->right = b.right;
	if (a->bottom < b.bottom) a->bottom = b.bottom;
}

static inline void az_screen_sample_draw(az_screen_sample_t *s, az_sample_box_t pending[2],
    uint32_t w, uint32_t h, uint32_t count, uint32_t x, uint32_t y, uint32_t sw, uint32_t sh,
    uint32_t read, uint32_t write, bool sync)
{
	az_sample_box_t b = {0, 0, w, h};
	enum az_sample_shape shape = AZ_SS_MULTI;
	if (count == 1u) {
		b = (az_sample_box_t){x < w ? x : w, y < h ? y : h, az_sample_edge(x,sw,w), az_sample_edge(y,sh,h)};
		bool full_width = !b.left && b.right == w, full_height = !b.top && b.bottom == h;
		if (az_sample_empty(b)) shape = AZ_SS_EMPTY;
		else if (full_width) shape = full_height ? AZ_SS_FULL : AZ_SS_BAND;
		else shape = full_height ? AZ_SS_COLUMN : AZ_SS_BOX;
		if (shape >= AZ_SS_BAND && shape <= AZ_SS_BOX && az_sample_empty(s->first_partial))
			s->first_partial = b;
	}
	s->shapes[shape]++;
	s->reads[read & 3u]++;
	s->writes[write & 3u]++;
	if (sync) {
		s->waits++;
		bool overlap = false;
		for (unsigned i = 0; i < 2; ++i) {
			if (read & (1u << i)) overlap |= az_sample_overlap(pending[i], b);
			pending[i] = (az_sample_box_t){0};
		}
		if (!overlap) s->disjoint_waits++;
	}
	for (unsigned i = 0; i < 2; ++i) {
		if (!(write & (1u << i))) continue;
		if (shape == AZ_SS_FULL) s->full_write[i]++;
		if (!(read & (1u << i))) az_sample_union(&pending[i], b);
	}
}
#endif
