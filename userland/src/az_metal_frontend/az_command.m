/*
 * AdrenoZero-Metal 零锁热路径命令队列、命令缓冲与三大编码器 MRC 壳层 (az_command.m)
 *
 * 性能铁律（针对 Flutter Impeller 88万 Draw 与 抖音 120Hz 零卡顿）：
 *   1. 每条 setBuffer/setTexture/setSampler/setBytes/setViewport/setScissor/setCull/draw 调用：
 *      0 锁、0 NSMutableSet、0 objc_setAssociatedObject、0 NSNumber 装箱、0 isKindOfClass: 继承链遍历；
 *   2. 资源保活改用 CommandBuffer 内联 64 槽平铺指针数组 (void *_retainedInline[64]) + 最近指针去重，
 *      常规帧 0 次堆分配，GPU 完工后一次性批量释放；
 *   3. 每条 CommandQueue 内置 16 槽 az_cmd_stream_t (64 KiB Bump Arena) 回收池，稳态 0 malloc；
 *   4. presentDrawable: 严格在 GPU 完工回调按序触发 [drawable present]，杜绝半帧撕裂/黑条；
 *   5. 遇到抖音 0x0 无附件 NoAttachmentPass 优雅进入 no-op 编码器，绝不炸毁整条 CommandBuffer。
 */
#include "az_frontend_internal.h"

#include <float.h>
#include <stdlib.h>
#include <string.h>

/* ============================================================================
 * AZMetalCommandBuffer（零锁平铺资源追踪 + 完工回调呈现）
 * ============================================================================ */

typedef struct az_handler_node {
	MTLCommandBufferHandler block;
	struct az_handler_node *next;
} az_handler_node_t;

typedef struct az_drawable_item {
	id      drawable;
	uint8_t kind;     /* 0=present, 1=presentAtTime:, 2=presentAfterMinimumDuration: */
	double  time_arg;
} az_drawable_item_t;

static void
az_present_drawable_item(const az_drawable_item_t *it)
{
	if (it == NULL || it->drawable == nil) {
		return;
	}
	id d = it->drawable;
	if (it->kind == 1u && [d respondsToSelector:@selector(presentAtTime:)]) {
		((void (*)(id, SEL, CFTimeInterval))objc_msgSend)(d, @selector(presentAtTime:), (CFTimeInterval)it->time_arg);
	} else if (it->kind == 2u && [d respondsToSelector:@selector(presentAfterMinimumDuration:)]) {
		((void (*)(id, SEL, CFTimeInterval))objc_msgSend)(d, @selector(presentAfterMinimumDuration:),
		    (CFTimeInterval)it->time_arg);
	} else if ([d respondsToSelector:@selector(present)]) {
		((void (*)(id, SEL))objc_msgSend)(d, @selector(present));
	}
}

@interface AZMetalCommandBuffer : _MTLObjectWithLabel {
@public
	AZMetalCommandQueue *        _queue;
	az_cmd_stream_t *            _stream;
	az_cmd_ticket_t *            _ticket;
	BOOL                         _retainedRefs;
	BOOL                         _committed;
	BOOL                         _failedLocally;
	MTLCommandBufferErrorOption  _errorOptions;
	uint64_t                     _protectionOptions;
	NSString *                   _localError;
	id                           _currentEncoder; /* 非持有弱引用，由编码器 init/endEncoding/dealloc 严格配对维护 */

	/* 平铺资源保活数组：64 槽内联 0 malloc + 8 槽热去重窗口，彻底消灭 Impeller 高频循环的重复 retain 与堆扩容 */
	id                     _retainedInline[64];
	id *                   _retainedPtrs;
	uint32_t               _retainedCount;
	uint32_t               _retainedCap;
	id                     _recentRetained[8];
	uint32_t               _recentPos;

	/* presentDrawable: 平铺数组（锁保护，完工回调按序透传 present/atTime/afterMinimumDuration） */
	az_drawable_item_t     _drawablesInline[8];
	az_drawable_item_t *   _drawables;
	uint32_t               _drawableCount;
	uint32_t               _drawableCap;

	/* 非 64B 对齐可写 Shadow 纹理回写列表（冷路径，GPU 完工后差分回写原 IOSurface） */
	AZMetalTexture *       _shadowWritesInline[8];
	AZMetalTexture **      _shadowWrites;
	uint32_t               _shadowWriteCount;
	uint32_t               _shadowWriteCap;

	/* scheduled / completed handlers + 完工同步条件锁（仅 commit/wait 触及，热路径编码 0 锁） */
	pthread_mutex_t        _syncLock;
	pthread_cond_t         _syncCond;
	az_handler_node_t *    _schedHead;
	az_handler_node_t *    _schedTail;
	az_handler_node_t *    _compHead;
	az_handler_node_t *    _compTail;
	BOOL                   _schedDone;
	BOOL                   _gpuDone;
	BOOL                   _compDone;
	BOOL                   _hasWaitEvent;
	az_cb_status_t         _finalStatus;
	int32_t                _finalErrCode;
	NSMutableDictionary *  _userDict;
}
- (instancetype)initWithQueue:(AZMetalCommandQueue *)queue retainedReferences:(BOOL)retained;
- (instancetype)initWithQueue:(AZMetalCommandQueue *)queue retainedReferences:(BOOL)retained
                 errorOptions:(MTLCommandBufferErrorOption)errorOptions;
- (MTLCommandBufferErrorOption)errorOptions;
- (void)setCurrentCommandEncoder:(id)encoder;
- (id)currentCommandEncoder;
- (void)azKeepObject:(id)obj;
- (void)azTrackShadowWrite:(AZMetalTexture *)tex;
- (void)azRefuse:(NSString *)reason;
- (void)azOnScheduled:(az_cb_status_t)st errorCode:(int32_t)err;
- (void)azOnCompleted:(az_cb_status_t)st errorCode:(int32_t)err;
@end

static inline void
az_cb_keep_fast(AZMetalCommandBuffer *cb, id obj)
{
	if (!cb->_retainedRefs || obj == nil) {
		return;
	}
	/* 8 槽寄存器指针热去重：覆盖 Impeller/抖音 单 Draw 交替绑定的 PSO+VB+IB+UBO+Tex+Samp，稳态 0 retain/0 malloc */
	for (uint32_t i = 0u; i < 8u; i++) {
		if (cb->_recentRetained[i] == obj) {
			return;
		}
	}
	if (__builtin_expect(cb->_retainedCount == cb->_retainedCap, 0)) {
		uint32_t newCap = cb->_retainedCap * 2u;
		id *grown = (id *)malloc(newCap * sizeof(id));
		if (grown == NULL) {
			return;
		}
		memcpy(grown, cb->_retainedPtrs, cb->_retainedCount * sizeof(id));
		if (cb->_retainedPtrs != cb->_retainedInline) {
			free(cb->_retainedPtrs);
		}
		cb->_retainedPtrs = grown;
		cb->_retainedCap = newCap;
	}
	cb->_retainedPtrs[cb->_retainedCount++] = [obj retain];
	cb->_recentRetained[cb->_recentPos & 7u] = obj;
	cb->_recentPos++;
}

static void
az_free_handler_list(az_handler_node_t *head)
{
	while (head != NULL) {
		az_handler_node_t *next = head->next;
		if (head->block != nil) {
			Block_release(head->block);
		}
		free(head);
		head = next;
	}
}

static void
az_run_and_free_handlers(az_handler_node_t *head, id<MTLCommandBuffer> cb)
{
	while (head != NULL) {
		az_handler_node_t *next = head->next;
		if (head->block != nil) {
			head->block(cb);
			Block_release(head->block);
		}
		free(head);
		head = next;
	}
}

static void
az_cb_scheduled_trampoline(void *ctx, az_cb_status_t st, int32_t err)
{
	AZMetalCommandBuffer *cb = (AZMetalCommandBuffer *)ctx;
	if (cb != nil) {
		[cb azOnScheduled:st errorCode:err];
	}
}

static void
az_cb_completed_trampoline(void *ctx, az_cb_status_t st, int32_t err)
{
	AZMetalCommandBuffer *cb = (AZMetalCommandBuffer *)ctx;
	if (cb != nil) {
		[cb azOnCompleted:st errorCode:err];
		[cb release]; /* 归还 commit 时为在飞回调持有的那份引用 */
	}
}

/* ============================================================================
 * 三大编码器类声明（全部继承 _MTLObjectWithLabel，彻底脱离 Apple _MTLCommandEncoder 私有耦合）
 * ============================================================================ */

@interface AZMetalRenderCommandEncoder : _MTLObjectWithLabel {
@public
	AZMetalCommandBuffer * _cb;
	az_cmd_stream_t *      _stream;
	BOOL                   _noOpPass; /* 0x0 无附件空 Pass 容错 */
	BOOL                   _ended;
}
- (instancetype)initWithCB:(AZMetalCommandBuffer *)cb noOp:(BOOL)noOp;
@end

@interface AZMetalComputeCommandEncoder : _MTLObjectWithLabel {
@public
	AZMetalCommandBuffer * _cb;
	az_cmd_stream_t *      _stream;
	BOOL                   _ended;
}
- (instancetype)initWithCB:(AZMetalCommandBuffer *)cb;
@end

@interface AZMetalBlitCommandEncoder : _MTLObjectWithLabel {
@public
	AZMetalCommandBuffer * _cb;
	az_cmd_stream_t *      _stream;
	BOOL                   _ended;
}
- (instancetype)initWithCB:(AZMetalCommandBuffer *)cb;
@end

/* ============================================================================
 * AZMetalRenderCommandEncoder 实现（纯热路径直写 az_cmd_stream）
 * ============================================================================ */

@implementation AZMetalRenderCommandEncoder

+ (void)initialize
{
	if (self == [AZMetalRenderCommandEncoder class]) {
		az_fe_adopt_protocol(self, @protocol(MTLRenderCommandEncoder), "MTLRenderCommandEncoder");
		az_fe_adopt_protocol(self, objc_getProtocol("MTLRenderCommandEncoderSPI"), "MTLRenderCommandEncoderSPI");
		az_fe_adopt_protocol(self, @protocol(MTLCommandEncoder), "MTLCommandEncoder");
	}
}

- (instancetype)initWithCB:(AZMetalCommandBuffer *)cb noOp:(BOOL)noOp
{
	self = [super init];
	if (self != nil) {
		_cb = [cb retain];
		_stream = cb->_stream;
		_noOpPass = noOp;
		_ended = NO;
		[_cb setCurrentCommandEncoder:self];
	}
	return self;
}

- (void)endEncoding
{
	if (!_ended) {
		_ended = YES;
		if (!_noOpPass && _stream != NULL) {
			(void)az_cmd_end_render_pass(_stream);
		}
		_stream = NULL;
		if (_cb != nil) {
			if ([_cb currentCommandEncoder] == self) {
				[_cb setCurrentCommandEncoder:nil];
			}
			[_cb release];
			_cb = nil;
		}
	}
}

- (void)dealloc
{
	if (!_ended) {
		[self endEncoding];
	}
	if (_cb != nil) {
		[_cb release];
		_cb = nil;
	}
	[super dealloc];
}

- (id<MTLDevice>)device { return _cb != nil ? (id<MTLDevice>)_cb->_queue->_device : nil; }
- (id<MTLCommandBuffer>)commandBuffer { return (id<MTLCommandBuffer>)_cb; }
- (uint64_t)globalTraceObjectID { return (uint64_t)(uintptr_t)self; }
- (NSUInteger)getType { return 0u; }
- (NSUInteger)numThisEncoder { return 0u; }
- (void)insertDebugSignpost:(NSString *)string { (void)string; }
- (void)pushDebugGroup:(NSString *)string { (void)string; }
- (void)popDebugGroup {}
- (void)setThreadgroupPackingDisabled:(BOOL)disabled { (void)disabled; }

- (void)setRenderPipelineState:(id<MTLRenderPipelineState>)pipelineState
{
	if (_noOpPass || _stream == NULL) return;
	if (!az_is_render_pso_obj(pipelineState)) {
		[_cb azRefuse:@"foreign render pipeline state"];
		return;
	}
	az_cb_keep_fast(_cb, pipelineState);
	az_cmd_set_render_pso(_stream, ((AZMetalRenderPipelineState *)pipelineState)->_azHandle);
}

- (void)setViewport:(MTLViewport)vp
{
	if (_noOpPass || _stream == NULL) return;
	az_viewport_desc_t d = { vp.originX, vp.originY, vp.width, vp.height, vp.znear, vp.zfar };
	az_cmd_set_viewports(_stream, &d, 1u);
}

- (void)setViewports:(const MTLViewport *)viewports count:(NSUInteger)count
{
	if (_noOpPass || _stream == NULL || viewports == NULL || count == 0u) return;
	uint32_t n = count > AZ_MAX_VIEWPORTS ? AZ_MAX_VIEWPORTS : (uint32_t)count;
	az_viewport_desc_t tmp[AZ_MAX_VIEWPORTS];
	for (uint32_t i = 0u; i < n; i++) {
		tmp[i].x = viewports[i].originX;
		tmp[i].y = viewports[i].originY;
		tmp[i].width = viewports[i].width;
		tmp[i].height = viewports[i].height;
		tmp[i].znear = viewports[i].znear;
		tmp[i].zfar = viewports[i].zfar;
	}
	az_cmd_set_viewports(_stream, tmp, n);
}

- (void)setScissorRect:(MTLScissorRect)rect
{
	if (_noOpPass || _stream == NULL) return;
	az_scissor_desc_t d = { (uint32_t)rect.x, (uint32_t)rect.y, (uint32_t)rect.width, (uint32_t)rect.height };
	az_cmd_set_scissors(_stream, &d, 1u);
}

- (void)setScissorRects:(const MTLScissorRect *)rects count:(NSUInteger)count
{
	if (_noOpPass || _stream == NULL || rects == NULL || count == 0u) return;
	uint32_t n = count > AZ_MAX_SCISSORS ? AZ_MAX_SCISSORS : (uint32_t)count;
	az_scissor_desc_t tmp[AZ_MAX_SCISSORS];
	for (uint32_t i = 0u; i < n; i++) {
		tmp[i].x = (uint32_t)rects[i].x;
		tmp[i].y = (uint32_t)rects[i].y;
		tmp[i].width = (uint32_t)rects[i].width;
		tmp[i].height = (uint32_t)rects[i].height;
	}
	az_cmd_set_scissors(_stream, tmp, n);
}

- (void)setCullMode:(MTLCullMode)cullMode { if (!_noOpPass && _stream != NULL) az_cmd_set_cull_mode(_stream, (uint32_t)cullMode); }
- (void)setFrontFacingWinding:(MTLWinding)winding { if (!_noOpPass && _stream != NULL) az_cmd_set_front_winding(_stream, (uint32_t)winding); }
- (void)setTriangleFillMode:(MTLTriangleFillMode)fillMode { if (!_noOpPass && _stream != NULL) az_cmd_set_fill_mode(_stream, (uint32_t)fillMode); }
- (void)setDepthClipMode:(MTLDepthClipMode)depthClipMode { if (!_noOpPass && _stream != NULL) az_cmd_set_depth_clip_mode(_stream, (uint32_t)depthClipMode); }
- (void)setDepthBias:(float)depthBias slopeScale:(float)slopeScale clamp:(float)clamp
{
	if (!_noOpPass && _stream != NULL) az_cmd_set_depth_bias(_stream, depthBias, slopeScale, clamp);
}
- (void)setLineWidth:(float)width { if (!_noOpPass && _stream != NULL) az_cmd_set_line_width(_stream, width); }

- (void)setDepthStencilState:(id<MTLDepthStencilState>)ds
{
	if (_noOpPass || _stream == NULL) return;
	if (ds != nil && !az_is_ds_obj(ds)) {
		[_cb azRefuse:@"foreign depthStencilState"];
		return;
	}
	if (ds != nil) az_cb_keep_fast(_cb, ds);
	az_cmd_set_depth_stencil(_stream, ds != nil ? ((AZMetalDepthStencil *)ds)->_handle : NULL);
}

- (void)setStencilReferenceValue:(uint32_t)referenceValue
{
	if (!_noOpPass && _stream != NULL) az_cmd_set_stencil_ref(_stream, referenceValue, referenceValue);
}

- (void)setStencilFrontReferenceValue:(uint32_t)frontReferenceValue backReferenceValue:(uint32_t)backReferenceValue
{
	if (!_noOpPass && _stream != NULL) az_cmd_set_stencil_ref(_stream, frontReferenceValue, backReferenceValue);
}

- (void)setBlendColorRed:(float)r green:(float)g blue:(float)b alpha:(float)a
{
	if (!_noOpPass && _stream != NULL) az_cmd_set_blend_color(_stream, r, g, b, a);
}

- (void)setVisibilityResultMode:(MTLVisibilityResultMode)mode offset:(NSUInteger)offset
{
	if (!_noOpPass && _stream != NULL) az_cmd_set_visibility_mode(_stream, (uint32_t)mode, (uint64_t)offset);
}

/* ---- Vertex / Fragment 绑定（零锁 O(1) 内联辅助） ---- */
static inline void
az_re_bind_buf(AZMetalRenderCommandEncoder *self, az_bind_stage_t st, id<MTLBuffer> buf, NSUInteger off, NSUInteger idx)
{
	if (self->_noOpPass || self->_stream == NULL) return;
	if (buf != nil && !az_is_buffer_obj(buf)) {
		[self->_cb azRefuse:@"foreign buffer"];
		return;
	}
	if (buf != nil) az_cb_keep_fast(self->_cb, buf);
	az_cmd_set_buffer(self->_stream, st, (uint32_t)idx, buf != nil ? ((AZMetalBuffer *)buf)->_handle : NULL, (uint64_t)off);
}

static inline void
az_re_bind_tex(AZMetalRenderCommandEncoder *self, az_bind_stage_t st, id<MTLTexture> tex, NSUInteger idx)
{
	if (self->_noOpPass || self->_stream == NULL) return;
	if (tex != nil && !az_is_texture_obj(tex)) {
		[self->_cb azRefuse:@"foreign texture"];
		return;
	}
	if (tex != nil) {
		AZMetalTexture *azTex = (AZMetalTexture *)tex;
		if (__builtin_expect(azTex->_shadowMode != 0u || azTex->_parentTexture != nil, 0)) {
			[azTex azRefreshShadowIfNeeded];
		}
		az_cb_keep_fast(self->_cb, tex);
	}
	az_cmd_set_texture(self->_stream, st, (uint32_t)idx, tex != nil ? ((AZMetalTexture *)tex)->_handle : NULL);
}

static inline void
az_re_bind_samp(AZMetalRenderCommandEncoder *self, az_bind_stage_t st, id<MTLSamplerState> s, float lmin, float lmax, NSUInteger idx)
{
	if (self->_noOpPass || self->_stream == NULL) return;
	if (s != nil && !az_is_sampler_obj(s)) {
		[self->_cb azRefuse:@"foreign sampler"];
		return;
	}
	if (s != nil) az_cb_keep_fast(self->_cb, s);
	az_cmd_set_sampler(self->_stream, st, (uint32_t)idx, s != nil ? ((AZMetalSampler *)s)->_azHandle : NULL, lmin, lmax);
}

- (void)setVertexBuffer:(id<MTLBuffer>)b offset:(NSUInteger)o atIndex:(NSUInteger)i { az_re_bind_buf(self, AZ_BIND_STAGE_VERTEX, b, o, i); }
- (void)setFragmentBuffer:(id<MTLBuffer>)b offset:(NSUInteger)o atIndex:(NSUInteger)i { az_re_bind_buf(self, AZ_BIND_STAGE_FRAGMENT, b, o, i); }
- (void)setVertexBufferOffset:(NSUInteger)o atIndex:(NSUInteger)i { if (!_noOpPass && _stream != NULL) az_cmd_set_buffer_offset(_stream, AZ_BIND_STAGE_VERTEX, (uint32_t)i, (uint64_t)o); }
- (void)setFragmentBufferOffset:(NSUInteger)o atIndex:(NSUInteger)i { if (!_noOpPass && _stream != NULL) az_cmd_set_buffer_offset(_stream, AZ_BIND_STAGE_FRAGMENT, (uint32_t)i, (uint64_t)o); }

- (void)setVertexBuffers:(const id<MTLBuffer> *)b offsets:(const NSUInteger *)o withRange:(NSRange)r
{
	for (NSUInteger k = 0u; k < r.length; k++) az_re_bind_buf(self, AZ_BIND_STAGE_VERTEX, b[k], o[k], r.location + k);
}
- (void)setFragmentBuffers:(const id<MTLBuffer> *)b offsets:(const NSUInteger *)o withRange:(NSRange)r
{
	for (NSUInteger k = 0u; k < r.length; k++) az_re_bind_buf(self, AZ_BIND_STAGE_FRAGMENT, b[k], o[k], r.location + k);
}

- (void)setVertexBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index
{
	if (!_noOpPass && _stream != NULL) (void)az_cmd_set_bytes(_stream, AZ_BIND_STAGE_VERTEX, (uint32_t)index, bytes, (uint32_t)length);
}
- (void)setFragmentBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index
{
	if (!_noOpPass && _stream != NULL) (void)az_cmd_set_bytes(_stream, AZ_BIND_STAGE_FRAGMENT, (uint32_t)index, bytes, (uint32_t)length);
}

- (void)setVertexTexture:(id<MTLTexture>)t atIndex:(NSUInteger)i { az_re_bind_tex(self, AZ_BIND_STAGE_VERTEX, t, i); }
- (void)setFragmentTexture:(id<MTLTexture>)t atIndex:(NSUInteger)i { az_re_bind_tex(self, AZ_BIND_STAGE_FRAGMENT, t, i); }
- (void)setVertexTextures:(const id<MTLTexture> *)t withRange:(NSRange)r
{
	for (NSUInteger k = 0u; k < r.length; k++) az_re_bind_tex(self, AZ_BIND_STAGE_VERTEX, t[k], r.location + k);
}
- (void)setFragmentTextures:(const id<MTLTexture> *)t withRange:(NSRange)r
{
	for (NSUInteger k = 0u; k < r.length; k++) az_re_bind_tex(self, AZ_BIND_STAGE_FRAGMENT, t[k], r.location + k);
}

- (void)setVertexSamplerState:(id<MTLSamplerState>)s atIndex:(NSUInteger)i { az_re_bind_samp(self, AZ_BIND_STAGE_VERTEX, s, -1.0f, -1.0f, i); }
- (void)setFragmentSamplerState:(id<MTLSamplerState>)s atIndex:(NSUInteger)i { az_re_bind_samp(self, AZ_BIND_STAGE_FRAGMENT, s, -1.0f, -1.0f, i); }
- (void)setVertexSamplerState:(id<MTLSamplerState>)s lodMinClamp:(float)a lodMaxClamp:(float)b atIndex:(NSUInteger)i { az_re_bind_samp(self, AZ_BIND_STAGE_VERTEX, s, a < 0.0f ? 0.0f : a, b < 0.0f ? 0.0f : b, i); }
- (void)setFragmentSamplerState:(id<MTLSamplerState>)s lodMinClamp:(float)a lodMaxClamp:(float)b atIndex:(NSUInteger)i { az_re_bind_samp(self, AZ_BIND_STAGE_FRAGMENT, s, a < 0.0f ? 0.0f : a, b < 0.0f ? 0.0f : b, i); }
- (void)setVertexSamplerStates:(const id<MTLSamplerState> *)s withRange:(NSRange)r
{
	for (NSUInteger k = 0u; k < r.length; k++) az_re_bind_samp(self, AZ_BIND_STAGE_VERTEX, s[k], -1.0f, -1.0f, r.location + k);
}
- (void)setFragmentSamplerStates:(const id<MTLSamplerState> *)s withRange:(NSRange)r
{
	for (NSUInteger k = 0u; k < r.length; k++) az_re_bind_samp(self, AZ_BIND_STAGE_FRAGMENT, s[k], -1.0f, -1.0f, r.location + k);
}
- (void)setVertexSamplerStates:(const id<MTLSamplerState> *)s lodMinClamps:(const float *)a lodMaxClamps:(const float *)b withRange:(NSRange)r
{
	for (NSUInteger k = 0u; k < r.length; k++) az_re_bind_samp(self, AZ_BIND_STAGE_VERTEX, s[k], a[k] < 0.0f ? 0.0f : a[k], b[k] < 0.0f ? 0.0f : b[k], r.location + k);
}
- (void)setFragmentSamplerStates:(const id<MTLSamplerState> *)s lodMinClamps:(const float *)a lodMaxClamps:(const float *)b withRange:(NSRange)r
{
	for (NSUInteger k = 0u; k < r.length; k++) az_re_bind_samp(self, AZ_BIND_STAGE_FRAGMENT, s[k], a[k] < 0.0f ? 0.0f : a[k], b[k] < 0.0f ? 0.0f : b[k], r.location + k);
}
- (void)setFragmentTexture:(id<MTLTexture>)t atTextureIndex:(NSUInteger)ti samplerState:(id<MTLSamplerState>)s atSamplerIndex:(NSUInteger)si
{
	az_re_bind_tex(self, AZ_BIND_STAGE_FRAGMENT, t, ti);
	az_re_bind_samp(self, AZ_BIND_STAGE_FRAGMENT, s, -1.0f, -1.0f, si);
}
- (void)setFragmentTexture:(id<MTLTexture>)t atTextureIndex:(NSUInteger)ti
              samplerState:(id<MTLSamplerState>)s atSamplerIndex:(NSUInteger)si
               lodMinClamp:(float)a lodMaxClamp:(float)b
{
	az_re_bind_tex(self, AZ_BIND_STAGE_FRAGMENT, t, ti);
	az_re_bind_samp(self, AZ_BIND_STAGE_FRAGMENT, s, a < 0.0f ? 0.0f : a, b < 0.0f ? 0.0f : b, si);
}
- (void)setVertexTexture:(id<MTLTexture>)t atTextureIndex:(NSUInteger)ti
            samplerState:(id<MTLSamplerState>)s atSamplerIndex:(NSUInteger)si
{
	az_re_bind_tex(self, AZ_BIND_STAGE_VERTEX, t, ti);
	az_re_bind_samp(self, AZ_BIND_STAGE_VERTEX, s, -1.0f, -1.0f, si);
}

/* ---- Draw 调用 ---- */
- (void)drawPrimitives:(MTLPrimitiveType)primitiveType vertexStart:(NSUInteger)vertexStart
           vertexCount:(NSUInteger)vertexCount instanceCount:(NSUInteger)instanceCount baseInstance:(NSUInteger)baseInstance
{
	if (_noOpPass || _stream == NULL) return;
	(void)az_cmd_draw(_stream, (uint32_t)primitiveType, (uint32_t)vertexStart, (uint32_t)vertexCount,
	    (uint32_t)instanceCount, (uint32_t)baseInstance);
}

- (void)drawPrimitives:(MTLPrimitiveType)t vertexStart:(NSUInteger)s vertexCount:(NSUInteger)c instanceCount:(NSUInteger)ic
{
	[self drawPrimitives:t vertexStart:s vertexCount:c instanceCount:ic baseInstance:0u];
}

- (void)drawPrimitives:(MTLPrimitiveType)t vertexStart:(NSUInteger)s vertexCount:(NSUInteger)c
{
	[self drawPrimitives:t vertexStart:s vertexCount:c instanceCount:1u baseInstance:0u];
}

- (void)drawIndexedPrimitives:(MTLPrimitiveType)primitiveType indexCount:(NSUInteger)indexCount
                    indexType:(MTLIndexType)indexType indexBuffer:(id<MTLBuffer>)indexBuffer
            indexBufferOffset:(NSUInteger)indexBufferOffset instanceCount:(NSUInteger)instanceCount
                   baseVertex:(NSInteger)baseVertex baseInstance:(NSUInteger)baseInstance
{
	if (_noOpPass || _stream == NULL) return;
	if (!az_is_buffer_obj(indexBuffer)) {
		[_cb azRefuse:@"foreign index buffer"];
		return;
	}
	az_cb_keep_fast(_cb, indexBuffer);
	(void)az_cmd_draw_indexed(_stream, (uint32_t)primitiveType, (uint32_t)indexCount, (uint32_t)indexType,
	    ((AZMetalBuffer *)indexBuffer)->_handle, (uint64_t)indexBufferOffset,
	    (uint32_t)instanceCount, (int32_t)baseVertex, (uint32_t)baseInstance);
}

- (void)drawIndexedPrimitives:(MTLPrimitiveType)t indexCount:(NSUInteger)n indexType:(MTLIndexType)k
                  indexBuffer:(id<MTLBuffer>)b indexBufferOffset:(NSUInteger)o instanceCount:(NSUInteger)ic
{
	[self drawIndexedPrimitives:t indexCount:n indexType:k indexBuffer:b indexBufferOffset:o
	              instanceCount:ic baseVertex:0 baseInstance:0u];
}

- (void)drawIndexedPrimitives:(MTLPrimitiveType)t indexCount:(NSUInteger)n indexType:(MTLIndexType)k
                  indexBuffer:(id<MTLBuffer>)b indexBufferOffset:(NSUInteger)o
{
	[self drawIndexedPrimitives:t indexCount:n indexType:k indexBuffer:b indexBufferOffset:o
	              instanceCount:1u baseVertex:0 baseInstance:0u];
}

- (void)drawPrimitives:(MTLPrimitiveType)t indirectBuffer:(id<MTLBuffer>)ib indirectBufferOffset:(NSUInteger)io
{
	if (_noOpPass || _stream == NULL) return;
	if (!az_is_buffer_obj(ib)) {
		[_cb azRefuse:@"foreign indirect draw buffer"];
		return;
	}
	az_cb_keep_fast(_cb, ib);
	(void)az_cmd_draw_indirect(_stream, (uint32_t)t, false, 0u, ((AZMetalBuffer *)ib)->_handle, (uint64_t)io, NULL, 0ULL);
}

- (void)drawIndexedPrimitives:(MTLPrimitiveType)t indexType:(MTLIndexType)k indexBuffer:(id<MTLBuffer>)idxBuf
            indexBufferOffset:(NSUInteger)idxOff indirectBuffer:(id<MTLBuffer>)ib indirectBufferOffset:(NSUInteger)io
{
	if (_noOpPass || _stream == NULL) return;
	if (!az_is_buffer_obj(idxBuf) || !az_is_buffer_obj(ib)) {
		[_cb azRefuse:@"foreign indirect indexed draw buffer"];
		return;
	}
	az_cb_keep_fast(_cb, idxBuf);
	az_cb_keep_fast(_cb, ib);
	(void)az_cmd_draw_indirect(_stream, (uint32_t)t, true, (uint32_t)k, ((AZMetalBuffer *)ib)->_handle, (uint64_t)io,
	    ((AZMetalBuffer *)idxBuf)->_handle, (uint64_t)idxOff);
}

- (void)updateFence:(id<MTLFence>)fence afterStages:(MTLRenderStages)stages
{
	if (!_noOpPass && _stream != NULL && az_is_fence_obj(fence)) {
		az_cb_keep_fast(_cb, fence);
		(void)az_cmd_update_fence(_stream, ((AZMetalFence *)fence)->_handle, (uint32_t)stages);
	}
}

- (void)waitForFence:(id<MTLFence>)fence beforeStages:(MTLRenderStages)stages
{
	if (!_noOpPass && _stream != NULL && az_is_fence_obj(fence)) {
		az_cb_keep_fast(_cb, fence);
		(void)az_cmd_wait_fence(_stream, ((AZMetalFence *)fence)->_handle, (uint32_t)stages);
	}
}

- (void)memoryBarrierWithScope:(MTLBarrierScope)scope afterStages:(MTLRenderStages)after beforeStages:(MTLRenderStages)before
{
	if (!_noOpPass && _stream != NULL) {
		(void)az_cmd_memory_barrier(_stream, (uint32_t)scope, (uint32_t)after, (uint32_t)before);
	}
}

- (void)memoryBarrierWithResources:(const id<MTLResource> *)resources count:(NSUInteger)count
                       afterStages:(MTLRenderStages)after beforeStages:(MTLRenderStages)before
{
	(void)resources; (void)count;
	if (!_noOpPass && _stream != NULL) {
		(void)az_cmd_memory_barrier(_stream, (uint32_t)(MTLBarrierScopeBuffers | MTLBarrierScopeTextures),
		    (uint32_t)after, (uint32_t)before);
	}
}

- (void)setColorStoreAction:(MTLStoreAction)storeAction atIndex:(NSUInteger)colorAttachmentIndex
{
	if (!_noOpPass && _stream != NULL) {
		az_cmd_set_color_store_action(_stream, (uint32_t)colorAttachmentIndex, (uint32_t)storeAction);
	}
}

- (void)setDepthStoreAction:(MTLStoreAction)storeAction
{
	if (!_noOpPass && _stream != NULL) {
		az_cmd_set_depth_store_action(_stream, (uint32_t)storeAction);
	}
}

- (void)setStencilStoreAction:(MTLStoreAction)storeAction
{
	if (!_noOpPass && _stream != NULL) {
		az_cmd_set_stencil_store_action(_stream, (uint32_t)storeAction);
	}
}

- (void)setColorStoreActionOptions:(MTLStoreActionOptions)storeActionOptions atIndex:(NSUInteger)colorAttachmentIndex
{
	(void)storeActionOptions; (void)colorAttachmentIndex;
}

- (void)setDepthStoreActionOptions:(MTLStoreActionOptions)storeActionOptions { (void)storeActionOptions; }
- (void)setStencilStoreActionOptions:(MTLStoreActionOptions)storeActionOptions { (void)storeActionOptions; }
- (NSUInteger)tileWidth { return 0u; }
- (NSUInteger)tileHeight { return 0u; }
- (void)setTileBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index
{
	(void)bytes; (void)length; (void)index;
	[_cb azRefuse:@"tile shaders are not supported"];
}
- (void)setTileBuffer:(id<MTLBuffer>)buf offset:(NSUInteger)offset atIndex:(NSUInteger)index
{
	(void)buf; (void)offset; (void)index;
	[_cb azRefuse:@"tile shaders are not supported"];
}
- (void)setTileTexture:(id<MTLTexture>)tex atIndex:(NSUInteger)index
{
	(void)tex; (void)index;
	[_cb azRefuse:@"tile shaders are not supported"];
}
- (void)dispatchThreadsPerTile:(MTLSize)threadsPerTile
{
	(void)threadsPerTile;
	[_cb azRefuse:@"tile shaders are not supported"];
}
- (void)useHeap:(id<MTLHeap>)heap { (void)heap; }
- (void)useHeap:(id<MTLHeap>)heap stages:(MTLRenderStages)stages { (void)heap; (void)stages; }
- (void)useHeaps:(const id<MTLHeap> *)heaps count:(NSUInteger)count { (void)heaps; (void)count; }
- (void)useHeaps:(const id<MTLHeap> *)heaps count:(NSUInteger)count stages:(MTLRenderStages)stages
{
	(void)heaps; (void)count; (void)stages;
}

- (void)useResource:(id<MTLResource>)r usage:(MTLResourceUsage)u { (void)u; if (r != nil) az_cb_keep_fast(_cb, r); }
- (void)useResource:(id<MTLResource>)r usage:(MTLResourceUsage)u stages:(MTLRenderStages)s { (void)u; (void)s; if (r != nil) az_cb_keep_fast(_cb, r); }
- (void)useResources:(const id<MTLResource> *)rs count:(NSUInteger)c usage:(MTLResourceUsage)u
{
	(void)u;
	for (NSUInteger i = 0u; i < c; i++) if (rs[i] != nil) az_cb_keep_fast(_cb, rs[i]);
}
- (void)useResources:(const id<MTLResource> *)rs count:(NSUInteger)c usage:(MTLResourceUsage)u stages:(MTLRenderStages)s
{
	(void)u; (void)s;
	for (NSUInteger i = 0u; i < c; i++) if (rs[i] != nil) az_cb_keep_fast(_cb, rs[i]);
}

AZ_FE_SAFE_FORWARDING_WITH_BASE("_MTLCommandEncoder")

@end

/* ============================================================================
 * AZMetalComputeCommandEncoder 实现
 * ============================================================================ */

@implementation AZMetalComputeCommandEncoder

+ (void)initialize
{
	if (self == [AZMetalComputeCommandEncoder class]) {
		az_fe_adopt_protocol(self, @protocol(MTLComputeCommandEncoder), "MTLComputeCommandEncoder");
		az_fe_adopt_protocol(self, objc_getProtocol("MTLComputeCommandEncoderSPI"), "MTLComputeCommandEncoderSPI");
		az_fe_adopt_protocol(self, @protocol(MTLCommandEncoder), "MTLCommandEncoder");
	}
}

- (instancetype)initWithCB:(AZMetalCommandBuffer *)cb
{
	self = [super init];
	if (self != nil) {
		_cb = [cb retain];
		_stream = cb->_stream;
		_ended = NO;
		[_cb setCurrentCommandEncoder:self];
	}
	return self;
}

- (void)endEncoding
{
	if (!_ended) {
		_ended = YES;
		if (_stream != NULL) {
			(void)az_cmd_end_compute(_stream);
		}
		_stream = NULL;
		if (_cb != nil) {
			if ([_cb currentCommandEncoder] == self) {
				[_cb setCurrentCommandEncoder:nil];
			}
			[_cb release];
			_cb = nil;
		}
	}
}

- (void)dealloc
{
	if (!_ended) {
		[self endEncoding];
	}
	if (_cb != nil) {
		[_cb release];
		_cb = nil;
	}
	[super dealloc];
}

- (id<MTLDevice>)device { return _cb != nil ? (id<MTLDevice>)_cb->_queue->_device : nil; }
- (id<MTLCommandBuffer>)commandBuffer { return (id<MTLCommandBuffer>)_cb; }
- (MTLDispatchType)dispatchType { return MTLDispatchTypeSerial; }
- (uint64_t)globalTraceObjectID { return (uint64_t)(uintptr_t)self; } /* Flutter Impeller 实测查询 */
- (NSUInteger)getType { return 1u; }
- (NSUInteger)numThisEncoder { return 0u; }
- (void)insertDebugSignpost:(NSString *)string { (void)string; }
- (void)pushDebugGroup:(NSString *)string { (void)string; }
- (void)popDebugGroup {}
- (void)setThreadgroupPackingDisabled:(BOOL)disabled { (void)disabled; }

- (void)setComputePipelineState:(id<MTLComputePipelineState>)state
{
	if (_stream == NULL) return;
	if (!az_is_compute_pso_obj(state)) {
		[_cb azRefuse:@"foreign compute pipeline state"];
		return;
	}
	az_cb_keep_fast(_cb, state);
	az_cmd_set_compute_pso(_stream, ((AZMetalComputePipelineState *)state)->_azHandle);
}

- (void)setBuffer:(id<MTLBuffer>)buf offset:(NSUInteger)offset atIndex:(NSUInteger)index
{
	if (_stream == NULL) return;
	if (buf != nil && !az_is_buffer_obj(buf)) { [_cb azRefuse:@"foreign compute buffer"]; return; }
	if (buf != nil) az_cb_keep_fast(_cb, buf);
	az_cmd_set_buffer(_stream, AZ_BIND_STAGE_COMPUTE, (uint32_t)index,
	    buf != nil ? ((AZMetalBuffer *)buf)->_handle : NULL, (uint64_t)offset);
}

- (void)setBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index
{
	if (_stream != NULL) az_cmd_set_buffer_offset(_stream, AZ_BIND_STAGE_COMPUTE, (uint32_t)index, (uint64_t)offset);
}

- (void)setBuffers:(const id<MTLBuffer> *)b offsets:(const NSUInteger *)o withRange:(NSRange)r
{
	for (NSUInteger k = 0u; k < r.length; k++) [self setBuffer:b[k] offset:o[k] atIndex:r.location + k];
}

- (void)setBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index
{
	if (_stream != NULL) (void)az_cmd_set_bytes(_stream, AZ_BIND_STAGE_COMPUTE, (uint32_t)index, bytes, (uint32_t)length);
}

- (void)setTexture:(id<MTLTexture>)tex atIndex:(NSUInteger)index
{
	if (_stream == NULL) return;
	if (tex != nil && !az_is_texture_obj(tex)) { [_cb azRefuse:@"foreign compute texture"]; return; }
	if (tex != nil) {
		AZMetalTexture *azTex = (AZMetalTexture *)tex;
		if (__builtin_expect(azTex->_shadowMode != 0u || azTex->_parentTexture != nil, 0)) {
			[azTex azRefreshShadowIfNeeded];
			if ([azTex azIsShadowWritable]) {
				[_cb azTrackShadowWrite:azTex];
			}
		}
		az_cb_keep_fast(_cb, tex);
	}
	az_cmd_set_texture(_stream, AZ_BIND_STAGE_COMPUTE, (uint32_t)index,
	    tex != nil ? ((AZMetalTexture *)tex)->_handle : NULL);
}

- (void)setTextures:(const id<MTLTexture> *)t withRange:(NSRange)r
{
	for (NSUInteger k = 0u; k < r.length; k++) [self setTexture:t[k] atIndex:r.location + k];
}

- (void)setSamplerState:(id<MTLSamplerState>)s lodMinClamp:(float)a lodMaxClamp:(float)b atIndex:(NSUInteger)i
{
	if (_stream == NULL) return;
	if (s != nil && !az_is_sampler_obj(s)) { [_cb azRefuse:@"foreign compute sampler"]; return; }
	if (s != nil) az_cb_keep_fast(_cb, s);
	az_cmd_set_sampler(_stream, AZ_BIND_STAGE_COMPUTE, (uint32_t)i,
	    s != nil ? ((AZMetalSampler *)s)->_azHandle : NULL, a < 0.0f ? 0.0f : a, b < 0.0f ? 0.0f : b);
}

- (void)setSamplerState:(id<MTLSamplerState>)s atIndex:(NSUInteger)i
{
	if (_stream == NULL) return;
	if (s != nil && !az_is_sampler_obj(s)) { [_cb azRefuse:@"foreign compute sampler"]; return; }
	if (s != nil) az_cb_keep_fast(_cb, s);
	az_cmd_set_sampler(_stream, AZ_BIND_STAGE_COMPUTE, (uint32_t)i,
	    s != nil ? ((AZMetalSampler *)s)->_azHandle : NULL, -1.0f, -1.0f);
}
- (void)setSamplerStates:(const id<MTLSamplerState> *)s withRange:(NSRange)r
{
	for (NSUInteger k = 0u; k < r.length; k++) [self setSamplerState:s[k] atIndex:r.location + k];
}
- (void)setSamplerStates:(const id<MTLSamplerState> *)s lodMinClamps:(const float *)a lodMaxClamps:(const float *)b withRange:(NSRange)r
{
	for (NSUInteger k = 0u; k < r.length; k++) [self setSamplerState:s[k] lodMinClamp:a[k] lodMaxClamp:b[k] atIndex:r.location + k];
}

- (void)setThreadgroupMemoryLength:(NSUInteger)length atIndex:(NSUInteger)index
{
	if (_stream != NULL) az_cmd_set_tg_memory(_stream, (uint32_t)index, (uint32_t)length);
}

- (void)dispatchThreadgroups:(MTLSize)grid threadsPerThreadgroup:(MTLSize)tg
{
	if (_stream == NULL) return;
	uint32_t g3[3] = { (uint32_t)grid.width, (uint32_t)grid.height, (uint32_t)grid.depth };
	uint32_t t3[3] = { (uint32_t)tg.width, (uint32_t)tg.height, (uint32_t)tg.depth };
	(void)az_cmd_dispatch(_stream, false, g3, t3);
}

- (void)dispatchThreads:(MTLSize)threads threadsPerThreadgroup:(MTLSize)tg
{
	if (_stream == NULL) return;
	uint32_t g3[3] = { (uint32_t)threads.width, (uint32_t)threads.height, (uint32_t)threads.depth };
	uint32_t t3[3] = { (uint32_t)tg.width, (uint32_t)tg.height, (uint32_t)tg.depth };
	(void)az_cmd_dispatch(_stream, true, g3, t3);
}

- (void)dispatchThreadgroupsWithIndirectBuffer:(id<MTLBuffer>)ib indirectBufferOffset:(NSUInteger)io
                         threadsPerThreadgroup:(MTLSize)tg
{
	if (_stream == NULL) return;
	if (!az_is_buffer_obj(ib)) { [_cb azRefuse:@"foreign indirect dispatch buffer"]; return; }
	az_cb_keep_fast(_cb, ib);
	uint32_t t3[3] = { (uint32_t)tg.width, (uint32_t)tg.height, (uint32_t)tg.depth };
	(void)az_cmd_dispatch_indirect(_stream, ((AZMetalBuffer *)ib)->_handle, (uint64_t)io, t3);
}

- (void)updateFence:(id<MTLFence>)fence
{
	if (_stream != NULL && az_is_fence_obj(fence)) {
		az_cb_keep_fast(_cb, fence);
		(void)az_cmd_update_fence(_stream, ((AZMetalFence *)fence)->_handle, 0u);
	}
}

- (void)waitForFence:(id<MTLFence>)fence
{
	if (_stream != NULL && az_is_fence_obj(fence)) {
		az_cb_keep_fast(_cb, fence);
		(void)az_cmd_wait_fence(_stream, ((AZMetalFence *)fence)->_handle, 0u);
	}
}

- (void)memoryBarrierWithScope:(MTLBarrierScope)scope
{
	if (_stream != NULL) (void)az_cmd_memory_barrier(_stream, (uint32_t)scope, 0u, 0u);
}

- (void)memoryBarrierWithResources:(const id<MTLResource> *)resources count:(NSUInteger)count
{
	(void)resources; (void)count;
	if (_stream != NULL) {
		(void)az_cmd_memory_barrier(_stream, (uint32_t)(MTLBarrierScopeBuffers | MTLBarrierScopeTextures), 0u, 0u);
	}
}

- (void)useHeap:(id<MTLHeap>)heap { (void)heap; }
- (void)useHeaps:(const id<MTLHeap> *)heaps count:(NSUInteger)count { (void)heaps; (void)count; }

- (void)useResource:(id<MTLResource>)r usage:(MTLResourceUsage)u { (void)u; if (r != nil) az_cb_keep_fast(_cb, r); }
- (void)useResources:(const id<MTLResource> *)rs count:(NSUInteger)c usage:(MTLResourceUsage)u
{
	(void)u;
	for (NSUInteger i = 0u; i < c; i++) if (rs[i] != nil) az_cb_keep_fast(_cb, rs[i]);
}

AZ_FE_SAFE_FORWARDING_WITH_BASE("_MTLCommandEncoder")

@end

/* ============================================================================
 * AZMetalBlitCommandEncoder 实现
 * ============================================================================ */

@implementation AZMetalBlitCommandEncoder

+ (void)initialize
{
	if (self == [AZMetalBlitCommandEncoder class]) {
		az_fe_adopt_protocol(self, @protocol(MTLBlitCommandEncoder), "MTLBlitCommandEncoder");
		az_fe_adopt_protocol(self, objc_getProtocol("MTLBlitCommandEncoderSPI"), "MTLBlitCommandEncoderSPI");
		az_fe_adopt_protocol(self, @protocol(MTLCommandEncoder), "MTLCommandEncoder");
	}
}

- (instancetype)initWithCB:(AZMetalCommandBuffer *)cb
{
	self = [super init];
	if (self != nil) {
		_cb = [cb retain];
		_stream = cb->_stream;
		_ended = NO;
		[_cb setCurrentCommandEncoder:self];
	}
	return self;
}

- (void)endEncoding
{
	if (!_ended) {
		_ended = YES;
		_stream = NULL;
		if (_cb != nil) {
			if ([_cb currentCommandEncoder] == self) {
				[_cb setCurrentCommandEncoder:nil];
			}
			[_cb release];
			_cb = nil;
		}
	}
}

- (void)dealloc
{
	if (!_ended) {
		[self endEncoding];
	}
	if (_cb != nil) {
		[_cb release];
		_cb = nil;
	}
	[super dealloc];
}

- (id<MTLDevice>)device { return _cb != nil ? (id<MTLDevice>)_cb->_queue->_device : nil; }
- (id<MTLCommandBuffer>)commandBuffer { return (id<MTLCommandBuffer>)_cb; }
- (uint64_t)globalTraceObjectID { return (uint64_t)(uintptr_t)self; }
- (NSUInteger)getType { return 2u; }
- (NSUInteger)numThisEncoder { return 0u; }
- (void)insertDebugSignpost:(NSString *)string { (void)string; }
- (void)pushDebugGroup:(NSString *)string { (void)string; }
- (void)popDebugGroup {}
- (void)setThreadgroupPackingDisabled:(BOOL)disabled { (void)disabled; }
- (void)synchronizeResource:(id<MTLResource>)resource { (void)resource; }
- (void)synchronizeTexture:(id<MTLTexture>)t slice:(NSUInteger)s level:(NSUInteger)l { (void)t; (void)s; (void)l; }
- (void)optimizeContentsForGPUAccess:(id<MTLTexture>)t { (void)t; }
- (void)optimizeContentsForGPUAccess:(id<MTLTexture>)t slice:(NSUInteger)s level:(NSUInteger)l { (void)t; (void)s; (void)l; }
- (void)optimizeContentsForCPUAccess:(id<MTLTexture>)t { (void)t; }

- (void)fillBuffer:(id<MTLBuffer>)buffer range:(NSRange)range value:(uint8_t)value
{
	if (_stream == NULL) return;
	if (!az_is_buffer_obj(buffer)) { [_cb azRefuse:@"foreign blit fill buffer"]; return; }
	az_cb_keep_fast(_cb, buffer);
	(void)az_cmd_blit_fill(_stream, ((AZMetalBuffer *)buffer)->_handle, (uint64_t)range.location, (uint64_t)range.length, value);
}

- (void)copyFromBuffer:(id<MTLBuffer>)src sourceOffset:(NSUInteger)srcOff
              toBuffer:(id<MTLBuffer>)dst destinationOffset:(NSUInteger)dstOff size:(NSUInteger)size
{
	if (_stream == NULL) return;
	if (!az_is_buffer_obj(src) || !az_is_buffer_obj(dst)) { [_cb azRefuse:@"foreign blit copy buffer"]; return; }
	az_cb_keep_fast(_cb, src);
	az_cb_keep_fast(_cb, dst);
	(void)az_cmd_blit_copy_buf(_stream, ((AZMetalBuffer *)src)->_handle, (uint64_t)srcOff,
	    ((AZMetalBuffer *)dst)->_handle, (uint64_t)dstOff, (uint64_t)size);
}

- (void)copyFromTexture:(id<MTLTexture>)src sourceSlice:(NSUInteger)ss sourceLevel:(NSUInteger)sl
           sourceOrigin:(MTLOrigin)so sourceSize:(MTLSize)sz
              toTexture:(id<MTLTexture>)dst destinationSlice:(NSUInteger)ds destinationLevel:(NSUInteger)dl
      destinationOrigin:(MTLOrigin)dO
{
	if (_stream == NULL) return;
	if (!az_is_texture_obj(src) || !az_is_texture_obj(dst)) { [_cb azRefuse:@"foreign blit copy texture"]; return; }
	AZMetalTexture *azSrc = (AZMetalTexture *)src;
	if (__builtin_expect(azSrc->_shadowMode != 0u || azSrc->_parentTexture != nil, 0)) {
		[azSrc azRefreshShadowIfNeeded];
	}
	AZMetalTexture *azDst = (AZMetalTexture *)dst;
	if (__builtin_expect(azDst->_shadowMode != 0u || azDst->_parentTexture != nil, 0)) {
		[azDst azMarkShadowWritable];
		[azDst azRefreshShadowIfNeeded];
		[_cb azTrackShadowWrite:azDst];
	}
	az_cb_keep_fast(_cb, src);
	az_cb_keep_fast(_cb, dst);
	uint32_t s3[3] = { (uint32_t)so.x, (uint32_t)so.y, (uint32_t)so.z };
	uint32_t z3[3] = { (uint32_t)sz.width, (uint32_t)sz.height, (uint32_t)sz.depth };
	uint32_t d3[3] = { (uint32_t)dO.x, (uint32_t)dO.y, (uint32_t)dO.z };
	(void)az_cmd_blit_copy_tex(_stream, ((AZMetalTexture *)src)->_handle, (uint32_t)ss, (uint32_t)sl, s3, z3,
	    ((AZMetalTexture *)dst)->_handle, (uint32_t)ds, (uint32_t)dl, d3);
}

- (void)copyFromTexture:(id<MTLTexture>)src toTexture:(id<MTLTexture>)dst
{
	if (_stream == NULL || !az_is_texture_obj(src) || !az_is_texture_obj(dst)) {
		[_cb azRefuse:@"foreign blit full texture copy"];
		return;
	}
	NSUInteger levels = [src mipmapLevelCount] < [dst mipmapLevelCount] ? [src mipmapLevelCount] : [dst mipmapLevelCount];
	NSUInteger slices = [src arrayLength] < [dst arrayLength] ? [src arrayLength] : [dst arrayLength];
	for (NSUInteger sl = 0u; sl < slices; sl++) {
		for (NSUInteger lv = 0u; lv < levels; lv++) {
			NSUInteger w = ([src width] >> lv) > 0u ? ([src width] >> lv) : 1u;
			NSUInteger h = ([src height] >> lv) > 0u ? ([src height] >> lv) : 1u;
			NSUInteger d = ([src depth] >> lv) > 0u ? ([src depth] >> lv) : 1u;
			[self copyFromTexture:src sourceSlice:sl sourceLevel:lv sourceOrigin:MTLOriginMake(0, 0, 0)
			           sourceSize:MTLSizeMake(w, h, d) toTexture:dst destinationSlice:sl destinationLevel:lv
			    destinationOrigin:MTLOriginMake(0, 0, 0)];
		}
	}
}

- (void)copyFromTexture:(id<MTLTexture>)src sourceSlice:(NSUInteger)ss sourceLevel:(NSUInteger)sl
              toTexture:(id<MTLTexture>)dst destinationSlice:(NSUInteger)ds destinationLevel:(NSUInteger)dl
             sliceCount:(NSUInteger)sliceCount levelCount:(NSUInteger)levelCount
{
	if (_stream == NULL || !az_is_texture_obj(src) || !az_is_texture_obj(dst)) {
		[_cb azRefuse:@"foreign blit multi-slice texture copy"];
		return;
	}
	for (NSUInteger si = 0u; si < sliceCount; si++) {
		for (NSUInteger li = 0u; li < levelCount; li++) {
			NSUInteger lv = sl + li;
			NSUInteger w = ([src width] >> lv) > 0u ? ([src width] >> lv) : 1u;
			NSUInteger h = ([src height] >> lv) > 0u ? ([src height] >> lv) : 1u;
			NSUInteger d = ([src depth] >> lv) > 0u ? ([src depth] >> lv) : 1u;
			[self copyFromTexture:src sourceSlice:ss + si sourceLevel:lv sourceOrigin:MTLOriginMake(0, 0, 0)
			           sourceSize:MTLSizeMake(w, h, d) toTexture:dst destinationSlice:ds + si
			     destinationLevel:dl + li destinationOrigin:MTLOriginMake(0, 0, 0)];
		}
	}
}

- (void)copyFromBuffer:(id<MTLBuffer>)src sourceOffset:(NSUInteger)srcOff sourceBytesPerRow:(NSUInteger)bpr
    sourceBytesPerImage:(NSUInteger)bpi sourceSize:(MTLSize)sz toTexture:(id<MTLTexture>)dst
       destinationSlice:(NSUInteger)ds destinationLevel:(NSUInteger)dl destinationOrigin:(MTLOrigin)dO
                options:(MTLBlitOption)options
{
	(void)options;
	[self copyFromBuffer:src sourceOffset:srcOff sourceBytesPerRow:bpr sourceBytesPerImage:bpi
	          sourceSize:sz toTexture:dst destinationSlice:ds destinationLevel:dl destinationOrigin:dO];
}

- (void)copyFromTexture:(id<MTLTexture>)src sourceSlice:(NSUInteger)ss sourceLevel:(NSUInteger)sl
           sourceOrigin:(MTLOrigin)so sourceSize:(MTLSize)sz toBuffer:(id<MTLBuffer>)dst
      destinationOffset:(NSUInteger)dstOff destinationBytesPerRow:(NSUInteger)bpr destinationBytesPerImage:(NSUInteger)bpi
                options:(MTLBlitOption)options
{
	(void)options;
	[self copyFromTexture:src sourceSlice:ss sourceLevel:sl sourceOrigin:so sourceSize:sz
	             toBuffer:dst destinationOffset:dstOff destinationBytesPerRow:bpr destinationBytesPerImage:bpi];
}

- (void)copyFromBuffer:(id<MTLBuffer>)src sourceOffset:(NSUInteger)srcOff sourceBytesPerRow:(NSUInteger)bpr
    sourceBytesPerImage:(NSUInteger)bpi sourceSize:(MTLSize)sz toTexture:(id<MTLTexture>)dst
       destinationSlice:(NSUInteger)ds destinationLevel:(NSUInteger)dl destinationOrigin:(MTLOrigin)dO
{
	if (_stream == NULL) return;
	if (!az_is_buffer_obj(src) || !az_is_texture_obj(dst)) { [_cb azRefuse:@"foreign blit buf->tex"]; return; }
	AZMetalTexture *azDst = (AZMetalTexture *)dst;
	if (__builtin_expect(azDst->_shadowMode != 0u || azDst->_parentTexture != nil, 0)) {
		[azDst azMarkShadowWritable];
		[azDst azRefreshShadowIfNeeded];
		[_cb azTrackShadowWrite:azDst];
	}
	az_cb_keep_fast(_cb, src);
	az_cb_keep_fast(_cb, dst);
	uint32_t z3[3] = { (uint32_t)sz.width, (uint32_t)sz.height, (uint32_t)sz.depth };
	uint32_t d3[3] = { (uint32_t)dO.x, (uint32_t)dO.y, (uint32_t)dO.z };
	(void)az_cmd_blit_buf_to_tex(_stream, ((AZMetalBuffer *)src)->_handle, (uint64_t)srcOff, (uint64_t)bpr, (uint64_t)bpi,
	    z3, ((AZMetalTexture *)dst)->_handle, (uint32_t)ds, (uint32_t)dl, d3);
}

- (void)copyFromTexture:(id<MTLTexture>)src sourceSlice:(NSUInteger)ss sourceLevel:(NSUInteger)sl
           sourceOrigin:(MTLOrigin)so sourceSize:(MTLSize)sz toBuffer:(id<MTLBuffer>)dst
      destinationOffset:(NSUInteger)dstOff destinationBytesPerRow:(NSUInteger)bpr destinationBytesPerImage:(NSUInteger)bpi
{
	if (_stream == NULL) return;
	if (!az_is_texture_obj(src) || !az_is_buffer_obj(dst)) { [_cb azRefuse:@"foreign blit tex->buf"]; return; }
	AZMetalTexture *azSrc = (AZMetalTexture *)src;
	if (__builtin_expect(azSrc->_shadowMode != 0u || azSrc->_parentTexture != nil, 0)) {
		[azSrc azRefreshShadowIfNeeded];
	}
	az_cb_keep_fast(_cb, src);
	az_cb_keep_fast(_cb, dst);
	uint32_t s3[3] = { (uint32_t)so.x, (uint32_t)so.y, (uint32_t)so.z };
	uint32_t z3[3] = { (uint32_t)sz.width, (uint32_t)sz.height, (uint32_t)sz.depth };
	(void)az_cmd_blit_tex_to_buf(_stream, ((AZMetalTexture *)src)->_handle, (uint32_t)ss, (uint32_t)sl, s3, z3,
	    ((AZMetalBuffer *)dst)->_handle, (uint64_t)dstOff, (uint64_t)bpr, (uint64_t)bpi);
}

- (void)generateMipmapsForTexture:(id<MTLTexture>)tex
{
	if (_stream == NULL) return;
	if (!az_is_texture_obj(tex)) { [_cb azRefuse:@"foreign generateMipmaps texture"]; return; }
	az_cb_keep_fast(_cb, tex);
	(void)az_cmd_blit_gen_mips(_stream, ((AZMetalTexture *)tex)->_handle);
}

- (void)updateFence:(id<MTLFence>)fence
{
	if (_stream != NULL && az_is_fence_obj(fence)) {
		az_cb_keep_fast(_cb, fence);
		(void)az_cmd_update_fence(_stream, ((AZMetalFence *)fence)->_handle, 0u);
	}
}

- (void)waitForFence:(id<MTLFence>)fence
{
	if (_stream != NULL && az_is_fence_obj(fence)) {
		az_cb_keep_fast(_cb, fence);
		(void)az_cmd_wait_fence(_stream, ((AZMetalFence *)fence)->_handle, 0u);
	}
}

AZ_FE_SAFE_FORWARDING_WITH_BASE("_MTLCommandEncoder")

@end

/* ============================================================================
 * AZMetalCommandBuffer 实现
 * ============================================================================ */

@implementation AZMetalCommandBuffer

+ (void)initialize
{
	if (self == [AZMetalCommandBuffer class]) {
		az_fe_adopt_protocol(self, @protocol(MTLCommandBuffer), "MTLCommandBuffer");
		az_fe_adopt_protocol(self, objc_getProtocol("MTLCommandBufferSPI"), "MTLCommandBufferSPI");
	}
}

- (instancetype)initWithQueue:(AZMetalCommandQueue *)queue retainedReferences:(BOOL)retained
{
	return [self initWithQueue:queue retainedReferences:retained errorOptions:MTLCommandBufferErrorOptionNone];
}

- (instancetype)initWithQueue:(AZMetalCommandQueue *)queue retainedReferences:(BOOL)retained
                 errorOptions:(MTLCommandBufferErrorOption)errorOptions
{
	self = [super init];
	if (self != nil) {
		_queue = [queue retain];
		_stream = [queue azBorrowStream];
		_retainedRefs = az_cmd_resolve_cb_retained_refs(retained ? true : false) ? YES : NO;
		_errorOptions = errorOptions;
		_currentEncoder = nil;
		_retainedPtrs = _retainedInline;
		_retainedCap = (uint32_t)(sizeof(_retainedInline) / sizeof(_retainedInline[0]));
		_drawables = _drawablesInline;
		_drawableCap = (uint32_t)(sizeof(_drawablesInline) / sizeof(_drawablesInline[0]));
		_shadowWrites = _shadowWritesInline;
		_shadowWriteCap = (uint32_t)(sizeof(_shadowWritesInline) / sizeof(_shadowWritesInline[0]));
		_finalStatus = AZ_CB_STATUS_NOT_ENQUEUED;
		pthread_mutex_init(&_syncLock, NULL);
		pthread_cond_init(&_syncCond, NULL);
	}
	return self;
}

- (void)azReleaseRetainedResources
{
	for (uint32_t i = 0u; i < _retainedCount; i++) {
		[_retainedPtrs[i] release];
	}
	_retainedCount = 0u;
	memset(_recentRetained, 0, sizeof(_recentRetained));
	_recentPos = 0u;
}

- (void)dealloc
{
	[self azReleaseRetainedResources];
	if (_retainedPtrs != _retainedInline) {
		free(_retainedPtrs);
	}
	for (uint32_t i = 0u; i < _drawableCount; i++) {
		[_drawables[i].drawable release];
	}
	if (_drawables != _drawablesInline) {
		free(_drawables);
	}
	for (uint32_t i = 0u; i < _shadowWriteCount; i++) {
		[_shadowWrites[i] release];
	}
	if (_shadowWrites != _shadowWritesInline) {
		free(_shadowWrites);
	}
	az_free_handler_list(_schedHead);
	az_free_handler_list(_compHead);
	if (_ticket != NULL) {
		az_ticket_release(_ticket);
		_ticket = NULL;
	}
	if (_stream != NULL) {
		[_queue azReturnStream:_stream];
		_stream = NULL;
	}
	[_localError release];
	[_userDict release];
	[_queue release];
	pthread_cond_destroy(&_syncCond);
	pthread_mutex_destroy(&_syncLock);
	[super dealloc];
}

- (id<MTLDevice>)device { return (id<MTLDevice>)_queue->_device; }
- (id<MTLCommandQueue>)commandQueue { return (id<MTLCommandQueue>)_queue; }
- (BOOL)retainedReferences { return _retainedRefs; }
- (MTLCommandBufferErrorOption)errorOptions { return _errorOptions; }
- (void)setCurrentCommandEncoder:(id)encoder { _currentEncoder = encoder; }
- (id)currentCommandEncoder { return _currentEncoder; }
- (BOOL)isCommitted { return _committed; }
- (BOOL)committed { return _committed; }
- (uint64_t)protectionOptions { return _protectionOptions; }
- (void)setProtectionOptions:(uint64_t)options { _protectionOptions = options; }
- (void)setResponsibleTaskIDs:(const void *)ids count:(NSUInteger)count { (void)ids; (void)count; }
- (void)encodeCacheHintTag:(uint64_t)tag resourceGroups:(const id *)groups count:(NSUInteger)count
{
	(void)tag; (void)groups; (void)count;
}
- (void)encodeCacheHintFinalize:(uint64_t)tag resourceGroups:(const id *)groups count:(NSUInteger)count
{
	(void)tag; (void)groups; (void)count;
}
- (void)addPurgedResource:(id)resource { (void)resource; }
- (void)addPurgedHeap:(id)heap { (void)heap; }
- (void)enqueue {}
- (void)commitAndHold { [self commit]; }
- (BOOL)isProfilingEnabled { return NO; }
- (void)setProfilingEnabled:(BOOL)enabled { (void)enabled; }
- (NSDictionary *)profilingResults { return nil; }
- (void)setOwnedByGPU:(BOOL)owned { (void)owned; }
- (id)deadlineProfile { return nil; }
- (BOOL)synchronousDebugMode { return NO; }
- (void)setSynchronousDebugMode:(BOOL)mode { (void)mode; }
- (void)encodeDashboardTagForResourceGroup:(id)group { (void)group; }
- (void)encodeDashboardFinalizeForResourceGroup:(id)group dashboard:(uint64_t)d value:(uint64_t)v forIndex:(uint64_t)i
{
	(void)group; (void)d; (void)v; (void)i;
}
- (NSUInteger)listIndex { return 0u; }
- (uint64_t)globalTraceObjectID { return (uint64_t)(uintptr_t)self; }
- (id)logs { return nil; }
- (void)pushDebugGroup:(NSString *)string { (void)string; }
- (void)popDebugGroup {}
- (CFTimeInterval)kernelStartTime { return 0.0; }
- (CFTimeInterval)kernelEndTime { return 0.0; }

- (NSMutableDictionary *)userDictionary
{
	pthread_mutex_lock(&_syncLock);
	if (_userDict == nil) {
		_userDict = [[NSMutableDictionary alloc] init];
	}
	NSMutableDictionary *d = [[_userDict retain] autorelease];
	pthread_mutex_unlock(&_syncLock);
	return d;
}

- (void)azKeepObject:(id)obj { az_cb_keep_fast(self, obj); }

- (void)azTrackShadowWrite:(AZMetalTexture *)tex
{
	if (tex == nil) {
		return;
	}
	AZMetalTexture *root = tex;
	while (root->_parentTexture != nil) {
		root = root->_parentTexture;
	}
	if (root->_rotationBacking != nil) root = root->_rotationBacking;
	if (root->_shadowMode != 1u || !root->_shadowWritable) {
		return;
	}
	pthread_mutex_lock(&_syncLock);
	for (uint32_t i = 0u; i < _shadowWriteCount; i++) {
		if (_shadowWrites[i] == root) {
			pthread_mutex_unlock(&_syncLock);
			return;
		}
	}
	if (_shadowWriteCount == _shadowWriteCap) {
		uint32_t nextCap = _shadowWriteCap * 2u;
		AZMetalTexture **grown = (AZMetalTexture **)malloc(nextCap * sizeof(*grown));
		if (grown == NULL) {
			pthread_mutex_unlock(&_syncLock);
			return;
		}
		memcpy(grown, _shadowWrites, _shadowWriteCount * sizeof(*grown));
		if (_shadowWrites != _shadowWritesInline) {
			free(_shadowWrites);
		}
		_shadowWrites = grown;
		_shadowWriteCap = nextCap;
	}
	_shadowWrites[_shadowWriteCount++] = [root retain];
	pthread_mutex_unlock(&_syncLock);
}

- (void)azRefuse:(NSString *)reason
{
	pthread_mutex_lock(&_syncLock);
	BOOL first = !_failedLocally;
	if (first) {
		_failedLocally = YES;
		_localError = [reason copy];
		if (_stream != NULL) {
			az_cmd_stream_fail(_stream, [reason UTF8String]);
		}
	}
	pthread_mutex_unlock(&_syncLock);
	if (first) {
		az_fe_log("commandBuffer refused: %s\n", [reason UTF8String]);
	}
}

- (MTLCommandBufferStatus)status
{
	pthread_mutex_lock(&_syncLock);
	if (_failedLocally) {
		pthread_mutex_unlock(&_syncLock);
		return MTLCommandBufferStatusError;
	}
	if (_gpuDone) {
		MTLCommandBufferStatus s = (MTLCommandBufferStatus)_finalStatus;
		pthread_mutex_unlock(&_syncLock);
		return s;
	}
	az_cmd_ticket_t *tk = _ticket;
	if (tk != NULL) az_ticket_retain(tk);
	BOOL schedDone = _schedDone;
	BOOL committed = _committed;
	pthread_mutex_unlock(&_syncLock);
	if (tk != NULL) {
		MTLCommandBufferStatus st = (MTLCommandBufferStatus)az_ticket_status(tk);
		az_ticket_release(tk);
		return st;
	}
	if (schedDone) {
		return MTLCommandBufferStatusScheduled;
	}
	return committed ? MTLCommandBufferStatusCommitted : MTLCommandBufferStatusNotEnqueued;
}

- (NSError *)error
{
	pthread_mutex_lock(&_syncLock);
	BOOL failed = _failedLocally;
	NSString *localMsg = failed ? [[_localError retain] autorelease] : nil;
	az_cmd_ticket_t *tk = _ticket;
	if (tk != NULL) az_ticket_retain(tk);
	int32_t errCode = _finalErrCode;
	pthread_mutex_unlock(&_syncLock);

	if (failed) {
		if (tk != NULL) az_ticket_release(tk);
		return az_fe_make_error(MTLCommandBufferErrorDomain, MTLCommandBufferErrorInternal,
		    localMsg != nil ? localMsg : @"local encode failure");
	}
	if ([self status] != MTLCommandBufferStatusError) {
		if (tk != NULL) az_ticket_release(tk);
		return nil;
	}
	const char *msg = tk != NULL ? az_ticket_error_string(tk) : "GPU execution error";
	NSString *errStr = [NSString stringWithUTF8String:msg != NULL ? msg : "GPU error"];
	if (tk != NULL) az_ticket_release(tk);
	return az_fe_make_error(MTLCommandBufferErrorDomain,
	    errCode != 0 ? (NSInteger)errCode : MTLCommandBufferErrorInternal, errStr);
}

- (CFTimeInterval)GPUStartTime
{
	double s = 0.0, e = 0.0;
	pthread_mutex_lock(&_syncLock);
	az_cmd_ticket_t *tk = _ticket;
	if (tk != NULL) az_ticket_retain(tk);
	pthread_mutex_unlock(&_syncLock);
	if (tk != NULL) {
		az_ticket_gpu_times(tk, &s, &e);
		az_ticket_release(tk);
	}
	return s;
}

- (CFTimeInterval)GPUEndTime
{
	double s = 0.0, e = 0.0;
	pthread_mutex_lock(&_syncLock);
	az_cmd_ticket_t *tk = _ticket;
	if (tk != NULL) az_ticket_retain(tk);
	pthread_mutex_unlock(&_syncLock);
	if (tk != NULL) {
		az_ticket_gpu_times(tk, &s, &e);
		az_ticket_release(tk);
	}
	return e;
}

- (void)addScheduledHandler:(MTLCommandBufferHandler)block
{
	if (block == nil) return;
	az_handler_node_t *node = (az_handler_node_t *)malloc(sizeof(*node));
	if (node == NULL) return;
	node->block = Block_copy(block);
	node->next = NULL;

	pthread_mutex_lock(&_syncLock);
	BOOL already = _schedDone;
	if (!already) {
		if (_schedTail != NULL) _schedTail->next = node;
		else _schedHead = node;
		_schedTail = node;
	}
	pthread_mutex_unlock(&_syncLock);

	if (already) {
		az_run_and_free_handlers(node, (id<MTLCommandBuffer>)self);
	}
}

- (void)addCompletedHandler:(MTLCommandBufferHandler)block
{
	if (block == nil) return;
	az_handler_node_t *node = (az_handler_node_t *)malloc(sizeof(*node));
	if (node == NULL) return;
	node->block = Block_copy(block);
	node->next = NULL;

	pthread_mutex_lock(&_syncLock);
	BOOL already = _gpuDone;
	if (!already) {
		if (_compTail != NULL) _compTail->next = node;
		else _compHead = node;
		_compTail = node;
	}
	pthread_mutex_unlock(&_syncLock);

	if (already) {
		az_run_and_free_handlers(node, (id<MTLCommandBuffer>)self);
	}
}

- (void)azQueueDrawable:(id<MTLDrawable>)drawable kind:(uint8_t)kind timeArg:(double)timeArg
{
	if (drawable == nil) return;
	az_drawable_item_t item;
	item.drawable = [drawable retain];
	item.kind = kind;
	item.time_arg = timeArg;

	BOOL immediate = NO;
	pthread_mutex_lock(&_syncLock);
	if (_compDone) {
		immediate = YES;
	} else {
		if (_drawableCount == _drawableCap) {
			uint32_t nextCap = _drawableCap * 2u;
			az_drawable_item_t *grown = (az_drawable_item_t *)malloc(nextCap * sizeof(*grown));
			if (grown == NULL) {
				pthread_mutex_unlock(&_syncLock);
				[item.drawable release];
				return;
			}
			memcpy(grown, _drawables, _drawableCount * sizeof(*grown));
			if (_drawables != _drawablesInline) free(_drawables);
			_drawables = grown;
			_drawableCap = nextCap;
		}
		_drawables[_drawableCount++] = item;
	}
	pthread_mutex_unlock(&_syncLock);

	if (immediate) {
		az_present_drawable_item(&item);
		[item.drawable release];
	}
}

- (void)presentDrawable:(id<MTLDrawable>)drawable
{
	[self azQueueDrawable:drawable kind:0u timeArg:0.0];
}

- (void)presentDrawable:(id<MTLDrawable>)drawable atTime:(CFTimeInterval)presentationTime
{
	[self azQueueDrawable:drawable kind:1u timeArg:(double)presentationTime];
}

- (void)presentDrawable:(id<MTLDrawable>)drawable afterMinimumDuration:(CFTimeInterval)duration
{
	[self azQueueDrawable:drawable kind:2u timeArg:(double)duration];
}

- (void)encodeSignalEvent:(id<MTLEvent>)event value:(uint64_t)value
{
	if (_committed || _stream == NULL) return;
	if (!az_is_event_obj(event)) { [self azRefuse:@"foreign signal event"]; return; }
	az_cb_keep_fast(self, event);
	(void)az_cmd_signal_event(_stream, ((AZMetalEvent *)event)->_handle, value);
}

- (void)encodeWaitForEvent:(id<MTLEvent>)event value:(uint64_t)value
{
	if (_committed || _stream == NULL) return;
	if (!az_is_event_obj(event)) { [self azRefuse:@"foreign wait event"]; return; }
	_hasWaitEvent = YES;
	az_cb_keep_fast(self, event);
	(void)az_cmd_wait_event(_stream, ((AZMetalEvent *)event)->_handle, value);
}

static bool
az_fill_pass_att(AZMetalCommandBuffer *cb, MTLRenderPassAttachmentDescriptor *src, az_pass_attachment_t *dst,
    uint32_t *ioW, uint32_t *ioH, uint32_t *ioSamples, bool *outIsMemoryless)
{
	if (outIsMemoryless != NULL) {
		*outIsMemoryless = false;
	}
	id<MTLTexture> tex = [src texture];
	if (tex == nil) {
		return true;
	}
	if (!az_is_texture_obj(tex)) {
		return false;
	}
	AZMetalTexture *t = (AZMetalTexture *)tex;
	if (__builtin_expect(t->_shadowMode != 0u || t->_parentTexture != nil, 0)) {
		[t azMarkShadowWritable];
		[t azRefreshShadowIfNeeded];
		[cb azTrackShadowWrite:t];
	}
	az_cb_keep_fast(cb, t);
	const bool isMemoryless = az_cmd_is_memoryless_resource_options(t->_desc.resource_options);
	if (outIsMemoryless != NULL) {
		*outIsMemoryless = isMemoryless;
	}
	dst->tex = t->_handle;
	dst->level = (uint32_t)[src level];
	dst->slice = (uint32_t)[src slice];
	dst->depth_plane = (uint32_t)[src depthPlane];
	dst->load_action = (uint32_t)[src loadAction];
	dst->store_action = (uint32_t)[src storeAction];
	az_cmd_normalize_memoryless_actions(isMemoryless, &dst->load_action, &dst->store_action);
	uint32_t lv = dst->level;
	if (*ioW == 0u) {
		*ioW = (t->_desc.width >> lv) > 0u ? (t->_desc.width >> lv) : 1u;
	}
	if (*ioH == 0u) {
		*ioH = (t->_desc.height >> lv) > 0u ? (t->_desc.height >> lv) : 1u;
	}
	uint32_t attSamples = t->_desc.sample_count > 0u ? t->_desc.sample_count : 1u;
	if (attSamples > *ioSamples) {
		*ioSamples = attSamples;
	}

	id<MTLTexture> rtex = [src resolveTexture];
	if (rtex != nil) {
		if (!az_is_texture_obj(rtex)) {
			return false;
		}
		AZMetalTexture *rt = (AZMetalTexture *)rtex;
		if (__builtin_expect(rt->_shadowMode != 0u || rt->_parentTexture != nil, 0)) {
			[rt azMarkShadowWritable];
			[rt azRefreshShadowIfNeeded];
			[cb azTrackShadowWrite:rt];
		}
		az_cb_keep_fast(cb, rt);
		dst->resolve_tex = rt->_handle;
		dst->resolve_level = (uint32_t)[src resolveLevel];
		dst->resolve_slice = (uint32_t)[src resolveSlice];
		dst->resolve_depth_plane = (uint32_t)[src resolveDepthPlane];
	}
	return true;
}

- (id<MTLRenderCommandEncoder>)renderCommandEncoderWithDescriptor:(MTLRenderPassDescriptor *)d
{
	if (_committed || _stream == NULL || d == nil) {
		[self azRefuse:@"renderCommandEncoder invalid state or nil descriptor"];
		return nil;
	}

	az_cmd_begin_render_pass_t rp;
	memset(&rp, 0, sizeof(rp));
	uint32_t w = (uint32_t)[d renderTargetWidth];
	uint32_t h = (uint32_t)[d renderTargetHeight];
	uint32_t samples = (uint32_t)[d defaultRasterSampleCount];
	uint16_t memlessMask = 0u;

	for (uint32_t i = 0u; i < AZ_MAX_COLOR_ATTACHMENTS; i++) {
		MTLRenderPassColorAttachmentDescriptor *c = [[d colorAttachments] objectAtIndexedSubscript:i];
		if (c == nil || [c texture] == nil) {
			continue;
		}
		bool attMemless = false;
		if (!az_fill_pass_att(self, c, &rp.colors[i], &w, &h, &samples, &attMemless)) {
			[self azRefuse:@"foreign color attachment texture"];
			return nil;
		}
		if (attMemless) {
			memlessMask |= (uint16_t)(1u << i);
		}
		MTLClearColor cc = [c clearColor];
		rp.colors[i].clear_val[0] = cc.red;
		rp.colors[i].clear_val[1] = cc.green;
		rp.colors[i].clear_val[2] = cc.blue;
		rp.colors[i].clear_val[3] = cc.alpha;
		rp.color_mask |= (1u << i);
	}

	MTLRenderPassDepthAttachmentDescriptor *da = [d depthAttachment];
	if (da != nil && [da texture] != nil) {
		bool attMemless = false;
		if (!az_fill_pass_att(self, da, &rp.depth, &w, &h, &samples, &attMemless)) {
			[self azRefuse:@"foreign depth attachment texture"];
			return nil;
		}
		if (attMemless) {
			memlessMask |= (uint16_t)(1u << 8);
		}
		rp.depth.clear_val[0] = [da clearDepth];
		rp.depth.resolve_filter = (uint32_t)[da depthResolveFilter];
		rp.has_depth_stencil |= 1u;
	}

	MTLRenderPassStencilAttachmentDescriptor *sa = [d stencilAttachment];
	if (sa != nil && [sa texture] != nil) {
		bool attMemless = false;
		if (!az_fill_pass_att(self, sa, &rp.stencil, &w, &h, &samples, &attMemless)) {
			[self azRefuse:@"foreign stencil attachment texture"];
			return nil;
		}
		if (attMemless) {
			memlessMask |= (uint16_t)(1u << 9);
		}
		rp.stencil.clear_val[0] = (double)[sa clearStencil];
		rp.stencil.resolve_filter = (uint32_t)[sa stencilResolveFilter];
		rp.has_depth_stencil |= 2u;
	}

	/* 抖音容错：无任何颜色/深度/模板附件的空 RenderPass（含 0x0 及非零尺寸）均返回零成本 no-op encoder，绝不炸毁整条 CB */
	if (rp.color_mask == 0u && rp.has_depth_stencil == 0u) {
		AZ_FE_ONCE("tolerating empty NoAttachmentPass (%ux%u) without failing command buffer\n", w, h);
		return (id<MTLRenderCommandEncoder>)[[[AZMetalRenderCommandEncoder alloc] initWithCB:self noOp:YES] autorelease];
	}

	if ([d visibilityResultBuffer] != nil) {
		id<MTLBuffer> vb = [d visibilityResultBuffer];
		if (!az_is_buffer_obj(vb)) {
			[self azRefuse:@"foreign visibility result buffer"];
			return nil;
		}
		az_cb_keep_fast(self, vb);
		rp.visibility_buf = ((AZMetalBuffer *)vb)->_handle;
	}

	rp.width = w;
	rp.height = h;
	rp.array_length = (uint32_t)([d renderTargetArrayLength] > 0u ? [d renderTargetArrayLength] : 1u);
	rp.sample_count = samples > 0u ? samples : 1u;

	if (az_cmd_begin_render_pass(_stream, &rp) != 0) {
		[self azRefuse:@"failed to encode begin_render_pass"];
		return nil;
	}
	if (memlessMask != 0u) {
		az_cmd_set_pass_memoryless_mask(_stream, memlessMask);
	}
	return (id<MTLRenderCommandEncoder>)[[[AZMetalRenderCommandEncoder alloc] initWithCB:self noOp:NO] autorelease];
}

- (id<MTLComputeCommandEncoder>)computeCommandEncoder
{
	if (_committed || _stream == NULL) {
		[self azRefuse:@"computeCommandEncoder after commit"];
		return nil;
	}
	if (az_cmd_begin_compute(_stream) != 0) {
		[self azRefuse:@"failed to encode begin_compute"];
		return nil;
	}
	return (id<MTLComputeCommandEncoder>)[[[AZMetalComputeCommandEncoder alloc] initWithCB:self] autorelease];
}

- (id<MTLComputeCommandEncoder>)computeCommandEncoderWithDispatchType:(MTLDispatchType)dispatchType
{
	(void)dispatchType;
	return [self computeCommandEncoder];
}

- (id<MTLComputeCommandEncoder>)computeCommandEncoderWithDescriptor:(MTLComputePassDescriptor *)desc
{
	(void)desc;
	return [self computeCommandEncoder];
}

- (id<MTLBlitCommandEncoder>)blitCommandEncoder
{
	if (_committed || _stream == NULL) {
		[self azRefuse:@"blitCommandEncoder after commit"];
		return nil;
	}
	return (id<MTLBlitCommandEncoder>)[[[AZMetalBlitCommandEncoder alloc] initWithCB:self] autorelease];
}

- (id<MTLBlitCommandEncoder>)blitCommandEncoderWithDescriptor:(MTLBlitPassDescriptor *)desc
{
	(void)desc;
	return [self blitCommandEncoder];
}

- (id)resourceStateCommandEncoder { return nil; }
- (id)accelerationStructureCommandEncoder { return nil; }

- (void)azOnScheduled:(az_cb_status_t)st errorCode:(int32_t)err
{
	(void)st;
	(void)err;
	pthread_mutex_lock(&_syncLock);
	if (_schedDone) {
		pthread_mutex_unlock(&_syncLock);
		return;
	}
	_schedDone = YES;
	az_handler_node_t *list = _schedHead;
	_schedHead = _schedTail = NULL;
	pthread_cond_broadcast(&_syncCond);
	pthread_mutex_unlock(&_syncLock);

	az_run_and_free_handlers(list, (id<MTLCommandBuffer>)self);
}

- (void)azOnCompleted:(az_cb_status_t)st errorCode:(int32_t)err
{
	/* 原子持锁换出待回写 Shadow / 待呈现 Drawables / Stream，严禁持锁执行回写或回调 CoreAnimation */
	AZMetalTexture *localShadows[8];
	AZMetalTexture **shadowPtr = localShadows;
	uint32_t shadowCnt = 0u;
	BOOL freeShadowPtr = NO;
	az_drawable_item_t localDrawables[8];
	az_drawable_item_t *drawPtr = localDrawables;
	uint32_t drawCnt = 0u;
	BOOL freeDrawPtr = NO;
	az_cmd_stream_t *streamToReturn = NULL;

	pthread_mutex_lock(&_syncLock);
	shadowCnt = _shadowWriteCount;
	if (shadowCnt > 0u) {
		if (shadowCnt <= 8u) {
			memcpy(localShadows, _shadowWrites, shadowCnt * sizeof(*shadowPtr));
		} else {
			shadowPtr = (AZMetalTexture **)malloc(shadowCnt * sizeof(*shadowPtr));
			if (shadowPtr != NULL) {
				memcpy(shadowPtr, _shadowWrites, shadowCnt * sizeof(*shadowPtr));
				freeShadowPtr = YES;
			} else {
				for (uint32_t i = 0u; i < shadowCnt; i++) {
					[_shadowWrites[i] release];
				}
				shadowCnt = 0u;
			}
		}
		_shadowWriteCount = 0u;
	}
	drawCnt = _drawableCount;
	if (drawCnt > 0u) {
		if (drawCnt <= 8u) {
			memcpy(localDrawables, _drawables, drawCnt * sizeof(*drawPtr));
		} else {
			drawPtr = (az_drawable_item_t *)malloc(drawCnt * sizeof(*drawPtr));
			if (drawPtr != NULL) {
				memcpy(drawPtr, _drawables, drawCnt * sizeof(*drawPtr));
				freeDrawPtr = YES;
			} else {
				for (uint32_t i = 0u; i < drawCnt; i++) {
					[_drawables[i].drawable release];
				}
				drawCnt = 0u;
			}
		}
		_drawableCount = 0u;
	}
	streamToReturn = _stream;
	_stream = NULL;
	pthread_mutex_unlock(&_syncLock);

	/* 先把可写非 64B Shadow 纹理差分回写到原 IOSurface（确保 present / completedHandler 看到完整最新像素） */
	for (uint32_t i = 0u; i < shadowCnt; i++) {
		if (st == AZ_CB_STATUS_COMPLETED) {
			[shadowPtr[i] azWriteBackShadow];
		}
		[shadowPtr[i] release];
	}
	if (freeShadowPtr) {
		free(shadowPtr);
	}

	/* 再按序呈现所有已登记的 CAMetalDrawable（GPU 已完工，透传 120Hz 步调，保证 0 撕裂/0 半帧黑条） */
	for (uint32_t i = 0u; i < drawCnt; i++) {
		az_present_drawable_item(&drawPtr[i]);
		[drawPtr[i].drawable release];
	}
	if (freeDrawPtr) {
		free(drawPtr);
	}

	/* 释放资源保活数组并将 Arena 归还队列复用池 */
	[self azReleaseRetainedResources];
	if (streamToReturn != NULL) {
		[_queue azReturnStream:streamToReturn];
	}

	pthread_mutex_lock(&_syncLock);
	az_handler_node_t *schedList = NULL;
	if (!_schedDone) {
		_schedDone = YES;
		schedList = _schedHead;
		_schedHead = _schedTail = NULL;
	}
	_gpuDone = YES;
	_finalStatus = st;
	_finalErrCode = err;
	az_handler_node_t *compList = _compHead;
	_compHead = _compTail = NULL;
	pthread_mutex_unlock(&_syncLock);

	/* 低频零锁遥测：在串口直观汇报真实 App (Aweme/Runner/backboardd/QQ) 的 GMEM/Sysmem/Draw/提交耗时 */
	static uint64_t s_proc_completed_cbs = 0ULL;
	uint64_t cb_no = __atomic_add_fetch(&s_proc_completed_cbs, 1ULL, __ATOMIC_RELAXED);
	if (cb_no == 1ULL || cb_no == 10ULL || cb_no == 60ULL || cb_no == 300ULL || (cb_no % 600ULL) == 0ULL) {
		az_dev_t *rawDev = (_queue != nil && _queue->_device != nil) ? _queue->_device->_dev : NULL;
		if (rawDev != NULL) {
			char stBuf[832];
			stBuf[0] = '\0';
			az_dev_format_status(rawDev, stBuf, sizeof(stBuf));
			az_fe_log("stats cb=%llu %s", (unsigned long long)cb_no, stBuf);
		}
	}

	if (schedList != NULL) {
		az_run_and_free_handlers(schedList, (id<MTLCommandBuffer>)self);
	}
	if (compList != NULL) {
		dispatch_queue_t cq = [_queue azCopyCompletionQueue];
		if (cq != NULL) {
			[self retain];
			dispatch_async(cq, ^{
				az_run_and_free_handlers(compList, (id<MTLCommandBuffer>)self);
				pthread_mutex_lock(&_syncLock);
				_compDone = YES;
				pthread_cond_broadcast(&_syncCond);
				pthread_mutex_unlock(&_syncLock);
				[self release];
			});
			dispatch_release(cq);
			return;
		}
		az_run_and_free_handlers(compList, (id<MTLCommandBuffer>)self);
	}

	pthread_mutex_lock(&_syncLock);
	_compDone = YES;
	pthread_cond_broadcast(&_syncCond);
	pthread_mutex_unlock(&_syncLock);
}

- (void)commit
{
	az_fe_promote_backboardd_render_thread_if_needed();
	pthread_mutex_lock(&_syncLock);
	if (_committed) {
		pthread_mutex_unlock(&_syncLock);
		AZ_FE_ONCE("commandBuffer commit called twice\n");
		return;
	}
	_committed = YES;
	BOOL failNow = (_failedLocally || _stream == NULL || _stream->has_error);
	if (failNow) {
		_failedLocally = YES;
	}
	az_cmd_stream_t *streamSnap = _stream;
	BOOL hasPresent = (_drawableCount > 0u);
	pthread_mutex_unlock(&_syncLock);

	if (failNow) {
		[self retain];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			[self azOnCompleted:AZ_CB_STATUS_ERROR errorCode:-1];
			[self release];
		});
		return;
	}

	/* 保留 self 直到后端完工回调 */
	[self retain];
	az_cb_submit_info_t info;
	memset(&info, 0, sizeof(info));
	info.stream = streamSnap;
	info.on_scheduled = az_cb_scheduled_trampoline;
	info.scheduled_ctx = self;
	info.on_completed = az_cb_completed_trampoline;
	info.completed_ctx = self;
	info.has_present = hasPresent ? true : false;

	az_cmd_ticket_t *tk = az_queue_submit(_queue->_handle, &info);
	if (tk == NULL) {
		[self azRefuse:[NSString stringWithFormat:@"queue submit failed: %s", az_last_error()]];
		[self azOnCompleted:AZ_CB_STATUS_ERROR errorCode:-1];
		[self release];
		return;
	}
	pthread_mutex_lock(&_syncLock);
	_ticket = tk;
	BOOL needWaitSched = az_cmd_should_wait_scheduled_after_submit(
	    az_fe_is_backboardd() ? true : false,
	    _hasWaitEvent ? true : false,
	    _schedDone ? true : false) ? YES : NO;
	if (needWaitSched) {
		az_ticket_retain(tk);
	}
	pthread_mutex_unlock(&_syncLock);

	/* r469: 后端 submit_in_flight 快路径在 az_queue_submit 返回前已同步入核并置 _schedDone=YES -> 0 次 wait_scheduled / 0 跨线程唤醒；
	 * 仅极端多线程同队列并发回落异步队列时安全兜底等待入核，确保 backboardd 永不抢跑 SwapEnd */
	if (needWaitSched) {
		(void)az_ticket_wait_scheduled(tk, 0u);
		az_ticket_release(tk);
	}
}

- (void)commitWithDeadline:(uint64_t)deadline { (void)deadline; [self commit]; }

- (BOOL)commitAndWaitUntilSubmitted
{
	[self commit];
	[self waitUntilScheduled];
	return !_failedLocally;
}

- (void)waitUntilScheduled
{
	if (!_committed) return;
	pthread_mutex_lock(&_syncLock);
	az_cmd_ticket_t *tk = _ticket;
	if (tk != NULL) az_ticket_retain(tk);
	pthread_mutex_unlock(&_syncLock);

	if (tk != NULL) {
		(void)az_ticket_wait_scheduled(tk, 0u);
		az_ticket_release(tk);
	}

	pthread_mutex_lock(&_syncLock);
	while (!_schedDone) {
		pthread_cond_wait(&_syncCond, &_syncLock);
	}
	pthread_mutex_unlock(&_syncLock);
}

- (void)waitUntilCompleted
{
	if (!_committed) return;
	pthread_mutex_lock(&_syncLock);
	az_cmd_ticket_t *tk = _ticket;
	if (tk != NULL) az_ticket_retain(tk);
	pthread_mutex_unlock(&_syncLock);

	if (tk != NULL) {
		(void)az_ticket_wait_completed(tk, 0u);
		az_ticket_release(tk);
	}

	pthread_mutex_lock(&_syncLock);
	while (!_compDone) {
		pthread_cond_wait(&_syncCond, &_syncLock);
	}
	pthread_mutex_unlock(&_syncLock);
}

AZ_FE_SAFE_FORWARDING_WITH_BASE("_MTLCommandBuffer")

@end

/* ============================================================================
 * AZMetalCommandQueue 实现（16 槽 Arena 池化复用）
 * ============================================================================ */

@implementation AZMetalCommandQueue

+ (void)initialize
{
	if (self == [AZMetalCommandQueue class]) {
		az_fe_adopt_protocol(self, @protocol(MTLCommandQueue), "MTLCommandQueue");
		az_fe_adopt_protocol(self, objc_getProtocol("MTLCommandQueueSPI"), "MTLCommandQueueSPI");
	}
}

- (instancetype)initWithDevice:(AZMetalDevice *)device handle:(az_queue_t *)handle maxCommandBufferCount:(NSUInteger)maxCount
{
	self = [super init];
	if (self != nil) {
		_device = [device retain];
		_handle = handle;
		_maxCmdBuffers = maxCount > 0u ? maxCount : 64u;
		_gpuPriority = 1u;
		_bgGpuPriority = 3u;
		_executionEnabled = YES;
		pthread_mutex_init(&_poolLock, NULL);
	}
	return self;
}

- (void)dealloc
{
	pthread_mutex_lock(&_poolLock);
	for (uint32_t i = 0u; i < _poolCount; i++) {
		az_cmd_stream_destroy(_streamPool[i]);
		free(_streamPool[i]);
		_streamPool[i] = NULL;
	}
	_poolCount = 0u;
	pthread_mutex_unlock(&_poolLock);
	pthread_mutex_destroy(&_poolLock);

	if (_completionQueue != NULL) {
		dispatch_release(_completionQueue);
		_completionQueue = NULL;
	}
	if (_commitQueue != NULL) {
		dispatch_release(_commitQueue);
		_commitQueue = NULL;
	}
	if (_handle != NULL) {
		az_queue_release(_handle);
		_handle = NULL;
	}
	[_device release];
	[super dealloc];
}

- (az_cmd_stream_t *)azBorrowStream
{
	az_cmd_stream_t *s = NULL;
	pthread_mutex_lock(&_poolLock);
	if (_poolCount > 0u) {
		s = _streamPool[--_poolCount];
	}
	pthread_mutex_unlock(&_poolLock);
	if (s != NULL) {
		az_cmd_stream_reset(s);
		return s;
	}
	s = (az_cmd_stream_t *)malloc(sizeof(*s));
	if (s != NULL) {
		az_cmd_stream_init(s, AZ_ARENA_DEFAULT_CHUNK_BYTES);
	}
	return s;
}

- (void)azReturnStream:(az_cmd_stream_t *)stream
{
	if (stream == NULL) return;
	az_cmd_stream_reset(stream);
	bool kept = false;
	pthread_mutex_lock(&_poolLock);
	if (_poolCount < (uint32_t)(sizeof(_streamPool) / sizeof(_streamPool[0]))) {
		_streamPool[_poolCount++] = stream;
		kept = true;
	}
	pthread_mutex_unlock(&_poolLock);
	if (!kept) {
		az_cmd_stream_destroy(stream);
		free(stream);
	}
}

- (id<MTLDevice>)device { return (id<MTLDevice>)_device; }
- (NSUInteger)maxCommandBufferCount { return _maxCmdBuffers; }
- (void)insertDebugCaptureBoundary {}
- (void)finish {}
- (void)setSubmissionQueue:(dispatch_queue_t)queue
{
	pthread_mutex_lock(&_poolLock);
	dispatch_queue_t old = _commitQueue;
	if (old != queue) {
		if (queue != NULL) dispatch_retain(queue);
		_commitQueue = queue;
	} else {
		old = NULL;
	}
	pthread_mutex_unlock(&_poolLock);
	if (old != NULL) dispatch_release(old);
}

- (dispatch_queue_t)commitQueue
{
	pthread_mutex_lock(&_poolLock);
	dispatch_queue_t q = _commitQueue;
	pthread_mutex_unlock(&_poolLock);
	return q;
}

- (dispatch_queue_t)completionQueue
{
	pthread_mutex_lock(&_poolLock);
	dispatch_queue_t q = _completionQueue;
	pthread_mutex_unlock(&_poolLock);
	return q;
}

- (dispatch_queue_t)azCopyCompletionQueue
{
	pthread_mutex_lock(&_poolLock);
	dispatch_queue_t q = _completionQueue;
	if (q != NULL) dispatch_retain(q);
	pthread_mutex_unlock(&_poolLock);
	return q;
}

- (BOOL)commitSynchronously { return NO; }
- (NSUInteger)qosLevel { return 2u; }
- (BOOL)disableCrossQueueHazardTracking { return NO; }
- (BOOL)isProfilingEnabled { return _profilingEnabled; }
- (void)setProfilingEnabled:(BOOL)enabled { _profilingEnabled = enabled; }
- (BOOL)isStatEnabled { return _statEnabled; }
- (void)setStatEnabled:(BOOL)enabled { _statEnabled = enabled; }
- (BOOL)skipRender { return _skipRender; }
- (void)setSkipRender:(BOOL)skip { _skipRender = skip; }
- (BOOL)executionEnabled { return _executionEnabled; }
- (void)setExecutionEnabled:(BOOL)enabled { _executionEnabled = enabled; }
- (int)backgroundTrackingPID { return _backgroundTrackingPID; }
- (void)setBackgroundTrackingPID:(int)pid { _backgroundTrackingPID = pid; }

- (void)setCompletionQueue:(dispatch_queue_t)queue
{
	pthread_mutex_lock(&_poolLock);
	dispatch_queue_t old = _completionQueue;
	if (old != queue) {
		if (queue != NULL) dispatch_retain(queue);
		_completionQueue = queue;
	} else {
		old = NULL;
	}
	pthread_mutex_unlock(&_poolLock);
	if (old != NULL) dispatch_release(old);
}

- (BOOL)setGPUPriority:(NSUInteger)priority offset:(unsigned short)offset
{
	if (priority > 5u) return NO;
	_gpuPriority = priority;
	_gpuPriorityOffset = offset;
	if (_handle != NULL) az_queue_set_priority(_handle, (uint32_t)priority, UINT32_MAX);
	return YES;
}

- (BOOL)setGPUPriority:(NSUInteger)priority
{
	return [self setGPUPriority:priority offset:0];
}

- (BOOL)setBackgroundGPUPriority:(NSUInteger)priority offset:(unsigned short)offset
{
	if (priority > 5u) return NO;
	_bgGpuPriority = priority;
	_bgGpuPriorityOffset = offset;
	if (_handle != NULL) az_queue_set_priority(_handle, UINT32_MAX, (uint32_t)priority);
	return YES;
}

- (BOOL)setBackgroundGPUPriority:(NSUInteger)priority
{
	return [self setBackgroundGPUPriority:priority offset:0];
}

- (NSUInteger)getGPUPriority { return _gpuPriority; }
- (NSUInteger)getBackgroundGPUPriority { return _bgGpuPriority; }

- (id<MTLCommandBuffer>)commandBuffer
{
	return (id<MTLCommandBuffer>)[[[AZMetalCommandBuffer alloc] initWithQueue:self retainedReferences:YES] autorelease];
}

- (id<MTLCommandBuffer>)commandBufferWithUnretainedReferences
{
	/* r469: 对拍 HakiosMetalCA.m:5107，统一走保活 CB（az_cb_keep_fast 零锁 64 槽内联热去重），
	 * 彻底根治临时 AZMetalTexture (IOSurfaceUseCount) 与 BO 在 GPU 完工前被提前释放引起的肉眼闪屏 */
	return [self commandBuffer];
}

- (id<MTLCommandBuffer>)commandBufferWithDescriptor:(MTLCommandBufferDescriptor *)descriptor
{
	BOOL reqRetained = descriptor != nil ? [descriptor retainedReferences] : YES;
	BOOL effRetained = az_cmd_resolve_cb_retained_refs(reqRetained ? true : false) ? YES : NO;
	MTLCommandBufferErrorOption errOpts = descriptor != nil ? [descriptor errorOptions] : MTLCommandBufferErrorOptionNone;
	return (id<MTLCommandBuffer>)[[[AZMetalCommandBuffer alloc] initWithQueue:self
	                                                       retainedReferences:effRetained
	                                                             errorOptions:errOpts] autorelease];
}

AZ_FE_SAFE_FORWARDING_WITH_BASE("_MTLCommandQueue")

@end
