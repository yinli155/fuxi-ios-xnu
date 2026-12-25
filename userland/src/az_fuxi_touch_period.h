#ifndef AZ_FUXI_TOUCH_PERIOD_H
#define AZ_FUXI_TOUCH_PERIOD_H

#include <stdbool.h>
#include <string.h>

/* ReportInterval uses microseconds. The stock FTM5 profile has a nominal
 * 120 Hz report stream. Leave profiles with an explicit rate override alone. */
static inline int az_fuxi_touch_period(const char *args)
{
	bool fuxi = false;
	if (!args) return 0;
	while (*args) {
		args += strspn(args, " \t\r\n");
		size_t n = strcspn(args, " \t\r\n");
		if (n >= sizeof("fuxi_touch=")-1 && !memcmp(args,"fuxi_touch=",sizeof("fuxi_touch=")-1)) {
			if (n != sizeof("fuxi_touch=2")-1 || args[n-1]!='2') return 0;
			fuxi=true;
		}
		if (n >= sizeof("fuxi_touch_rate=")-1 &&
		    !memcmp(args,"fuxi_touch_rate=",sizeof("fuxi_touch_rate=")-1) &&
		    !(n == sizeof("fuxi_touch_rate=0")-1 && args[n-1]=='0')) return 0;
		args += n;
	}
	return fuxi ? 8333 : 0;
}

#endif
