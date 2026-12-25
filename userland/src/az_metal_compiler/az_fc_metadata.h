#ifndef AZ_FC_METADATA_H
#define AZ_FC_METADATA_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Immutable reflection, owned by the library that owns the bitcode. */
struct az_fc_declaration {
	const char *name;
	uint32_t named_index;
	uint32_t default_index;
	bool has_default;
};

struct az_fc_metadata {
	unsigned count;
	struct az_fc_declaration declarations[];
};

struct az_fc_metadata *az_fc_metadata_read(const void *bitcode, size_t size);
void az_fc_metadata_free(struct az_fc_metadata *metadata);

#endif
