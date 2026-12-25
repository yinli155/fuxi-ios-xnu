/*
 * AdrenoZero-Metal 同步原语 MRC ObjC 壳层 (az_sync.m)
 *
 * 实现 AZMetalFence / AZMetalEvent / AZMetalSharedEvent，零 NSMutableArray/NSNumber 装箱，
 * 直接委托纯 C az_fence_t / az_event_t，listener 通知走轻结构体零泄漏回调。
 */
#include "az_frontend_internal.h"

#include <stdlib.h>

Class g_az_cls_fence = Nil;
Class g_az_cls_event = Nil;
Class g_az_cls_shared_event = Nil;

/* ============================================================================
 * AZMetalFence
 * ============================================================================ */

@implementation AZMetalFence

+ (void)initialize
{
	if (self == [AZMetalFence class]) {
		g_az_cls_fence = self;
		az_fe_adopt_protocol(self, @protocol(MTLFence), "MTLFence");
	}
}

- (instancetype)initWithDevice:(AZMetalDevice *)device handle:(az_fence_t *)handle
{
	self = [super init];
	if (self != nil) {
		_device = [device retain];
		_handle = handle;
	}
	return self;
}

- (void)dealloc
{
	if (_handle != NULL) {
		az_fence_release(_handle);
		_handle = NULL;
	}
	[_label release];
	[_device release];
	[super dealloc];
}

- (id<MTLDevice>)device { return (id<MTLDevice>)_device; }
- (NSString *)label { return _label; }

- (void)setLabel:(NSString *)label
{
	if (_label != label) {
		NSString *copy = [label copy];
		[_label release];
		_label = copy;
	}
}

AZ_FE_SAFE_FORWARDING

@end

/* ============================================================================
 * AZMetalEvent / AZMetalSharedEvent
 * ============================================================================ */

typedef struct az_event_listener_ctx {
	AZMetalSharedEvent *    event;
	dispatch_queue_t        queue;
	MTLSharedEventNotificationBlock block;
} az_event_listener_ctx_t;

static void
az_event_listener_trampoline(void *raw_ctx, uint64_t signaled_value)
{
	az_event_listener_ctx_t *ctx = (az_event_listener_ctx_t *)raw_ctx;
	if (ctx == NULL) {
		return;
	}
	AZMetalSharedEvent *ev = ctx->event;
	dispatch_queue_t q = ctx->queue;
	MTLSharedEventNotificationBlock block = ctx->block;
	free(ctx);

	if (block == nil) {
		if (q != NULL) {
			dispatch_release(q);
		}
		[ev release];
		return;
	}

	dispatch_queue_t target = q != NULL ? q : dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0);
	dispatch_async(target, ^{
		block((id<MTLSharedEvent>)ev, signaled_value);
		Block_release(block);
		[ev release];
	});
	if (q != NULL) {
		dispatch_release(q);
	}
}

@implementation AZMetalEvent

+ (void)initialize
{
	if (self == [AZMetalEvent class]) {
		g_az_cls_event = self;
		az_fe_adopt_protocol(self, @protocol(MTLEvent), "MTLEvent");
	}
}

- (instancetype)initWithDevice:(AZMetalDevice *)device handle:(az_event_t *)handle
{
	self = [super init];
	if (self != nil) {
		_device = [device retain];
		_handle = handle;
	}
	return self;
}

- (void)dealloc
{
	if (_handle != NULL) {
		az_event_release(_handle);
		_handle = NULL;
	}
	[_label release];
	[_device release];
	[super dealloc];
}

- (id<MTLDevice>)device { return (id<MTLDevice>)_device; }
- (NSString *)label { return _label; }

- (void)setLabel:(NSString *)label
{
	if (_label != label) {
		NSString *copy = [label copy];
		[_label release];
		_label = copy;
	}
}

AZ_FE_SAFE_FORWARDING

@end

@implementation AZMetalSharedEvent

+ (void)initialize
{
	if (self == [AZMetalSharedEvent class]) {
		g_az_cls_shared_event = self;
		az_fe_adopt_protocol(self, @protocol(MTLSharedEvent), "MTLSharedEvent");
	}
}

- (uint64_t)signaledValue
{
	return _handle != NULL ? az_event_signaled_value(_handle) : 0ULL;
}

- (void)setSignaledValue:(uint64_t)value
{
	if (_handle != NULL) {
		az_event_signal_cpu(_handle, value);
	}
}

- (BOOL)waitUntilSignaledValue:(uint64_t)value timeoutMS:(uint64_t)milliseconds
{
	if (_handle == NULL) {
		return NO;
	}
	uint32_t ms = milliseconds > UINT32_MAX ? UINT32_MAX : (uint32_t)milliseconds;
	return az_event_wait_cpu(_handle, value, ms) ? YES : NO;
}

- (void)notifyListener:(MTLSharedEventListener *)listener atValue:(uint64_t)value
                 block:(MTLSharedEventNotificationBlock)block
{
	if (_handle == NULL || block == nil) {
		return;
	}
	az_event_listener_ctx_t *ctx = (az_event_listener_ctx_t *)calloc(1, sizeof(*ctx));
	if (ctx == NULL) {
		return;
	}
	ctx->event = [self retain];
	ctx->block = Block_copy(block);
	if (listener != nil && [listener respondsToSelector:@selector(dispatchQueue)]) {
		dispatch_queue_t q = [listener dispatchQueue];
		if (q != NULL) {
			dispatch_retain(q);
			ctx->queue = q;
		}
	}
	az_event_notify(_handle, value, az_event_listener_trampoline, ctx);
}

- (MTLSharedEventHandle *)newSharedEventHandle
{
	AZ_FE_ONCE("shared event cross-process handle not supported; returning nil\n");
	return nil;
}

@end
