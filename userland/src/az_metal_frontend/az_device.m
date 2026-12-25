/*
 * AdrenoZero-Metal 设备与公共运行时工具 MRC ObjC 壳层 (az_device.m)
 *
 * 实现：
 *   1. 前端日志 (stderr -> /dev/console 回退)、协议注入、动态方法签名推导、2 的幂次节流安全兜底转发；
 *   2. AZMetalDevice : _MTLDevice (<MTLDevice>, <MTLDeviceSPI>)；
 *      - featureProfile = 1 + 精准 supportsFamily: 兼顾 MPSDevice 与 RenderBox；
 *      - 24B targetDeviceInfo + newPipelineLibraryWithFilePath:error: 空缓存镜像；
 *      - 完整资源/库/RenderPSO/ComputePSO/Sync 工厂与磁盘缓存目录配置；
 *   3. 公开 C 入口 az_metal_device_open(az_io_service_t)。
 */
#include "az_frontend_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

/* 直接声明 3 个 IOKit 符号，避免依赖不同 iOS SDK 的 IOKitLib.h 路径差异 */
extern kern_return_t IORegistryEntryGetRegistryEntryID(az_io_service_t entry, uint64_t *entryID);
extern kern_return_t IOObjectRetain(az_io_service_t object);
extern kern_return_t IOObjectRelease(az_io_service_t object);

/* _MTLDevice 私有方法声明（供 [super ...] 零告警调用） */
@interface _MTLDevice (AZPrivateSPI)
- (id)newPipelineLibraryWithFilePath:(NSString *)filepath error:(NSError **)error;
@end

/* ============================================================================
 * 1. 公共运行时工具（日志、协议注入、安全未实现选择器转发、错误与计时）
 * ============================================================================ */

static int g_az_log_fd = -1;
static pthread_once_t g_az_log_once = PTHREAD_ONCE_INIT;

static void
az_fe_log_init(void)
{
	struct stat st_err;
	struct stat st_null;
	int fd = STDERR_FILENO;

	if (fstat(STDERR_FILENO, &st_err) == 0 && stat("/dev/null", &st_null) == 0 &&
	    st_err.st_dev == st_null.st_dev && st_err.st_ino == st_null.st_ino) {
		int cfd = open("/dev/console", O_WRONLY | O_CLOEXEC | O_NOCTTY);
		if (cfd >= 0) {
			fd = cfd;
		}
	}
	g_az_log_fd = fd;
}

void
az_fe_log(const char *fmt, ...)
{
	pthread_once(&g_az_log_once, az_fe_log_init);
	if (g_az_log_fd < 0 || fmt == NULL) {
		return;
	}

	char buf[1024];
	const char *proc = getprogname();
	if (proc == NULL || proc[0] == '\0') {
		proc = "?";
	}
	int prefix = snprintf(buf, sizeof(buf), "[az-metal][%s:%d] ", proc, (int)getpid());
	if (prefix < 0) {
		return;
	}
	size_t off = (size_t)prefix;
	if (off >= sizeof(buf) - 2u) {
		off = sizeof(buf) - 2u;
	}

	va_list ap;
	va_start(ap, fmt);
	int body = vsnprintf(buf + off, sizeof(buf) - off - 1u, fmt, ap);
	va_end(ap);

	if (body > 0) {
		size_t add = (size_t)body;
		if (off + add > sizeof(buf) - 2u) {
			add = sizeof(buf) - 2u - off;
		}
		off += add;
	}
	if (off == 0u || buf[off - 1u] != '\n') {
		buf[off++] = '\n';
	}
	ssize_t ignored = write(g_az_log_fd, buf, off);
	(void)ignored;
}

void
az_fe_adopt_protocol(Class cls, Protocol *proto, const char *name)
{
	if (cls == Nil) {
		return;
	}
	if (proto == NULL && name != NULL) {
		proto = objc_getProtocol(name);
	}
	if (proto != NULL) {
		class_addProtocol(cls, proto);
	}
}

static const char *
az_find_sel_in_protocol(Protocol *proto, SEL sel, int depth)
{
	if (proto == NULL || depth > 8) {
		return NULL;
	}
	struct objc_method_description d = protocol_getMethodDescription(proto, sel, YES, YES);
	if (d.types != NULL) {
		return d.types;
	}
	d = protocol_getMethodDescription(proto, sel, NO, YES);
	if (d.types != NULL) {
		return d.types;
	}
	unsigned int count = 0;
	Protocol * __unsafe_unretained *parents = protocol_copyProtocolList(proto, &count);
	const char *found = NULL;
	if (parents != NULL) {
		for (unsigned int i = 0; i < count; i++) {
			found = az_find_sel_in_protocol(parents[i], sel, depth + 1);
			if (found != NULL) {
				break;
			}
		}
		free(parents);
	}
	return found;
}

NSMethodSignature *
az_fe_protocol_signature(Class cls, SEL sel)
{
	if (cls == Nil || sel == NULL) {
		return nil;
	}
	for (Class cur = cls; cur != Nil; cur = class_getSuperclass(cur)) {
		unsigned int count = 0;
		Protocol * __unsafe_unretained *protos = class_copyProtocolList(cur, &count);
		const char *types = NULL;
		if (protos != NULL) {
			for (unsigned int i = 0; i < count; i++) {
				types = az_find_sel_in_protocol(protos[i], sel, 0);
				if (types != NULL) {
					break;
				}
			}
			free(protos);
		}
		if (types != NULL) {
			return [NSMethodSignature signatureWithObjCTypes:types];
		}
	}
	return nil;
}

NSMethodSignature *
az_fe_fallback_signature(Class cls, const char *appleBaseName, SEL sel)
{
	NSMethodSignature *sig = az_fe_protocol_signature(cls, sel);
	if (sig != nil) {
		return sig;
	}
	if (appleBaseName != NULL && sel != NULL) {
		Class appleBase = objc_getClass(appleBaseName);
		if (appleBase != Nil) {
			return [appleBase instanceMethodSignatureForSelector:sel];
		}
	}
	return nil;
}

/* 2 的幂次节流表：防止未实现私有 SPI 在高频帧循环里刷屏拖慢系统 */
typedef struct az_unimpl_slot {
	Class    cls;
	SEL      sel;
	uint32_t hits;
} az_unimpl_slot_t;

static pthread_mutex_t g_az_unimpl_lock = PTHREAD_MUTEX_INITIALIZER;
static az_unimpl_slot_t g_az_unimpl_slots[128];

static uint32_t
az_record_unimpl_hit(Class cls, SEL sel)
{
	uint32_t hits = 1u;
	pthread_mutex_lock(&g_az_unimpl_lock);
	const char *sname = sel != NULL ? sel_getName(sel) : "";
	uint32_t idx = (uint32_t)((((uintptr_t)cls >> 4) ^ ((uintptr_t)sname >> 3)) & 127u);
	for (uint32_t probe = 0; probe < 128u; probe++) {
		az_unimpl_slot_t *s = &g_az_unimpl_slots[(idx + probe) & 127u];
		if (s->cls == cls && s->sel == sel) {
			s->hits++;
			hits = s->hits;
			break;
		}
		if (s->cls == Nil) {
			s->cls = cls;
			s->sel = sel;
			s->hits = 1u;
			hits = 1u;
			break;
		}
	}
	pthread_mutex_unlock(&g_az_unimpl_lock);
	return hits;
}

void
az_fe_forward_zero(id self, NSInvocation *inv)
{
	if (inv == nil) {
		return;
	}
	Class cls = object_getClass(self);
	SEL sel = [inv selector];
	uint32_t hits = az_record_unimpl_hit(cls, sel);
	if ((hits & (hits - 1u)) == 0u) {
		az_fe_log("unimplemented selector -[%s %s] (hits=%u), returning zero",
		    cls != Nil ? class_getName(cls) : "?",
		    sel != NULL ? sel_getName(sel) : "?",
		    hits);
	}
	NSUInteger retLen = [[inv methodSignature] methodReturnLength];
	if (retLen > 0u) {
		if (retLen <= 128u) {
			uint8_t zero[128];
			memset(zero, 0, retLen);
			[inv setReturnValue:zero];
		} else {
			void *zero = calloc(1u, retLen);
			if (zero != NULL) {
				[inv setReturnValue:zero];
				free(zero);
			}
		}
	}
}

NSError *
az_fe_make_error(NSErrorDomain domain, NSInteger code, NSString *msg)
{
	NSErrorDomain d = domain != nil ? domain : @"AdrenoZeroMetalErrorDomain";
	NSDictionary *info = msg != nil ? @{NSLocalizedDescriptionKey : msg} : nil;
	return [NSError errorWithDomain:d code:code userInfo:info];
}

uint64_t
az_fe_next_resource_id(void)
{
	static uint64_t s_next = 1u;
	return __atomic_fetch_add(&s_next, 1u, __ATOMIC_RELAXED);
}

double
az_fe_now_seconds(void)
{
	struct timespec ts;
	if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
		return 0.0;
	}
	return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

void
az_fe_promote_backboardd_render_thread_if_needed(void)
{
	static _Thread_local bool tls_checked = false;
	if (__builtin_expect(tls_checked, 1)) {
		return;
	}
	tls_checked = true;
	if (!az_fe_is_backboardd()) {
		return;
	}
	/* 限制最多提权前 4 个实际提交渲染帧的 backboardd 合成线程（覆盖开屏+常驻 RenderServer，避免滥提后台线程） */
	static uint32_t s_promoted_cnt = 0u;
	uint32_t prev = __atomic_fetch_add(&s_promoted_cnt, 1u, __ATOMIC_RELAXED);
	if (prev >= 4u) {
		return;
	}
	(void)pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
	struct sched_param sp;
	memset(&sp, 0, sizeof(sp));
	sp.sched_priority = 46;
	int rc = pthread_setschedparam(pthread_self(), SCHED_RR, &sp);
	az_fe_log("backboardd render thread #%u promoted (USER_INTERACTIVE + SCHED_RR pri=46 rc=%d)",
	    prev + 1u, rc);
}

/* ============================================================================
 * 2. 内部辅助：目录探测、NoCopy 析构、PSO 描述符平铺构建
 * ============================================================================ */

static bool
az_try_writable_dir(const char *path)
{
	if (path == NULL || path[0] == '\0') {
		return false;
	}
	if (mkdir(path, 0755) != 0 && errno != EEXIST) {
		return false;
	}
	if (access(path, W_OK | X_OK) != 0) {
		return false;
	}
	/* 穿透 iOS App Sandbox 对 /private/var/db 的 access() 假阳性：实测创建并立即删除零字节探针文件 */
	char probe[600];
	int n = snprintf(probe, sizeof(probe), "%s/.az_wprobe_%d", path, (int)getpid());
	if (n <= 0 || (size_t)n >= sizeof(probe)) {
		return false;
	}
	int fd = open(probe, O_CREAT | O_WRONLY | O_TRUNC | O_CLOEXEC, 0644);
	if (fd < 0) {
		return false;
	}
	close(fd);
	unlink(probe);
	return true;
}

static void
az_pick_shader_cache_dir(char *out, size_t out_size)
{
	if (out == NULL || out_size == 0u) {
		return;
	}
	out[0] = '\0';
	if (az_try_writable_dir("/private/var/db/az-metal-cache")) {
		snprintf(out, out_size, "/private/var/db/az-metal-cache");
		return;
	}
	/* 沙盒 App 优先落持久 $HOME/Library/Caches/az-metal-cache，避免重启清 $TMPDIR 丢盘缓重编译 */
	const char *home = getenv("HOME");
	if (home != NULL && home[0] == '/') {
		size_t hlen = strlen(home);
		while (hlen > 1u && home[hlen - 1u] == '/') {
			hlen--;
		}
		char parent[512];
		char cand[512];
		int pn = snprintf(parent, sizeof(parent), "%.*s/Library", (int)hlen, home);
		if (pn > 0 && (size_t)pn < sizeof(parent)) {
			(void)mkdir(parent, 0755);
		}
		pn = snprintf(parent, sizeof(parent), "%.*s/Library/Caches", (int)hlen, home);
		if (pn > 0 && (size_t)pn < sizeof(parent)) {
			(void)mkdir(parent, 0755);
		}
		int cn = snprintf(cand, sizeof(cand), "%.*s/Library/Caches/az-metal-cache", (int)hlen, home);
		if (cn > 0 && (size_t)cn < sizeof(cand) && az_try_writable_dir(cand)) {
			snprintf(out, out_size, "%s", cand);
			return;
		}
	}
	const char *tmp = getenv("TMPDIR");
	if (tmp != NULL && tmp[0] != '\0') {
		char cand[512];
		snprintf(cand, sizeof(cand), "%s/az-metal-cache", tmp);
		if (az_try_writable_dir(cand)) {
			snprintf(out, out_size, "%s", cand);
			return;
		}
	}
	if (az_try_writable_dir("/private/var/tmp/az-metal-cache")) {
		snprintf(out, out_size, "/private/var/tmp/az-metal-cache");
		return;
	}
}

typedef struct az_nocopy_dealloc_ctx {
	void (^block)(void *pointer, NSUInteger length);
} az_nocopy_dealloc_ctx_t;

static void
az_nocopy_dealloc_trampoline(void *raw_ctx, void *ptr, uint64_t length)
{
	az_nocopy_dealloc_ctx_t *ctx = (az_nocopy_dealloc_ctx_t *)raw_ctx;
	if (ctx == NULL) {
		return;
	}
	void (^blk)(void *, NSUInteger) = ctx->block;
	free(ctx);
	if (blk != nil) {
		blk(ptr, (NSUInteger)length);
		[blk release];
	}
}

static uint32_t
az_collect_linked_functions(MTLLinkedFunctions *linked, az_func_t **out_buf, uint32_t max_count)
{
	if (linked == nil || out_buf == NULL || max_count == 0u) {
		return 0u;
	}
	uint32_t n = 0u;
	NSArray *lists[3];
	lists[0] = [linked functions];
	lists[1] = [linked binaryFunctions];
	lists[2] = [linked privateFunctions];

	for (int li = 0; li < 3 && n < max_count; li++) {
		NSArray *arr = lists[li];
		NSUInteger cnt = [arr count];
		for (NSUInteger i = 0; i < cnt && n < max_count; i++) {
			id obj = [arr objectAtIndex:i];
			if (!az_is_func_obj(obj)) {
				continue;
			}
			az_func_t *fn = ((AZMetalFunction *)obj)->_handle;
			if (fn == NULL) {
				continue;
			}
			bool dup = false;
			for (uint32_t k = 0; k < n; k++) {
				if (out_buf[k] == fn) {
					dup = true;
					break;
				}
			}
			if (!dup) {
				out_buf[n++] = fn;
			}
		}
	}
	return n;
}

static bool
az_build_render_pso_desc(MTLRenderPipelineDescriptor *desc,
                         az_render_pso_desc_t *out,
                         az_func_t **vlinked,
                         az_func_t **flinked,
                         uint32_t max_linked,
                         NSString **out_err)
{
	memset(out, 0, sizeof(*out));
	if (desc == nil) {
		if (out_err != NULL) *out_err = @"MTLRenderPipelineDescriptor is nil";
		return false;
	}
	id vfnObj = [desc vertexFunction];
	if (!az_is_func_obj(vfnObj) || ((AZMetalFunction *)vfnObj)->_handle == NULL) {
		if (out_err != NULL) *out_err = @"vertexFunction is missing or foreign";
		return false;
	}
	out->vertex_fn = ((AZMetalFunction *)vfnObj)->_handle;

	id ffnObj = [desc fragmentFunction];
	if (ffnObj != nil) {
		if (!az_is_func_obj(ffnObj) || ((AZMetalFunction *)ffnObj)->_handle == NULL) {
			if (out_err != NULL) *out_err = @"fragmentFunction is foreign";
			return false;
		}
		out->fragment_fn = ((AZMetalFunction *)ffnObj)->_handle;
	}

	if ([desc respondsToSelector:@selector(vertexLinkedFunctions)]) {
		out->vertex_linked_count = az_collect_linked_functions([desc vertexLinkedFunctions], vlinked, max_linked);
		out->vertex_linked = out->vertex_linked_count > 0u ? vlinked : NULL;
	}
	if ([desc respondsToSelector:@selector(fragmentLinkedFunctions)]) {
		out->fragment_linked_count = az_collect_linked_functions([desc fragmentLinkedFunctions], flinked, max_linked);
		out->fragment_linked = out->fragment_linked_count > 0u ? flinked : NULL;
	}

	MTLRenderPipelineColorAttachmentDescriptorArray *colors = [desc colorAttachments];
	for (NSUInteger i = 0; i < AZ_MAX_COLOR_ATTACHMENTS; i++) {
		MTLRenderPipelineColorAttachmentDescriptor *ca = [colors objectAtIndexedSubscript:i];
		if (ca == nil) {
			continue;
		}
		az_color_blend_desc_t *dst = &out->colors[i];
		dst->pixel_format = (uint32_t)[ca pixelFormat];
		dst->write_mask = (uint32_t)[ca writeMask];
		dst->blending_enabled = [ca isBlendingEnabled] ? 1u : 0u;
		dst->src_rgb_factor = (uint32_t)[ca sourceRGBBlendFactor];
		dst->dst_rgb_factor = (uint32_t)[ca destinationRGBBlendFactor];
		dst->rgb_blend_op = (uint32_t)[ca rgbBlendOperation];
		dst->src_alpha_factor = (uint32_t)[ca sourceAlphaBlendFactor];
		dst->dst_alpha_factor = (uint32_t)[ca destinationAlphaBlendFactor];
		dst->alpha_blend_op = (uint32_t)[ca alphaBlendOperation];
	}

	out->depth_format = (uint32_t)[desc depthAttachmentPixelFormat];
	out->stencil_format = (uint32_t)[desc stencilAttachmentPixelFormat];
	NSUInteger sc = [desc rasterSampleCount];
	out->sample_count = (uint32_t)(sc > 0 ? sc : 1);
	out->topology = (uint32_t)[desc inputPrimitiveTopology];
	out->rasterization_enabled = [desc isRasterizationEnabled] ? 1u : 0u;
	out->alpha_to_coverage = [desc isAlphaToCoverageEnabled] ? 1u : 0u;
	out->alpha_to_one = [desc isAlphaToOneEnabled] ? 1u : 0u;

	MTLVertexDescriptor *vd = [desc vertexDescriptor];
	if (vd != nil) {
		out->has_vertex_desc = 1u;
		MTLVertexAttributeDescriptorArray *attrs = [vd attributes];
		for (NSUInteger i = 0; i < AZ_MAX_VERTEX_ATTRIBS; i++) {
			MTLVertexAttributeDescriptor *a = [attrs objectAtIndexedSubscript:i];
			if (a != nil && [a format] != MTLVertexFormatInvalid) {
				out->attribs[i].format = (uint32_t)[a format];
				out->attribs[i].offset = (uint32_t)[a offset];
				out->attribs[i].buffer_index = (uint32_t)[a bufferIndex];
			}
		}
		MTLVertexBufferLayoutDescriptorArray *lays = [vd layouts];
		for (NSUInteger i = 0; i < AZ_MAX_VERTEX_LAYOUTS; i++) {
			MTLVertexBufferLayoutDescriptor *l = [lays objectAtIndexedSubscript:i];
			if (l != nil && [l stride] > 0) {
				out->layouts[i].stride = (uint32_t)[l stride];
				out->layouts[i].step_function = (uint32_t)[l stepFunction];
				out->layouts[i].step_rate = (uint32_t)[l stepRate];
			}
		}
	}

	NSString *lbl = [desc label];
	out->label = lbl != nil ? [lbl UTF8String] : NULL;
	return true;
}

bool
az_fe_is_backboardd(void)
{
	static int s_is_bb = -1;
	int v = __atomic_load_n(&s_is_bb, __ATOMIC_RELAXED);
	if (v < 0) {
		const char *p = getprogname();
		v = (p != NULL && strcmp(p, "backboardd") == 0) ? 1 : 0;
		__atomic_store_n(&s_is_bb, v, __ATOMIC_RELAXED);
	}
	return v != 0;
}

static void
az_fe_disable_ca_compression_once(void)
{
	static dispatch_once_t s_once;
	dispatch_once(&s_once, ^{
		/* 强制关闭 Apple 无损 IOSurface/帧缓冲硬件压缩，保证 Adreno 740 跨进程 100% 零拷贝线性读写 */
		setenv("CA_DISABLE_FRAMEBUFFER_COMPRESSION", "1", 1);
		CFPreferencesSetAppValue(CFSTR("CAEnableIOSurfaceCompression"), kCFBooleanFalse, kCFPreferencesCurrentApplication);
		CFPreferencesSetAppValue(CFSTR("CAEnableFramebufferCompression"), kCFBooleanFalse, kCFPreferencesCurrentApplication);
	});
}

static uint32_t
az_pixel_format_bpp_fallback(MTLPixelFormat fmt)
{
	switch (fmt) {
	case MTLPixelFormatA8Unorm:
	case MTLPixelFormatR8Unorm:
	case MTLPixelFormatR8Unorm_sRGB:
	case MTLPixelFormatR8Snorm:
	case MTLPixelFormatR8Uint:
	case MTLPixelFormatR8Sint:
	case MTLPixelFormatStencil8:
		return 1u;
	case MTLPixelFormatR16Unorm:
	case MTLPixelFormatR16Snorm:
	case MTLPixelFormatR16Uint:
	case MTLPixelFormatR16Sint:
	case MTLPixelFormatR16Float:
	case MTLPixelFormatRG8Unorm:
	case MTLPixelFormatRG8Unorm_sRGB:
	case MTLPixelFormatRG8Snorm:
	case MTLPixelFormatRG8Uint:
	case MTLPixelFormatRG8Sint:
	case MTLPixelFormatB5G6R5Unorm:
	case MTLPixelFormatA1BGR5Unorm:
	case MTLPixelFormatABGR4Unorm:
	case MTLPixelFormatBGR5A1Unorm:
	case MTLPixelFormatDepth16Unorm:
		return 2u;
	case MTLPixelFormatRGBA16Unorm:
	case MTLPixelFormatRGBA16Snorm:
	case MTLPixelFormatRGBA16Uint:
	case MTLPixelFormatRGBA16Sint:
	case MTLPixelFormatRGBA16Float:
	case MTLPixelFormatRG32Uint:
	case MTLPixelFormatRG32Sint:
	case MTLPixelFormatRG32Float:
	case MTLPixelFormatDepth32Float_Stencil8:
	case MTLPixelFormatX32_Stencil8:
		return 8u;
	case MTLPixelFormatRGBA32Uint:
	case MTLPixelFormatRGBA32Sint:
	case MTLPixelFormatRGBA32Float:
		return 16u;
	default:
		return 4u;
	}
}

/* ============================================================================
 * 3. AZMetalDevice 实现
 * ============================================================================ */

@implementation AZMetalDevice

+ (void)initialize
{
	if (self == [AZMetalDevice class]) {
		az_fe_adopt_protocol(self, @protocol(MTLDevice), "MTLDevice");
		az_fe_adopt_protocol(self, objc_getProtocol("MTLDeviceSPI"), "MTLDeviceSPI");
	}
}

- (instancetype)initWithAcceleratorPort:(az_io_service_t)port
{
	self = [super init];
	if (self == nil) {
		return nil;
	}

	_accelPort = port;
	pthread_mutex_init(&_shadowCacheLock, NULL);
	memset(&_shadowCache, 0, sizeof(_shadowCache));
	az_fe_disable_ca_compression_once();
	if (_accelPort != MACH_PORT_NULL) {
		IOObjectRetain(_accelPort);
		uint64_t reg = 0;
		if (IORegistryEntryGetRegistryEntryID(_accelPort, &reg) == KERN_SUCCESS) {
			_registryID = reg;
		}
	}

	int rc = az_dev_open(_registryID, &_dev);
	if (rc != 0 || _dev == NULL) {
		az_fe_log("az_dev_open(reg=%#llx) failed: rc=%d err=%s",
		    (unsigned long long)_registryID, rc, az_last_error() ? az_last_error() : "none");
		[self release];
		return nil;
	}

	memset(&_caps, 0, sizeof(_caps));
	az_dev_get_caps(_dev, &_caps);

	char rwCache[512];
	az_pick_shader_cache_dir(rwCache, sizeof(rwCache));
	(void)az_dev_set_shader_cache(_dev, rwCache[0] ? rwCache : NULL, "/redwood/share/az-metal-cache");

	if (_caps.device_name[0] != '\0') {
		_name = [[NSString alloc] initWithUTF8String:_caps.device_name];
	} else {
		_name = [[NSString alloc] initWithFormat:@"Adreno 740 (AdrenoZero-Metal %#x)", _caps.chip_id];
	}
	if (_caps.vendor_name[0] != '\0') {
		_vendorName = [[NSString alloc] initWithUTF8String:_caps.vendor_name];
	} else {
		_vendorName = [@"Qualcomm" retain];
	}

	NSString *compact = [_name stringByReplacingOccurrencesOfString:@" " withString:@""];
	snprintf(_targetName, sizeof(_targetName), "%s", compact != nil ? [compact UTF8String] : "AdrenoZeroMetal");
	_targetArch.target = 0;
	_targetArch.version = 0;
	_targetArch.name = _targetName;

	az_fe_log("opened device '%s' chip=%#x reg=%#llx gmem=%lluKiB coh=%u cache=%s seed=/redwood/share/az-metal-cache(ok=%d)",
	    [_name UTF8String], _caps.chip_id, (unsigned long long)_registryID,
	    (unsigned long long)(_caps.gmem_size >> 10), (unsigned)_caps.has_hardware_coherency,
	    rwCache[0] ? rwCache : "(none)",
	    access("/redwood/share/az-metal-cache", R_OK | X_OK) == 0 ? 1 : 0);
	return self;
}

- (void)azDrainShadowCache
{
	void *dead[AZ_SHADOW_CACHE_CAP];
	pthread_mutex_lock(&_shadowCacheLock);
	uint32_t n = az_shadow_cache_clear(&_shadowCache, dead, AZ_SHADOW_CACHE_CAP);
	pthread_mutex_unlock(&_shadowCacheLock);
	for (uint32_t i = 0u; i < n; i++) {
		if (dead[i] != NULL) {
			az_tex_release((az_tex_t *)dead[i]);
		}
	}
}

- (void)azShadowCacheUpdateSeed:(az_tex_t *)texHandle seed:(uint32_t)newSeed
{
	if (texHandle == NULL) {
		return;
	}
	pthread_mutex_lock(&_shadowCacheLock);
	az_shadow_cache_update_seed(&_shadowCache, texHandle, newSeed);
	pthread_mutex_unlock(&_shadowCacheLock);
}

- (void)azShadowCacheInvalidateHandle:(az_tex_t *)texHandle
{
	if (texHandle == NULL) {
		return;
	}
	pthread_mutex_lock(&_shadowCacheLock);
	void *old = az_shadow_cache_invalidate_handle(&_shadowCache, texHandle);
	pthread_mutex_unlock(&_shadowCacheLock);
	if (old != NULL) {
		az_tex_release((az_tex_t *)old);
	}
}

- (void)dealloc
{
	[self azDrainShadowCache];
	if (_dev != NULL) {
		az_dev_close(_dev);
		_dev = NULL;
	}
	if (_accelPort != MACH_PORT_NULL) {
		IOObjectRelease(_accelPort);
		_accelPort = MACH_PORT_NULL;
	}
	[_name release];
	[_vendorName release];
	pthread_mutex_destroy(&_shadowCacheLock);
	[super dealloc];
}

/* ---- 设备身份、私有 SPI 与静态零锁能力查询 ---- */

- (NSString *)name { return _name != nil ? _name : @"Adreno 740 (AdrenoZero-Metal)"; }
- (NSString *)vendorName { return _vendorName != nil ? _vendorName : @"Qualcomm"; }
- (uint64_t)registryID { return _registryID; }

/* featureProfile = 1 使 Apple _MTLDevice initLimits 安全填充内部表，并满足 MPSDevice Apple2 要求 */
- (NSUInteger)featureProfile { return 1; }

- (const struct az_mtl_target_device_arch *)targetDeviceInfo
{
	if (_targetArch.name == NULL) {
		_targetArch.name = _targetName;
	}
	return &_targetArch;
}

- (NSUInteger)maxBufferLength
{
	return _caps.max_buffer_length > 0 ? (NSUInteger)_caps.max_buffer_length : (NSUInteger)(256ULL << 20);
}

- (NSUInteger)gpuCoreCount { return _caps.gpu_core_count > 0 ? (NSUInteger)_caps.gpu_core_count : 8; }
- (BOOL)hasUnifiedMemory { return YES; }
- (uint64_t)dedicatedMemorySize { return 0; }

- (uint64_t)sharedMemorySize
{
	if (_caps.shared_memory_size > 0) {
		return _caps.shared_memory_size;
	}
	return [[NSProcessInfo processInfo] physicalMemory];
}

- (uint64_t)recommendedMaxWorkingSetSize
{
	uint64_t total = [self sharedMemorySize];
	return total > 0 ? (total / 2ULL) : (2ULL << 30);
}

- (NSUInteger)currentAllocatedSize
{
	return _dev != NULL ? (NSUInteger)az_dev_allocated_bytes(_dev) : 0;
}

- (MTLSize)maxThreadsPerThreadgroup
{
	NSUInteger x = _caps.max_threads_per_tg[0] > 0 ? _caps.max_threads_per_tg[0] : 1024;
	NSUInteger y = _caps.max_threads_per_tg[1] > 0 ? _caps.max_threads_per_tg[1] : 1024;
	NSUInteger z = _caps.max_threads_per_tg[2] > 0 ? _caps.max_threads_per_tg[2] : 1024;
	return MTLSizeMake(x, y, z);
}

- (NSUInteger)maxThreadgroupMemoryLength
{
	return _caps.max_tg_memory_length > 0 ? (NSUInteger)_caps.max_tg_memory_length : 32768;
}

- (NSUInteger)maxArgumentBufferSamplerCount { return AZ_MAX_SAMPLER_SLOTS; }
- (MTLReadWriteTextureTier)readWriteTextureSupport { return MTLReadWriteTextureTier2; }
- (MTLArgumentBuffersTier)argumentBuffersSupport { return MTLArgumentBuffersTier1; }
- (BOOL)isLowPower { return NO; }
- (BOOL)isHeadless { return NO; }
- (BOOL)isRemovable { return NO; }
- (BOOL)isDepth24Stencil8PixelFormatSupported { return NO; }
- (BOOL)areProgrammableSamplePositionsSupported { return NO; }
- (BOOL)areRasterOrderGroupsSupported { return NO; }
- (BOOL)areBarycentricCoordsSupported { return NO; }
- (BOOL)supports32BitFloatFiltering { return YES; }
- (BOOL)supports32BitMSAA { return YES; }
- (BOOL)supportsQueryTextureLOD { return YES; }
- (BOOL)supportsBCTextureCompression { return _caps.supports_bc != 0; }
- (BOOL)supportsPullModelInterpolation { return NO; }
- (BOOL)supportsShaderBarycentricCoordinates { return NO; }
- (BOOL)supportsFunctionPointers { return NO; }
- (BOOL)supportsFunctionPointersFromRender { return NO; }
- (BOOL)supportsDynamicLibraries { return NO; }
- (BOOL)supportsRenderDynamicLibraries { return NO; }
- (BOOL)supportsRaytracing { return NO; }
- (BOOL)supportsRaytracingFromRender { return NO; }
- (BOOL)supportsPrimitiveMotionBlur { return NO; }
- (BOOL)supportsNonUniformThreadgroupSize { return YES; }
- (BOOL)supportsRenderTargetTextureRotation { return NO; }
- (BOOL)supportsExtendedXR10Formats { return _caps.supports_xr10_scanout != 0; }
- (BOOL)supportsFramebufferFetch { return _caps.supports_framebuffer_fetch != 0; }
- (BOOL)supportsTileShaders { return _caps.supports_tile_shaders != 0; }
- (BOOL)supportsProgrammableBlending { return _caps.supports_framebuffer_fetch != 0; }
- (BOOL)supportsImageBlockSampleCoverageControl { return NO; }
- (BOOL)supportsPrimitiveRestartOverride { return NO; }
- (BOOL)supportsVertexAmplificationCount:(NSUInteger)count { return count <= 1; }
- (BOOL)supportsCounterSampling:(MTLCounterSamplingPoint)samplingPoint { (void)samplingPoint; return NO; }
- (BOOL)supportsRasterizationRateMapWithLayerCount:(NSUInteger)layerCount { (void)layerCount; return NO; }
- (BOOL)supportsDynamicAttributeStride { return NO; }
- (BOOL)supportsTextureWriteRoundingMode:(NSInteger)roundingMode
{
	return roundingMode == 0; /* MTLTextureWriteRoundingModeTruncate */
}
- (BOOL)supportsSampleCount:(NSUInteger)sampleCount { return [self supportsTextureSampleCount:sampleCount]; }
- (NSUInteger)maxTextureWidth2D { return 16384u; }
- (NSUInteger)maxTextureHeight2D { return 16384u; }
- (NSUInteger)maxTextureDepth3D { return 2048u; }
- (NSUInteger)maxTextureLayers { return 2048u; }
- (NSUInteger)maxColorAttachments { return _caps.max_color_attachments > 0u ? (NSUInteger)_caps.max_color_attachments : AZ_MAX_COLOR_ATTACHMENTS; }
- (NSUInteger)linearTextureAlignmentBytes { return _caps.linear_texture_align_bytes > 0u ? (NSUInteger)_caps.linear_texture_align_bytes : 64u; }
- (NSUInteger)deviceLinearTextureAlignmentBytes { return [self linearTextureAlignmentBytes]; }
- (NSUInteger)deviceLinearReadOnlyTextureAlignmentBytes { return [self linearTextureAlignmentBytes]; }

- (void)getDefaultSamplePositions:(MTLSamplePosition *)positions count:(NSUInteger)count
{
	if (positions == NULL || count == 0u) {
		return;
	}
	float xy[8];
	uint32_t n = az_cmd_default_sample_positions((uint32_t)count, xy);
	for (uint32_t i = 0u; i < n; i++) {
		positions[i].x = xy[i * 2u];
		positions[i].y = xy[i * 2u + 1u];
	}
}

- (NSString *)formatStatus
{
	if (_dev == NULL) {
		return @"AdrenoZero-Metal: closed";
	}
	char buf[512];
	buf[0] = '\0';
	az_dev_format_status(_dev, buf, sizeof(buf));
	return [NSString stringWithUTF8String:buf];
}

- (BOOL)supportsTextureSampleCount:(NSUInteger)sampleCount
{
	uint32_t maxSc = _caps.max_sample_count > 0 ? _caps.max_sample_count : 4u;
	return sampleCount == 1 || sampleCount == 2 || (sampleCount == 4 && maxSc >= 4u);
}

/* 精确控制 GPUFamily：声明 Apple1/Apple2 + Common1/Common2，拦截 Apple3+ 避免 RenderBox/Impeller 误走不支持扩展 */
- (BOOL)supportsFamily:(MTLGPUFamily)gpuFamily
{
	switch (gpuFamily) {
	case MTLGPUFamilyApple1:
	case MTLGPUFamilyApple2:
	case MTLGPUFamilyCommon1:
	case MTLGPUFamilyCommon2:
		return YES;
	default:
		return NO;
	}
}

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
- (BOOL)supportsFeatureSet:(MTLFeatureSet)featureSet
{
	switch ((NSUInteger)featureSet) {
	case 0: /* iOS_GPUFamily1_v1 */
	case 1: /* iOS_GPUFamily2_v1 */
	case 2: /* iOS_GPUFamily1_v2 */
	case 3: /* iOS_GPUFamily2_v2 */
	case 5: /* iOS_GPUFamily1_v3 */
	case 6: /* iOS_GPUFamily2_v3 */
	case 8: /* iOS_GPUFamily1_v4 */
	case 9: /* iOS_GPUFamily2_v4 */
	case 12: /* iOS_GPUFamily1_v5 */
	case 13: /* iOS_GPUFamily2_v5 */
		return YES;
	default:
		return NO;
	}
}
#pragma clang diagnostic pop

- (NSUInteger)minimumLinearTextureAlignmentForPixelFormat:(MTLPixelFormat)format
{
	if (_dev != NULL) {
		uint64_t a = az_dev_linear_texture_align(_dev, (uint32_t)format);
		if (a > 0) {
			return (NSUInteger)a;
		}
	}
	return _caps.linear_texture_align_bytes > 0 ? (NSUInteger)_caps.linear_texture_align_bytes : 64;
}

- (NSUInteger)minimumTextureBufferAlignmentForPixelFormat:(MTLPixelFormat)format
{
	return [self minimumLinearTextureAlignmentForPixelFormat:format];
}

- (NSUInteger)iosurfaceReadOnlyTextureAlignmentBytes
{
	return _caps.linear_texture_align_bytes > 0 ? (NSUInteger)_caps.linear_texture_align_bytes : 64;
}

- (NSUInteger)iosurfaceTextureAlignmentBytes
{
	return _caps.linear_texture_align_bytes > 0 ? (NSUInteger)_caps.linear_texture_align_bytes : 64;
}

- (NSUInteger)requiredLinearTextureBytesPerRowForDescriptor:(MTLTextureDescriptor *)desc
{
	if (desc == nil) {
		return 64;
	}
	if (_dev != NULL) {
		uint64_t bpr = az_dev_linear_bytes_per_row(_dev, (uint32_t)[desc pixelFormat], (uint32_t)[desc width]);
		if (bpr > 0) {
			return (NSUInteger)bpr;
		}
	}
	uint64_t raw = (uint64_t)[desc width] * (uint64_t)az_pixel_format_bpp_fallback([desc pixelFormat]);
	uint64_t align = [self minimumLinearTextureAlignmentForPixelFormat:[desc pixelFormat]];
	return (NSUInteger)((raw + align - 1u) & ~(align - 1u));
}

- (MTLSizeAndAlign)heapBufferSizeAndAlignWithLength:(NSUInteger)length options:(MTLResourceOptions)options
{
	(void)options;
	MTLSizeAndAlign sa;
	sa.align = 256;
	sa.size = (length + 255u) & ~(NSUInteger)255u;
	return sa;
}

- (MTLSizeAndAlign)heapTextureSizeAndAlignWithDescriptor:(MTLTextureDescriptor *)desc
{
	MTLSizeAndAlign sa = { 0, 256 };
	if (desc == nil || _dev == NULL) {
		return sa;
	}
	az_tex_desc_t raw;
	az_fe_fill_tex_desc(desc, &raw);
	uint64_t sz = 0, al = 256;
	if (az_tex_plan_bytes(_dev, &raw, &sz, &al) == 0) {
		sa.size = (NSUInteger)sz;
		sa.align = (NSUInteger)(al > 0 ? al : 256);
	}
	return sa;
}

- (void)sampleTimestamps:(MTLTimestamp *)cpuTimestamp gpuTimestamp:(MTLTimestamp *)gpuTimestamp
{
	struct timespec ts;
	uint64_t ns = 0;
	if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0) {
		ns = (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
	}
	if (cpuTimestamp != NULL) *cpuTimestamp = ns;
	if (gpuTimestamp != NULL) *gpuTimestamp = ns;
}

- (void)trimCaches
{
	if (_dev != NULL) {
		az_dev_trim_caches(_dev, false);
	}
}

- (void)purgeCaches
{
	[self azDrainShadowCache];
	if (_dev != NULL) {
		az_dev_trim_caches(_dev, true);
	}
}

/* ---- Command Queue 工厂 ---- */

- (id<MTLCommandQueue>)newCommandQueue
{
	return [self newCommandQueueWithMaxCommandBufferCount:64];
}

- (id<MTLCommandQueue>)newCommandQueueWithMaxCommandBufferCount:(NSUInteger)maxCommandBufferCount
{
	if (_dev == NULL) {
		return nil;
	}
	NSUInteger count = maxCommandBufferCount > 0 ? maxCommandBufferCount : 64;
	az_queue_t *q = az_queue_create(_dev, (uint32_t)count);
	if (q == NULL) {
		az_fe_log("az_queue_create(%lu) failed: %s", (unsigned long)count,
		    az_last_error() ? az_last_error() : "none");
		return nil;
	}
	return (id<MTLCommandQueue>)[[AZMetalCommandQueue alloc] initWithDevice:self handle:q maxCommandBufferCount:count];
}

/* QuartzCore / backboardd 私有命令队列工厂 SPI */
- (id<MTLCommandQueue>)newCommandQueueWithDescriptor:(id)descriptor
{
	NSUInteger count = 64u;
	if (descriptor != nil && [descriptor respondsToSelector:@selector(maxCommandBufferCount)]) {
		NSUInteger c = ((NSUInteger (*)(id, SEL))objc_msgSend)(descriptor, @selector(maxCommandBufferCount));
		if (c > 0u) {
			count = c;
		}
	}
	return [self newCommandQueueWithMaxCommandBufferCount:count];
}

/* ---- Buffer 工厂 ---- */

- (id<MTLBuffer>)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options
{
	if (_dev == NULL) {
		return nil;
	}
	az_buf_t *b = az_buf_create(_dev, (uint64_t)length, (uint32_t)options, NULL);
	if (b == NULL) {
		az_fe_log("az_buf_create(len=%lu) failed: %s", (unsigned long)length,
		    az_last_error() ? az_last_error() : "none");
		return nil;
	}
	return (id<MTLBuffer>)[[AZMetalBuffer alloc] initWithDevice:self handle:b options:options wrappedPtr:NULL];
}

- (id<MTLBuffer>)newBufferWithBytes:(const void *)pointer length:(NSUInteger)length options:(MTLResourceOptions)options
{
	if (_dev == NULL || (length > 0 && pointer == NULL)) {
		return nil;
	}
	az_buf_t *b = az_buf_create(_dev, (uint64_t)length, (uint32_t)options, pointer);
	if (b == NULL) {
		az_fe_log("az_buf_create(bytes, len=%lu) failed: %s", (unsigned long)length,
		    az_last_error() ? az_last_error() : "none");
		return nil;
	}
	return (id<MTLBuffer>)[[AZMetalBuffer alloc] initWithDevice:self handle:b options:options wrappedPtr:NULL];
}

- (id<MTLBuffer>)azNewUserptrBufferWithBytesNoCopy:(void *)pointer
                                            length:(NSUInteger)length
                                           options:(MTLResourceOptions)options
                                       deallocator:(void (^)(void *pointer, NSUInteger length))deallocator
{
	if (_dev == NULL || pointer == NULL || length == 0u) {
		return nil;
	}
	az_nocopy_dealloc_ctx_t *ctx = NULL;
	az_dealloc_fn cb = NULL;
	if (deallocator != nil) {
		ctx = (az_nocopy_dealloc_ctx_t *)malloc(sizeof(*ctx));
		if (ctx == NULL) {
			return nil;
		}
		ctx->block = [deallocator copy];
		cb = az_nocopy_dealloc_trampoline;
	}
	az_buf_t *b = az_buf_create_nocopy(_dev, pointer, (uint64_t)length, (uint32_t)options, cb, ctx);
	if (b == NULL) {
		if (ctx != NULL) {
			[ctx->block release];
			free(ctx);
		}
		az_fe_log("az_buf_create_nocopy(len=%lu) failed: %s", (unsigned long)length,
		    az_last_error() ? az_last_error() : "none");
		return nil;
	}
	return (id<MTLBuffer>)[[AZMetalBuffer alloc] initWithDevice:self handle:b options:options wrappedPtr:pointer];
}

- (id<MTLBuffer>)newBufferWithBytesNoCopy:(void *)pointer
                                   length:(NSUInteger)length
                                  options:(MTLResourceOptions)options
                              deallocator:(void (^)(void *pointer, NSUInteger length))deallocator
{
	if (_dev == NULL || pointer == NULL || length == 0u) {
		return nil;
	}
	/* 对拍 HakiosMetalCA.m:2712-2729：QuartzCore (backboardd) 及带 deallocator 的上传型 NoCopy 缓冲
	 * 直接拷贝入托管 BO 池并在 buffer 析构时回调 deallocator，彻底消除高频 userBuffer() 锁页/SMMU 刷表
	 * 与释放瞬间同步 wait_fence 堵死合成线程；无 deallocator 需外部共享回读或超 16MiB 大块保留 userptr 零拷贝 */
	if (az_fe_is_backboardd() || (deallocator != nil && length <= (16u << 20))) {
		az_buf_t *b = az_buf_create(_dev, (uint64_t)length, (uint32_t)options, pointer);
		if (b != NULL) {
			AZMetalBuffer *buf = [[AZMetalBuffer alloc] initWithDevice:self handle:b options:options wrappedPtr:pointer];
			if (buf == nil) {
				az_buf_release(b);
				return nil;
			}
			if (deallocator != nil) {
				[buf azSetNoCopyDeallocator:deallocator pointer:pointer length:length];
			}
			return (id<MTLBuffer>)buf;
		}
	}
	return [self azNewUserptrBufferWithBytesNoCopy:pointer length:length options:options deallocator:deallocator];
}

/* ---- Texture 与 TextureLayout 工厂 ---- */

- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)descriptor
{
	if (_dev == NULL || descriptor == nil) {
		return nil;
	}
	az_tex_desc_t raw;
	az_fe_fill_tex_desc(descriptor, &raw);
	az_tex_t *t = az_tex_create(_dev, &raw);
	if (t == NULL) {
		az_fe_log("az_tex_create(%ux%u fmt=%u) failed: %s",
		    raw.width, raw.height, raw.pixel_format, az_last_error() ? az_last_error() : "none");
		return nil;
	}
	return (id<MTLTexture>)[[AZMetalTexture alloc] initWithDevice:self handle:t desc:&raw];
}

static bool
az_is_compressed_mtl_fmt(uint32_t fmt)
{
	return (fmt >= 130u && fmt <= 239u);
}

- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)descriptor
                                 iosurface:(IOSurfaceRef)iosurface
                                     plane:(NSUInteger)plane
{
	if (_dev == NULL || descriptor == nil || iosurface == NULL) {
		return nil;
	}
	az_tex_desc_t raw;
	az_fe_fill_tex_desc(descriptor, &raw);
	if (!raw.rotation)
		return [self azNewUprightSurface:iosurface plane:plane descriptor:raw];
	const size_t planes = IOSurfaceGetPlaneCount(iosurface);
	if (planes > 1u || plane != 0u) return nil;
	az_tex_desc_t storage = raw;
	storage.rotation = 0u;
	storage.width = planes ? (uint32_t)IOSurfaceGetWidthOfPlane(iosurface, 0u) : 0u;
	storage.height = planes ? (uint32_t)IOSurfaceGetHeightOfPlane(iosurface, 0u) : 0u;
	if (!storage.width) storage.width = (uint32_t)IOSurfaceGetWidth(iosurface);
	if (!storage.height) storage.height = (uint32_t)IOSurfaceGetHeight(iosurface);
	const bool quarter = raw.rotation != 2u;
	if (!raw.width) raw.width = quarter ? storage.height : storage.width;
	if (!raw.height) raw.height = quarter ? storage.width : storage.height;
	if (raw.width > (quarter ? storage.height : storage.width) ||
	    raw.height > (quarter ? storage.width : storage.height)) return nil;
	storage.width = quarter ? raw.height : raw.width;
	storage.height = quarter ? raw.width : raw.height;
	AZMetalTexture *base = (AZMetalTexture *)[self azNewUprightSurface:iosurface plane:plane descriptor:storage];
	if (!base) return nil;
	az_tex_t *drawn = az_tex_create_rotated(base->_handle, &raw);
	AZMetalTexture *tex = drawn ? [[AZMetalTexture alloc] initWithDevice:self handle:drawn desc:&raw] : nil;
	if (tex) {
		[tex azAttachIOSurface:iosurface plane:plane countUse:(az_cmd_should_count_iosurface_use(az_fe_is_backboardd()) ? YES : NO)];
		if (base->_shadowMode == 1u) {
			tex->_rotationBacking = [base retain];
			tex->_shadowMode = 3u;
		}
	} else {
		az_tex_release(drawn);
		az_fe_log("rotated IOSurface creation failed (id=%u rot=%u %ux%u fmt=%u)",
		    IOSurfaceGetID(iosurface), raw.rotation, raw.width, raw.height, raw.pixel_format);
	}
	[base release];
	return (id<MTLTexture>)tex;
}

- (id<MTLTexture>)azNewUprightSurface:(IOSurfaceRef)iosurface plane:(NSUInteger)plane descriptor:(az_tex_desc_t)raw
{
	/* Apple 私有双平面 YCbCr420 纹理格式 (500/505: CoreAnimation HEIC 壁纸/相片 YCbCr->RGB;
	 * 540/541: VideoToolbox 动态壁纸原始 Cr/Y/Cb 通道): Adreno 纹理单元无内置 Apple YCbCr 采样转换，
	 * 走设备级 32 槽 LRU 缓存 + IOSurface seed 懒刷新（CoreAnimation 重建临时 MTLTexture 时 0 分配、0 转换、0 阻塞） */
	if ((raw.pixel_format == 500u || raw.pixel_format == 505u ||
	     raw.pixel_format == 540u || raw.pixel_format == 541u) &&
	    IOSurfaceGetPlaneCount(iosurface) == 2u && plane == 0u) {
		if (raw.width == 0u) raw.width = (uint32_t)IOSurfaceGetWidthOfPlane(iosurface, 0u);
		if (raw.height == 0u) raw.height = (uint32_t)IOSurfaceGetHeightOfPlane(iosurface, 0u);
		const uint32_t surfId = IOSurfaceGetID(iosurface);
		const uint32_t curSeed = IOSurfaceGetSeed(iosurface);
		az_tex_t *cached = NULL;
		bool seedMatch = false;
		if (surfId != 0u) {
			pthread_mutex_lock(&_shadowCacheLock);
			cached = (az_tex_t *)az_shadow_cache_lookup(&_shadowCache, surfId, raw.pixel_format,
			    raw.width, raw.height, 0u, 1u, curSeed, &seedMatch);
			if (cached != NULL) {
				az_tex_retain(cached);
			}
			pthread_mutex_unlock(&_shadowCacheLock);
		}
		if (cached != NULL) {
			AZMetalTexture *tex = [[AZMetalTexture alloc] initWithDevice:self handle:cached desc:&raw];
			if (tex == nil) {
				az_tex_release(cached);
				return nil;
			}
			[tex azAttachIOSurface:iosurface plane:0u countUse:(az_cmd_should_count_iosurface_use(az_fe_is_backboardd()) ? YES : NO)];
			[tex azConfigureYCbCrSurface:iosurface format:(MTLPixelFormat)raw.pixel_format
			                      cached:YES seed:(seedMatch ? curSeed : 0u) ready:(seedMatch ? YES : NO)];
			if (!seedMatch) {
				[tex azRefreshShadowIfNeeded];
			}
			return (id<MTLTexture>)tex;
		}

		az_tex_desc_t backing = raw;
		backing.pixel_format = (raw.pixel_format == 505u || raw.pixel_format == 541u) ?
		    (uint32_t)MTLPixelFormatRGBA8Unorm_sRGB : (uint32_t)MTLPixelFormatRGBA8Unorm;
		backing.texture_type = (uint32_t)MTLTextureType2D;
		backing.mipmap_levels = 1u;
		backing.sample_count = 1u;
		backing.array_length = 1u;
		backing.depth = 1u;
		backing.usage = (uint32_t)MTLTextureUsageShaderRead;
		backing.framebuffer_only = 0u;
		az_tex_t *t = az_tex_create(_dev, &backing);
		if (t == NULL) {
			az_fe_log("az_tex_create(ycbcr-backing fmt=%u %ux%u) failed: %s",
			    raw.pixel_format, raw.width, raw.height, az_last_error() ? az_last_error() : "none");
			return nil;
		}
		AZMetalTexture *tex = [[AZMetalTexture alloc] initWithDevice:self handle:t desc:&raw];
		if (tex == nil) {
			az_tex_release(t);
			return nil;
		}
		[tex azAttachIOSurface:iosurface plane:0u countUse:(az_cmd_should_count_iosurface_use(az_fe_is_backboardd()) ? YES : NO)];
		[tex azConfigureYCbCrSurface:iosurface format:(MTLPixelFormat)raw.pixel_format
		                      cached:(surfId != 0u ? YES : NO) seed:0u ready:NO];
		[tex azRefreshShadowIfNeeded];
		if (surfId != 0u && __atomic_load_n(&tex->_shadowReady, __ATOMIC_ACQUIRE)) {
			void *evicted = NULL;
			az_tex_retain(t);
			pthread_mutex_lock(&_shadowCacheLock);
			az_shadow_cache_store(&_shadowCache, surfId, raw.pixel_format, raw.width, raw.height,
			    0u, 1u, __atomic_load_n(&tex->_shadowSeed, __ATOMIC_RELAXED), t, &evicted);
			pthread_mutex_unlock(&_shadowCacheLock);
			if (evicted != NULL) {
				az_tex_release((az_tex_t *)evicted);
			}
		}
		AZ_FE_ONCE("YCbCr420 two-plane IOSurface (fmt=%u %ux%u fourcc=%#x) active via device-cached RGBA8 shadow",
		    raw.pixel_format, raw.width, raw.height, (unsigned)IOSurfaceGetPixelFormat(iosurface));
		return (id<MTLTexture>)tex;
	}

	az_iosurface_desc_t surf;
	if (!az_fe_fill_iosurface_desc(iosurface, plane, &surf)) {
		az_fe_log("az_fe_fill_iosurface_desc(plane=%lu) failed", (unsigned long)plane);
		return nil;
	}
	/* 若描述符未显式设宽/高，以 IOSurface 对应平面几何兜底 */
	if (raw.width == 0u) raw.width = surf.surface_width;
	if (raw.height == 0u) raw.height = surf.surface_height;

	/* Adreno 740 TPL1 纹理 pitch 与 RB 渲染目标 pitch 严格要求 64B 对齐（RB_MRT_PITCH = row_bytes >> 6）：
	 * 对非 64B 对齐或紧打包的 IOSurface 启用 64B 对齐内部 Shadow 纹理，彻底根治斜纹花屏；
	 * 只读 Shadow 走设备级 32 槽 LRU 缓存，可写 Shadow 随 GPU 完工差分回写原 IOSurface */
	const uint32_t pIdx = (surf.plane < AZ_MAX_IOSURFACE_PLANES) ? surf.plane : 0u;
	const uint32_t pRowBytes = surf.plane_row_bytes[pIdx];
	const uint64_t pOffset = surf.plane_offset[pIdx];
	const uint32_t bpp = az_pixel_format_bpp_fallback((MTLPixelFormat)raw.pixel_format);
	if (!az_is_compressed_mtl_fmt(raw.pixel_format) && raw.sample_count <= 1u &&
	    az_cmd_iosurface_needs_shadow(pRowBytes, pOffset, raw.width, raw.height, bpp, surf.alloc_size)) {
		if (surf.release_fn != NULL && surf.release_ctx != NULL) {
			surf.release_fn(surf.release_ctx, NULL, 0);
		}
		const BOOL writable = (raw.usage == 0u ||
		    (raw.usage & (MTLTextureUsageRenderTarget | MTLTextureUsageShaderWrite)) != 0u) ? YES : NO;
		const uint32_t curSeed = IOSurfaceGetSeed(iosurface);
		if (!writable && surf.surface_id != 0u && plane <= 255u) {
			az_tex_t *cached = NULL;
			bool seedMatch = false;
			pthread_mutex_lock(&_shadowCacheLock);
			cached = (az_tex_t *)az_shadow_cache_lookup(&_shadowCache, surf.surface_id, raw.pixel_format,
			    raw.width, raw.height, (uint8_t)plane, 0u, curSeed, &seedMatch);
			if (cached != NULL) {
				az_tex_retain(cached);
			}
			pthread_mutex_unlock(&_shadowCacheLock);
			if (cached != NULL) {
				AZMetalTexture *tex = [[AZMetalTexture alloc] initWithDevice:self handle:cached desc:&raw];
				if (tex == nil) {
					az_tex_release(cached);
					return nil;
				}
				[tex azAttachIOSurface:iosurface plane:plane countUse:(az_cmd_should_count_iosurface_use(az_fe_is_backboardd()) ? YES : NO)];
				[tex azConfigureLinearShadowSurface:iosurface plane:plane writable:NO cached:YES
				                               seed:(seedMatch ? curSeed : 0u) ready:(seedMatch ? YES : NO)];
				if (!seedMatch) {
					[tex azRefreshShadowIfNeeded];
				}
				return (id<MTLTexture>)tex;
			}
		}

		az_tex_desc_t backing = raw;
		backing.texture_type = (uint32_t)MTLTextureType2D;
		backing.mipmap_levels = 1u;
		backing.sample_count = 1u;
		backing.array_length = 1u;
		backing.depth = 1u;
		backing.usage = raw.usage | (uint32_t)MTLTextureUsageShaderRead | (uint32_t)MTLTextureUsageRenderTarget;
		backing.framebuffer_only = 0u;
		az_tex_t *t = az_tex_create(_dev, &backing);
		if (t == NULL) {
			az_fe_log("az_tex_create(linear-shadow id=%u plane=%lu %ux%u fmt=%u row=%u) failed: %s",
			    surf.surface_id, (unsigned long)plane, raw.width, raw.height,
			    raw.pixel_format, pRowBytes, az_last_error() ? az_last_error() : "none");
			return nil;
		}
		AZMetalTexture *tex = [[AZMetalTexture alloc] initWithDevice:self handle:t desc:&raw];
		if (tex == nil) {
			az_tex_release(t);
			return nil;
		}
		const BOOL canCache = (!writable && surf.surface_id != 0u && plane <= 255u) ? YES : NO;
		[tex azAttachIOSurface:iosurface plane:plane countUse:(az_cmd_should_count_iosurface_use(az_fe_is_backboardd()) ? YES : NO)];
		[tex azConfigureLinearShadowSurface:iosurface plane:plane writable:writable
		                             cached:canCache seed:0u ready:NO];
		[tex azRefreshShadowIfNeeded];
		if (canCache && __atomic_load_n(&tex->_shadowReady, __ATOMIC_ACQUIRE)) {
			void *evicted = NULL;
			az_tex_retain(t);
			pthread_mutex_lock(&_shadowCacheLock);
			az_shadow_cache_store(&_shadowCache, surf.surface_id, raw.pixel_format, raw.width, raw.height,
			    (uint8_t)plane, 0u, __atomic_load_n(&tex->_shadowSeed, __ATOMIC_RELAXED), t, &evicted);
			pthread_mutex_unlock(&_shadowCacheLock);
			if (evicted != NULL) {
				az_tex_release((az_tex_t *)evicted);
			}
		}
		AZ_FE_ONCE("non-64B IOSurface shadow active (id=%u plane=%lu %ux%u fmt=%u row=%u off=%llu writable=%d)",
		    surf.surface_id, (unsigned long)plane, raw.width, raw.height,
		    raw.pixel_format, pRowBytes, (unsigned long long)pOffset, writable ? 1 : 0);
		return (id<MTLTexture>)tex;
	}

	az_tex_t *t = az_tex_create_iosurface(_dev, &raw, &surf);
	if (t == NULL) {
		if (surf.release_fn != NULL && surf.release_ctx != NULL) {
			surf.release_fn(surf.release_ctx, NULL, 0);
		}
		az_fe_log("az_tex_create_iosurface(id=%u fourcc=%#x plane=%lu %ux%u fmt=%u) failed: %s",
		    surf.surface_id, surf.fourcc, (unsigned long)plane,
		    raw.width, raw.height, raw.pixel_format, az_last_error() ? az_last_error() : "none");
		return nil;
	}
	AZMetalTexture *tex = [[AZMetalTexture alloc] initWithDevice:self handle:t desc:&raw];
	if (tex != nil) {
		[tex azAttachIOSurface:iosurface plane:plane countUse:(az_cmd_should_count_iosurface_use(az_fe_is_backboardd()) ? YES : NO)];
	} else {
		az_tex_release(t);
	}
	return (id<MTLTexture>)tex;
}

- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)descriptor
                                 iosurface:(IOSurfaceRef)iosurface
                                     plane:(NSUInteger)plane
                                     slice:(NSUInteger)slice
{
	(void)slice;
	return [self newTextureWithDescriptor:descriptor iosurface:iosurface plane:plane];
}

- (id<MTLTexture>)newSharedTextureWithDescriptor:(MTLTextureDescriptor *)descriptor
{
	return [self newTextureWithDescriptor:descriptor];
}

- (id<MTLTexture>)newSharedTextureWithHandle:(MTLSharedTextureHandle *)sharedHandle
{
	if (_dev == NULL || sharedHandle == nil) {
		return nil;
	}
	/* 若共享句柄内含 IOSurfaceRef，优先走零拷贝导入，否则安全返回 nil 不崩 */
	SEL surfSel = sel_registerName("ioSurface");
	if ([sharedHandle respondsToSelector:surfSel]) {
		IOSurfaceRef surf = ((IOSurfaceRef (*)(id, SEL))objc_msgSend)(sharedHandle, surfSel);
		if (surf != NULL) {
			MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
			                                                                             width:IOSurfaceGetWidth(surf)
			                                                                            height:IOSurfaceGetHeight(surf)
			                                                                         mipmapped:NO];
			[d setUsage:MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget];
			return [self newTextureWithDescriptor:d iosurface:surf plane:0];
		}
	}
	AZ_FE_ONCE("newSharedTextureWithHandle: unsupported cross-process handle, returning nil");
	return nil;
}

- (id<MTLBuffer>)newBufferWithIOSurface:(IOSurfaceRef)iosurface
{
	if (_dev == NULL || iosurface == NULL) {
		return nil;
	}
	void *base = IOSurfaceGetBaseAddress(iosurface);
	size_t len = IOSurfaceGetAllocSize(iosurface);
	if (base == NULL || len == 0u) {
		return nil;
	}
	CFRetain(iosurface);
	id<MTLBuffer> buf = [self azNewUserptrBufferWithBytesNoCopy:base
	                                                     length:len
	                                                    options:MTLResourceStorageModeShared
	                                                deallocator:^(void *p, NSUInteger l) {
		(void)p;
		(void)l;
		CFRelease(iosurface);
	}];
	if (buf == nil) {
		CFRelease(iosurface);
	}
	return buf;
}

- (id)newTextureLayoutWithDescriptor:(MTLTextureDescriptor *)descriptor isHeapOrBufferBacked:(BOOL)isHeapOrBufferBacked
{
	(void)isHeapOrBufferBacked;
	return az_fe_new_texture_layout(descriptor);
}

- (id<MTLTexture>)newTextureWithBytesNoCopy:(void *)pointer
                                     length:(NSUInteger)length
                                 descriptor:(MTLTextureDescriptor *)descriptor
                                deallocator:(void (^)(void *pointer, NSUInteger length))deallocator
{
	if (_dev == NULL || pointer == NULL || descriptor == nil) {
		return nil;
	}
	id<MTLTexture> tex = [self newTextureWithDescriptor:descriptor];
	if (tex == nil) {
		return nil;
	}
	id layout = az_fe_new_texture_layout(descriptor);
	bool uploaded = false;
	if (layout != nil) {
		uploaded = az_fe_upload_texture_layout(layout, pointer, (size_t)length, tex);
		[layout release];
	}
	if (!uploaded) {
		uint64_t pitch = 0ULL;
		const uint32_t w = (uint32_t)[descriptor width];
		const uint32_t h = (uint32_t)[descriptor height];
		const uint32_t bpp = az_pixel_format_bpp_fallback([descriptor pixelFormat]);
		if (!az_cmd_resolve_nocopy_tex_pitch(w, h, bpp, (uint64_t)length, &pitch)) {
			az_fe_log("newTextureWithBytesNoCopy rejected: %ux%u fmt=%lu bpp=%u len=%lu",
			    w, h, (unsigned long)[descriptor pixelFormat], bpp, (unsigned long)length);
			[tex release];
			return nil;
		}
		MTLRegion reg = MTLRegionMake2D(0, 0, w, h);
		[tex replaceRegion:reg mipmapLevel:0 withBytes:pointer bytesPerRow:(NSUInteger)pitch];
	}
	if (deallocator != nil) {
		deallocator(pointer, length);
	}
	return tex;
}

/* ---- Sampler & DepthStencil 工厂 ---- */

- (id<MTLSamplerState>)newSamplerStateWithDescriptor:(MTLSamplerDescriptor *)descriptor
{
	if (_dev == NULL || descriptor == nil) {
		return nil;
	}
	az_samp_desc_t raw;
	bool valid = false;
	az_fe_fill_sampler_desc(descriptor, &raw, &valid);
	if (!valid) {
		az_fe_log("newSamplerStateWithDescriptor: invalid enum in descriptor, rejecting safely");
		return nil;
	}
	az_samp_t *s = az_samp_create(_dev, &raw);
	if (s == NULL) {
		az_fe_log("az_samp_create failed: %s", az_last_error() ? az_last_error() : "none");
		return nil;
	}
	return (id<MTLSamplerState>)[[AZMetalSampler alloc] initWithAZDevice:self descriptor:descriptor handle:s rawDesc:&raw];
}

- (id<MTLDepthStencilState>)newDepthStencilStateWithDescriptor:(MTLDepthStencilDescriptor *)descriptor
{
	if (_dev == NULL || descriptor == nil) {
		return nil;
	}
	az_ds_desc_t raw;
	az_fe_fill_ds_desc(descriptor, &raw);
	az_ds_t *ds = az_ds_create(_dev, &raw);
	if (ds == NULL) {
		az_fe_log("az_ds_create failed: %s", az_last_error() ? az_last_error() : "none");
		return nil;
	}
	return [[AZMetalDepthStencil alloc] initWithDevice:self handle:ds label:[descriptor label]];
}

/* ---- Library 工厂（metallib / bundle / MSL 实时编译 / Function Stitching） ---- */

- (id<MTLLibrary>)azOpenLibraryWithData:(NSData *)data error:(NSError **)error
{
	if (_dev == NULL || data == nil || [data length] == 0) {
		if (error != NULL) *error = az_fe_make_error(MTLLibraryErrorDomain, MTLLibraryErrorInternal, @"empty library data");
		return nil;
	}
	const uint8_t *bytes = (const uint8_t *)[data bytes];
	size_t len = (size_t)[data length];
	az_lib_t *lib = az_lib_open_metallib(_dev, bytes, len);
	if (lib == NULL) {
		lib = az_lib_open_air(_dev, bytes, len);
	}
	if (lib == NULL) {
		const char *errStr = az_last_error();
		if (error != NULL) {
			*error = az_fe_make_error(MTLLibraryErrorDomain, MTLLibraryErrorUnsupported,
			    errStr != NULL ? [NSString stringWithUTF8String:errStr] : @"az_lib_open failed");
		}
		return nil;
	}
	return [[AZMetalLibrary alloc] initWithDevice:self handle:lib storage:data bytes:bytes length:len];
}

- (id<MTLLibrary>)newDefaultLibrary
{
	return [self newDefaultLibraryWithBundle:[NSBundle mainBundle] error:NULL];
}

- (id<MTLLibrary>)newDefaultLibraryWithBundle:(NSBundle *)bundle error:(NSError **)error
{
	NSBundle *b = bundle != nil ? bundle : [NSBundle mainBundle];
	NSString *path = [b pathForResource:@"default" ofType:@"metallib"];
	if (path == nil) {
		if (error != NULL) {
			*error = az_fe_make_error(MTLLibraryErrorDomain, MTLLibraryErrorFileNotFound,
			    @"default.metallib not found in bundle");
		}
		return nil;
	}
	return [self newLibraryWithFile:path error:error];
}

- (id<MTLLibrary>)newLibraryWithFile:(NSString *)filepath error:(NSError **)error
{
	if (filepath == nil) {
		if (error != NULL) *error = az_fe_make_error(MTLLibraryErrorDomain, MTLLibraryErrorFileNotFound, @"filepath is nil");
		return nil;
	}
	NSError *ioErr = nil;
	NSData *data = [NSData dataWithContentsOfFile:filepath options:NSDataReadingMappedIfSafe error:&ioErr];
	if (data == nil) {
		if (error != NULL) *error = ioErr;
		return nil;
	}
	id<MTLLibrary> lib = [self azOpenLibraryWithData:data error:error];
	if (lib != nil) {
		[lib setLabel:[filepath lastPathComponent]];
	}
	return lib;
}

- (id<MTLLibrary>)newLibraryWithURL:(NSURL *)url error:(NSError **)error
{
	if (url == nil || ![url isFileURL]) {
		if (error != NULL) *error = az_fe_make_error(MTLLibraryErrorDomain, MTLLibraryErrorFileNotFound, @"invalid library URL");
		return nil;
	}
	return [self newLibraryWithFile:[url path] error:error];
}

- (id<MTLLibrary>)newLibraryWithData:(dispatch_data_t)data error:(NSError **)error
{
	if (_dev == NULL || data == nil) {
		if (error != NULL) *error = az_fe_make_error(MTLLibraryErrorDomain, MTLLibraryErrorInternal, @"dispatch_data is nil");
		return nil;
	}
	const void *buf = NULL;
	size_t len = 0;
	dispatch_data_t contig = dispatch_data_create_map(data, &buf, &len);
	if (contig == nil || buf == NULL || len == 0) {
		if (contig != nil) dispatch_release(contig);
		if (error != NULL) *error = az_fe_make_error(MTLLibraryErrorDomain, MTLLibraryErrorInternal, @"empty dispatch_data");
		return nil;
	}
	az_lib_t *lib = az_lib_open_metallib(_dev, buf, len);
	if (lib == NULL) {
		lib = az_lib_open_air(_dev, buf, len);
	}
	if (lib == NULL) {
		dispatch_release(contig);
		const char *errStr = az_last_error();
		if (error != NULL) {
			*error = az_fe_make_error(MTLLibraryErrorDomain, MTLLibraryErrorUnsupported,
			    errStr != NULL ? [NSString stringWithUTF8String:errStr] : @"az_lib_open(dispatch_data) failed");
		}
		return nil;
	}
	id<MTLLibrary> res = [[AZMetalLibrary alloc] initWithDevice:self
	                                                     handle:lib
	                                                    storage:(id)contig
	                                                      bytes:(const uint8_t *)buf
	                                                     length:len];
	dispatch_release(contig);
	return res;
}

- (id<MTLLibrary>)newLibraryWithSource:(NSString *)source options:(MTLCompileOptions *)options error:(NSError **)error
{
	NSString *warn = nil;
	NSString *errMsg = nil;
	NSData *metallib = az_fe_compile_msl_source(source, options, &warn, &errMsg);
	if (metallib == nil) {
		if (error != NULL) {
			*error = az_fe_make_error(MTLLibraryErrorDomain, MTLLibraryErrorCompileFailure,
			    errMsg != nil ? errMsg : @"MSL compilation failed");
		}
		return nil;
	}
	id<MTLLibrary> lib = [self azOpenLibraryWithData:metallib error:error];
	if (lib != nil && warn != nil && [warn length] > 0 && error != NULL && *error == nil) {
		*error = az_fe_make_error(MTLLibraryErrorDomain, MTLLibraryErrorCompileWarning, warn);
	}
	return lib;
}

- (void)newLibraryWithSource:(NSString *)source
                     options:(MTLCompileOptions *)options
           completionHandler:(MTLNewLibraryCompletionHandler)completionHandler
{
	if (completionHandler == nil) {
		return;
	}
	NSString *srcCopy = [source copy];
	MTLCompileOptions *optCopy = [options copy];
	MTLNewLibraryCompletionHandler cbCopy = [completionHandler copy];
	[self retain];
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
		@autoreleasepool {
			NSError *err = nil;
			id<MTLLibrary> lib = [self newLibraryWithSource:srcCopy options:optCopy error:&err];
			cbCopy(lib, err);
			[lib release];
		}
		[cbCopy release];
		[optCopy release];
		[srcCopy release];
		[self release];
	});
}

- (id<MTLLibrary>)newLibraryWithStitchedDescriptor:(MTLStitchedLibraryDescriptor *)descriptor error:(NSError **)error
{
	NSString *warn = nil;
	NSString *errMsg = nil;
	NSData *metallib = az_fe_stitch_library(self, descriptor, &warn, &errMsg);
	if (metallib == nil) {
		if (error != NULL) {
			*error = az_fe_make_error(MTLLibraryErrorDomain, MTLLibraryErrorCompileFailure,
			    errMsg != nil ? errMsg : @"stitched library compilation failed");
		}
		return nil;
	}
	return [self azOpenLibraryWithData:metallib error:error];
}

- (void)newLibraryWithStitchedDescriptor:(MTLStitchedLibraryDescriptor *)descriptor
                       completionHandler:(MTLNewLibraryCompletionHandler)completionHandler
{
	if (completionHandler == nil) {
		return;
	}
	MTLStitchedLibraryDescriptor *descCopy = [descriptor copy];
	MTLNewLibraryCompletionHandler cbCopy = [completionHandler copy];
	[self retain];
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
		@autoreleasepool {
			NSError *err = nil;
			id<MTLLibrary> lib = [self newLibraryWithStitchedDescriptor:descCopy error:&err];
			cbCopy(lib, err);
			[lib release];
		}
		[cbCopy release];
		[descCopy release];
		[self release];
	});
}

/* ---- Render Pipeline State 工厂 ---- */

- (id<MTLRenderPipelineState>)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)descriptor
                                                           options:(MTLPipelineOption)options
                                                        reflection:(MTLAutoreleasedRenderPipelineReflection *)reflection
                                                             error:(NSError **)error
{
	if (_dev == NULL) {
		if (error != NULL) *error = az_fe_make_error(MTLLibraryErrorDomain, MTLLibraryErrorInternal, @"device closed");
		return nil;
	}
	az_render_pso_desc_t raw;
	az_func_t *vlinked[64];
	az_func_t *flinked[64];
	NSString *errMsg = nil;
	if (!az_build_render_pso_desc(descriptor, &raw, vlinked, flinked, 64u, &errMsg)) {
		if (error != NULL) *error = az_fe_make_error(MTLLibraryErrorDomain, MTLLibraryErrorInternal, errMsg);
		return nil;
	}
	az_render_pso_t *pso = az_render_pso_create(_dev, &raw);
	if (pso == NULL) {
		const char *e = az_last_error();
		az_fe_log("az_render_pso_create(label=%s) failed: %s",
		    raw.label ? raw.label : "(null)", e ? e : "none");
		if (error != NULL) {
			*error = az_fe_make_error(MTLLibraryErrorDomain, MTLLibraryErrorCompileFailure,
			    e != NULL ? [NSString stringWithUTF8String:e] : @"render pipeline creation failed");
		}
		return nil;
	}
	if (reflection != NULL) {
		if (options != MTLPipelineOptionNone) {
			*reflection = (MTLRenderPipelineReflection *)az_fe_make_render_reflection(pso);
		} else {
			*reflection = nil;
		}
	}
	return (id<MTLRenderPipelineState>)[[AZMetalRenderPipelineState alloc]
	    initWithAZDevice:self descriptor:descriptor handle:pso color0Format:raw.colors[0].pixel_format];
}

- (id<MTLRenderPipelineState>)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)descriptor
                                                             error:(NSError **)error
{
	return [self newRenderPipelineStateWithDescriptor:descriptor options:MTLPipelineOptionNone reflection:NULL error:error];
}

- (void)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)descriptor
                           completionHandler:(MTLNewRenderPipelineStateCompletionHandler)completionHandler
{
	if (completionHandler == nil) {
		return;
	}
	MTLRenderPipelineDescriptor *copy = [descriptor copy];
	MTLNewRenderPipelineStateCompletionHandler cb = [completionHandler copy];
	[self retain];
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
		@autoreleasepool {
			NSError *err = nil;
			id<MTLRenderPipelineState> pso = [self newRenderPipelineStateWithDescriptor:copy error:&err];
			cb(pso, err);
			[pso release];
		}
		[cb release];
		[copy release];
		[self release];
	});
}

- (void)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)descriptor
                                     options:(MTLPipelineOption)options
                           completionHandler:(MTLNewRenderPipelineStateWithReflectionCompletionHandler)completionHandler
{
	if (completionHandler == nil) {
		return;
	}
	MTLRenderPipelineDescriptor *copy = [descriptor copy];
	MTLNewRenderPipelineStateWithReflectionCompletionHandler cb = [completionHandler copy];
	[self retain];
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
		@autoreleasepool {
			NSError *err = nil;
			MTLAutoreleasedRenderPipelineReflection refl = nil;
			id<MTLRenderPipelineState> pso =
			    [self newRenderPipelineStateWithDescriptor:copy options:options reflection:&refl error:&err];
			cb(pso, refl, err);
			[pso release];
		}
		[cb release];
		[copy release];
		[self release];
	});
}

/* ---- Compute Pipeline State 工厂 ---- */

- (id<MTLComputePipelineState>)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)descriptor
                                                             options:(MTLPipelineOption)options
                                                          reflection:(MTLAutoreleasedComputePipelineReflection *)reflection
                                                               error:(NSError **)error
{
	if (_dev == NULL || descriptor == nil) {
		if (error != NULL) *error = az_fe_make_error(MTLLibraryErrorDomain, MTLLibraryErrorInternal, @"invalid compute descriptor");
		return nil;
	}
	id fnObj = [descriptor computeFunction];
	if (!az_is_func_obj(fnObj) || ((AZMetalFunction *)fnObj)->_handle == NULL) {
		if (error != NULL) *error = az_fe_make_error(MTLLibraryErrorDomain, MTLLibraryErrorInternal, @"computeFunction missing");
		return nil;
	}
	AZMetalFunction *azFn = (AZMetalFunction *)fnObj;
	az_func_t *linked[64];
	az_compute_pso_desc_t raw;
	memset(&raw, 0, sizeof(raw));
	raw.compute_fn = azFn->_handle;
	if ([descriptor respondsToSelector:@selector(linkedFunctions)]) {
		raw.linked_count = az_collect_linked_functions([descriptor linkedFunctions], linked, 64u);
		raw.linked = raw.linked_count > 0u ? linked : NULL;
	}
	raw.max_threads_per_tg = (uint32_t)[descriptor maxTotalThreadsPerThreadgroup];
	raw.tg_size_is_multiple = [descriptor threadGroupSizeIsMultipleOfThreadExecutionWidth] ? 1u : 0u;
	NSString *lbl = [descriptor label];
	raw.label = lbl != nil ? [lbl UTF8String] : NULL;

	az_compute_pso_t *pso = az_compute_pso_create(_dev, &raw);
	/* 缺失函数常量时以 zeroRest:YES 自动兜底重试一次（兼容 CoreImage / QQ） */
	if (pso == NULL && azFn->_library != nil && azFn->_name != nil) {
		id<MTLFunction> retryFn = [azFn->_library azNewFunctionWithName:azFn->_name
		                                                 constantValues:azFn->_constValues
		                                                       zeroRest:YES
		                                                          error:NULL];
		if (az_is_func_obj(retryFn) && ((AZMetalFunction *)retryFn)->_handle != NULL) {
			raw.compute_fn = ((AZMetalFunction *)retryFn)->_handle;
			pso = az_compute_pso_create(_dev, &raw);
		}
		[retryFn release];
	}
	if (pso == NULL) {
		const char *e = az_last_error();
		az_fe_log("az_compute_pso_create(fn=%s) failed: %s",
		    azFn->_name ? [azFn->_name UTF8String] : "?", e ? e : "none");
		if (error != NULL) {
			*error = az_fe_make_error(MTLLibraryErrorDomain, MTLLibraryErrorCompileFailure,
			    e != NULL ? [NSString stringWithUTF8String:e] : @"compute pipeline creation failed");
		}
		return nil;
	}
	if (reflection != NULL) {
		if (options != MTLPipelineOptionNone) {
			*reflection = (MTLComputePipelineReflection *)az_fe_make_compute_reflection(pso);
		} else {
			*reflection = nil;
		}
	}
	return (id<MTLComputePipelineState>)[[AZMetalComputePipelineState alloc]
	    initWithAZDevice:self descriptor:descriptor handle:pso];
}

- (id<MTLComputePipelineState>)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)descriptor
                                                               error:(NSError **)error
{
	return [self newComputePipelineStateWithDescriptor:descriptor options:MTLPipelineOptionNone reflection:NULL error:error];
}

- (id<MTLRenderPipelineState>)newRenderPipelineStateWithTileDescriptor:(id)descriptor
                                                               options:(MTLPipelineOption)options
                                                            reflection:(MTLAutoreleasedRenderPipelineReflection *)reflection
                                                                 error:(NSError **)error
{
	(void)descriptor; (void)options;
	if (reflection != NULL) *reflection = nil;
	if (error != NULL) *error = az_fe_make_error(MTLLibraryErrorDomain, MTLLibraryErrorUnsupported, @"tile shaders are not supported");
	return nil;
}

- (id<MTLRenderPipelineState>)newRenderPipelineStateWithTileDescriptor:(id)descriptor error:(NSError **)error
{
	return [self newRenderPipelineStateWithTileDescriptor:descriptor options:MTLPipelineOptionNone reflection:NULL error:error];
}

- (void)newRenderPipelineStateWithTileDescriptor:(id)descriptor
                                         options:(MTLPipelineOption)options
                               completionHandler:(MTLNewRenderPipelineStateWithReflectionCompletionHandler)completionHandler
{
	NSError *err = nil;
	MTLAutoreleasedRenderPipelineReflection refl = nil;
	id<MTLRenderPipelineState> pso = [self newRenderPipelineStateWithTileDescriptor:descriptor options:options reflection:&refl error:&err];
	if (completionHandler != nil) completionHandler(pso, refl, err);
	[pso release];
}

- (void)newRenderPipelineStateWithTileDescriptor:(id)descriptor
                               completionHandler:(MTLNewRenderPipelineStateCompletionHandler)completionHandler
{
	NSError *err = nil;
	id<MTLRenderPipelineState> pso = [self newRenderPipelineStateWithTileDescriptor:descriptor error:&err];
	if (completionHandler != nil) completionHandler(pso, err);
	[pso release];
}

- (id<MTLRenderPipelineState>)newRenderPipelineStateWithMeshDescriptor:(id)descriptor
                                                               options:(MTLPipelineOption)options
                                                            reflection:(MTLAutoreleasedRenderPipelineReflection *)reflection
                                                                 error:(NSError **)error
{
	(void)descriptor; (void)options;
	if (reflection != NULL) *reflection = nil;
	if (error != NULL) *error = az_fe_make_error(MTLLibraryErrorDomain, MTLLibraryErrorUnsupported, @"mesh shaders are not supported");
	return nil;
}

- (id<MTLRenderPipelineState>)newRenderPipelineStateWithMeshDescriptor:(id)descriptor error:(NSError **)error
{
	return [self newRenderPipelineStateWithMeshDescriptor:descriptor options:MTLPipelineOptionNone reflection:NULL error:error];
}

- (void)newRenderPipelineStateWithMeshDescriptor:(id)descriptor
                                         options:(MTLPipelineOption)options
                               completionHandler:(MTLNewRenderPipelineStateWithReflectionCompletionHandler)completionHandler
{
	NSError *err = nil;
	MTLAutoreleasedRenderPipelineReflection refl = nil;
	id<MTLRenderPipelineState> pso = [self newRenderPipelineStateWithMeshDescriptor:descriptor options:options reflection:&refl error:&err];
	if (completionHandler != nil) completionHandler(pso, refl, err);
	[pso release];
}

- (void)newRenderPipelineStateWithMeshDescriptor:(id)descriptor
                               completionHandler:(MTLNewRenderPipelineStateCompletionHandler)completionHandler
{
	NSError *err = nil;
	id<MTLRenderPipelineState> pso = [self newRenderPipelineStateWithMeshDescriptor:descriptor error:&err];
	if (completionHandler != nil) completionHandler(pso, err);
	[pso release];
}

- (id<MTLHeap>)newHeapWithDescriptor:(MTLHeapDescriptor *)descriptor
{
	(void)descriptor;
	AZ_FE_ONCE("AZMetalDevice newHeapWithDescriptor: not supported, returning nil");
	return nil;
}

- (id<MTLArgumentEncoder>)newArgumentEncoderWithArguments:(NSArray *)arguments
{
	(void)arguments;
	AZ_FE_ONCE("AZMetalDevice newArgumentEncoderWithArguments: not supported, returning nil");
	return nil;
}

- (id<MTLComputePipelineState>)newComputePipelineStateWithFunction:(id<MTLFunction>)computeFunction
                                                           options:(MTLPipelineOption)options
                                                        reflection:(MTLAutoreleasedComputePipelineReflection *)reflection
                                                             error:(NSError **)error
{
	MTLComputePipelineDescriptor *desc = [[MTLComputePipelineDescriptor alloc] init];
	[desc setComputeFunction:computeFunction];
	id<MTLComputePipelineState> pso = [self newComputePipelineStateWithDescriptor:desc options:options reflection:reflection error:error];
	[desc release];
	return pso;
}

- (id<MTLComputePipelineState>)newComputePipelineStateWithFunction:(id<MTLFunction>)computeFunction error:(NSError **)error
{
	return [self newComputePipelineStateWithFunction:computeFunction options:MTLPipelineOptionNone reflection:NULL error:error];
}

- (void)newComputePipelineStateWithFunction:(id<MTLFunction>)computeFunction
                          completionHandler:(MTLNewComputePipelineStateCompletionHandler)completionHandler
{
	if (completionHandler == nil) {
		return;
	}
	MTLComputePipelineDescriptor *desc = [[MTLComputePipelineDescriptor alloc] init];
	[desc setComputeFunction:computeFunction];
	MTLNewComputePipelineStateCompletionHandler cb = [completionHandler copy];
	[self retain];
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
		@autoreleasepool {
			NSError *err = nil;
			id<MTLComputePipelineState> pso =
			    [self newComputePipelineStateWithDescriptor:desc options:MTLPipelineOptionNone reflection:NULL error:&err];
			cb(pso, err);
			[pso release];
		}
		[cb release];
		[desc release];
		[self release];
	});
}

- (void)newComputePipelineStateWithFunction:(id<MTLFunction>)computeFunction
                                    options:(MTLPipelineOption)options
                          completionHandler:(MTLNewComputePipelineStateWithReflectionCompletionHandler)completionHandler
{
	MTLComputePipelineDescriptor *desc = [[MTLComputePipelineDescriptor alloc] init];
	[desc setComputeFunction:computeFunction];
	[self newComputePipelineStateWithDescriptor:desc options:options completionHandler:completionHandler];
	[desc release];
}

- (void)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)descriptor
                                      options:(MTLPipelineOption)options
                            completionHandler:(MTLNewComputePipelineStateWithReflectionCompletionHandler)completionHandler
{
	if (completionHandler == nil) {
		return;
	}
	MTLComputePipelineDescriptor *copy = [descriptor copy];
	MTLNewComputePipelineStateWithReflectionCompletionHandler cb = [completionHandler copy];
	[self retain];
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
		@autoreleasepool {
			NSError *err = nil;
			MTLAutoreleasedComputePipelineReflection refl = nil;
			id<MTLComputePipelineState> pso =
			    [self newComputePipelineStateWithDescriptor:copy options:options reflection:&refl error:&err];
			cb(pso, refl, err);
			[pso release];
		}
		[cb release];
		[copy release];
		[self release];
	});
}

/* ---- Sync 原语工厂 ---- */

- (id<MTLFence>)newFence
{
	if (_dev == NULL) {
		return nil;
	}
	az_fence_t *f = az_fence_create(_dev);
	if (f == NULL) {
		return nil;
	}
	return [[AZMetalFence alloc] initWithDevice:self handle:f];
}

- (id<MTLEvent>)newEvent
{
	if (_dev == NULL) {
		return nil;
	}
	az_event_t *e = az_event_create(_dev, false);
	if (e == NULL) {
		return nil;
	}
	return [[AZMetalEvent alloc] initWithDevice:self handle:e];
}

- (id<MTLSharedEvent>)newSharedEvent
{
	if (_dev == NULL) {
		return nil;
	}
	az_event_t *e = az_event_create(_dev, true);
	if (e == NULL) {
		return nil;
	}
	return [[AZMetalSharedEvent alloc] initWithDevice:self handle:e];
}

- (id<MTLSharedEvent>)newSharedEventWithHandle:(MTLSharedEventHandle *)sharedEventHandle
{
	(void)sharedEventHandle;
	return [self newSharedEvent];
}

/* ---- CoreAnimation / RenderBox PipelineLibrary 适配 ----
 * Apple 预编译 .pipelinelib 内含 AGX 机器码并会生成不兼容的内部 _MTLFunction；
 * sysroot_r231 原生自带完整 AIR bitcode 的 QuartzCore/RenderBox default.metallib，
 * 返回 nil + NSError 让 QuartzCore 与 RenderBox 干净走标准 default.metallib -> AZMetalLibrary -> 离线 .azsc 缓存！ */

- (id)newPipelineLibraryWithFilePath:(NSString *)filepath error:(NSError **)error
{
	if (error != NULL) {
		*error = az_fe_make_error(MTLLibraryErrorDomain, MTLLibraryErrorUnsupported,
		    [NSString stringWithFormat:@"no precompiled pipeline library on AdrenoZero-Metal: %@",
		        filepath != nil ? [filepath lastPathComponent] : @"(nil)"]);
	}
	return nil;
}

AZ_FE_SAFE_FORWARDING

@end

id
az_metal_device_open(az_io_service_t accelerator_port)
{
	return [[AZMetalDevice alloc] initWithAcceleratorPort:accelerator_port];
}
