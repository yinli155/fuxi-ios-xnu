/*
 * AdrenoZero-Metal 终极纯单轨原生 Metal 插件入口 (az_standalone_bundle.m)
 *
 * 彻底脱离 HakiosMetalCA.m / hakios-metal / metal2vulkan (m2v) / Vulkan / Turnip / Mesa 25！
 * 当以 AZ_METAL_ONLY=1 构建 AdrenoZeroMetal.bundle/HakiosMetal 并部署至
 * /System/Library/Extensions/HakiosMetal.bundle 时，iOS 16.5 Metal.framework 通过
 * IOAcceleratorES::MetalPluginClassName ("HakiosMetalDevice") 直接加载本类并实例化 AZMetalDevice。
 *
 * 严格非 ARC (-fno-objc-arc)，纯洁净室 MIT，零 Vulkan/Turnip/DRM/m2v 依赖。
 */
#include "az_frontend_internal.h"

#include <mach-o/dyld.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>

@interface HakiosMetalDevice : _MTLDevice
- (instancetype)initWithAcceleratorPort:(az_io_service_t)port;
@end

static struct az_mtl_target_device_arch g_az_standalone_target = {
	0ULL,
	0u,
	(char *)"AdrenoZero740",
};

@implementation HakiosMetalDevice

+ (void)initialize
{
	if (self == [HakiosMetalDevice class]) {
		az_fe_adopt_protocol(self, @protocol(MTLDevice), "MTLDevice");
		az_fe_adopt_protocol(self, objc_getProtocol("MTLDeviceSPI"), "MTLDeviceSPI");
	}
}

- (instancetype)initWithAcceleratorPort:(az_io_service_t)port
{
	const char *proc = getprogname();
	char exec_path[1024];
	uint32_t exec_sz = (uint32_t)(sizeof(exec_path) - 1u);
	memset(exec_path, 0, sizeof(exec_path));
	if (_NSGetExecutablePath(exec_path, &exec_sz) != 0) {
		exec_path[0] = '\0';
	}

	char bootargs[1024];
	size_t ba_sz = sizeof(bootargs) - 1u;
	memset(bootargs, 0, sizeof(bootargs));
	if (sysctlbyname("kern.bootargs", bootargs, &ba_sz, NULL, 0) != 0) {
		bootargs[0] = '\0';
	}

	const char *env_az = getenv("AZ_METAL");
	if (!az_cmd_standalone_process_allowed(proc, exec_path, env_az, bootargs)) {
		AZ_FE_ONCE("standalone bundle hiding Metal device from %s (allowlist guard)", proc ? proc : "?");
		return nil; /* 严禁 release 未 [super init] 的 self，防 _MTLDevice dealloc 崩溃 */
	}

	id dev = az_metal_device_open(port);
	if (dev == nil) {
		az_fe_log("standalone az_metal_device_open(port=%#x) failed for %s", (unsigned)port, proc ? proc : "?");
		return nil;
	}

	AZ_FE_ONCE("standalone pure-native AdrenoZeroMetal.bundle active for %s (ZERO Vulkan/Turnip/m2v/Mesa25)",
	    proc ? proc : "?");
	return dev; /* 已 +1 owned，直接交还给 Metal.framework */
}

/* 静态协议契约兜底（以防 Metal 校验器直接对 HakiosMetalDevice 实例查询） */
- (NSUInteger)featureProfile { return 1u; }
- (NSUInteger)maxBufferLength { return (NSUInteger)(256ULL << 20); }
- (BOOL)supportsVertexAmplificationCount:(NSUInteger)count { return count <= 1u; }
- (const struct az_mtl_target_device_arch *)targetDeviceInfo { return &g_az_standalone_target; }

AZ_FE_SAFE_FORWARDING

@end
