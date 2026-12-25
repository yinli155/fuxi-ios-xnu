/*
 * AdrenoZero-Metal 双轨灰度路由器 (az_router.m)
 *
 * 复用零外部依赖纯 C 探针头 az_router_probe.h，导出 C ABI 路由与打开入口。
 */
#include "az_frontend_internal.h"
#include "az_router_probe.h"

bool
az_metal_should_use_for_current_process(char *reason, size_t reason_size)
{
	return az_router_probe_should_use(reason, reason_size);
}

id
az_metal_try_open_for_port(az_io_service_t accelerator_port)
{
	char reason[128];
	if (!az_router_probe_should_use(reason, sizeof(reason))) {
		return nil;
	}
	az_fe_log("routing enabled (%s); opening AdrenoZero-Metal device", reason);
	id dev = az_metal_device_open(accelerator_port);
	if (dev == nil) {
		az_fe_log("az_metal_device_open failed; falling back to legacy Metal plugin");
	}
	return dev;
}
