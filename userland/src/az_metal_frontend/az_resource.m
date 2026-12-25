/*
 * AdrenoZero-Metal 资源与不可变状态 MRC ObjC 壳层 (az_resource.m)
 *
 * 实现：
 *   - AZMetalBuffer      (<MTLBuffer>, <MTLResourceSPI>)
 *   - AZMetalTexture     (<MTLTexture>, <MTLTextureSPI>, <MTLTextureImplementation>, <MTLResourceSPI>)
 *   - AZMetalSampler     (_MTLSamplerState, <MTLSamplerState>)
 *   - AZMetalDepthStencil (<MTLDepthStencilState>)
 *   - AZMetalTextureLayout (ASTC/ETC2 线性紧凑纹理布局，适配 ImageIO ASTCTwiddler)
 *
 * 重点：单/双平面 NV12 ('420v'/'420f') 及 'b3a8' IOSurface 零拷贝元数据提取，
 * 全程 MRC 零锁热路径查询、无冗余 sys_dcache_flush（依赖 SM8550 coh=1 硬件一致性）。
 */
#include "az_frontend_internal.h"

#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>

Class g_az_cls_buffer = Nil;
Class g_az_cls_texture = Nil;
Class g_az_cls_sampler = Nil;
Class g_az_cls_ds = Nil;

static bool az_compressed_block_info(MTLPixelFormat fmt, uint32_t *bw, uint32_t *bh, uint32_t *bytes);

/* The scene harness uses mach_absolute_time. CLOCK_UPTIME_RAW is the same
 * uptime domain, unlike wall time; emit only sparse samples, outside the copy. */
static uint64_t az_yuv_uptime_us(void)
{
	struct timespec t;
	if (clock_gettime(CLOCK_UPTIME_RAW, &t) != 0) return 0;
	return (uint64_t)t.tv_sec * 1000000u + (uint64_t)t.tv_nsec / 1000u;
}

/* ---- IOSurface 释放回调（GPU 最后一个引用归零时释放） ---- */
static void
az_iosurface_release_trampoline(void *ctx, void *ptr, uint64_t length)
{
	(void)ptr;
	(void)length;
	if (ctx != NULL) {
		CFRelease((IOSurfaceRef)ctx);
	}
}

/* ---- 私有描述符属性安全读取 ---- */
static uint8_t
az_read_tex_rotation(id descriptor)
{
	SEL sel = sel_registerName("rotation");
	if (descriptor != nil && [descriptor respondsToSelector:sel]) {
		NSUInteger r = ((NSUInteger (*)(id, SEL))objc_msgSend)(descriptor, sel);
		return r <= 3u ? (uint8_t)r : 0u;
	}
	return 0u;
}

static uint8_t
az_read_tex_bool(id descriptor, const char *selName)
{
	SEL sel = sel_registerName(selName);
	if (descriptor != nil && [descriptor respondsToSelector:sel]) {
		return ((BOOL (*)(id, SEL))objc_msgSend)(descriptor, sel) ? 1u : 0u;
	}
	return 0u;
}

void
az_fe_fill_tex_desc(MTLTextureDescriptor *d, az_tex_desc_t *out)
{
	memset(out, 0, sizeof(*out));
	if (d == nil) {
		return;
	}
	out->texture_type = (uint32_t)[d textureType];
	out->pixel_format = (uint32_t)[d pixelFormat];
	out->width = (uint32_t)[d width];
	out->height = (uint32_t)[d height];
	out->depth = (uint32_t)([d depth] > 0 ? [d depth] : 1);
	out->mipmap_levels = (uint32_t)([d mipmapLevelCount] > 0 ? [d mipmapLevelCount] : 1);
	out->sample_count = (uint32_t)([d sampleCount] > 0 ? [d sampleCount] : 1);
	out->array_length = (uint32_t)([d arrayLength] > 0 ? [d arrayLength] : 1);
	out->usage = (uint32_t)[d usage];
	out->resource_options = (uint32_t)[d resourceOptions];
	out->rotation = az_read_tex_rotation(d);
	out->framebuffer_only = az_read_tex_bool(d, "framebufferOnly");
	out->is_drawable = az_read_tex_bool(d, "isDrawable");

	MTLTextureSwizzleChannels sw = [d swizzle];
	if (sw.red != MTLTextureSwizzleRed || sw.green != MTLTextureSwizzleGreen ||
	    sw.blue != MTLTextureSwizzleBlue || sw.alpha != MTLTextureSwizzleAlpha) {
		out->has_swizzle = 1u;
		out->swizzle_rgba[0] = (uint8_t)sw.red;
		out->swizzle_rgba[1] = (uint8_t)sw.green;
		out->swizzle_rgba[2] = (uint8_t)sw.blue;
		out->swizzle_rgba[3] = (uint8_t)sw.alpha;
	}
}

bool
az_fe_fill_iosurface_desc(IOSurfaceRef surface, NSUInteger plane, az_iosurface_desc_t *out)
{
	memset(out, 0, sizeof(*out));
	if (surface == NULL) {
		return false;
	}
	const size_t planes = IOSurfaceGetPlaneCount(surface);
	if (planes > 0u ? (plane >= planes) : (plane != 0u)) {
		return false;
	}

	az_iosurf_raw_query_t q;
	memset(&q, 0, sizeof(q));
	q.surface_id = IOSurfaceGetID(surface);
	q.fourcc = (uint32_t)IOSurfaceGetPixelFormat(surface);
	q.plane_count = (uint32_t)planes;
	q.full_width = (uint32_t)IOSurfaceGetWidth(surface);
	q.full_height = (uint32_t)IOSurfaceGetHeight(surface);
	q.full_bytes_per_row = (uint32_t)IOSurfaceGetBytesPerRow(surface);
	q.alloc_size = (uint64_t)IOSurfaceGetAllocSize(surface);
	q.base_cpu = IOSurfaceGetBaseAddress(surface);
	for (uint32_t p = 0u; p < AZ_MAX_IOSURFACE_PLANES; p++) {
		q.planes[p].rel_offset = UINT64_MAX;
	}

	if (planes > 0u) {
		size_t n = planes < AZ_MAX_IOSURFACE_PLANES ? planes : AZ_MAX_IOSURFACE_PLANES;
		uintptr_t base = (uintptr_t)q.base_cpu;
		for (size_t p = 0u; p < n; p++) {
			q.planes[p].width = (uint32_t)IOSurfaceGetWidthOfPlane(surface, p);
			q.planes[p].height = (uint32_t)IOSurfaceGetHeightOfPlane(surface, p);
			q.planes[p].bytes_per_row = (uint32_t)IOSurfaceGetBytesPerRowOfPlane(surface, p);
			void *pptr = IOSurfaceGetBaseAddressOfPlane(surface, p);
			if (q.base_cpu != NULL && pptr != NULL && (uintptr_t)pptr >= base) {
				q.planes[p].rel_offset = (uint64_t)((uintptr_t)pptr - base);
			}
		}
	}

	if (!az_cmd_resolve_iosurface_plane(&q, (uint32_t)plane, out)) {
		az_fe_log("az_fe_fill_iosurface_desc failed: id=%u fourcc=%#x planes=%zu req_plane=%lu %ux%u alloc=%llu",
		    q.surface_id, q.fourcc, planes, (unsigned long)plane,
		    q.full_width, q.full_height, (unsigned long long)q.alloc_size);
		return false;
	}

	/* 后端持有期间保活 IOSurface，避免仍在飞的 GPU 命令读到已回收表面 */
	CFRetain(surface);
	out->release_fn = az_iosurface_release_trampoline;
	out->release_ctx = (void *)surface;
	return true;
}

void
az_fe_fill_sampler_desc(MTLSamplerDescriptor *d, az_samp_desc_t *out, bool *outValid)
{
	memset(out, 0, sizeof(*out));
	if (outValid != NULL) {
		*outValid = false;
	}
	if (d == nil || ![d isKindOfClass:[MTLSamplerDescriptor class]]) {
		return;
	}
	NSUInteger minF = [d minFilter];
	NSUInteger magF = [d magFilter];
	NSUInteger mipF = [d mipFilter];
	NSUInteger sA = [d sAddressMode];
	NSUInteger tA = [d tAddressMode];
	NSUInteger rA = [d rAddressMode];
	NSUInteger border = 0u;
	if ([d respondsToSelector:@selector(borderColor)]) {
		border = ((NSUInteger (*)(id, SEL))objc_msgSend)(d, @selector(borderColor));
	}
	NSUInteger cmp = [d compareFunction];

	/* 提前校验合法范围，防止 Apple _MTLSamplerState initWithDevice:samplerDescriptor: 触发 _MTLReportFailure abort */
	if (minF > 1u || magF > 1u || mipF > 2u || sA > 6u || tA > 6u || rA > 6u || border > 3u || cmp > 7u) {
		return;
	}

	out->min_filter = (uint32_t)minF;
	out->mag_filter = (uint32_t)magF;
	out->mip_filter = (uint32_t)mipF;
	out->s_address = (uint32_t)sA;
	out->t_address = (uint32_t)tA;
	out->r_address = (uint32_t)rA;
	out->border_color = (uint32_t)border;
	out->compare_function = (uint32_t)cmp;
	out->max_anisotropy = (uint32_t)([d maxAnisotropy] > 0 ? [d maxAnisotropy] : 1);
	out->normalized_coords = [d normalizedCoordinates] ? 1u : 0u;
	out->lod_average = [d lodAverage] ? 1u : 0u;
	out->lod_min_clamp = [d lodMinClamp];
	out->lod_max_clamp = [d lodMaxClamp];
	if (outValid != NULL) {
		*outValid = true;
	}
}

static void
az_fill_stencil_face(MTLStencilDescriptor *s, az_stencil_face_desc_t *out, uint8_t *outEnabled)
{
	if (s == nil) {
		out->compare_fn = (uint32_t)MTLCompareFunctionAlways;
		out->stencil_fail_op = (uint32_t)MTLStencilOperationKeep;
		out->depth_fail_op = (uint32_t)MTLStencilOperationKeep;
		out->depth_stencil_pass_op = (uint32_t)MTLStencilOperationKeep;
		out->read_mask = 0xffu;
		out->write_mask = 0xffu;
		*outEnabled = 0u;
		return;
	}
	out->compare_fn = (uint32_t)[s stencilCompareFunction];
	out->stencil_fail_op = (uint32_t)[s stencilFailureOperation];
	out->depth_fail_op = (uint32_t)[s depthFailureOperation];
	out->depth_stencil_pass_op = (uint32_t)[s depthStencilPassOperation];
	out->read_mask = [s readMask];
	out->write_mask = [s writeMask];
	*outEnabled = (out->compare_fn != (uint32_t)MTLCompareFunctionAlways ||
	    out->stencil_fail_op != (uint32_t)MTLStencilOperationKeep ||
	    out->depth_fail_op != (uint32_t)MTLStencilOperationKeep ||
	    out->depth_stencil_pass_op != (uint32_t)MTLStencilOperationKeep) ? 1u : 0u;
}

void
az_fe_fill_ds_desc(MTLDepthStencilDescriptor *d, az_ds_desc_t *out)
{
	memset(out, 0, sizeof(*out));
	if (d == nil) {
		out->depth_compare_fn = (uint32_t)MTLCompareFunctionAlways;
		return;
	}
	out->depth_compare_fn = (uint32_t)[d depthCompareFunction];
	out->depth_write_enabled = [d isDepthWriteEnabled] ? 1u : 0u;
	az_fill_stencil_face([d frontFaceStencil], &out->front_stencil, &out->has_front_stencil);
	az_fill_stencil_face([d backFaceStencil], &out->back_stencil, &out->has_back_stencil);
}

/* ============================================================================
 * AZMetalBuffer
 * ============================================================================ */

@implementation AZMetalBuffer

+ (void)initialize
{
	if (self == [AZMetalBuffer class]) {
		g_az_cls_buffer = self;
		az_fe_adopt_protocol(self, @protocol(MTLBuffer), "MTLBuffer");
		az_fe_adopt_protocol(self, objc_getProtocol("MTLBufferSPI"), "MTLBufferSPI");
		az_fe_adopt_protocol(self, objc_getProtocol("MTLResourceSPI"), "MTLResourceSPI");
	}
}

- (instancetype)initWithDevice:(AZMetalDevice *)device handle:(az_buf_t *)handle
                       options:(MTLResourceOptions)options wrappedPtr:(void *)wrapped
{
	self = [super init];
	if (self != nil) {
		_device = [device retain];
		_handle = handle;
		_options = options;
		_wrappedPtr = wrapped;
		_uniqueID = az_fe_next_resource_id();
	}
	return self;
}

- (void)azSetNoCopyDeallocator:(void (^)(void *pointer, NSUInteger length))deallocator
                       pointer:(void *)pointer length:(NSUInteger)length
{
	if (_nocopyDeallocator != nil) {
		[_nocopyDeallocator release];
		_nocopyDeallocator = nil;
	}
	_wrappedPtr = pointer;
	_nocopyLen = length;
	if (deallocator != nil) {
		_nocopyDeallocator = [deallocator copy];
	}
}

- (void)dealloc
{
	if (_handle != NULL) {
		az_buf_release(_handle);
		_handle = NULL;
	}
	if (_nocopyDeallocator != nil) {
		void (^blk)(void *, NSUInteger) = _nocopyDeallocator;
		void *ptr = _wrappedPtr;
		NSUInteger len = _nocopyLen;
		_nocopyDeallocator = nil;
		_wrappedPtr = NULL;
		_nocopyLen = 0u;
		blk(ptr, len);
		[blk release];
	}
	[_device release];
	[super dealloc];
}

- (id<MTLDevice>)device { return (id<MTLDevice>)_device; }
- (NSUInteger)length { return _handle != NULL ? (NSUInteger)az_buf_length(_handle) : 0u; }
- (void *)contents { return _handle != NULL ? az_buf_contents(_handle) : NULL; }
- (uint64_t)gpuAddress { return _handle != NULL ? az_buf_gpu_address(_handle) : 0ULL; }
- (NSUInteger)allocatedSize { return [self length]; }
- (MTLResourceOptions)resourceOptions { return _options; }
- (MTLResourceOptions)unfilteredResourceOptions { return _options; }
- (MTLStorageMode)storageMode { return (MTLStorageMode)((_options & MTLResourceStorageModeMask) >> MTLResourceStorageModeShift); }
- (MTLCPUCacheMode)cpuCacheMode { return (MTLCPUCacheMode)((_options & MTLResourceCPUCacheModeMask) >> MTLResourceCPUCacheModeShift); }
- (MTLHazardTrackingMode)hazardTrackingMode { return (MTLHazardTrackingMode)((_options & MTLResourceHazardTrackingModeMask) >> MTLResourceHazardTrackingModeShift); }
- (id<MTLHeap>)heap { return nil; }
- (NSUInteger)heapOffset { return 0u; }
- (BOOL)isAliasable { return NO; }
- (BOOL)isComplete { return YES; }
- (void)waitUntilComplete {}
- (void)didModifyRange:(NSRange)range { (void)range; }
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state { return state == MTLPurgeableStateKeepCurrent ? MTLPurgeableStateNonVolatile : state; }
- (IOSurfaceRef)iosurface { return NULL; }
- (uint64_t)protectionOptions { return 0ULL; }
- (uint64_t)uniqueIdentifier { return _uniqueID; }
- (int)setOwnerWithIdentity:(unsigned)identity { (void)identity; return 46; }
- (void)setResponsibleProcess:(int)pid { (void)pid; }
- (void)addDebugMarker:(NSString *)marker range:(NSRange)range { (void)marker; (void)range; }
- (void)removeAllDebugMarkers {}

- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)descriptor
                                    offset:(NSUInteger)offset
                               bytesPerRow:(NSUInteger)bytesPerRow
{
	if (_handle == NULL || descriptor == nil) {
		return nil;
	}
	az_tex_desc_t desc;
	az_fe_fill_tex_desc(descriptor, &desc);
	az_tex_t *th = az_tex_create_from_buffer(_handle, &desc, (uint64_t)offset, (uint32_t)bytesPerRow);
	if (th == NULL) {
		az_fe_log("buffer newTextureWithDescriptor failed (fmt=%u %ux%u off=%lu bpr=%lu): %s\n",
		    desc.pixel_format, desc.width, desc.height, (unsigned long)offset, (unsigned long)bytesPerRow,
		    az_last_error());
		return nil;
	}
	az_tex_get_desc(th, &desc);
	AZMetalTexture *tex = [[AZMetalTexture alloc] initWithDevice:_device handle:th desc:&desc];
	if (tex == nil) {
		az_tex_release(th);
		return nil;
	}
	[tex azAttachBuffer:self offset:offset bytesPerRow:bytesPerRow];
	return (id<MTLTexture>)tex;
}

- (id<MTLTexture>)newLinearTextureWithDescriptor:(MTLTextureDescriptor *)descriptor
                                          offset:(NSUInteger)offset
                                     bytesPerRow:(NSUInteger)bytesPerRow
                                   bytesPerImage:(NSUInteger)bytesPerImage
{
	(void)bytesPerImage;
	return [self newTextureWithDescriptor:descriptor offset:offset bytesPerRow:bytesPerRow];
}

AZ_FE_SAFE_FORWARDING

@end

/* ============================================================================
 * AZMetalTexture
 * ============================================================================ */

@implementation AZMetalTexture

+ (void)initialize
{
	if (self == [AZMetalTexture class]) {
		g_az_cls_texture = self;
		az_fe_adopt_protocol(self, @protocol(MTLTexture), "MTLTexture");
		az_fe_adopt_protocol(self, objc_getProtocol("MTLTextureSPI"), "MTLTextureSPI");
		az_fe_adopt_protocol(self, objc_getProtocol("MTLTextureImplementation"), "MTLTextureImplementation");
		az_fe_adopt_protocol(self, objc_getProtocol("MTLResourceSPI"), "MTLResourceSPI");
	}
}

static uint32_t
az_linear_pixel_bpp(uint32_t mtl_fmt)
{
	switch (mtl_fmt) {
	case 1u:  /* A8Unorm */
	case 10u: case 11u: case 12u: case 13u: case 14u: /* R8* */
	case 253u: /* Stencil8 */
		return 1u;
	case 20u: case 22u: case 23u: case 24u: case 25u: /* R16* */
	case 30u: case 31u: case 32u: case 33u: case 34u: /* RG8* */
	case 40u: case 41u: case 42u: case 43u:           /* 16-bit packed */
	case 250u: /* Depth16Unorm */
		return 2u;
	case 103u: case 104u: case 105u: /* RG32* */
	case 110u: case 112u: case 113u: case 114u: case 115u: /* RGBA16* */
		return 8u;
	case 123u: case 124u: case 125u: /* RGBA32* */
		return 16u;
	default:
		return 4u;
	}
}

static bool
az_iosurf_plane_geom(IOSurfaceRef surf, NSUInteger plane,
    uint8_t **out_ptr, size_t *out_row_bytes, uint32_t *out_w, uint32_t *out_h)
{
	if (surf == NULL) {
		return false;
	}
	const size_t planes = IOSurfaceGetPlaneCount(surf);
	if (planes <= 1u && plane == 0u) {
		*out_ptr = (uint8_t *)IOSurfaceGetBaseAddress(surf);
		*out_row_bytes = IOSurfaceGetBytesPerRow(surf);
		*out_w = (uint32_t)IOSurfaceGetWidth(surf);
		*out_h = (uint32_t)IOSurfaceGetHeight(surf);
	} else if (plane < planes) {
		*out_ptr = (uint8_t *)IOSurfaceGetBaseAddressOfPlane(surf, plane);
		*out_row_bytes = IOSurfaceGetBytesPerRowOfPlane(surf, plane);
		*out_w = (uint32_t)IOSurfaceGetWidthOfPlane(surf, plane);
		*out_h = (uint32_t)IOSurfaceGetHeightOfPlane(surf, plane);
	} else {
		return false;
	}
	return (*out_ptr != NULL && *out_row_bytes > 0u && *out_w > 0u && *out_h > 0u);
}

- (instancetype)initWithDevice:(AZMetalDevice *)device handle:(az_tex_t *)handle desc:(const az_tex_desc_t *)desc
{
	self = [super init];
	if (self != nil) {
		_device = [device retain];
		_handle = handle;
		if (desc != NULL) {
			_desc = *desc;
		}
		_uniqueID = az_fe_next_resource_id();
		pthread_mutex_init(&_shadowLock, NULL);
	}
	return self;
}

- (void)azConfigureYCbCrSurface:(IOSurfaceRef)surface format:(MTLPixelFormat)fmt cached:(BOOL)cached seed:(uint32_t)seed ready:(BOOL)ready
{
	if (surface == NULL) {
		return;
	}
	_shadowMode = 2u;
	_shadowWritable = NO;
	_shadowCached = cached;
	_ycbcrFormat = (uint32_t)fmt;
	_ycbcrBT709 = 0u;
	CFTypeRef matrix = IOSurfaceCopyValue(surface, CFSTR("IOSurfaceYCbCrMatrix"));
	if (matrix != NULL) {
		if (CFGetTypeID(matrix) == CFStringGetTypeID() &&
		    CFStringFind((CFStringRef)matrix, CFSTR("709"), 0).location != kCFNotFound) {
			_ycbcrBT709 = 1u;
		}
		CFRelease(matrix);
	}
	/* '420v' (0x34323076) 为视频范围 (16..235)，其余 ('420f' 等) 为全范围 (0..255) */
	_ycbcrFullRange = (IOSurfaceGetPixelFormat(surface) != 0x34323076u) ? 1u : 0u;
	__atomic_store_n(&_shadowSeed, seed, __ATOMIC_RELAXED);
	__atomic_store_n(&_shadowReady, ready, __ATOMIC_RELEASE);
}

- (void)azConfigureLinearShadowSurface:(IOSurfaceRef)surface plane:(NSUInteger)plane writable:(BOOL)writable
                                cached:(BOOL)cached seed:(uint32_t)seed ready:(BOOL)ready
{
	(void)surface;
	(void)plane;
	_shadowMode = 1u;
	_shadowWritable = writable;
	_shadowCached = cached;
	_ycbcrFormat = 0u;
	__atomic_store_n(&_shadowSeed, seed, __ATOMIC_RELAXED);
	__atomic_store_n(&_shadowReady, ready, __ATOMIC_RELEASE);
}

- (void)azMarkShadowWritable
{
	if (_rotationBacking) { [_rotationBacking azMarkShadowWritable]; return; }
	if (_parentTexture != nil) {
		[_parentTexture azMarkShadowWritable];
		return;
	}
	if (_shadowMode != 1u) {
		return;
	}
	pthread_mutex_lock(&_shadowLock);
	if (_shadowCached && _device != nil && _handle != NULL) {
		[_device azShadowCacheInvalidateHandle:_handle];
		_shadowCached = NO;
	}
	if (!_shadowWritable) {
		_shadowWritable = YES;
		/* 首次升级为可写 Shadow：强制触发一次快照刷新以建立 _shadowBase 供差分回写 */
		__atomic_store_n(&_shadowReady, NO, __ATOMIC_RELEASE);
	}
	pthread_mutex_unlock(&_shadowLock);
}

- (BOOL)azIsShadowWritable
{
	if (_rotationBacking) return [_rotationBacking azIsShadowWritable];
	if (_parentTexture != nil) {
		return [_parentTexture azIsShadowWritable];
	}
	return (_shadowMode == 1u && _shadowWritable) ? YES : NO;
}

- (void)azRefreshShadowIfNeeded
{
	if (_rotationBacking) { [_rotationBacking azRefreshShadowIfNeeded]; return; }
	if (_parentTexture != nil) {
		[_parentTexture azRefreshShadowIfNeeded];
		return;
	}
	if (_shadowMode == 0u || _iosurface == NULL || _handle == NULL) {
		return;
	}
	uint32_t seed = IOSurfaceGetSeed(_iosurface);
	if (__atomic_load_n(&_shadowReady, __ATOMIC_ACQUIRE) &&
	    __atomic_load_n(&_shadowSeed, __ATOMIC_RELAXED) == seed) {
		return;
	}
	pthread_mutex_lock(&_shadowLock);
	seed = IOSurfaceGetSeed(_iosurface);
	if (_shadowReady && _shadowSeed == seed) {
		pthread_mutex_unlock(&_shadowLock);
		return;
	}
	if (IOSurfaceLock(_iosurface, kIOSurfaceLockReadOnly, NULL) != 0) {
		pthread_mutex_unlock(&_shadowLock);
		return;
	}

	if (_shadowMode == 2u) {
		const uint32_t w = _desc.width;
		const uint32_t h = _desc.height;
		static uint32_t refresh_count;
		const uint32_t serial = __atomic_add_fetch(&refresh_count, 1u, __ATOMIC_RELAXED);
		const BOOL sample = (serial <= 3u || (serial & 127u) == 0u);
		const uint64_t start = sample ? az_yuv_uptime_us() : 0;
		const uint8_t *luma = (const uint8_t *)IOSurfaceGetBaseAddressOfPlane(_iosurface, 0u);
		const uint8_t *chroma = (const uint8_t *)IOSurfaceGetBaseAddressOfPlane(_iosurface, 1u);
		const size_t lumaRow = IOSurfaceGetBytesPerRowOfPlane(_iosurface, 0u);
		const size_t chromaRow = IOSurfaceGetBytesPerRowOfPlane(_iosurface, 1u);
		const uint32_t cw = (uint32_t)IOSurfaceGetWidthOfPlane(_iosurface, 1u);
		const uint32_t ch = (uint32_t)IOSurfaceGetHeightOfPlane(_iosurface, 1u);

		const BOOL bounds = w && h && w <= IOSurfaceGetWidthOfPlane(_iosurface, 0u) &&
		    h <= IOSurfaceGetHeightOfPlane(_iosurface, 0u) && (uint64_t)w * h <= SIZE_MAX / 4u;
		size_t rgbaBytes = bounds ? (size_t)w * h * 4u : 0;
		uint8_t *rgba = (rgbaBytes > 0u && luma != NULL && chroma != NULL && cw > 0u && ch > 0u) ?
		    (uint8_t *)malloc(rgbaBytes) : NULL;
		bool ok = false;
		if (rgba != NULL) {
			ok = az_cmd_convert_ycbcr420_to_rgba8(_ycbcrFormat, _ycbcrBT709, _ycbcrFullRange,
			    w, h, luma, lumaRow, chroma, chromaRow, cw, ch, rgba);
		}
		IOSurfaceUnlock(_iosurface, kIOSurfaceLockReadOnly, NULL);
		const uint64_t converted = sample ? az_yuv_uptime_us() : 0;
		bool uploaded = false;
		if (ok) {
			az_region_3d_t reg = { 0u, 0u, 0u, w, h, 1u };
			if (az_tex_replace_region(_handle, &reg, 0u, 0u, rgba, (uint64_t)w * 4u, (uint64_t)rgbaBytes) == 0) {
				uploaded = true;
				__atomic_store_n(&_shadowSeed, seed, __ATOMIC_RELAXED);
				__atomic_store_n(&_shadowReady, YES, __ATOMIC_RELEASE);
				if (_shadowCached && _device != nil) {
					[_device azShadowCacheUpdateSeed:_handle seed:seed];
				}
			}
		}
		free(rgba);
		if (sample) {
			const uint64_t end = az_yuv_uptime_us();
			if (start && converted >= start && end >= converted)
				az_fe_log("[az-yuv] n=%u %ux%u at=%llu convert_us=%llu upload_us=%llu ok=%u",
				    serial, w, h, (unsigned long long)start, (unsigned long long)(converted-start),
				    (unsigned long long)(end-converted), (unsigned)uploaded);
		}
	} else if (_shadowMode == 1u) {
		uint8_t *surfPtr = NULL;
		size_t surfRow = 0u;
		uint32_t surfW = 0u, surfH = 0u;
		bool geomOk = az_iosurf_plane_geom(_iosurface, _iosurfacePlane, &surfPtr, &surfRow, &surfW, &surfH);
		uint32_t w = (_desc.width > 0u && _desc.width <= surfW) ? _desc.width : surfW;
		uint32_t h = (_desc.height > 0u && _desc.height <= surfH) ? _desc.height : surfH;
		size_t widthBytes = (size_t)w * az_linear_pixel_bpp(_desc.pixel_format);
		size_t copyBytes = (geomOk && w && h && widthBytes && widthBytes <= surfRow &&
		    surfRow <= SIZE_MAX / h) ? (h - 1u) * surfRow + widthBytes : 0u;
		uint8_t *snap = (copyBytes > 0u) ? (uint8_t *)malloc(copyBytes) : NULL;
		if (snap != NULL) {
			memcpy(snap, surfPtr, copyBytes);
		}
		IOSurfaceUnlock(_iosurface, kIOSurfaceLockReadOnly, NULL);

		if (snap != NULL && w > 0u && h > 0u) {
			az_region_3d_t reg = { 0u, 0u, 0u, w, h, 1u };
			if (az_tex_replace_region(_handle, &reg, 0u, 0u, snap, (uint64_t)surfRow, (uint64_t)copyBytes) == 0) {
				if (_shadowWritable) {
					free(_shadowBase);
					_shadowBase = snap;
					_shadowBaseBytes = copyBytes;
					snap = NULL;
				}
				__atomic_store_n(&_shadowSeed, seed, __ATOMIC_RELAXED);
				__atomic_store_n(&_shadowReady, YES, __ATOMIC_RELEASE);
				if (_shadowCached && _device != nil) {
					[_device azShadowCacheUpdateSeed:_handle seed:seed];
				}
			}
		}
		free(snap);
	} else {
		IOSurfaceUnlock(_iosurface, kIOSurfaceLockReadOnly, NULL);
	}
	pthread_mutex_unlock(&_shadowLock);
}

- (void)azWriteBackShadow
{
	if (_rotationBacking) { [_rotationBacking azWriteBackShadow]; return; }
	if (_parentTexture != nil) {
		[_parentTexture azWriteBackShadow];
		return;
	}
	if (_shadowMode != 1u || !_shadowWritable || _iosurface == NULL || _handle == NULL) {
		return;
	}
	pthread_mutex_lock(&_shadowLock);
	const size_t planes = IOSurfaceGetPlaneCount(_iosurface);
	const size_t surfRow = (planes <= 1u && _iosurfacePlane == 0u) ?
	    IOSurfaceGetBytesPerRow(_iosurface) : IOSurfaceGetBytesPerRowOfPlane(_iosurface, _iosurfacePlane);
	const uint32_t surfW = (uint32_t)((planes <= 1u && _iosurfacePlane == 0u) ?
	    IOSurfaceGetWidth(_iosurface) : IOSurfaceGetWidthOfPlane(_iosurface, _iosurfacePlane));
	const uint32_t surfH = (uint32_t)((planes <= 1u && _iosurfacePlane == 0u) ?
	    IOSurfaceGetHeight(_iosurface) : IOSurfaceGetHeightOfPlane(_iosurface, _iosurfacePlane));
	const uint32_t w = (_desc.width > 0u && _desc.width <= surfW) ? _desc.width : surfW;
	const uint32_t h = (_desc.height > 0u && _desc.height <= surfH) ? _desc.height : surfH;
	const uint32_t bpp = az_linear_pixel_bpp(_desc.pixel_format);
	const uint32_t widthBytes = w * bpp;
	const size_t totalBytes = (h && surfRow <= SIZE_MAX / h && widthBytes <= surfRow) ?
	    (h - 1u) * surfRow + widthBytes : 0u;

	if (surfRow == 0u || w == 0u || h == 0u || widthBytes == 0u || widthBytes > surfRow || totalBytes == 0u) {
		pthread_mutex_unlock(&_shadowLock);
		return;
	}

	uint8_t *nowBuf = (uint8_t *)malloc(totalBytes);
	if (nowBuf == NULL) {
		pthread_mutex_unlock(&_shadowLock);
		return;
	}
	if (_shadowBase != NULL && _shadowBaseBytes == totalBytes) {
		memcpy(nowBuf, _shadowBase, totalBytes);
	} else {
		memset(nowBuf, 0, totalBytes);
	}

	az_region_3d_t reg = { 0u, 0u, 0u, w, h, 1u };
	if (az_tex_get_bytes(_handle, nowBuf, (uint64_t)surfRow, (uint64_t)totalBytes, &reg, 0u, 0u) != 0) {
		free(nowBuf);
		pthread_mutex_unlock(&_shadowLock);
		return;
	}

	if (IOSurfaceLock(_iosurface, 0, NULL) == 0) {
		uint8_t *surfPtr = NULL;
		size_t lockedRow = 0u;
		uint32_t lw = 0u, lh = 0u;
		if (az_iosurf_plane_geom(_iosurface, _iosurfacePlane, &surfPtr, &lockedRow, &lw, &lh) &&
		    lockedRow == surfRow && h <= lh) {
			const uint8_t *basePtr = (_shadowBase != NULL && _shadowBaseBytes == totalBytes) ? _shadowBase : NULL;
			(void)az_cmd_shadow_merge_diff(surfPtr, nowBuf, basePtr, widthBytes, h, lockedRow, surfRow);
		}
		IOSurfaceUnlock(_iosurface, 0, NULL);
		free(_shadowBase);
		_shadowBase = nowBuf;
		_shadowBaseBytes = totalBytes;
		__atomic_store_n(&_shadowSeed, IOSurfaceGetSeed(_iosurface), __ATOMIC_RELAXED);
		__atomic_store_n(&_shadowReady, YES, __ATOMIC_RELEASE);
	} else {
		free(nowBuf);
	}
	pthread_mutex_unlock(&_shadowLock);
}

- (void)azAttachIOSurface:(IOSurfaceRef)surface plane:(NSUInteger)plane countUse:(BOOL)countUse
{
	if (_iosurface != NULL) {
		if (_countedUse) {
			IOSurfaceDecrementUseCount(_iosurface);
			_countedUse = NO;
		}
		CFRelease(_iosurface);
		_iosurface = NULL;
	}
	if (surface != NULL) {
		_iosurface = (IOSurfaceRef)CFRetain(surface);
		_iosurfacePlane = plane;
		if (countUse) {
			IOSurfaceIncrementUseCount(_iosurface);
			_countedUse = YES;
		}
	}
}

- (void)azAttachBuffer:(AZMetalBuffer *)buffer offset:(NSUInteger)offset bytesPerRow:(NSUInteger)rowBytes
{
	if (_parentBuffer != buffer) {
		[buffer retain];
		[_parentBuffer release];
		_parentBuffer = buffer;
	}
	_bufferOffset = offset;
	_bufferRowBytes = rowBytes;
}

- (void)azAttachParentTexture:(AZMetalTexture *)parent baseLevel:(NSUInteger)baseLevel baseSlice:(NSUInteger)baseSlice
{
	if (_parentTexture != parent) {
		[parent retain];
		[_parentTexture release];
		_parentTexture = parent;
	}
	_parentBaseLevel = baseLevel;
	_parentBaseSlice = baseSlice;
}

- (void)dealloc
{
	if (_handle != NULL) {
		az_tex_release(_handle);
		_handle = NULL;
	}
	if (_iosurface != NULL) {
		if (_countedUse) {
			IOSurfaceDecrementUseCount(_iosurface);
		}
		CFRelease(_iosurface);
		_iosurface = NULL;
	}
	free(_shadowBase);
	_shadowBase = NULL;
	_shadowBaseBytes = 0u;
	[_parentBuffer release];
	[_parentTexture release];
	[_rotationBacking release];
	[_device release];
	pthread_mutex_destroy(&_shadowLock);
	[super dealloc];
}

- (id<MTLDevice>)device { return (id<MTLDevice>)_device; }
- (MTLTextureType)textureType { return (MTLTextureType)_desc.texture_type; }
- (MTLPixelFormat)pixelFormat { return (MTLPixelFormat)_desc.pixel_format; }
- (NSUInteger)width { return _desc.width; }
- (NSUInteger)height { return _desc.height; }
- (NSUInteger)depth { return _desc.depth; }
- (NSUInteger)mipmapLevelCount { return _desc.mipmap_levels; }
- (NSUInteger)sampleCount { return _desc.sample_count; }
- (NSUInteger)arrayLength { return _desc.array_length; }
- (MTLTextureUsage)usage { return (MTLTextureUsage)_desc.usage; }
- (MTLResourceOptions)resourceOptions { return (MTLResourceOptions)_desc.resource_options; }
- (MTLResourceOptions)unfilteredResourceOptions { return (MTLResourceOptions)_desc.resource_options; }
- (MTLStorageMode)storageMode { return (MTLStorageMode)((_desc.resource_options & MTLResourceStorageModeMask) >> MTLResourceStorageModeShift); }
- (MTLCPUCacheMode)cpuCacheMode { return (MTLCPUCacheMode)((_desc.resource_options & MTLResourceCPUCacheModeMask) >> MTLResourceCPUCacheModeShift); }
- (MTLHazardTrackingMode)hazardTrackingMode { return (MTLHazardTrackingMode)((_desc.resource_options & MTLResourceHazardTrackingModeMask) >> MTLResourceHazardTrackingModeShift); }
- (BOOL)isFramebufferOnly { return _desc.framebuffer_only != 0u; }
- (BOOL)isDrawable { return _desc.is_drawable != 0u; }
- (BOOL)allowGPUOptimizedContents { return YES; }
- (BOOL)isShareable { return _iosurface != NULL; }
- (BOOL)isComplete { return YES; }
- (BOOL)isSparse { return NO; }
- (BOOL)isCompressed
{
	uint32_t bw = 0u, bh = 0u, bytes = 0u;
	return az_compressed_block_info((MTLPixelFormat)_desc.pixel_format, &bw, &bh, &bytes) ? YES : NO;
}
- (NSInteger)compressionFeedback { return 0; }
- (NSInteger)compressionType { return 0; } /* MTLTextureCompressionTypeLossless=0 */
- (BOOL)isPurgeable { return NO; }
- (uint64_t)sparseSurfaceDefaultValue { return 0ULL; }
- (NSUInteger)firstMipmapInTail { return 0u; }
- (NSUInteger)tailSizeInBytes { return 0u; }
- (BOOL)iosurfaceReadOnly { return NO; }
- (unsigned)swizzleKey { return (unsigned)az_cmd_tex_swizzle_key(_desc.has_swizzle, _desc.swizzle_rgba); }
- (NSUInteger)numFaces
{
	return (_desc.texture_type == (uint32_t)MTLTextureTypeCube ||
	        _desc.texture_type == (uint32_t)MTLTextureTypeCubeArray) ? 6u : 1u;
}
- (id)newSharedTextureHandle
{
	AZ_FE_ONCE("AZMetalTexture newSharedTextureHandle requested (iosurface=%p); cross-process handle not exported, returning nil",
	    (void *)_iosurface);
	return nil;
}
- (void)waitUntilComplete {}
- (IOSurfaceRef)iosurface { return _iosurface; }
- (NSUInteger)iosurfacePlane { return _iosurfacePlane; }
- (NSUInteger)rotation { return _desc.rotation; }
- (id<MTLBuffer>)buffer { return _iosurface != NULL ? nil : (id<MTLBuffer>)_parentBuffer; }
- (NSUInteger)bufferOffset { return _bufferOffset; }
- (NSUInteger)bufferBytesPerRow { return _bufferRowBytes != 0u ? _bufferRowBytes : (_handle != NULL ? az_tex_bytes_per_row(_handle) : 0u); }
- (id<MTLTexture>)parentTexture { return (id<MTLTexture>)_parentTexture; }
- (id<MTLResource>)rootResource { return _parentTexture != nil ? [_parentTexture rootResource] : (id<MTLResource>)_parentBuffer; }
- (NSUInteger)parentRelativeLevel { return _parentBaseLevel; }
- (NSUInteger)parentRelativeSlice { return _parentBaseSlice; }
- (id<MTLHeap>)heap { return nil; }
- (NSUInteger)heapOffset { return 0u; }
- (BOOL)isAliasable { return NO; }
- (void)makeAliasable {}
- (BOOL)doesAliasResource:(id<MTLResource>)resource { (void)resource; return NO; }
- (BOOL)doesAliasAllResources:(const id<MTLResource> *)resources count:(NSUInteger)count { (void)resources; (void)count; return NO; }
- (BOOL)doesAliasAnyResources:(const id<MTLResource> *)resources count:(NSUInteger)count { (void)resources; (void)count; return NO; }
- (uint64_t)protectionOptions { return 0ULL; }
- (uint64_t)uniqueIdentifier { return _uniqueID; }
- (uint64_t)resourceIndex { return _uniqueID; }
- (uint64_t)gpuAddress { return _handle != NULL ? az_tex_gpu_resource_id(_handle) : 0ULL; }
- (uint64_t)gpuHandle { return _handle != NULL ? az_tex_gpu_resource_id(_handle) : 0ULL; }
- (MTLResourceID)gpuResourceID { MTLResourceID rid = { _handle != NULL ? az_tex_gpu_resource_id(_handle) : 0ULL }; return rid; }
- (NSUInteger)allocatedSize { return _handle != NULL ? (NSUInteger)az_tex_allocated_bytes(_handle) : 0u; }
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state { return state == MTLPurgeableStateKeepCurrent ? MTLPurgeableStateNonVolatile : state; }
- (int)setOwnerWithIdentity:(unsigned)identity { (void)identity; return 46; }
- (int)responsibleProcess { return 0; }
- (void)setResponsibleProcess:(int)pid { (void)pid; }
- (NSString *)formattedDescription:(NSUInteger)indent
{
	(void)indent;
	return [NSString stringWithFormat:@"<AZMetalTexture %p %ux%u fmt=%u sc=%u mips=%u iosurf=%p>",
	    (void *)self, _desc.width, _desc.height, _desc.pixel_format, _desc.sample_count,
	    _desc.mipmap_levels, (void *)_iosurface];
}

- (MTLTextureSwizzleChannels)swizzle
{
	if (_desc.has_swizzle != 0u) {
		return MTLTextureSwizzleChannelsMake(
		    (MTLTextureSwizzle)_desc.swizzle_rgba[0], (MTLTextureSwizzle)_desc.swizzle_rgba[1],
		    (MTLTextureSwizzle)_desc.swizzle_rgba[2], (MTLTextureSwizzle)_desc.swizzle_rgba[3]);
	}
	return MTLTextureSwizzleChannelsDefault;
}

- (void)replaceRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level slice:(NSUInteger)slice
            withBytes:(const void *)pixelBytes bytesPerRow:(NSUInteger)bytesPerRow bytesPerImage:(NSUInteger)bytesPerImage
{
	if (_handle == NULL || pixelBytes == NULL) {
		return;
	}
	BOOL isShadow = (_shadowMode != 0u || _parentTexture != nil) ? YES : NO;
	if (__builtin_expect(isShadow, 0)) {
		[self azMarkShadowWritable];
		[self azRefreshShadowIfNeeded];
	}
	az_region_3d_t r = {
		(uint32_t)region.origin.x, (uint32_t)region.origin.y, (uint32_t)region.origin.z,
		(uint32_t)region.size.width, (uint32_t)region.size.height, (uint32_t)region.size.depth
	};
	if (az_tex_replace_region(_handle, &r, (uint32_t)level, (uint32_t)slice, pixelBytes,
	    (uint64_t)bytesPerRow, (uint64_t)bytesPerImage) != 0) {
		AZ_FE_ONCE("replaceRegion failed (fmt=%u %ux%u lvl=%lu): %s\n",
		    _desc.pixel_format, _desc.width, _desc.height, (unsigned long)level, az_last_error());
	} else if (__builtin_expect(isShadow && [self azIsShadowWritable], 0)) {
		[self azWriteBackShadow];
	}
}

- (void)replaceRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level
            withBytes:(const void *)pixelBytes bytesPerRow:(NSUInteger)bytesPerRow
{
	[self replaceRegion:region mipmapLevel:level slice:0 withBytes:pixelBytes
	        bytesPerRow:bytesPerRow bytesPerImage:bytesPerRow * region.size.height];
}

- (void)getBytes:(void *)pixelBytes bytesPerRow:(NSUInteger)bytesPerRow bytesPerImage:(NSUInteger)bytesPerImage
      fromRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level slice:(NSUInteger)slice
{
	if (_handle == NULL || pixelBytes == NULL) {
		return;
	}
	if (__builtin_expect(_shadowMode != 0u || _parentTexture != nil, 0)) {
		[self azRefreshShadowIfNeeded];
	}
	az_region_3d_t r = {
		(uint32_t)region.origin.x, (uint32_t)region.origin.y, (uint32_t)region.origin.z,
		(uint32_t)region.size.width, (uint32_t)region.size.height, (uint32_t)region.size.depth
	};
	if (az_tex_get_bytes(_handle, pixelBytes, (uint64_t)bytesPerRow, (uint64_t)bytesPerImage,
	    &r, (uint32_t)level, (uint32_t)slice) != 0) {
		AZ_FE_ONCE("getBytes failed (fmt=%u %ux%u lvl=%lu): %s\n",
		    _desc.pixel_format, _desc.width, _desc.height, (unsigned long)level, az_last_error());
	}
}

- (void)getBytes:(void *)pixelBytes bytesPerRow:(NSUInteger)bytesPerRow
      fromRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level
{
	[self getBytes:pixelBytes bytesPerRow:bytesPerRow bytesPerImage:bytesPerRow * region.size.height
	    fromRegion:region mipmapLevel:level slice:0];
}

- (id<MTLTexture>)azMakeViewFormat:(MTLPixelFormat)pixelFormat type:(MTLTextureType)type
                            levels:(NSRange)levels slices:(NSRange)slices
                        hasSwizzle:(BOOL)hasSwizzle swizzle:(MTLTextureSwizzleChannels)sw
{
	if (_handle == NULL) {
		return nil;
	}
	uint8_t sw_arr[4] = { (uint8_t)sw.red, (uint8_t)sw.green, (uint8_t)sw.blue, (uint8_t)sw.alpha };
	az_tex_t *vh = az_tex_create_view(_handle, (uint32_t)pixelFormat, (uint32_t)type,
	    (uint32_t)levels.location, (uint32_t)levels.length, (uint32_t)slices.location, (uint32_t)slices.length,
	    hasSwizzle ? true : false, sw_arr);
	if (vh == NULL) {
		az_fe_log("newTextureView failed (fmt=%lu type=%lu): %s\n",
		    (unsigned long)pixelFormat, (unsigned long)type, az_last_error());
		return nil;
	}
	az_tex_desc_t vd;
	az_tex_get_desc(vh, &vd);
	AZMetalTexture *view = [[AZMetalTexture alloc] initWithDevice:_device handle:vh desc:&vd];
	if (view == nil) {
		az_tex_release(vh);
		return nil;
	}
	[view azAttachParentTexture:self baseLevel:levels.location baseSlice:slices.location];
	if (_iosurface != NULL) {
		[view azAttachIOSurface:_iosurface plane:_iosurfacePlane countUse:_countedUse];
	}
	if (_parentBuffer != nil) {
		[view azAttachBuffer:_parentBuffer offset:_bufferOffset bytesPerRow:_bufferRowBytes];
	}
	return (id<MTLTexture>)view;
}

- (id<MTLTexture>)newTextureViewWithPixelFormat:(MTLPixelFormat)pixelFormat
{
	return [self azMakeViewFormat:pixelFormat type:(MTLTextureType)_desc.texture_type
	                       levels:NSMakeRange(0, _desc.mipmap_levels)
	                       slices:NSMakeRange(0, _desc.array_length)
	                   hasSwizzle:NO swizzle:MTLTextureSwizzleChannelsDefault];
}

- (id<MTLTexture>)newTextureViewWithPixelFormat:(MTLPixelFormat)pixelFormat
                                    textureType:(MTLTextureType)textureType
                                         levels:(NSRange)levelRange
                                         slices:(NSRange)sliceRange
{
	return [self azMakeViewFormat:pixelFormat type:textureType levels:levelRange slices:sliceRange
	                   hasSwizzle:NO swizzle:MTLTextureSwizzleChannelsDefault];
}

- (id<MTLTexture>)newTextureViewWithPixelFormat:(MTLPixelFormat)pixelFormat
                                    textureType:(MTLTextureType)textureType
                                         levels:(NSRange)levelRange
                                         slices:(NSRange)sliceRange
                                        swizzle:(MTLTextureSwizzleChannels)swizzle
{
	return [self azMakeViewFormat:pixelFormat type:textureType levels:levelRange slices:sliceRange
	                   hasSwizzle:YES swizzle:swizzle];
}

AZ_FE_SAFE_FORWARDING

@end

/* ============================================================================
 * AZMetalSampler
 * ============================================================================ */

@implementation AZMetalSampler

+ (void)initialize
{
	if (self == [AZMetalSampler class]) {
		g_az_cls_sampler = self;
		az_fe_adopt_protocol(self, @protocol(MTLSamplerState), "MTLSamplerState");
		az_fe_adopt_protocol(self, objc_getProtocol("MTLSamplerStateSPI"), "MTLSamplerStateSPI");
	}
}

- (instancetype)initWithAZDevice:(AZMetalDevice *)device descriptor:(MTLSamplerDescriptor *)descriptor
                          handle:(az_samp_t *)handle rawDesc:(const az_samp_desc_t *)rawDesc
{
	self = [super initWithDevice:device samplerDescriptor:descriptor];
	if (self == nil) {
		if (handle != NULL) {
			az_samp_release(handle);
		}
		return nil;
	}
	_azDevice = [device retain];
	_azHandle = handle;
	_azUniqueID = az_fe_next_resource_id();
	if (rawDesc != NULL) {
		_azDesc = *rawDesc;
	}
	return self;
}

- (void)dealloc
{
	if (_azHandle != NULL) {
		az_samp_release(_azHandle);
		_azHandle = NULL;
	}
	[_azDevice release];
	[super dealloc];
}

- (uint64_t)uniqueIdentifier { return _azUniqueID; }

- (MTLResourceID)gpuResourceID
{
	MTLResourceID rid = { _azHandle != NULL ? az_samp_gpu_resource_id(_azHandle) : 0ULL };
	return rid;
}

AZ_FE_SAFE_FORWARDING

@end

/* ============================================================================
 * AZMetalDepthStencil
 * ============================================================================ */

@implementation AZMetalDepthStencil

+ (void)initialize
{
	if (self == [AZMetalDepthStencil class]) {
		g_az_cls_ds = self;
		az_fe_adopt_protocol(self, @protocol(MTLDepthStencilState), "MTLDepthStencilState");
	}
}

- (instancetype)initWithDevice:(AZMetalDevice *)device handle:(az_ds_t *)handle label:(NSString *)label
{
	self = [super init];
	if (self != nil) {
		_device = [device retain];
		_handle = handle;
		_label = [label copy];
	}
	return self;
}

- (void)dealloc
{
	if (_handle != NULL) {
		az_ds_release(_handle);
		_handle = NULL;
	}
	[_label release];
	[_device release];
	[super dealloc];
}

- (id<MTLDevice>)device { return (id<MTLDevice>)_device; }
- (NSString *)label { return _label; }
- (MTLResourceID)gpuResourceID { MTLResourceID rid = { (uint64_t)(uintptr_t)_handle }; return rid; }

AZ_FE_SAFE_FORWARDING_WITH_BASE("_MTLDepthStencilState")

@end

/* ============================================================================
 * AZMetalTextureLayout (ASTC / ETC2 线性紧凑块布局，支撑 ImageIO Asset Catalog)
 * ============================================================================ */

static bool
az_compressed_block_info(MTLPixelFormat fmt, uint32_t *bw, uint32_t *bh, uint32_t *bytes)
{
	switch ((uint32_t)fmt) {
	case 160: case 161: case 164: case 165:                     /* PVRTC 2BPP (8x4, 8B) */
		*bw = 8u; *bh = 4u; *bytes = 8u; return true;
	case 162: case 163: case 166: case 167:                     /* PVRTC 4BPP (4x4, 8B) */
	case 130: case 131: case 140: case 141:                     /* BC1_RGBA[_sRGB] / BC4_R[Unorm|Snorm] */
	case 170: case 172: case 180: case 181: case 182: case 183: /* EAC_R11 / ETC2_RGB8[A1] */
		*bw = 4u; *bh = 4u; *bytes = 8u; return true;
	case 132: case 133: case 134: case 135:                     /* BC2 / BC3 */
	case 142: case 143: case 150: case 151: case 152: case 153: /* BC5 / BC6H / BC7 */
	case 174: case 176: case 178: case 179:                     /* EAC_RG11 / EAC_RGBA8 */
	case 186: case 204: case 222:                               /* ASTC 4x4 */
		*bw = 4u; *bh = 4u; *bytes = 16u; return true;
	case 187: case 205: case 223: *bw = 5u; *bh = 4u; *bytes = 16u; return true;
	case 188: case 206: case 224: *bw = 5u; *bh = 5u; *bytes = 16u; return true;
	case 189: case 207: case 225: *bw = 6u; *bh = 5u; *bytes = 16u; return true;
	case 190: case 208: case 226: *bw = 6u; *bh = 6u; *bytes = 16u; return true;
	case 192: case 210: case 228: *bw = 8u; *bh = 5u; *bytes = 16u; return true;
	case 193: case 211: case 229: *bw = 8u; *bh = 6u; *bytes = 16u; return true;
	case 194: case 212: case 230: *bw = 8u; *bh = 8u; *bytes = 16u; return true;
	case 195: case 213: case 231: *bw = 10u; *bh = 5u; *bytes = 16u; return true;
	case 196: case 214: case 232: *bw = 10u; *bh = 6u; *bytes = 16u; return true;
	case 197: case 215: case 233: *bw = 10u; *bh = 8u; *bytes = 16u; return true;
	case 198: case 216: case 234: *bw = 10u; *bh = 10u; *bytes = 16u; return true;
	case 199: case 217: case 235: *bw = 12u; *bh = 10u; *bytes = 16u; return true;
	case 200: case 218: case 236: *bw = 12u; *bh = 12u; *bytes = 16u; return true;
	default:
		return false;
	}
}

typedef struct az_layout_watermark {
	uint64_t words[2];
} az_layout_watermark_t;

@interface AZMetalTextureLayout : NSObject {
@public
	uint32_t _bw, _bh, _blockBytes;
	uint32_t _width, _height, _depth, _levels, _slices;
	size_t   _chainBytes;
	size_t   _totalSize;
}
- (instancetype)initWithWidth:(uint32_t)w height:(uint32_t)h depth:(uint32_t)d
                       levels:(uint32_t)levels slices:(uint32_t)slices
                           bw:(uint32_t)bw bh:(uint32_t)bh bytes:(uint32_t)bytes;
@end

@implementation AZMetalTextureLayout

static inline uint32_t az_tl_dim(uint32_t base, uint32_t level)
{
	uint32_t v = (level < 31u) ? (base >> level) : 1u;
	return v > 0u ? v : 1u;
}

- (size_t)azRowBytesForLevel:(uint32_t)level
{
	uint32_t lw = az_tl_dim(_width, level);
	return (size_t)((lw + _bw - 1u) / _bw) * (size_t)_blockBytes;
}

- (size_t)azImageBytesForLevel:(uint32_t)level
{
	uint32_t lh = az_tl_dim(_height, level);
	return [self azRowBytesForLevel:level] * (size_t)((lh + _bh - 1u) / _bh);
}

- (size_t)azOffsetForSlice:(uint32_t)slice level:(uint32_t)level
{
	size_t off = (size_t)slice * _chainBytes;
	for (uint32_t l = 0u; l < level; l++) {
		off += [self azImageBytesForLevel:l] * (size_t)az_tl_dim(_depth, l);
	}
	return off;
}

- (instancetype)initWithWidth:(uint32_t)w height:(uint32_t)h depth:(uint32_t)d
                       levels:(uint32_t)levels slices:(uint32_t)slices
                           bw:(uint32_t)bw bh:(uint32_t)bh bytes:(uint32_t)bytes
{
	self = [super init];
	if (self != nil) {
		_bw = bw > 0u ? bw : 1u;
		_bh = bh > 0u ? bh : 1u;
		_blockBytes = bytes > 0u ? bytes : 1u;
		_width = w > 0u ? w : 1u;
		_height = h > 0u ? h : 1u;
		_depth = d > 0u ? d : 1u;
		_levels = levels > 0u ? levels : 1u;
		_slices = slices > 0u ? slices : 1u;
		size_t chain = 0u;
		for (uint32_t l = 0u; l < _levels; l++) {
			chain += [self azImageBytesForLevel:l] * (size_t)az_tl_dim(_depth, l);
		}
		_chainBytes = chain;
		_totalSize = chain * (size_t)_slices;
	}
	return self;
}

- (NSUInteger)size { return (NSUInteger)_totalSize; }
- (NSUInteger)alignment { return 64u; }
- (MTLSize)copyGranularity { return MTLSizeMake(_bw, _bh, 1u); }

- (az_layout_watermark_t)watermark
{
	static const char mark[16] = "AdrenoZeroLinV1";
	az_layout_watermark_t wm;
	memcpy(&wm, mark, sizeof(wm));
	return wm;
}

- (void)initializeTextureMemory:(void *)mem { (void)mem; }
- (void)finalizeTextureMemory:(void *)mem { (void)mem; }

- (void)azMoveRegion:(MTLRegion)region slice:(NSUInteger)slice level:(NSUInteger)level
              memory:(uint8_t *)mem linear:(uint8_t *)lin
            rowBytes:(NSUInteger)linBpr imageBytes:(NSUInteger)linBpi toMemory:(BOOL)toMemory
{
	if (mem == NULL || lin == NULL || slice >= _slices || level >= _levels) {
		return;
	}
	uint32_t lvl = (uint32_t)level;
	uint32_t lw = az_tl_dim(_width, lvl);
	uint32_t lh = az_tl_dim(_height, lvl);
	uint32_t ld = az_tl_dim(_depth, lvl);
	uint32_t across = (lw + _bw - 1u) / _bw;
	uint32_t down = (lh + _bh - 1u) / _bh;
	uint32_t bx = (uint32_t)(region.origin.x / _bw);
	uint32_t by = (uint32_t)(region.origin.y / _bh);
	uint32_t bz = (uint32_t)region.origin.z;
	if (bx >= across || by >= down || bz >= ld) {
		return;
	}
	uint32_t endX = (uint32_t)((region.origin.x + region.size.width + _bw - 1u) / _bw);
	uint32_t endY = (uint32_t)((region.origin.y + region.size.height + _bh - 1u) / _bh);
	uint32_t rDepth = region.size.depth > 0u ? (uint32_t)region.size.depth : 1u;
	uint32_t endZ = bz + rDepth;
	if (endX > across) endX = across;
	if (endY > down) endY = down;
	if (endZ > ld) endZ = ld;
	if (endX <= bx || endY <= by || endZ <= bz) {
		return;
	}

	size_t copyBytes = (size_t)(endX - bx) * (size_t)_blockBytes;
	size_t row = (size_t)across * (size_t)_blockBytes;
	size_t img = row * (size_t)down;
	uint8_t *base = mem + [self azOffsetForSlice:(uint32_t)slice level:lvl];

	for (uint32_t z = 0u; z < (endZ - bz); z++) {
		for (uint32_t y = 0u; y < (endY - by); y++) {
			uint8_t *t = base + (size_t)(bz + z) * img + (size_t)(by + y) * row + (size_t)bx * (size_t)_blockBytes;
			uint8_t *l = lin + (size_t)z * (size_t)linBpi + (size_t)y * (size_t)linBpr;
			if (toMemory) {
				memcpy(t, l, copyBytes);
			} else {
				memcpy(l, t, copyBytes);
			}
		}
	}
}

- (void)copyFromLinearBytes:(const void *)src linearOffset:(NSUInteger)srcOffset linearBytesPerRow:(NSUInteger)srcBpr
        linearBytesPerImage:(NSUInteger)srcBpi toTextureMemory:(void *)dst textureSlice:(NSUInteger)slice
               textureLevel:(NSUInteger)level textureRegion:(MTLRegion)region
{
	if (src == NULL || dst == NULL) {
		return;
	}
	[self azMoveRegion:region slice:slice level:level memory:(uint8_t *)dst
	            linear:(uint8_t *)src + srcOffset rowBytes:srcBpr imageBytes:srcBpi toMemory:YES];
}

- (void)copyFromTextureMemory:(const void *)src textureSlice:(NSUInteger)slice textureLevel:(NSUInteger)level
                textureRegion:(MTLRegion)region toLinearBytes:(void *)dst linearOffset:(NSUInteger)dstOffset
            linearBytesPerRow:(NSUInteger)dstBpr linearBytesPerImage:(NSUInteger)dstBpi
{
	if (src == NULL || dst == NULL) {
		return;
	}
	[self azMoveRegion:region slice:slice level:level memory:(uint8_t *)src
	            linear:(uint8_t *)dst + dstOffset rowBytes:dstBpr imageBytes:dstBpi toMemory:NO];
}

AZ_FE_SAFE_FORWARDING_WITH_BASE("_MTLTextureLayout")

@end

id
az_fe_new_texture_layout(MTLTextureDescriptor *d)
{
	if (d == nil) {
		return nil;
	}
	uint32_t bw = 0u, bh = 0u, bytes = 0u;
	if (!az_compressed_block_info([d pixelFormat], &bw, &bh, &bytes)) {
		return nil;
	}
	MTLTextureType tt = [d textureType];
	uint32_t depth = (tt == MTLTextureType3D) ? (uint32_t)[d depth] : 1u;
	BOOL isCube = (tt == MTLTextureTypeCube || tt == MTLTextureTypeCubeArray);
	uint32_t arr = [d arrayLength] > 0u ? (uint32_t)[d arrayLength] : 1u;
	uint32_t slices = isCube ? (arr * 6u) : arr;
	return [[AZMetalTextureLayout alloc] initWithWidth:(uint32_t)[d width] height:(uint32_t)[d height]
	                                             depth:depth levels:(uint32_t)[d mipmapLevelCount]
	                                            slices:slices bw:bw bh:bh bytes:bytes];
}

bool
az_fe_upload_texture_layout(id layoutObj, const void *bytes, size_t length, id<MTLTexture> tex)
{
	if (![layoutObj isKindOfClass:[AZMetalTextureLayout class]] || bytes == NULL || tex == nil) {
		return false;
	}
	AZMetalTextureLayout *ly = (AZMetalTextureLayout *)layoutObj;
	if (length < ly->_totalSize) {
		return false;
	}
	const uint8_t *p = (const uint8_t *)bytes;
	for (uint32_t s = 0u; s < ly->_slices; s++) {
		for (uint32_t l = 0u; l < ly->_levels; l++) {
			uint32_t lw = az_tl_dim(ly->_width, l);
			uint32_t lh = az_tl_dim(ly->_height, l);
			uint32_t ld = az_tl_dim(ly->_depth, l);
			size_t rb = [ly azRowBytesForLevel:l];
			size_t img = [ly azImageBytesForLevel:l];
			size_t off = [ly azOffsetForSlice:s level:l];
			[tex replaceRegion:MTLRegionMake3D(0, 0, 0, lw, lh, ld) mipmapLevel:l slice:s
			         withBytes:p + off bytesPerRow:rb bytesPerImage:img];
		}
	}
	return true;
}
