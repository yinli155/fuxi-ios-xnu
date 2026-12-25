/*
 * AdrenoZero-Metal MRC ObjC 前端内部共享头 (az_frontend_internal.h)
 *
 * 严格非 ARC (-fno-objc-arc) 编译，避免热路径 ARC retain/release 往返与隐式锁。
 * 私有 Apple Metal 基类仅按类名声明 designated initializers，不假设任何私有 ivar 布局。
 */
#ifndef AZ_FRONTEND_INTERNAL_H
#define AZ_FRONTEND_INTERNAL_H

#import <CoreFoundation/CoreFoundation.h>
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurfaceRef.h>
#import <Metal/Metal.h>
#import <objc/message.h>
#import <objc/runtime.h>

#include <mach/kern_return.h>
#include <mach/port.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>

#include "az_cmd_stream.h"
#include "az_metal_api.h"

/* IOKit 最小端口类型，避免不同 SDK 头文件差异 */
typedef mach_port_t az_io_service_t;

/* ---- Apple 私有基类前向声明（无 ivar 布局假设） ---- */
@interface _MTLDevice : NSObject
- (instancetype)init;
@end

@interface _MTLObjectWithLabel : NSObject
- (instancetype)init;
- (NSString *)label;
- (void)setLabel:(NSString *)label;
@end

@interface _MTLResource : _MTLObjectWithLabel
@end

@interface _MTLRenderPipelineState : NSObject
- (instancetype)initWithDevice:(id)device pipelineStateDescriptor:(id)descriptor;
@end

@interface _MTLComputePipelineState : NSObject
- (instancetype)initWithDevice:(id)device pipelineStateDescriptor:(id)descriptor;
@end

@interface _MTLSamplerState : NSObject
- (instancetype)initWithDevice:(id)device samplerDescriptor:(id)descriptor;
@end

/* Apple Metal.framework 读取 -targetDeviceInfo 所需的精确 24B ABI 结构体 */
struct az_mtl_target_device_arch {
	uint64_t target;
	uint32_t version;
	char *   name;
};

_Static_assert(sizeof(struct az_mtl_target_device_arch) == 24 &&
    __builtin_offsetof(struct az_mtl_target_device_arch, version) == 8 &&
    __builtin_offsetof(struct az_mtl_target_device_arch, name) == 16,
    "MTLTargetDeviceArch ABI mismatch");

/* ---- 日志、协议注入与安全未实现选择器兜底 ---- */
void               az_fe_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void               az_fe_adopt_protocol(Class cls, Protocol *proto, const char *name);
NSMethodSignature *az_fe_protocol_signature(Class cls, SEL sel);
NSMethodSignature *az_fe_fallback_signature(Class cls, const char *appleBaseName, SEL sel);
void               az_fe_forward_zero(id self, NSInvocation *inv);
NSError           *az_fe_make_error(NSErrorDomain domain, NSInteger code, NSString *msg);
uint64_t           az_fe_next_resource_id(void);
double             az_fe_now_seconds(void);
bool               az_fe_is_backboardd(void);
void               az_fe_promote_backboardd_render_thread_if_needed(void);

#define AZ_FE_ONCE(...) \
	do { \
		static int az_once_flag_ = 0; \
		if (__atomic_exchange_n(&az_once_flag_, 1, __ATOMIC_RELAXED) == 0) { \
			az_fe_log(__VA_ARGS__); \
		} \
	} while (0)

#define AZ_FE_SAFE_FORWARDING_WITH_BASE(appleBaseName) \
- (NSMethodSignature *)methodSignatureForSelector:(SEL)sel \
{ \
	NSMethodSignature *sig = [super methodSignatureForSelector:sel]; \
	return sig != nil ? sig : az_fe_fallback_signature([self class], (appleBaseName), sel); \
} \
- (void)forwardInvocation:(NSInvocation *)invocation \
{ \
	az_fe_forward_zero(self, invocation); \
}

#define AZ_FE_SAFE_FORWARDING AZ_FE_SAFE_FORWARDING_WITH_BASE(NULL)

/* ---- 热路径 O(1) 零函数调用类型判别（单条指针比较替代 isKindOfClass:） ---- */
extern Class g_az_cls_buffer;
extern Class g_az_cls_texture;
extern Class g_az_cls_sampler;
extern Class g_az_cls_ds;
extern Class g_az_cls_render_pso;
extern Class g_az_cls_compute_pso;
extern Class g_az_cls_fence;
extern Class g_az_cls_event;
extern Class g_az_cls_shared_event;
extern Class g_az_cls_func;

static inline bool az_is_buffer_obj(id obj)      { return obj != nil && object_getClass(obj) == g_az_cls_buffer; }
static inline bool az_is_texture_obj(id obj)     { return obj != nil && object_getClass(obj) == g_az_cls_texture; }
static inline bool az_is_sampler_obj(id obj)     { return obj != nil && object_getClass(obj) == g_az_cls_sampler; }
static inline bool az_is_ds_obj(id obj)          { return obj != nil && object_getClass(obj) == g_az_cls_ds; }
static inline bool az_is_render_pso_obj(id obj)  { return obj != nil && object_getClass(obj) == g_az_cls_render_pso; }
static inline bool az_is_compute_pso_obj(id obj) { return obj != nil && object_getClass(obj) == g_az_cls_compute_pso; }
static inline bool az_is_fence_obj(id obj)       { return obj != nil && object_getClass(obj) == g_az_cls_fence; }
static inline bool az_is_event_obj(id obj) {
	if (obj == nil) {
		return false;
	}
	Class c = object_getClass(obj);
	return c == g_az_cls_event || c == g_az_cls_shared_event;
}
static inline bool az_is_func_obj(id obj)        { return obj != nil && object_getClass(obj) == g_az_cls_func; }

/* ---- ObjC 前端类声明 ---- */
@class AZMetalDevice;
@class AZMetalBuffer;
@class AZMetalTexture;
@class AZMetalSampler;
@class AZMetalDepthStencil;
@class AZMetalLibrary;
@class AZMetalFunction;
@class AZMetalRenderPipelineState;
@class AZMetalComputePipelineState;
@class AZMetalFence;
@class AZMetalEvent;
@class AZMetalSharedEvent;
@class AZMetalCommandQueue;
@class AZMetalCommandBuffer;

@interface AZMetalDevice : _MTLDevice {
@public
	az_io_service_t                  _accelPort;
	uint64_t                         _registryID;
	az_dev_t *                       _dev;
	az_dev_caps_t                    _caps;
	struct az_mtl_target_device_arch _targetArch;
	char                             _targetName[96];
	NSString *                       _name;
	NSString *                       _vendorName;
	pthread_mutex_t                  _shadowCacheLock;
	az_shadow_cache_t                _shadowCache;
}
- (instancetype)initWithAcceleratorPort:(az_io_service_t)port;
- (void)azShadowCacheUpdateSeed:(az_tex_t *)texHandle seed:(uint32_t)newSeed;
- (void)azShadowCacheInvalidateHandle:(az_tex_t *)texHandle;
@end

@interface AZMetalBuffer : _MTLResource {
@public
	AZMetalDevice *    _device;
	az_buf_t *         _handle;
	MTLResourceOptions _options;
	void *             _wrappedPtr;
	void (^_nocopyDeallocator)(void *pointer, NSUInteger length);
	NSUInteger         _nocopyLen;
	uint64_t           _uniqueID;
}
- (instancetype)initWithDevice:(AZMetalDevice *)device handle:(az_buf_t *)handle
                       options:(MTLResourceOptions)options wrappedPtr:(void *)wrapped;
- (void)azSetNoCopyDeallocator:(void (^)(void *pointer, NSUInteger length))deallocator
                       pointer:(void *)pointer length:(NSUInteger)length;
@end

@interface AZMetalTexture : _MTLResource {
@public
	AZMetalDevice *  _device;
	az_tex_t *       _handle;
	az_tex_desc_t    _desc;
	IOSurfaceRef     _iosurface;
	NSUInteger       _iosurfacePlane;
	BOOL             _countedUse;
	AZMetalBuffer *  _parentBuffer;
	NSUInteger       _bufferOffset;
	NSUInteger       _bufferRowBytes;
	AZMetalTexture * _parentTexture;
	AZMetalTexture * _rotationBacking; /* CPU shadow for an unaligned upright IOSurface. */
	NSUInteger       _parentBaseLevel;
	NSUInteger       _parentBaseSlice;
	uint64_t         _uniqueID;
	uint8_t          _shadowMode;      /* 0=直通零拷贝, 1=非64B对齐线性Shadow, 2=YCbCr420->RGBA8 Shadow */
	uint8_t          _ycbcrBT709;
	uint8_t          _ycbcrFullRange;
	BOOL             _shadowWritable;
	BOOL             _shadowCached;
	BOOL             _shadowReady;
	uint32_t         _shadowSeed;
	uint32_t         _ycbcrFormat;     /* 0=普通, 500/505=YCbCr420->RGBA8, 540/541=RGB8_420_2P */
	uint8_t *        _shadowBase;      /* 可写 Shadow 基准行快照，用于完工差分合并回写 */
	size_t           _shadowBaseBytes;
	pthread_mutex_t  _shadowLock;
}
- (instancetype)initWithDevice:(AZMetalDevice *)device handle:(az_tex_t *)handle desc:(const az_tex_desc_t *)desc;
- (void)azAttachIOSurface:(IOSurfaceRef)surface plane:(NSUInteger)plane countUse:(BOOL)countUse;
- (void)azAttachBuffer:(AZMetalBuffer *)buffer offset:(NSUInteger)offset bytesPerRow:(NSUInteger)rowBytes;
- (void)azAttachParentTexture:(AZMetalTexture *)parent baseLevel:(NSUInteger)baseLevel baseSlice:(NSUInteger)baseSlice;
- (void)azConfigureYCbCrSurface:(IOSurfaceRef)surface format:(MTLPixelFormat)fmt cached:(BOOL)cached seed:(uint32_t)seed ready:(BOOL)ready;
- (void)azConfigureLinearShadowSurface:(IOSurfaceRef)surface plane:(NSUInteger)plane writable:(BOOL)writable cached:(BOOL)cached seed:(uint32_t)seed ready:(BOOL)ready;
- (void)azMarkShadowWritable;
- (BOOL)azIsShadowWritable;
- (void)azRefreshShadowIfNeeded;
- (void)azWriteBackShadow;
@end

@interface AZMetalSampler : _MTLSamplerState {
@public
	AZMetalDevice * _azDevice;
	az_samp_t *     _azHandle;
	az_samp_desc_t  _azDesc;
	uint64_t        _azUniqueID;
}
- (instancetype)initWithAZDevice:(AZMetalDevice *)device descriptor:(MTLSamplerDescriptor *)descriptor
                          handle:(az_samp_t *)handle rawDesc:(const az_samp_desc_t *)rawDesc;
@end

@interface AZMetalDepthStencil : NSObject <MTLDepthStencilState> {
@public
	AZMetalDevice * _device;
	az_ds_t *       _handle;
	NSString *      _label;
}
- (instancetype)initWithDevice:(AZMetalDevice *)device handle:(az_ds_t *)handle label:(NSString *)label;
@end

@interface AZMetalFence : NSObject <MTLFence> {
@public
	AZMetalDevice * _device;
	az_fence_t *    _handle;
	NSString *      _label;
}
- (instancetype)initWithDevice:(AZMetalDevice *)device handle:(az_fence_t *)handle;
@end

@interface AZMetalEvent : NSObject <MTLEvent> {
@public
	AZMetalDevice * _device;
	az_event_t *    _handle;
	NSString *      _label;
}
- (instancetype)initWithDevice:(AZMetalDevice *)device handle:(az_event_t *)handle;
@end

@interface AZMetalSharedEvent : AZMetalEvent <MTLSharedEvent>
@end

@interface AZMetalLibrary : NSObject <MTLLibrary> {
@public
	AZMetalDevice * _device;
	az_lib_t *      _handle;
	id              _backingStorage; /* NSData 或 dispatch_data_t */
	const uint8_t * _bytes;
	size_t          _length;
	NSString *      _label;
}
- (instancetype)initWithDevice:(AZMetalDevice *)device handle:(az_lib_t *)handle
                       storage:(id)storage bytes:(const uint8_t *)bytes length:(size_t)length;
- (id<MTLFunction>)azNewFunctionWithName:(NSString *)name constantValues:(MTLFunctionConstantValues *)values
                                zeroRest:(BOOL)zeroRest error:(NSError **)error;
@end

@interface AZMetalFunction : NSObject <MTLFunction> {
@public
	AZMetalDevice *            _device;
	AZMetalLibrary *           _library;
	az_func_t *                _handle;
	NSString *                 _name;
	NSString *                 _label;
	MTLFunctionType            _functionType;
	MTLFunctionConstantValues *_constValues;
	uint8_t                    _bitcodeHash[32];
	BOOL                       _hasHash;
}
- (instancetype)initWithDevice:(AZMetalDevice *)device library:(AZMetalLibrary *)library
                        handle:(az_func_t *)handle name:(NSString *)name
                          type:(MTLFunctionType)type constValues:(MTLFunctionConstantValues *)constValues;
@end

@interface AZMetalRenderPipelineState : _MTLRenderPipelineState {
@public
	AZMetalDevice *   _azDevice;
	az_render_pso_t * _azHandle;
	uint32_t          _color0Format;
	uint64_t          _azUniqueID;
}
- (instancetype)initWithAZDevice:(AZMetalDevice *)device descriptor:(MTLRenderPipelineDescriptor *)descriptor
                          handle:(az_render_pso_t *)handle color0Format:(uint32_t)color0Format;
@end

@interface AZMetalComputePipelineState : _MTLComputePipelineState {
@public
	AZMetalDevice *    _azDevice;
	az_compute_pso_t * _azHandle;
	uint32_t           _maxThreads;
	uint32_t           _simdWidth;
	uint32_t           _staticTgMem;
	uint64_t           _azUniqueID;
}
- (instancetype)initWithAZDevice:(AZMetalDevice *)device descriptor:(MTLComputePipelineDescriptor *)descriptor
                          handle:(az_compute_pso_t *)handle;
@end

@interface AZMetalCommandQueue : _MTLObjectWithLabel {
@public
	AZMetalDevice *   _device;
	az_queue_t *      _handle;
	dispatch_queue_t  _completionQueue;
	dispatch_queue_t  _commitQueue;
	NSUInteger        _maxCmdBuffers;
	NSUInteger        _gpuPriority;
	NSUInteger        _bgGpuPriority;
	unsigned short    _gpuPriorityOffset;
	unsigned short    _bgGpuPriorityOffset;
	int               _backgroundTrackingPID;
	BOOL              _profilingEnabled;
	BOOL              _statEnabled;
	BOOL              _skipRender;
	BOOL              _executionEnabled;
	pthread_mutex_t   _poolLock;
	az_cmd_stream_t * _streamPool[16];
	uint32_t          _poolCount;
}
- (instancetype)initWithDevice:(AZMetalDevice *)device handle:(az_queue_t *)handle maxCommandBufferCount:(NSUInteger)maxCount;
- (az_cmd_stream_t *)azBorrowStream;
- (void)azReturnStream:(az_cmd_stream_t *)stream;
- (dispatch_queue_t)azCopyCompletionQueue;
@end

/* ---- 内部工具函数声明（跨 .m 共享） ---- */
void            az_fe_fill_tex_desc(MTLTextureDescriptor *d, az_tex_desc_t *out);
bool            az_fe_fill_iosurface_desc(IOSurfaceRef surface, NSUInteger plane, az_iosurface_desc_t *out);
void            az_fe_fill_sampler_desc(MTLSamplerDescriptor *d, az_samp_desc_t *out, bool *outValid);
void            az_fe_fill_ds_desc(MTLDepthStencilDescriptor *d, az_ds_desc_t *out);

NSData         *az_fe_compile_msl_source(NSString *source, MTLCompileOptions *options,
                                         NSString **outWarnings, NSString **outError);
NSData         *az_fe_stitch_library(id deviceObj, MTLStitchedLibraryDescriptor *desc,
                                     NSString **outWarnings, NSString **outError);
id              az_fe_make_render_reflection(az_render_pso_t *pso);
id              az_fe_make_compute_reflection(az_compute_pso_t *pso);
id              az_fe_new_texture_layout(MTLTextureDescriptor *d);
bool            az_fe_upload_texture_layout(id layoutObj, const void *bytes, size_t length, id<MTLTexture> tex);

/* 双轨路由器公开入口（嵌入 HakiosMetal.bundle 的 initWithAcceleratorPort: 调用） */
#ifdef __cplusplus
extern "C" {
#endif
bool az_metal_should_use_for_current_process(char *reason, size_t reason_size);
id   az_metal_device_open(az_io_service_t accelerator_port);
id   az_metal_try_open_for_port(az_io_service_t accelerator_port);
#ifdef __cplusplus
}
#endif

#endif /* AZ_FRONTEND_INTERNAL_H */
