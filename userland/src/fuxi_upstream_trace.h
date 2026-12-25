#ifndef FUXI_UPSTREAM_TRACE_H
#define FUXI_UPSTREAM_TRACE_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

static inline bool
fuxi_upstream_trace_enabled(const char *args)
{
	static const char option[] = "fuxi_upstream_trace=1";
	const char *at = args;

	while ((at = strstr(at, option)) != NULL) {
		const char *end = at + sizeof(option) - 1;
		if ((at == args || at[-1] == ' ') && (*end == '\0' || *end == ' ')) {
			return true;
		}
		at = end;
	}
	return false;
}

static inline bool
fuxi_upstream_trace_window(uint64_t us)
{
	/* The stock fuxi replay brings Home to the foreground before 236 s. */
	return us >= 230000000 && us < 245000000;
}

#endif
