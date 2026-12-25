/*
 * libhakios.media.dylib: code of ours inside mediaserverd (see inject.c for how it gets there).
 *
 * mediaserverd is the audio server, and also the camera's: the capture stack of CMCapture lives
 * in the same process. Soon after it starts, that stack "prewarms" the Core Image filters of the
 * portrait mode, for which Core Image wants an OpenGL ES context; there is no GPU, the context
 * has no functions behind it, and the daemon jumps to address 0 -- every time launchd restarts
 * it. Nobody is going to take a portrait here: the prewarming is skipped.
 *
 * What the daemon is wanted for meanwhile is neither sound nor the camera: it is where
 * VideoToolbox decodes for everybody else (the service com.apple.coremedia.decompressionsession),
 * and a HEIC picture is HEVC inside. Without the daemon ImageIO has "no way to decode a HEIC",
 * and the stock wallpaper of Darwin userland 16, whose layers are four such pictures, is its gradient alone.
 * There is no hardware decoder here; VideoToolbox takes its software one (VCPHEVC.videocodec).
 *
 * The flashlight (only where the kernel has one: torch=3, /dev/hakios-torch): Control Center's
 * button and AVFlashlight reach FigFlashlight in here, which asks the capture stack's device vendor
 * (+[BWFigCaptureDeviceVendor sharedCaptureDeviceVendor]) for the camera device and its back
 * camera's stream, and sets the stream's "TorchLevel" (0 to 1). Without a camera there is no
 * vendor (it is nil), every message to it does nothing, and FigFlashlight says it has set the level
 * when nothing has been. So where there is no vendor, FigFlashlight -- and only FigFlashlight,
 * by where it calls from -- is given one of ours, with a device and a stream whose torch level goes
 * to the kernel (see flashlight_*() below). Everybody else still gets none, as before.
 *
 * The camera (only where the kernel has one: cam=5, /dev/hakios-camera): the vendor is made for
 * everybody, with the create function of our capture device (camera_device.c) in place of the
 * one H10ISP.mediacapture would give for the iPhone's ISP; the capture graph is built around it and
 * its frames reach Camera.app's preview (see camera_device.c). Its stream takes the torch level too,
 * so FigFlashlight would need nothing of its own then (not tried yet).
 *
 * What the capture stack asks of hardware this phone has none of is refused here: there is no ISP
 * processing session, so there can be no video stabilization (see video_stabilization_method below).
 *
 * CMCapture is not loaded yet when this library is: the methods are replaced when its image
 * arrives.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <dlfcn.h>
#include <execinfo.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <mach-o/nlist.h>
#include <mach/mach.h>
#include "hakios_openh264_vt.h"
#include <mach/mach_time.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ucontext.h>
#include <unistd.h>

static void
say(const char *format, ...)
{
	char line[512];
	va_list ap;
	int n;

	va_start(ap, format);
	n = vsnprintf(line, sizeof(line), format, ap);
	va_end(ap);
	if (n <= 0) {
		return;
	}
	if (n > (int)sizeof(line) - 1) {
		n = sizeof(line) - 1;
	}
	write(2, line, (size_t)n);
}

extern const void *_dyld_get_shared_cache_range(size_t *length);

#define CACHE_BASE 0x180000000UL                /* where the cache was built to be, before the slide */

static uintptr_t slide;

/* +[BWCoreImageFilterRenderer prewarmPortraitFilterVersion:semanticStyleFilters:] */
static void
prewarm_portrait_filter(__unused id self, __unused SEL selector, __unused int version, __unused BOOL styles)
{
}

/* ---- the flashlight ------------------------------------------------------------------------------- */

static int torch = -1;                  /* /dev/hakios-torch */
static bool camera;                     /* /dev/hakios-camera is there */
extern int hakios_camera_device_create(const void *allocator, const void *options, void **out);
static Class vendor_class, device_class, stream_class;
static IMP original_shared_vendor;
static unsigned torch_said;

/*
 * FigFlashlight's functions that ask for the vendor, unslid (20F66): flashlight_IsAvailable,
 * _NotifyForCurrentState and _setupDevice lie together, _teardownDevice apart.
 */
static const struct { uintptr_t from, to; } flashlight_code[] = {
	{ 0x1a1fb0830UL, 0x1a1fb0c5cUL }, { 0x1a1eee5c0UL, 0x1a1eee6e8UL },
};

/* +[BWFigCaptureDeviceVendor sharedCaptureDeviceVendor] */
static id
shared_vendor(id self, SEL selector)
{
	uintptr_t caller = (uintptr_t)__builtin_return_address(0) - slide;
	id vendor = ((id (*)(id, SEL))original_shared_vendor)(self, selector);
	static id ours, camera_vendor;
	static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

	if (vendor != NULL) {
		return vendor;
	}
	if (!camera && access("/dev/hakios-camera", F_OK) == 0) {
		camera = true;          /* (should the kernel have made it after mediaserverd started) */
		say("hakios: mediaserverd: the kernel has a camera (/dev/hakios-camera)\n");
	}
	if (camera) {
		pthread_mutex_lock(&lock);
		if (camera_vendor == NULL) {
			id made = ((id (*)(Class, SEL))objc_msgSend)(objc_getClass("BWFigCaptureDeviceVendor"), sel_registerName("alloc"));

			camera_vendor = ((id (*)(id, SEL, void *))objc_msgSend)(made, sel_registerName("initWithDeviceCreateFunction:"),
			    (void *)hakios_camera_device_create);
			say("hakios: mediaserverd: the camera's device vendor %s\n", camera_vendor ? "made (camera_device.c)" :
			    "CANNOT BE MADE");
		}
		pthread_mutex_unlock(&lock);
		return camera_vendor;
	}
	for (size_t i = 0; torch >= 0 && i < sizeof(flashlight_code) / sizeof(flashlight_code[0]); i++) {
		if (caller >= flashlight_code[i].from && caller < flashlight_code[i].to) {
			if (ours == NULL) {
				ours = class_createInstance(vendor_class, 0);
				say("hakios: mediaserverd: no camera, so no device vendor: FigFlashlight gets the flashlight's own\n");
			}
			return ours;
		}
	}
	return NULL;
}

static void
flashlight_set(uint32_t level)
{
	ssize_t written = write(torch, &level, sizeof(level));

	if (written != (ssize_t)sizeof(level) || torch_said < 40) {
		torch_said++;
		say("hakios: mediaserverd: the flashlight at %u of 1000%s\n", level, written == (ssize_t)sizeof(level) ? "" :
		    " (NOT TAKEN by /dev/hakios-torch)");
	}
}

/* the vendor's: one client, one device, always available to it */
static int
flashlight_register(__unused id self, __unused SEL selector, __unused int pid, __unused id description, __unused int priority,
    __unused BOOL steal, __unused BOOL share, __unused id handler)
{
	return 1;
}

static id
flashlight_copy_device(__unused id self, __unused SEL selector, __unused int client, __unused BOOL inform, int *error)
{
	if (error != NULL) {
		*error = 0;
	}
	return class_createInstance(device_class, 0);
}

static id
flashlight_copy_stream(__unused id self, __unused SEL selector, __unused int position, __unused int type, id device)
{
	return device != NULL && object_getClass(device) == device_class ? class_createInstance(stream_class, 0) : NULL;
}

static void
flashlight_take_back(__unused id self, __unused SEL selector, __unused id device, __unused int client, __unused BOOL inform)
{
	flashlight_set(0);
}

static BOOL
flashlight_active_equals(__unused id self, __unused SEL selector, id device)
{
	return device == NULL || object_getClass(device) == device_class;
}

/* the stream's -supportedProperties: none that FigFlashlight looks for ("HighCurrentTorchEnabled") */
static id
flashlight_stream_properties(__unused id self, __unused SEL selector)
{
	static CFDictionaryRef none;

	if (none == NULL) {
		none = CFDictionaryCreate(NULL, NULL, NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	}
	return (id)none;
}

/* the stream's -setProperty:value: -- "TorchLevel", 0 to 1, as thousandths to the kernel */
static int
flashlight_stream_set(__unused id self, __unused SEL selector, id key, id value)
{
	float level = 0;

	if (key != NULL && CFEqual((CFTypeRef)key, CFSTR("TorchLevel"))) {
		if (value != NULL && CFGetTypeID((CFTypeRef)value) == CFNumberGetTypeID()) {
			CFNumberGetValue((CFNumberRef)value, kCFNumberFloatType, &level);
		}
		level = level < 0 ? 0 : level > 1 ? 1 : level;
		flashlight_set((uint32_t)(level * 1000 + 0.5f));
	}
	return 0;
}

/*
 * Video stabilization, of which this hardware has none: the capture graph's VIS node
 * (-[FigCaptureVISPipeline _newVISNodeWithUpstreamOutput:...]) is made with the ISP's processing
 * session, and this device has no such session, so the node comes back nil, the VIS pipeline with
 * it, the movie file sink's tail pipeline with that, and captureSession_buildGraphWithConfiguration
 * tears the whole graph down -- the preview too, for all that the preview has nothing to do with
 * stabilizing a recording. The connection's stabilization method is where the whole stack reads the
 * wish from (+[FigVideoCaptureConnectionConfiguration videoStabilizationMethods:includeIris:] ->
 * cspc_getVideoStabilizationType -> the connections' FigCaptureVideoStabilizationType), and 0 there
 * means none: the graph is then built without a VIS pipeline anywhere
 * (+[FigCaptureVISPipeline visPipelineIsRequiredForFigCaptureVideoStabilizationType:] says no to
 * every type but 2 and 3), and recordings are as steady as the hand that holds the phone.
 */
static int
video_stabilization_method(id self, SEL selector)
{
	(void)self;
	(void)selector;
	return 0;
}

/*
 * The type the stack acts on. The connection configuration arrives from the application's
 * AVFoundation with the type in it, which is read straight out of the object and not computed from
 * the method above (-[FigCaptureSessionParsedConfiguration _computeVideoStabilizationTypes] only
 * fills in what the client left out), so the wish has to be refused here as well.
 */
static int
video_stabilization_type(id self, SEL selector)
{
	(void)self;
	(void)selector;
	return 0;                       /* kFigCaptureVideoStabilizationType_None */
}

/*
 * The microphone, which the capture stack has none of here. A capture session's sound comes through
 * CoreMedia's own capture audio session -- BWAudioSourceNode's start sets its properties and reads
 * its pull format, all of it through a brokered plug-in of the audio HAL -- and that plug-in is not
 * on this phone: the node's start comes back with 'nope', the HAL's word for "no such thing".
 *
 * Camera.app's session has an audio input in it, because it is a session for photographs and for
 * video both. The graph starts its source nodes late (startDeferredSourceNodesIfNeeded) and takes
 * the first error it gets for the whole graph's, so the session reported AVCaptureSessionRuntimeError
 * to the application, which took the session down and built it again, two seconds later, for ever:
 * the camera's preview came in bursts of five frames with the sensor powering down in between.
 *
 * The node is told that it started. It then produces no sound -- which is all a phone with no
 * capture audio has to offer -- and the rest of the graph, the preview and the photograph, runs.
 * Only that one error is swallowed: a microphone that is there and fails for another reason still
 * takes the session down, as it should. (The kernel's own microphone, adsp=1 mic=4, is a different
 * path: AVAudioRecorder and Voice Memos record through it, and nothing here touches it.)
 */
#define ERROR_NO_SUCH_THING     1852797029      /* 'nope' */

static IMP original_audio_source_start;

static BOOL
audio_source_start(id self, SEL selector, id *error)
{
	BOOL started = ((BOOL (*)(id, SEL, id *))original_audio_source_start)(self, selector, error);
	id made = error != NULL ? *error : NULL;
	static bool said;

	if (started || made == NULL || ((long (*)(id, SEL))objc_msgSend)(made, sel_registerName("code")) != ERROR_NO_SUCH_THING) {
		return started;
	}
	*error = NULL;                  /* (autoreleased by the capture stack: not ours to give back) */
	if (!said) {
		said = true;
		say("hakios: mediaserverd: there is no capture audio on this phone: the session's audio source gives nothing, "
		    "and the camera runs without it\n");
	}
	return true;
}

/*
 * A photograph's quality prioritization, "speed" at the most. Asked for "balanced" (Camera.app's) or
 * "quality", the capture device takes a scene for a low-light one whenever a frame was exposed at
 * least as long as the sensor's still image stabilization threshold
 * (-[BWFigVideoCaptureDevice _isLowLightSceneUsingFrameStatisticsByPortType:]) -- a threshold from
 * the sensor's tuning in CameraSetup.plist, 0 for a sensor it has no tuning for, as ours -- and
 * then asks the stream for a bracket of four frames for SIS fusion (captureType 4, BWSISNode), which
 * this port has nothing to fuse with: the photograph never came. With "speed" it asks for one frame
 * (-_resolveStillImageCaptureTypeFromStatisticsByPortType:..., captureType 1), which the stream
 * gives (camera_device.c, StillImageCaptureNow).
 */
static IMP original_quality_prioritization;

static int
quality_prioritization(id self, SEL selector)
{
	int asked = ((int (*)(id, SEL))original_quality_prioritization)(self, selector);
	static bool said;

	if (asked > 1 && !said) {
		said = true;
		say("hakios: mediaserverd: a photograph's quality prioritization %d taken as 1 (speed): one frame, no SIS bracket\n",
		    asked);
	}
	return asked > 1 ? 1 : asked;
}

/*
 * A photograph's noise reduction (BWGNRNode, between the still image coordinator and the photo
 * encoder) is a FigSampleBufferProcessor of the iPhone's, which is handed the picture and never
 * hands one back here: the photograph stopped there, with no error, and the request with it (the
 * shutter's second press asked for nothing more). The picture goes past it to the node's output as
 * it came, as with no noise reduction to do.
 */
static void
gnr_render(id self, SEL selector, void *sample_buffer, id input)
{
	id output = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("output"));
	static bool said;

	(void)selector, (void)input;
	if (!said) {
		said = true;
		say("hakios: mediaserverd: a photograph goes past the noise reduction, which has nothing to do it with here\n");
	}
	if (output != nil) {
		((void (*)(id, SEL, void *))objc_msgSend)(output, sel_registerName("emitSampleBuffer:"), sample_buffer);
	}
}

static bool
is_node(id node, const char *name)
{
	return node != nil && strcmp(object_getClassName(node), name) == 0;
}

/*
 * How long a photograph's encoding took, from the picture handed to the photo encoder node to the one
 * it hands on (HEVC in software, see register_hevc_encoder below: the slowest step of a photograph).
 */
static void
time_photo_encoder(id output, CMSampleBufferRef sample_buffer)
{
	CVImageBufferRef image = CMSampleBufferGetImageBuffer(sample_buffer);
	static uint64_t began;
	static mach_timebase_info_data_t timebase;
	id connection, input;

	if (image == NULL || CVPixelBufferGetWidth(image) < 2000) {
		return;                 /* not a photograph */
	}
	if (is_node(((id (*)(id, SEL))objc_msgSend)(output, sel_registerName("node")), "BWPhotoEncoderNode")) {
		if (began != 0) {
			if (timebase.denom == 0) {
				mach_timebase_info(&timebase);
			}
			say("hakios: mediaserverd: a photograph of %zux%zu encoded in %.0f ms\n", CVPixelBufferGetWidth(image),
			    CVPixelBufferGetHeight(image), (double)(mach_absolute_time() - began) * timebase.numer / timebase.denom / 1e6);
		}
		began = 0;
		return;
	}
	connection = ((id (*)(id, SEL))objc_msgSend)(output, sel_registerName("connection"));
	input = connection != nil ? ((id (*)(id, SEL))objc_msgSend)(connection, sel_registerName("input")) : nil;
	if (input != nil && is_node(((id (*)(id, SEL))objc_msgSend)(input, sel_registerName("node")), "BWPhotoEncoderNode")) {
		began = mach_absolute_time();
	}
}

/*
 * A node's output given no sample buffer at all, which no node takes: the session's audio source
 * (-[BWAudioSourceNode _generateSamples]), whose audio unit never started here (see audio_source_start
 * above), fills the silence by a timer with buffers it fails to make and emits them all the same --
 * NULL. Live Photo's staging node added that to an array (-[BWIrisStagingNode renderSampleBuffer:forInput:])
 * and mediaserverd died of the NSInvalidArgumentException, every half a minute with Live Photo on, the
 * preview black for a second each time. A NULL is not passed on.
 */
static IMP original_emit_sample_buffer;

static void
emit_sample_buffer(id self, SEL selector, CMSampleBufferRef sample_buffer)
{
	static bool said;

	if (sample_buffer == NULL) {
		if (!said) {
			said = true;
			say("hakios: mediaserverd: a node's output was given no sample buffer (the silent audio source's): not passed on\n");
		}
		return;
	}
	time_photo_encoder(self, sample_buffer);
	((void (*)(id, SEL, CMSampleBufferRef))original_emit_sample_buffer)(self, selector, sample_buffer);
}

/*
 * The photograph's encoder. Camera.app asks for HEIC -- HEVC inside a HEIF file, which CMPhoto makes
 * through VideoToolbox -- and VideoToolbox here has no HEVC encoder but the iPhone's hardware ones
 * (com.apple.videotoolbox.videoencoder.hevc and .hevc.gva, behind its AVE): the photo encoder node
 * failed with kVTCouldNotFindVideoEncoderErr (-12908). Apple's software HEVC codec is in the system
 * all the same, VCPHEVC.videocodec, whose decoder VideoToolbox takes here for every HEIC picture (see
 * the top), and there is an encoder in it, HEVCVideoEncoder_CreateInstance, that Darwin never registers:
 * the codec's VCPHEVCRegisterEncoder is an empty function. It is registered here, as the codec
 * registers its decoder (VTRegisterVideoDecoderWithInfo, not hardware accelerated).
 */
typedef int32_t (*h264_create_fn)(uint32_t codec_type, CFAllocatorRef allocator, void **out_encoder);
typedef void (*h264_finalize_fn)(void *obj);
typedef int32_t (*h264_set_prop_fn)(void *obj, CFStringRef key, CFTypeRef val);
typedef int32_t (*h264_encode_fn)(void *enc, void *source_frame_refcon, void *image_buffer,
    const void *pts_ptr, const void *dur_ptr, CFDictionaryRef frame_props, uint32_t *info_flags_out);
typedef int32_t (*h264_complete_fn)(void *enc, uintptr_t complete_until_pts);
static h264_create_fn orig_h264_create;
static void *(*fn_cm_get_derived_storage)(const void *object);
static const void *(*fn_cm_get_vtable)(const void *object);
static void *(*fn_vt_get_cm_base)(const void *enc);
static h264_finalize_fn orig_h264_finalize;
static h264_set_prop_fn orig_h264_set_prop;
static h264_encode_fn orig_h264_encode;
static h264_complete_fn orig_h264_complete;
static uintptr_t patched_h264_vtbl[4];
static uintptr_t patched_h264_base_cls[16];
static uintptr_t patched_h264_vt_cls[16];
static const void *orig_h264_vtbl_ptr;
static pthread_mutex_t h264_vtbl_lock = PTHREAD_MUTEX_INITIALIZER;
static unsigned h264_patch_logged;

static void
hakios_h264_finalize(void *obj)
{
	hakios_oh264_on_finalize(obj);
	if (orig_h264_finalize != NULL) {
		orig_h264_finalize(obj);
	}
}

static int32_t
hakios_h264_set_property(void *obj, CFStringRef key, CFTypeRef val)
{
	hakios_oh264_on_set_property(obj, key, val);
	return orig_h264_set_prop ? orig_h264_set_prop(obj, key, val) : 0;
}

static int32_t
hakios_h264_encode_frame(
    void *enc,
    void *source_frame_refcon,
    void *image_buffer,
    const void *pts_ptr,
    const void *dur_ptr,
    CFDictionaryRef frame_props,
    uint32_t *info_flags_out)
{
	void *cm_obj = (enc != NULL && fn_vt_get_cm_base != NULL) ? fn_vt_get_cm_base(enc) : enc;
	uint8_t *st = (cm_obj != NULL && fn_cm_get_derived_storage != NULL)
	    ? (uint8_t *)fn_cm_get_derived_storage(cm_obj) : NULL;
	void *vt_session = st != NULL ? *(void **)st : NULL;
	return hakios_oh264_encode_frame(cm_obj, vt_session, source_frame_refcon, image_buffer,
	    pts_ptr, dur_ptr, frame_props, info_flags_out);
}

static int32_t
hakios_h264_complete_frames(void *enc, uintptr_t complete_until_pts)
{
	(void)complete_until_pts;
	void *cm_obj = (enc != NULL && fn_vt_get_cm_base != NULL) ? fn_vt_get_cm_base(enc) : enc;
	return hakios_oh264_complete_frames(cm_obj);
}

/*
 * 根治原版 iOS 录屏（886x1920 @60fps avc1）编码失败 -8969：
 * 复用原版 H264VideoEncoder 的 CMBaseObject 与属性字典，将 EncodeFrame / CompleteFrames / Finalize
 * 接入 Cisco OpenH264 (ARM64 NEON, 4 线程) 并通过官方 VTEncoderSessionEmitEncodedFrame 同步发射。
 */
static int32_t
hakios_h264_encoder_create(uint32_t codec_type, CFAllocatorRef allocator, void **out_encoder)
{
	if (orig_h264_create == NULL) {
		return -12908;
	}
	int32_t rc = orig_h264_create(codec_type, allocator, out_encoder);
	if (rc == 0 && out_encoder != NULL && *out_encoder != NULL && fn_cm_get_derived_storage != NULL) {
		void *obj = *out_encoder;
		void *cm_obj = fn_vt_get_cm_base != NULL ? fn_vt_get_cm_base(obj) : obj;
		hakios_oh264_on_create(cm_obj);
		if (fn_cm_get_vtable != NULL) {
			const void *vt = fn_cm_get_vtable(obj);
			if (vt != NULL) {
				pthread_mutex_lock(&h264_vtbl_lock);
				if (orig_h264_vtbl_ptr == NULL) {
					const uintptr_t *src_v = (const uintptr_t *)vt;
					const uintptr_t *src_base = (const uintptr_t *)src_v[1];
					const uintptr_t *src_enc = (const uintptr_t *)src_v[2];
					if (src_base != NULL && src_enc != NULL && src_base[7] != 0 && src_enc[2] != 0) {
						memcpy(patched_h264_vtbl, src_v, 3 * sizeof(uintptr_t));
						memcpy(patched_h264_base_cls, src_base, sizeof(patched_h264_base_cls));
						memcpy(patched_h264_vt_cls, src_enc, sizeof(patched_h264_vt_cls));
						orig_h264_finalize = (h264_finalize_fn)src_base[1];
						orig_h264_set_prop = (h264_set_prop_fn)src_base[7];
						orig_h264_encode = (h264_encode_fn)src_enc[2];
						orig_h264_complete = (h264_complete_fn)src_enc[3];
						if (src_base[1] != 0) {
							patched_h264_base_cls[1] = (uintptr_t)hakios_h264_finalize;
						}
						patched_h264_base_cls[7] = (uintptr_t)hakios_h264_set_property;
						patched_h264_vt_cls[2] = (uintptr_t)hakios_h264_encode_frame;
						if (src_enc[3] != 0) {
							patched_h264_vt_cls[3] = (uintptr_t)hakios_h264_complete_frames;
						}
						patched_h264_vtbl[1] = (uintptr_t)patched_h264_base_cls;
						patched_h264_vtbl[2] = (uintptr_t)patched_h264_vt_cls;
						orig_h264_vtbl_ptr = vt;
						say("hakios: mediaserverd: H264VideoEncoder OpenH264 vtable hooked (vt=%p fin=%p setProp=%p enc=%p cmp=%p)\n",
						    vt, (void *)orig_h264_finalize, (void *)orig_h264_set_prop,
						    (void *)orig_h264_encode, (void *)orig_h264_complete);
					}
				}
				if (orig_h264_vtbl_ptr == vt) {
					uintptr_t *slots = (uintptr_t *)obj;
					int patched_slot = -1;
					for (int i = 0; i < 8; i++) {
						if (slots[i] == (uintptr_t)vt) {
							slots[i] = (uintptr_t)patched_h264_vtbl;
							patched_slot = i;
							break;
						}
					}
					if (h264_patch_logged < 4) {
						h264_patch_logged++;
						say("hakios: mediaserverd: H264VideoEncoder[OpenH264] obj=%p vtbl=%p patched_slot=%d\n",
						    obj, vt, patched_slot);
					}
				}
				pthread_mutex_unlock(&h264_vtbl_lock);
			}
		}
	}
	return rc;
}

static void
register_hevc_encoder(void)
{
	void *vt = dlopen("/System/Library/Frameworks/VideoToolbox.framework/VideoToolbox", RTLD_NOW | RTLD_GLOBAL);
	int (*register_encoder)(uint32_t, CFDictionaryRef, void *) = vt != NULL ? dlsym(vt, "VTRegisterVideoEncoderWithInfo") : NULL;
	CFStringRef *id_key = vt != NULL ? dlsym(vt, "kVTVideoEncoderList_EncoderID") : NULL;
	CFStringRef *name_key = vt != NULL ? dlsym(vt, "kVTVideoEncoderList_EncoderName") : NULL;
	CFStringRef *hardware_key = vt != NULL ? dlsym(vt, "kVTVideoEncoderList_IsHardwareAccelerated") : NULL;
	CFStringRef *reorder_key = vt != NULL ? dlsym(vt, "kVTVideoEncoderList_SupportsFrameReordering") : NULL;

	if (register_encoder == NULL || id_key == NULL || name_key == NULL || hardware_key == NULL) {
		say("hakios: mediaserverd: VideoToolbox without VTRegisterVideoEncoderWithInfo\n");
		return;
	}

	hakios_oh264_set_logger(say, "mediaserverd");

	void *cm = dlopen("/System/Library/Frameworks/CoreMedia.framework/CoreMedia", RTLD_NOW | RTLD_GLOBAL);
	fn_cm_get_derived_storage = cm != NULL ? (void *(*)(const void *))dlsym(cm, "CMBaseObjectGetDerivedStorage") : NULL;
	fn_cm_get_vtable = cm != NULL ? (const void *(*)(const void *))dlsym(cm, "CMBaseObjectGetVTable") : NULL;
	fn_vt_get_cm_base = vt != NULL ? (void *(*)(const void *))dlsym(vt, "VTVideoEncoderGetCMBaseObject") : NULL;

	/* 1. 注册 OpenH264 ARM64 NEON 驱动的原生 VideoToolbox 'avc1' 软件编码器 */
	void *vp = dlopen("/System/Library/PrivateFrameworks/VideoProcessing.framework/VideoProcessing", RTLD_NOW | RTLD_LOCAL);
	void *h264_create = vp != NULL ? dlsym(vp, "H264VideoEncoder_CreateInstance") : NULL;
	if (h264_create != NULL) {
		orig_h264_create = (h264_create_fn)h264_create;
		const void *keys[4] = { *id_key, *name_key, *hardware_key, reorder_key ? *reorder_key : NULL };
		const void *values[4] = { CFSTR("com.apple.videotoolbox.videoencoder.h264.vcp"),
			CFSTR("H.264 (OpenH264 ARM64 NEON)"), kCFBooleanFalse, kCFBooleanFalse };
		CFIndex cnt = reorder_key ? 4 : 3;
		CFDictionaryRef info = CFDictionaryCreate(NULL, keys, values, cnt, &kCFTypeDictionaryKeyCallBacks,
		    &kCFTypeDictionaryValueCallBacks);
		int st = register_encoder('avc1', info, (void *)hakios_h264_encoder_create);
		CFRelease(info);
		say("hakios: mediaserverd: OpenH264 ARM64 NEON encoder registered for 'avc1' (%d, cm_storage=%p)\n",
		    st, (void *)fn_cm_get_derived_storage);
	} else {
		say("hakios: mediaserverd: no software H.264 encoder to register (%s)\n",
		    vp == NULL ? "no VideoProcessing" : "no H264VideoEncoder_CreateInstance");
	}

	/* 2. 注册系统内置软件 HEVC 编码器 (VCPHEVC.videocodec) */
	void *codec = dlopen("/System/Library/VideoCodecs/VCPHEVC.videocodec", RTLD_NOW | RTLD_LOCAL);
	void *create = codec != NULL ? dlsym(codec, "HEVCVideoEncoder_CreateInstance") : NULL;
	if (create != NULL) {
		const void *keys[] = { *id_key, *name_key, *hardware_key };
		const void *values[] = { CFSTR("com.apple.videotoolbox.videoencoder.hevc.vcp"), CFSTR("HEVC (VCPHEVC, software)"),
			kCFBooleanFalse };
		CFDictionaryRef info = CFDictionaryCreate(NULL, keys, values, 3, &kCFTypeDictionaryKeyCallBacks,
		    &kCFTypeDictionaryValueCallBacks);
		int status = register_encoder('hvc1', info, create);
		CFRelease(info);
		say("hakios: mediaserverd: the software HEVC encoder of VCPHEVC.videocodec registered for 'hvc1' (%d)\n", status);
	} else {
		say("hakios: mediaserverd: no software HEVC encoder to register (%s)\n",
		    codec == NULL ? "no VCPHEVC.videocodec" : "no HEVCVideoEncoder_CreateInstance");
	}
}

struct method_spec {
	const char *selector, *types;
	IMP imp;
};

static Class
make_class(const char *name, const struct method_spec *methods, size_t count)
{
	Class cls = objc_allocateClassPair(objc_getClass("NSObject"), name, 0);

	for (size_t i = 0; i < count; i++) {
		class_addMethod(cls, sel_registerName(methods[i].selector), methods[i].imp, methods[i].types);
	}
	objc_registerClassPair(cls);
	return cls;
}

static void
flashlight_classes(void)
{
	static const struct method_spec vendor[] = {
		{ "registerClientWithPID:clientDescription:clientPriority:canStealFromClientsWithSamePriority:"
		  "deviceSharingWithOtherClientsAllowed:deviceAvailabilityChangedHandler:", "i@:i@iBB@", (IMP)flashlight_register },
		{ "copyDeviceForClient:informClientWhenDeviceAvailableAgain:error:", "@@:iB^i", (IMP)flashlight_copy_device },
		{ "copyStreamForFlashlightWithPosition:deviceType:forDevice:", "@@:ii@", (IMP)flashlight_copy_stream },
		{ "takeBackDevice:forClient:informClientWhenDeviceAvailableAgain:", "v@:@iB", (IMP)flashlight_take_back },
		{ "activeDeviceEquals:", "B@:@", (IMP)flashlight_active_equals },
	}, stream[] = {
		{ "supportedProperties", "@@:", (IMP)flashlight_stream_properties },
		{ "setProperty:value:", "i@:@@", (IMP)flashlight_stream_set },
	};

	vendor_class = make_class("HakiosFlashlightVendor", vendor, sizeof(vendor) / sizeof(vendor[0]));
	device_class = make_class("HakiosFlashlightDevice", NULL, 0);
	stream_class = make_class("HakiosFlashlightStream", stream, sizeof(stream) / sizeof(stream[0]));
}

/*
 * The class methods replaced, each as soon as its class exists. `expected` is the unslid address
 * of the code in Darwin userland 16.5 (20F66): a method that is not what it was is left alone. `original`, where
 * there is one, keeps what was there (the vendor's: given as it is wherever there is one, and where
 * there is none, ours only with the kernel's camera or flashlight).
 */
static struct replacement {
	const char *class_name, *selector;
	uintptr_t expected;
	IMP replacement, *original;
	bool instance;                  /* an instance method, not a class method */
	bool done;
} replacements[] = {
	{ "BWCoreImageFilterRenderer", "prewarmPortraitFilterVersion:semanticStyleFilters:", 0x1a2115c0cUL,
	  (IMP)prewarm_portrait_filter, NULL, false, false },
	{ "BWFigCaptureDeviceVendor", "sharedCaptureDeviceVendor", 0x1a1ef0d04UL,
	  (IMP)shared_vendor, &original_shared_vendor, false, false },
	{ "BWAudioSourceNode", "start:", 0x1a1eefa18UL, (IMP)audio_source_start, &original_audio_source_start, true, false },
	{ "FigVideoCaptureConnectionConfiguration", "videoStabilizationMethod", 0x1a1e99ef8UL,
	  (IMP)video_stabilization_method, NULL, true, false },
	{ "FigVideoCaptureConnectionConfiguration", "videoStabilizationType", 0x1a20d8f48UL,
	  (IMP)video_stabilization_type, NULL, true, false },
	{ "FigCaptureStillImageSettings", "qualityPrioritization", 0x1a1f533dcUL,
	  (IMP)quality_prioritization, &original_quality_prioritization, true, false },
	{ "BWGNRNode", "renderSampleBuffer:forInput:", 0x1a1ec83b8UL, (IMP)gnr_render, NULL, true, false },
	{ "BWNodeOutput", "emitSampleBuffer:", 0x1a1ea37e0UL, (IMP)emit_sample_buffer, &original_emit_sample_buffer, true, false },
};

/* ---- VirtualAudio.plugin 运行时透视（定位 AudioOutputUnitStart -> 'nope' 根因） ---- */

static void (*g_va_orig_os_log_impl)(void *dso, void *log, uint8_t type, const char *fmt, uint8_t *buf, uint32_t size);
static void (*g_va_orig_os_log_error)(void *dso, void *log, uint8_t type, const char *fmt, uint8_t *buf, uint32_t size);
static void (*g_va_orig_os_log_fault)(void *dso, void *log, uint8_t type, const char *fmt, uint8_t *buf, uint32_t size);
static int32_t (*g_va_orig_AudioDeviceStart)(uint32_t dev, void *procID);
static int32_t (*g_va_orig_AudioDeviceStartAtTime)(uint32_t dev, void *procID, void *ts, uint32_t flags);
static int32_t (*g_va_orig_AudioDeviceCreateIOProcID)(uint32_t dev, void *proc, void *ctx, void **outProcID);
static int32_t (*g_va_orig_AudioObjectSetPropertyData)(uint32_t obj, const void *addr, uint32_t qsz, const void *q, uint32_t dsz, const void *data);

static volatile int g_va_err_logs = 0;
static volatile int g_va_start_logs = 0;
static volatile int g_va_ioproc_logs = 0;
static volatile int g_va_prop_logs = 0;
static volatile int g_va_vtbl_logs = 0;
static volatile int g_va_nope_dumps = 0;

static void
va_dump_nope_state(uint32_t dev)
{
	if (__atomic_fetch_add(&g_va_nope_dumps, 1, __ATOMIC_RELAXED) >= 8) {
		return;
	}
	thread_act_array_t ths = NULL;
	mach_msg_type_number_t th_cnt = 0;
	kern_return_t kr = task_threads(mach_task_self(), &ths, &th_cnt);
	if (kr == KERN_SUCCESS && ths != NULL) {
		for (mach_msg_type_number_t i = 0; i < th_cnt; i++) {
			mach_port_deallocate(mach_task_self(), ths[i]);
		}
		vm_deallocate(mach_task_self(), (vm_address_t)ths, (vm_size_t)th_cnt * sizeof(thread_act_t));
	}
	typedef struct { uint32_t sel, scope, elem; } ca_pa_t;
	typedef int32_t (*ca_get_prop_fn)(uint32_t, const ca_pa_t *, uint32_t, const void *, uint32_t *, void *);
	ca_get_prop_fn get_prop = (ca_get_prop_fn)dlsym(RTLD_DEFAULT, "AudioObjectGetPropertyData");
	uint32_t alive = 0xdead, running = 0xdead, slep = 0xdead, powh = 0xdead;
	double nsrt = -1.0;
	uint32_t subs[8] = {0};
	uint32_t sz;
	int32_t e_al = -1, e_rn = -1, e_sr = -1, e_ag = -1, e_sl = -1, e_pw = -1;
	uint32_t nsubs = 0;
	if (get_prop != NULL) {
		ca_pa_t pa = { 0x6c69766eU /*'livn'*/, 0x676c6f62U /*'glob'*/, 0 };
		sz = sizeof(alive); e_al = get_prop(dev, &pa, 0, NULL, &sz, &alive);
		pa.sel = 0x676f696eU /*'goin'*/;
		sz = sizeof(running); e_rn = get_prop(dev, &pa, 0, NULL, &sz, &running);
		pa.sel = 0x6e737274U /*'nsrt'*/;
		sz = sizeof(nsrt); e_sr = get_prop(dev, &pa, 0, NULL, &sz, &nsrt);
		pa.sel = 0x61677270U /*'agrp'*/;
		sz = sizeof(subs); e_ag = get_prop(dev, &pa, 0, NULL, &sz, subs);
		if (e_ag == 0) nsubs = sz / sizeof(uint32_t);
		pa.sel = 0x736c6570U /*'slep'*/;
		sz = sizeof(slep); e_sl = get_prop(1, &pa, 0, NULL, &sz, &slep);
		pa.sel = 0x706f7768U /*'powh'*/;
		sz = sizeof(powh); e_pw = get_prop(1, &pa, 0, NULL, &sz, &powh);
	}
	say("hakios: mediaserverd: NOPE-DIAG dev=%u threads=%u(kr=%d) alive=%u(e=%d) run=%u(e=%d) nsrt=%.0f(e=%d) subs=%u[%u,%u](e=%d) sys.slep=%u(e=%d) sys.powh=%u(e=%d)\n",
	    (unsigned)dev, (unsigned)th_cnt, (int)kr,
	    (unsigned)alive, (int)e_al, (unsigned)running, (int)e_rn,
	    nsrt, (int)e_sr, (unsigned)nsubs, (unsigned)subs[0], (unsigned)subs[1], (int)e_ag,
	    (unsigned)slep, (int)e_sl, (unsigned)powh, (int)e_pw);
}

static bool
va_fmt_interesting(const char *fmt)
{
	if (!fmt) {
		return false;
	}
	static const char *const kws[] = {
		"nope", "1852797029", "Start", "Stop", "IOProc", "Buffer", "Sample",
		"Active", "EXCEPTION", "Error", "error", "fail", "unable", "invalid",
		"device", "stream", "Deactivat", "Disable", "Power", "Sleep",
	};
	for (size_t i = 0; i < sizeof(kws) / sizeof(kws[0]); i++) {
		if (strstr(fmt, kws[i]) != NULL) {
			return true;
		}
	}
	return false;
}

static void
va_hook_os_log_impl(void *dso, void *log, uint8_t type, const char *fmt, uint8_t *buf, uint32_t size)
{
	if (g_va_orig_os_log_impl) {
		g_va_orig_os_log_impl(dso, log, type, fmt, buf, size);
	}
	if (fmt != NULL && (type >= 16 || va_fmt_interesting(fmt))) {
		int n = __atomic_load_n(&g_va_err_logs, __ATOMIC_RELAXED);
		if (n < 160) {
			__atomic_fetch_add(&g_va_err_logs, 1, __ATOMIC_RELAXED);
			say("hakios: mediaserverd: VA-LOG[t=%u]: %s (sz=%u)\n", (unsigned)type, fmt, (unsigned)size);
		}
	}
}

static void
va_hook_os_log_error_impl(void *dso, void *log, uint8_t type, const char *fmt, uint8_t *buf, uint32_t size)
{
	if (g_va_orig_os_log_error) {
		g_va_orig_os_log_error(dso, log, type, fmt, buf, size);
	}
	if (fmt != NULL) {
		int n = __atomic_load_n(&g_va_err_logs, __ATOMIC_RELAXED);
		if (n < 80 || (n < 300 && va_fmt_interesting(fmt))) {
			__atomic_fetch_add(&g_va_err_logs, 1, __ATOMIC_RELAXED);
			say("hakios: mediaserverd: VA-ERR: %s (sz=%u)\n", fmt, (unsigned)size);
		}
	}
}

static void
va_hook_os_log_fault_impl(void *dso, void *log, uint8_t type, const char *fmt, uint8_t *buf, uint32_t size)
{
	if (g_va_orig_os_log_fault) {
		g_va_orig_os_log_fault(dso, log, type, fmt, buf, size);
	}
	if (fmt != NULL) {
		int n = __atomic_load_n(&g_va_err_logs, __ATOMIC_RELAXED);
		if (n < 300) {
			__atomic_fetch_add(&g_va_err_logs, 1, __ATOMIC_RELAXED);
			say("hakios: mediaserverd: VA-FAULT: %s (sz=%u)\n", fmt, (unsigned)size);
		}
	}
}

/*
 * CoreAudio.framework (20F66) HALB_MlockFailHandling::mHandling (unslid 0x1e2c45660, __DATA,__bss):
 *   2 = mlock() 失败时释放 IO 缓冲区并抛异常 'what' -> VirtualAudio 转译为 'nope' (1852797029)
 *   1 = 合成故障注入
 *   0 = mlock() 失败时仅记录日志并继续使用已 vm_allocate 成功的缓冲区（无 swap 环境下完全安全）
 */
#define COREAUDIO_MLOCK_HANDLING_VA 0x1e2c45660UL

static volatile int g_mlock_fix_logged = 0;

static void
ca_relax_mlock_handling(const char *when)
{
	if (slide == 0) {
		return;
	}
	volatile uint32_t *policy = (volatile uint32_t *)(COREAUDIO_MLOCK_HANDLING_VA + slide);
	uint32_t prev = __atomic_load_n(policy, __ATOMIC_ACQUIRE);
	if (prev != 0) {
		__atomic_store_n(policy, 0, __ATOMIC_RELEASE);
		if (__atomic_fetch_add(&g_mlock_fix_logged, 1, __ATOMIC_RELAXED) < 8) {
			say("hakios: mediaserverd: HALB_MlockFailHandling::mHandling %u -> 0 (%s, addr=%p)\n",
			    (unsigned)prev, when ? when : "?", (const void *)policy);
		}
	}
}

static int32_t
va_hook_AudioDeviceStart(uint32_t dev, void *procID)
{
	ca_relax_mlock_handling("pre-DeviceStart");
	int32_t st = g_va_orig_AudioDeviceStart ? g_va_orig_AudioDeviceStart(dev, procID) : -1;
	if (st != 0) {
		int n = __atomic_load_n(&g_va_start_logs, __ATOMIC_RELAXED);
		if (n < 30) {
			__atomic_fetch_add(&g_va_start_logs, 1, __ATOMIC_RELAXED);
			say("hakios: mediaserverd: VA->AudioDeviceStart(dev=%u proc=%p) -> err=%d (%#x)\n",
			    (unsigned)dev, procID, (int)st, (unsigned)st);
		}
		va_dump_nope_state(dev);
	}
	return st;
}

static int32_t
va_hook_AudioDeviceStartAtTime(uint32_t dev, void *procID, void *ts, uint32_t flags)
{
	ca_relax_mlock_handling("pre-DeviceStartAtTime");
	int32_t st = g_va_orig_AudioDeviceStartAtTime ? g_va_orig_AudioDeviceStartAtTime(dev, procID, ts, flags) : -1;
	if (st != 0) {
		int n = __atomic_load_n(&g_va_start_logs, __ATOMIC_RELAXED);
		if (n < 30) {
			__atomic_fetch_add(&g_va_start_logs, 1, __ATOMIC_RELAXED);
			say("hakios: mediaserverd: VA->AudioDeviceStartAtTime(dev=%u proc=%p flags=%#x) -> err=%d (%#x)\n",
			    (unsigned)dev, procID, (unsigned)flags, (int)st, (unsigned)st);
		}
		va_dump_nope_state(dev);
	}
	return st;
}

static int32_t
va_hook_AudioDeviceCreateIOProcID(uint32_t dev, void *proc, void *ctx, void **outProcID)
{
	int32_t st = g_va_orig_AudioDeviceCreateIOProcID
	    ? g_va_orig_AudioDeviceCreateIOProcID(dev, proc, ctx, outProcID) : -1;
	if (st != 0) {
		int n = __atomic_load_n(&g_va_ioproc_logs, __ATOMIC_RELAXED);
		if (n < 30) {
			__atomic_fetch_add(&g_va_ioproc_logs, 1, __ATOMIC_RELAXED);
			say("hakios: mediaserverd: VA->AudioDeviceCreateIOProcID(dev=%u proc=%p outProc=%p) -> err=%d (%#x)\n",
			    (unsigned)dev, proc, outProcID ? *outProcID : NULL, (int)st, (unsigned)st);
		}
	}
	return st;
}

static int32_t
va_hook_AudioObjectSetPropertyData(uint32_t obj, const void *addr, uint32_t qsz, const void *q, uint32_t dsz, const void *data)
{
	int32_t st = g_va_orig_AudioObjectSetPropertyData
	    ? g_va_orig_AudioObjectSetPropertyData(obj, addr, qsz, q, dsz, data) : -1;
	if (st != 0) {
		int n = __atomic_load_n(&g_va_prop_logs, __ATOMIC_RELAXED);
		if (n < 40) {
			__atomic_fetch_add(&g_va_prop_logs, 1, __ATOMIC_RELAXED);
			uint32_t sel = addr ? *(const uint32_t *)addr : 0;
			say("hakios: mediaserverd: VA->AudioObjectSetPropertyData(obj=%u sel='%c%c%c%c') -> err=%d (%#x)\n",
			    (unsigned)obj,
			    (int)(sel >> 24 & 0xff), (int)(sel >> 16 & 0xff),
			    (int)(sel >> 8 & 0xff), (int)(sel & 0xff),
			    (int)st, (unsigned)st);
		}
	}
	return st;
}

typedef struct {
	const char *sym_name;
	void *replacement;
	void **orig_out;
} va_rebind_entry_t;

static void
va_rebind_section(const struct section_64 *sect, intptr_t img_slide,
                  const struct nlist_64 *symtab, uint32_t nsyms,
                  const char *strtab, size_t strsize,
                  const uint32_t *indirect_symtab, uint32_t nindirect,
                  const va_rebind_entry_t *entries, size_t nentries,
                  const char *img_name)
{
	if (sect->size < sizeof(void *) || sect->reserved1 >= nindirect) {
		return;
	}
	uint32_t count = (uint32_t)(sect->size / sizeof(void *));
	if (sect->reserved1 + count > nindirect) {
		count = nindirect - sect->reserved1;
	}
	uintptr_t *ptrs = (uintptr_t *)(sect->addr + img_slide);
	const uint32_t *indices = indirect_symtab + sect->reserved1;

	bool hit = false;
	for (uint32_t i = 0; i < count && !hit; i++) {
		uint32_t symidx = indices[i];
		if ((symidx & (INDIRECT_SYMBOL_ABS | INDIRECT_SYMBOL_LOCAL)) || symidx >= nsyms) {
			continue;
		}
		uint32_t strx = symtab[symidx].n_un.n_strx;
		if (strx >= strsize) {
			continue;
		}
		const char *sname = strtab + strx;
		for (size_t e = 0; e < nentries; e++) {
			if (strcmp(sname, entries[e].sym_name) == 0) {
				hit = true;
				break;
			}
		}
	}
	if (!hit) {
		return;
	}

	vm_address_t page_start = ((vm_address_t)ptrs) & ~(vm_address_t)(vm_page_size - 1);
	vm_size_t page_len = (vm_size_t)((uintptr_t)(ptrs + count) - page_start);
	kern_return_t kr = vm_protect(mach_task_self(), page_start, page_len, FALSE,
	    VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY);
	if (kr != KERN_SUCCESS) {
		say("hakios: mediaserverd: VA vm_protect failed for %s (%d)\n", img_name, (int)kr);
		return;
	}
	for (uint32_t i = 0; i < count; i++) {
		uint32_t symidx = indices[i];
		if ((symidx & (INDIRECT_SYMBOL_ABS | INDIRECT_SYMBOL_LOCAL)) || symidx >= nsyms) {
			continue;
		}
		uint32_t strx = symtab[symidx].n_un.n_strx;
		if (strx >= strsize) {
			continue;
		}
		const char *sname = strtab + strx;
		for (size_t e = 0; e < nentries; e++) {
			if (strcmp(sname, entries[e].sym_name) == 0) {
				if (entries[e].orig_out && *entries[e].orig_out == NULL) {
					void *resolved = (sname[0] == '_') ? dlsym(RTLD_DEFAULT, sname + 1) : NULL;
					if (resolved == NULL && ptrs[i] != 0 && (void *)ptrs[i] != entries[e].replacement) {
						resolved = (void *)ptrs[i];
					}
					if (resolved != NULL && resolved != entries[e].replacement) {
						*entries[e].orig_out = resolved;
					}
				}
				ptrs[i] = (uintptr_t)entries[e].replacement;
				say("hakios: mediaserverd: VA rebound %s in %s\n", sname, img_name);
			}
		}
	}
	(void)vm_protect(mach_task_self(), page_start, page_len, FALSE, VM_PROT_READ);
}

static int32_t (*g_va_vtbl_DeviceStart)(void *self, uint32_t dev, void *proc);
static int32_t (*g_va_vtbl_DeviceStop)(void *self, uint32_t dev, void *proc);
static int32_t (*g_va_vtbl_DeviceStartAtTime)(void *self, uint32_t dev, void *proc, void *ts, uint32_t flags);
static int32_t (*g_va_vtbl_DeviceCreateIOProcID)(void *self, uint32_t dev, void *proc, void *ctx, void **outProc);
static int32_t (*g_va_vtbl_DeviceDestroyIOProcID)(void *self, uint32_t dev, void *proc);

static int32_t
va_vtbl_DeviceStart(void *self, uint32_t dev, void *proc)
{
	int32_t st = g_va_vtbl_DeviceStart ? g_va_vtbl_DeviceStart(self, dev, proc) : -1;
	if (st != 0) {
		int n = __atomic_load_n(&g_va_vtbl_logs, __ATOMIC_RELAXED);
		if (n < 30) {
			__atomic_fetch_add(&g_va_vtbl_logs, 1, __ATOMIC_RELAXED);
			say("hakios: mediaserverd: VA.DeviceStart(dev=%u proc=%p) -> %d (%#x)\n",
			    (unsigned)dev, proc, (int)st, (unsigned)st);
		}
	}
	return st;
}

static int32_t
va_vtbl_DeviceStop(void *self, uint32_t dev, void *proc)
{
	int32_t st = g_va_vtbl_DeviceStop ? g_va_vtbl_DeviceStop(self, dev, proc) : -1;
	if (st != 0) {
		int n = __atomic_load_n(&g_va_vtbl_logs, __ATOMIC_RELAXED);
		if (n < 30) {
			__atomic_fetch_add(&g_va_vtbl_logs, 1, __ATOMIC_RELAXED);
			say("hakios: mediaserverd: VA.DeviceStop(dev=%u proc=%p) -> %d (%#x)\n",
			    (unsigned)dev, proc, (int)st, (unsigned)st);
		}
	}
	return st;
}

static int32_t
va_vtbl_DeviceStartAtTime(void *self, uint32_t dev, void *proc, void *ts, uint32_t flags)
{
	int32_t st = g_va_vtbl_DeviceStartAtTime
	    ? g_va_vtbl_DeviceStartAtTime(self, dev, proc, ts, flags) : -1;
	if (st != 0) {
		int n = __atomic_load_n(&g_va_vtbl_logs, __ATOMIC_RELAXED);
		if (n < 30) {
			__atomic_fetch_add(&g_va_vtbl_logs, 1, __ATOMIC_RELAXED);
			say("hakios: mediaserverd: VA.DeviceStartAtTime(dev=%u proc=%p flags=%#x) -> %d (%#x)\n",
			    (unsigned)dev, proc, (unsigned)flags, (int)st, (unsigned)st);
		}
	}
	return st;
}

static int32_t
va_vtbl_DeviceCreateIOProcID(void *self, uint32_t dev, void *proc, void *ctx, void **outProc)
{
	int32_t st = g_va_vtbl_DeviceCreateIOProcID
	    ? g_va_vtbl_DeviceCreateIOProcID(self, dev, proc, ctx, outProc) : -1;
	if (st != 0) {
		int n = __atomic_load_n(&g_va_vtbl_logs, __ATOMIC_RELAXED);
		if (n < 30) {
			__atomic_fetch_add(&g_va_vtbl_logs, 1, __ATOMIC_RELAXED);
			say("hakios: mediaserverd: VA.DeviceCreateIOProcID(dev=%u proc=%p out=%p) -> %d (%#x)\n",
			    (unsigned)dev, proc, outProc ? *outProc : NULL, (int)st, (unsigned)st);
		}
	}
	return st;
}

static int32_t
va_vtbl_DeviceDestroyIOProcID(void *self, uint32_t dev, void *proc)
{
	int32_t st = g_va_vtbl_DeviceDestroyIOProcID
	    ? g_va_vtbl_DeviceDestroyIOProcID(self, dev, proc) : -1;
	if (st != 0) {
		int n = __atomic_load_n(&g_va_vtbl_logs, __ATOMIC_RELAXED);
		if (n < 30) {
			__atomic_fetch_add(&g_va_vtbl_logs, 1, __ATOMIC_RELAXED);
			say("hakios: mediaserverd: VA.DeviceDestroyIOProcID(dev=%u proc=%p) -> %d (%#x)\n",
			    (unsigned)dev, proc, (int)st, (unsigned)st);
		}
	}
	return st;
}

static void
va_instrument_image(const struct mach_header *mh, intptr_t img_slide, const char *img_name)
{
	static int va_done = 0;
	if (!mh || mh->magic != MH_MAGIC_64) {
		return;
	}
	int expected = 0;
	if (!__atomic_compare_exchange_n(&va_done, &expected, 1, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
		return;
	}

	const struct mach_header_64 *mh64 = (const struct mach_header_64 *)mh;
	const uint8_t *cur = (const uint8_t *)(mh64 + 1);
	const struct segment_command_64 *linkedit_seg = NULL;
	const struct symtab_command *symtab_cmd = NULL;
	const struct dysymtab_command *dysym_cmd = NULL;

	for (uint32_t i = 0; i < mh64->ncmds; i++) {
		const struct load_command *lc = (const struct load_command *)cur;
		if (lc->cmd == LC_SEGMENT_64) {
			const struct segment_command_64 *seg = (const struct segment_command_64 *)cur;
			if (strcmp(seg->segname, SEG_LINKEDIT) == 0) {
				linkedit_seg = seg;
			}
		} else if (lc->cmd == LC_SYMTAB) {
			symtab_cmd = (const struct symtab_command *)cur;
		} else if (lc->cmd == LC_DYSYMTAB) {
			dysym_cmd = (const struct dysymtab_command *)cur;
		}
		cur += lc->cmdsize;
	}
	if (linkedit_seg && symtab_cmd && dysym_cmd && dysym_cmd->nindirectsyms > 0) {
		uintptr_t linkedit_base = (uintptr_t)img_slide + linkedit_seg->vmaddr - linkedit_seg->fileoff;
		const struct nlist_64 *symtab = (const struct nlist_64 *)(linkedit_base + symtab_cmd->symoff);
		const char *strtab = (const char *)(linkedit_base + symtab_cmd->stroff);
		const uint32_t *ind = (const uint32_t *)(linkedit_base + dysym_cmd->indirectsymoff);

		const va_rebind_entry_t entries[] = {
			{ "_AudioDeviceStart", (void *)va_hook_AudioDeviceStart, (void **)&g_va_orig_AudioDeviceStart },
			{ "_AudioDeviceStartAtTime", (void *)va_hook_AudioDeviceStartAtTime, (void **)&g_va_orig_AudioDeviceStartAtTime },
			{ "_AudioDeviceCreateIOProcID", (void *)va_hook_AudioDeviceCreateIOProcID, (void **)&g_va_orig_AudioDeviceCreateIOProcID },
			{ "_AudioObjectSetPropertyData", (void *)va_hook_AudioObjectSetPropertyData, (void **)&g_va_orig_AudioObjectSetPropertyData },
		};

		cur = (const uint8_t *)(mh64 + 1);
		for (uint32_t i = 0; i < mh64->ncmds; i++) {
			const struct load_command *lc = (const struct load_command *)cur;
			if (lc->cmd == LC_SEGMENT_64) {
				const struct segment_command_64 *seg = (const struct segment_command_64 *)cur;
				const struct section_64 *sects = (const struct section_64 *)(seg + 1);
				for (uint32_t s = 0; s < seg->nsects; s++) {
					uint8_t stype = sects[s].flags & SECTION_TYPE;
					if (stype == S_LAZY_SYMBOL_POINTERS || stype == S_NON_LAZY_SYMBOL_POINTERS) {
						va_rebind_section(&sects[s], img_slide, symtab, symtab_cmd->nsyms,
						    strtab, symtab_cmd->strsize, ind, dysym_cmd->nindirectsyms,
						    entries, sizeof(entries) / sizeof(entries[0]), img_name);
					}
				}
			}
			cur += lc->cmdsize;
		}
	}

	uintptr_t base = (uintptr_t)mh;
	uintptr_t *vtbl = (uintptr_t *)(base + 0x6343a0UL);
	unsigned long o8  = (unsigned long)(vtbl[8]  - base);
	unsigned long o9  = (unsigned long)(vtbl[9]  - base);
	unsigned long o19 = (unsigned long)(vtbl[19] - base);
	unsigned long o28 = (unsigned long)(vtbl[28] - base);
	unsigned long o29 = (unsigned long)(vtbl[29] - base);
	say("hakios: mediaserverd: VA vtbl off [8,9,19,28,29]=0x%lx,0x%lx,0x%lx,0x%lx,0x%lx\n",
	    o8, o9, o19, o28, o29);
	if (o8 == 0x44c78UL && o9 == 0x7d134UL && o19 == 0x31e0b4UL && o28 == 0x31f2acUL && o29 == 0x31f634UL) {
		vm_address_t pstart = ((vm_address_t)&vtbl[8]) & ~(vm_address_t)(vm_page_size - 1);
		vm_size_t plen = (vm_size_t)((uintptr_t)&vtbl[30] - pstart);
		kern_return_t kr = vm_protect(mach_task_self(), pstart, plen, FALSE, VM_PROT_READ | VM_PROT_WRITE);
		if (kr == KERN_SUCCESS) {
			g_va_vtbl_DeviceStart = (int32_t (*)(void *, uint32_t, void *))vtbl[8];
			g_va_vtbl_DeviceStop = (int32_t (*)(void *, uint32_t, void *))vtbl[9];
			g_va_vtbl_DeviceStartAtTime = (int32_t (*)(void *, uint32_t, void *, void *, uint32_t))vtbl[19];
			g_va_vtbl_DeviceCreateIOProcID = (int32_t (*)(void *, uint32_t, void *, void *, void **))vtbl[28];
			g_va_vtbl_DeviceDestroyIOProcID = (int32_t (*)(void *, uint32_t, void *))vtbl[29];
			vtbl[8]  = (uintptr_t)va_vtbl_DeviceStart;
			vtbl[9]  = (uintptr_t)va_vtbl_DeviceStop;
			vtbl[19] = (uintptr_t)va_vtbl_DeviceStartAtTime;
			vtbl[28] = (uintptr_t)va_vtbl_DeviceCreateIOProcID;
			vtbl[29] = (uintptr_t)va_vtbl_DeviceDestroyIOProcID;
			say("hakios: mediaserverd: VA COM vtable hooked (5 slots)\n");
		} else {
			say("hakios: mediaserverd: VA vtbl vm_protect failed (%d)\n", (int)kr);
		}
	}
}

/* ---- CoreImage 无 GL 防崩溃护盾（根治原生 Camera.app 首帧后 mediaserverd SIGSEGV 重启循环） ---- */

static void *(*g_orig_ci_internal_gl)(id, SEL, id);
static void *(*g_orig_ci_internal_eagl)(id, SEL, id, id);
static id (*g_orig_ci_ctx_opts)(id, SEL, id);
static id (*g_orig_ci_ctx)(id, SEL);
static id (*g_orig_ci_ctx_eagl)(id, SEL, id);
static id (*g_orig_ci_ctx_eagl_opts)(id, SEL, id, id);
static id (*g_orig_ci_init_opts)(id, SEL, id);
static volatile int g_ci_guard_logs = 0;

static CFMutableDictionaryRef
media_ci_no_gl_options(id options)
{
	CFMutableDictionaryRef d = NULL;
	if (options != nil && CFGetTypeID((CFTypeRef)options) == CFDictionaryGetTypeID()) {
		d = CFDictionaryCreateMutableCopy(kCFAllocatorDefault, 0, (CFDictionaryRef)options);
	}
	if (d == NULL) {
		d = CFDictionaryCreateMutable(kCFAllocatorDefault, 4,
		    &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	}
	if (d != NULL) {
		/* iOS 16 CoreImage 在无 Metal 时默认回落 internalGLContextWithOptions: -> 空 gliDispatch SIGSEGV；
		 * 设 kCIContextUseMetalRenderer=true 将 allowGLFallback 置 0，安全返回 nil 而绝不崩溃。 */
		CFDictionarySetValue(d, CFSTR("kCIContextUseMetalRenderer"), kCFBooleanTrue);
	}
	return d;
}

static void *
media_ci_internal_gl(id self, SEL _cmd, id options)
{
	(void)self;
	(void)_cmd;
	(void)options;
	if (__atomic_fetch_add(&g_ci_guard_logs, 1, __ATOMIC_RELAXED) < 8) {
		say("hakios: mediaserverd: blocked +[CIContext internalGLContextWithOptions:] (prevent NULL gliDispatch SIGSEGV)\n");
	}
	return NULL;
}

static void *
media_ci_internal_eagl(id self, SEL _cmd, id eagl_ctx, id options)
{
	(void)self;
	(void)_cmd;
	(void)eagl_ctx;
	(void)options;
	if (__atomic_fetch_add(&g_ci_guard_logs, 1, __ATOMIC_RELAXED) < 8) {
		say("hakios: mediaserverd: blocked +[CIContext internalContextWithEAGLContext:options:] (prevent NULL gliDispatch SIGSEGV)\n");
	}
	return NULL;
}

static id
media_ci_ctx_opts(id self, SEL _cmd, id options)
{
	CFMutableDictionaryRef d = media_ci_no_gl_options(options);
	id res = g_orig_ci_ctx_opts ? g_orig_ci_ctx_opts(self, _cmd, (id)d) : nil;
	if (d != NULL) {
		CFRelease(d);
	}
	return res;
}

static id
media_ci_ctx(id self, SEL _cmd)
{
	(void)_cmd;
	CFMutableDictionaryRef d = media_ci_no_gl_options(nil);
	id res = g_orig_ci_ctx_opts ? g_orig_ci_ctx_opts(self, sel_registerName("contextWithOptions:"), (id)d) : nil;
	if (d != NULL) {
		CFRelease(d);
	}
	return res;
}

static id
media_ci_ctx_eagl(id self, SEL _cmd, id eagl_ctx)
{
	(void)_cmd;
	(void)eagl_ctx;
	CFMutableDictionaryRef d = media_ci_no_gl_options(nil);
	id res = g_orig_ci_ctx_opts ? g_orig_ci_ctx_opts(self, sel_registerName("contextWithOptions:"), (id)d) : nil;
	if (d != NULL) {
		CFRelease(d);
	}
	return res;
}

static id
media_ci_ctx_eagl_opts(id self, SEL _cmd, id eagl_ctx, id options)
{
	(void)_cmd;
	(void)eagl_ctx;
	CFMutableDictionaryRef d = media_ci_no_gl_options(options);
	id res = g_orig_ci_ctx_opts ? g_orig_ci_ctx_opts(self, sel_registerName("contextWithOptions:"), (id)d) : nil;
	if (d != NULL) {
		CFRelease(d);
	}
	return res;
}

static id
media_ci_init_opts(id self, SEL _cmd, id options)
{
	CFMutableDictionaryRef d = media_ci_no_gl_options(options);
	id res = g_orig_ci_init_opts ? g_orig_ci_init_opts(self, _cmd, (id)d) : nil;
	if (d != NULL) {
		CFRelease(d);
	}
	return res;
}

static void
media_arm_ci_no_gl_shield(void)
{
	static int armed = 0;
	Class cls = objc_getClass("CIContext");
	if (cls == Nil) {
		return;
	}
	int expected = 0;
	if (!__atomic_compare_exchange_n(&armed, &expected, 1, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
		return;
	}
	Method m;
	if ((m = class_getClassMethod(cls, sel_registerName("internalGLContextWithOptions:"))) != NULL) {
		g_orig_ci_internal_gl = (void *(*)(id, SEL, id))method_setImplementation(m, (IMP)media_ci_internal_gl);
	}
	if ((m = class_getClassMethod(cls, sel_registerName("internalContextWithEAGLContext:options:"))) != NULL) {
		g_orig_ci_internal_eagl = (void *(*)(id, SEL, id, id))method_setImplementation(m, (IMP)media_ci_internal_eagl);
	}
	if ((m = class_getClassMethod(cls, sel_registerName("contextWithOptions:"))) != NULL) {
		g_orig_ci_ctx_opts = (id (*)(id, SEL, id))method_setImplementation(m, (IMP)media_ci_ctx_opts);
	}
	if ((m = class_getClassMethod(cls, sel_registerName("context"))) != NULL) {
		g_orig_ci_ctx = (id (*)(id, SEL))method_setImplementation(m, (IMP)media_ci_ctx);
	}
	if ((m = class_getClassMethod(cls, sel_registerName("contextWithEAGLContext:"))) != NULL) {
		g_orig_ci_ctx_eagl = (id (*)(id, SEL, id))method_setImplementation(m, (IMP)media_ci_ctx_eagl);
	}
	if ((m = class_getClassMethod(cls, sel_registerName("contextWithEAGLContext:options:"))) != NULL) {
		g_orig_ci_ctx_eagl_opts = (id (*)(id, SEL, id, id))method_setImplementation(m, (IMP)media_ci_ctx_eagl_opts);
	}
	if ((m = class_getInstanceMethod(cls, sel_registerName("initWithOptions:"))) != NULL) {
		g_orig_ci_init_opts = (id (*)(id, SEL, id))method_setImplementation(m, (IMP)media_ci_init_opts);
	}
	say("hakios: mediaserverd: armed CIContext no-GL shield (internalGL blocked + kCIContextUseMetalRenderer)\n");
}

/* ---- mediaserverd 致命崩溃/未捕获异常堆栈捕获 ---- */

typedef void (*objc_exc_handler_t)(id);
static objc_exc_handler_t g_prev_media_exc;

static void
media_objc_exception_handler(id ex)
{
	id name = ((id (*)(id, SEL))objc_msgSend)(ex, sel_registerName("name"));
	id reason = ((id (*)(id, SEL))objc_msgSend)(ex, sel_registerName("reason"));
	const char *ns = name ? ((const char *(*)(id, SEL))objc_msgSend)(name, sel_registerName("UTF8String")) : "(nil)";
	const char *rs = reason ? ((const char *(*)(id, SEL))objc_msgSend)(reason, sel_registerName("UTF8String")) : "(nil)";
	say("hakios: media-crash[mediaserverd]: UNCAUGHT ObjC EXCEPTION name=%s reason=%.220s\n",
	    ns ? ns : "(nil)", rs ? rs : "(nil)");
	id syms = ((id (*)(id, SEL))objc_msgSend)(ex, sel_registerName("callStackSymbols"));
	if (syms != nil) {
		unsigned long cnt = ((unsigned long (*)(id, SEL))objc_msgSend)(syms, sel_registerName("count"));
		if (cnt > 12) cnt = 12;
		for (unsigned long i = 0; i < cnt; i++) {
			id s = ((id (*)(id, SEL, unsigned long))objc_msgSend)(syms, sel_registerName("objectAtIndex:"), i);
			const char *cs = s ? ((const char *(*)(id, SEL))objc_msgSend)(s, sel_registerName("UTF8String")) : "?";
			say("hakios: media-crash[mediaserverd]:   #%lu %.220s\n", i, cs ? cs : "?");
		}
	}
	if (g_prev_media_exc != NULL && g_prev_media_exc != media_objc_exception_handler) {
		g_prev_media_exc(ex);
	}
}

static void
media_fatal_signal_handler(int sig, siginfo_t *si, void *uctx)
{
	static volatile int in_crash = 0;
	if (__atomic_exchange_n(&in_crash, 1, __ATOMIC_SEQ_CST) == 0) {
		uintptr_t pc = 0, lr = 0;
#if defined(__aarch64__) || defined(__arm64__)
		if (uctx != NULL) {
			ucontext_t *uc = (ucontext_t *)uctx;
			if (uc->uc_mcontext != NULL) {
				pc = (uintptr_t)uc->uc_mcontext->__ss.__pc;
				lr = (uintptr_t)uc->uc_mcontext->__ss.__lr;
			}
		}
#endif
		Dl_info dpc, dlr;
		memset(&dpc, 0, sizeof(dpc));
		memset(&dlr, 0, sizeof(dlr));
		if (pc != 0) (void)dladdr((void *)pc, &dpc);
		if (lr != 0) (void)dladdr((void *)lr, &dlr);
		const char *pc_img = dpc.dli_fname ? strrchr(dpc.dli_fname, '/') : NULL;
		pc_img = pc_img ? pc_img + 1 : (dpc.dli_fname ? dpc.dli_fname : "?");
		const char *lr_img = dlr.dli_fname ? strrchr(dlr.dli_fname, '/') : NULL;
		lr_img = lr_img ? lr_img + 1 : (dlr.dli_fname ? dlr.dli_fname : "?");
		say("hakios: media-crash[mediaserverd]: FATAL sig=%d code=%d addr=%p pc=%p(%s+%#lx unslid=%#lx %s) lr=%p(%s+%#lx %s)\n",
		    sig, si ? si->si_code : 0, si ? si->si_addr : NULL,
		    (void *)pc, pc_img,
		    dpc.dli_fbase ? (unsigned long)(pc - (uintptr_t)dpc.dli_fbase) : 0UL,
		    (unsigned long)(pc - slide),
		    dpc.dli_sname ? dpc.dli_sname : "?",
		    (void *)lr, lr_img,
		    dlr.dli_fbase ? (unsigned long)(lr - (uintptr_t)dlr.dli_fbase) : 0UL,
		    dlr.dli_sname ? dlr.dli_sname : "?");
		void *bt[16];
		int n = backtrace(bt, 16);
		for (int i = 0; i < n && i < 12; i++) {
			Dl_info di;
			memset(&di, 0, sizeof(di));
			(void)dladdr(bt[i], &di);
			const char *bn = di.dli_fname ? strrchr(di.dli_fname, '/') : NULL;
			bn = bn ? bn + 1 : (di.dli_fname ? di.dli_fname : "?");
			say("hakios: media-crash[mediaserverd]:   bt#%d %p %s+%#lx unslid=%#lx %s\n",
			    i, bt[i], bn,
			    di.dli_fbase ? (unsigned long)((uintptr_t)bt[i] - (uintptr_t)di.dli_fbase) : 0UL,
			    (unsigned long)((uintptr_t)bt[i] - slide),
			    di.dli_sname ? di.dli_sname : "?");
		}
	}
	signal(sig, SIG_DFL);
	raise(sig);
}

static void
media_install_crash_reporter(void)
{
	objc_exc_handler_t (*get_eh)(void) = (objc_exc_handler_t (*)(void))dlsym(RTLD_DEFAULT, "NSGetUncaughtExceptionHandler");
	void (*set_eh)(objc_exc_handler_t) = (void (*)(objc_exc_handler_t))dlsym(RTLD_DEFAULT, "NSSetUncaughtExceptionHandler");
	if (get_eh != NULL) {
		g_prev_media_exc = get_eh();
	}
	if (set_eh != NULL) {
		set_eh(media_objc_exception_handler);
	}
	static const int sigs[] = { SIGSEGV, SIGBUS, SIGABRT, SIGILL, SIGTRAP, SIGFPE };
	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sa.sa_sigaction = media_fatal_signal_handler;
	sa.sa_flags = SA_SIGINFO | SA_RESETHAND;
	sigemptyset(&sa.sa_mask);
	for (size_t i = 0; i < sizeof(sigs) / sizeof(sigs[0]); i++) {
		(void)sigaction(sigs[i], &sa, NULL);
	}
}

static void (*g_orig_bw_mft_prepare)(id, SEL) = NULL;
static void (*g_orig_bw_mft_render)(id, SEL, void *, id) = NULL;
static volatile int g_bw_mft_logs = 0;

static void
media_bw_mft_prepare(id self, SEL _cmd)
{
	/* 原生 Camera.app 的 9 宫格滤镜缩略图节点 BWMultiFilterThumbnailNode 在无 Metal 的 mediaserverd 中
	 * 会因 _filter==nil 导致 [_filter filterDescriptor] 返回 NULL，随后 strb wzr, [x0, #8] 触发 SIGSEGV
	 * (CMCapture+0x61370) 使 mediaserverd 崩溃重启并令自带相机黑屏。此处直接调用父类实现安全跳过。 */
	if (__atomic_fetch_add(&g_bw_mft_logs, 1, __ATOMIC_RELAXED) < 4) {
		say("hakios: mediaserverd: BWMultiFilterThumbnailNode bypassed Metal filter prepare (prevent CMCapture+0x61370 SIGSEGV)\n");
	}
	Class cls = object_getClass(self);
	Class sup = cls ? class_getSuperclass(cls) : NULL;
	if (sup != NULL) {
		struct objc_super s = { self, sup };
		((void (*)(struct objc_super *, SEL))objc_msgSendSuper)(&s, _cmd);
	}
}

static void
media_bw_mft_render(id self, SEL _cmd, void *sbuf, id input)
{
	(void)self;
	(void)_cmd;
	(void)sbuf;
	(void)input;
}

static void
media_bw_mft_eof(id self, SEL _cmd, id input)
{
	Class cls = object_getClass(self);
	Class sup = cls ? class_getSuperclass(cls) : NULL;
	if (sup != NULL) {
		struct objc_super s = { self, sup };
		((void (*)(struct objc_super *, SEL, id))objc_msgSendSuper)(&s, _cmd, input);
	}
}

static void
media_arm_bw_multifilter_shield(void)
{
	static volatile int armed = 0;
	if (__atomic_load_n(&armed, __ATOMIC_ACQUIRE)) {
		return;
	}
	Class cls = objc_getClass("BWMultiFilterThumbnailNode");
	if (cls == NULL) {
		return;
	}
	if (__atomic_exchange_n(&armed, 1, __ATOMIC_SEQ_CST)) {
		return;
	}
	Method m1 = class_getInstanceMethod(cls, sel_registerName("prepareForCurrentConfigurationToBecomeLive"));
	if (m1 != NULL) {
		g_orig_bw_mft_prepare = (void (*)(id, SEL))method_setImplementation(m1, (IMP)media_bw_mft_prepare);
	}
	Method m2 = class_getInstanceMethod(cls, sel_registerName("renderSampleBuffer:forInput:"));
	if (m2 != NULL) {
		g_orig_bw_mft_render = (void (*)(id, SEL, void *, id))method_setImplementation(m2, (IMP)media_bw_mft_render);
	}
	Method m3 = class_getInstanceMethod(cls, sel_registerName("didReachEndOfDataForInput:"));
	if (m3 != NULL) {
		(void)method_setImplementation(m3, (IMP)media_bw_mft_eof);
	}
	say("hakios: mediaserverd: armed BWMultiFilterThumbnailNode no-Metal crash shield\n");
}

/* ---- 自带相机录像编码格式自动切 H.264 (OpenH264 NEON)，根治 HEVC 软件实时录像超时崩死 mediaserverd ---- */

static id (*g_orig_rec_get_vsettings)(id, SEL) = NULL;
static void (*g_orig_rec_set_vsettings)(id, SEL, id) = NULL;
static void *(*g_orig_bw_vc_create_enc)(id, SEL, int, int, uint32_t, BOOL, uint32_t, id, id, void *) = NULL;
static volatile int g_rec_avc_logs = 0;

static bool
media_cfstr_is_hevc(CFTypeRef v)
{
	if (v == NULL || CFGetTypeID(v) != CFStringGetTypeID()) {
		return false;
	}
	return CFEqual(v, CFSTR("hvc1")) || CFEqual(v, CFSTR("hev1")) || CFEqual(v, CFSTR("hevc"));
}

static CFDictionaryRef
media_rewrite_comp_props_to_avc(CFDictionaryRef props)
{
	if (props == NULL || CFGetTypeID(props) != CFDictionaryGetTypeID()) {
		return NULL;
	}
	CFTypeRef pl = CFDictionaryGetValue(props, CFSTR("ProfileLevel"));
	bool need_fix = false;
	if (pl != NULL && CFGetTypeID(pl) == CFStringGetTypeID()) {
		char buf[128] = { 0 };
		if (CFStringGetCString((CFStringRef)pl, buf, sizeof(buf), kCFStringEncodingUTF8) &&
		    (strstr(buf, "HEVC") != NULL || strstr(buf, "hevc") != NULL)) {
			need_fix = true;
		}
	}
	if (!need_fix) {
		return NULL;
	}
	CFMutableDictionaryRef m = CFDictionaryCreateMutableCopy(kCFAllocatorDefault, 0, props);
	if (m != NULL) {
		CFDictionarySetValue(m, CFSTR("ProfileLevel"), CFSTR("H264_High_AutoLevel"));
	}
	return m;
}

static id
media_rewrite_video_settings_to_avc(id settings, const char *where)
{
	if (settings == nil || CFGetTypeID((CFTypeRef)settings) != CFDictionaryGetTypeID()) {
		return settings;
	}
	CFDictionaryRef d = (CFDictionaryRef)settings;
	CFTypeRef codec = CFDictionaryGetValue(d, CFSTR("AVVideoCodecKey"));
	if (!media_cfstr_is_hevc(codec)) {
		return settings;
	}
	CFMutableDictionaryRef m = CFDictionaryCreateMutableCopy(kCFAllocatorDefault, 0, d);
	if (m == NULL) {
		return settings;
	}
	CFDictionarySetValue(m, CFSTR("AVVideoCodecKey"), CFSTR("avc1"));
	CFTypeRef cp = CFDictionaryGetValue(m, CFSTR("AVVideoCompressionPropertiesKey"));
	if (cp != NULL && CFGetTypeID(cp) == CFDictionaryGetTypeID()) {
		CFDictionaryRef fixed_cp = media_rewrite_comp_props_to_avc((CFDictionaryRef)cp);
		if (fixed_cp != NULL) {
			CFDictionarySetValue(m, CFSTR("AVVideoCompressionPropertiesKey"), fixed_cp);
			CFRelease(fixed_cp);
		}
	}
	if (__atomic_fetch_add(&g_rec_avc_logs, 1, __ATOMIC_RELAXED) < 8) {
		say("hakios: mediaserverd: movie recording videoSettings hvc1 -> avc1 (%s, OpenH264 NEON)\n", where);
	}
	/* 返回 autoreleased 对象，与 ObjC getter/setter 内存语义完全一致 */
	return ((id (*)(id, SEL))objc_msgSend)((id)m, sel_registerName("autorelease"));
}

static id
media_rec_get_vsettings(id self, SEL _cmd)
{
	id orig = g_orig_rec_get_vsettings ? g_orig_rec_get_vsettings(self, _cmd) : nil;
	return media_rewrite_video_settings_to_avc(orig, "get");
}

static void
media_rec_set_vsettings(id self, SEL _cmd, id settings)
{
	id fixed = media_rewrite_video_settings_to_avc(settings, "set");
	if (g_orig_rec_set_vsettings) {
		g_orig_rec_set_vsettings(self, _cmd, fixed);
	}
}

static void *
media_bw_vc_create_enc(
    id self, SEL _cmd,
    int width, int height, uint32_t pixfmt, BOOL is_hd,
    uint32_t codec, id enc_spec, id comp_props, void *node_ref)
{
	CFDictionaryRef owned_props = NULL;
	if (codec == 'hvc1' || codec == 'hev1') {
		codec = 'avc1';
		if (comp_props != nil) {
			owned_props = media_rewrite_comp_props_to_avc((CFDictionaryRef)comp_props);
			if (owned_props != NULL) {
				comp_props = (id)owned_props;
			}
		}
		if (__atomic_fetch_add(&g_rec_avc_logs, 1, __ATOMIC_RELAXED) < 12) {
			say("hakios: mediaserverd: BWVideoCompressorNode %dx%d hvc1 -> avc1 (OpenH264 NEON)\n", width, height);
		}
	}
	void *res = g_orig_bw_vc_create_enc
	    ? g_orig_bw_vc_create_enc(self, _cmd, width, height, pixfmt, is_hd, codec, enc_spec, comp_props, node_ref)
	    : NULL;
	if (owned_props != NULL) {
		CFRelease(owned_props);
	}
	return res;
}

static void
media_arm_movie_avc_recorder(void)
{
	static volatile int armed = 0;
	if (__atomic_load_n(&armed, __ATOMIC_ACQUIRE)) {
		return;
	}
	Class rec_cls = objc_getClass("FigCaptureMovieFileRecordingSettings");
	Class vc_cls = objc_getClass("BWVideoCompressorNode");
	if (rec_cls == NULL || vc_cls == NULL) {
		return;
	}
	if (__atomic_exchange_n(&armed, 1, __ATOMIC_SEQ_CST)) {
		return;
	}
	Method mg = class_getInstanceMethod(rec_cls, sel_registerName("videoSettings"));
	if (mg != NULL) {
		g_orig_rec_get_vsettings = (id (*)(id, SEL))method_setImplementation(mg, (IMP)media_rec_get_vsettings);
	}
	Method ms = class_getInstanceMethod(rec_cls, sel_registerName("setVideoSettings:"));
	if (ms != NULL) {
		g_orig_rec_set_vsettings = (void (*)(id, SEL, id))method_setImplementation(ms, (IMP)media_rec_set_vsettings);
	}
	SEL create_sel = sel_registerName(
	    "_createEncoderSessionWithWidth:height:inputPixelFormat:isHDResolution:videoCodec:encoderSpecification:compressionProperties:compressorNodeRef:");
	Method mc = class_getInstanceMethod(vc_cls, create_sel);
	if (mc != NULL) {
		g_orig_bw_vc_create_enc = (void *(*)(id, SEL, int, int, uint32_t, BOOL, uint32_t, id, id, void *))
		    method_setImplementation(mc, (IMP)media_bw_vc_create_enc);
	}
	say("hakios: mediaserverd: armed movie recording hvc1->avc1 OpenH264 redirect (rec=%d/%d vc=%d)\n",
	    mg != NULL, ms != NULL, mc != NULL);
}

static void
image_added(const struct mach_header *header, intptr_t image_slide)
{
	media_arm_ci_no_gl_shield();
	media_arm_bw_multifilter_shield();
	media_arm_movie_avc_recorder();
	for (size_t i = 0; i < sizeof(replacements) / sizeof(replacements[0]); i++) {
		struct replacement *r = &replacements[i];
		Class cls;
		Method method;
		IMP original;

		if (r->done || (cls = objc_getClass(r->class_name)) == NULL) {
			continue;
		}
		r->done = true;
		method = r->instance ? class_getInstanceMethod(cls, sel_registerName(r->selector)) :
		    class_getClassMethod(cls, sel_registerName(r->selector));
		original = method ? method_getImplementation(method) : NULL;
		if (original == NULL || (uintptr_t)original != r->expected + slide) {
			say("hakios: %c[%s %s]: found %#lx, expected %#lx; left alone\n", r->instance ? '-' : '+', r->class_name,
			    r->selector,
			    original ? (uintptr_t)original - slide : 0, r->expected);
			continue;
		}
		if (r->original != NULL) {
			*r->original = original;
		}
		method_setImplementation(method, r->replacement);
		say("hakios: mediaserverd: %c[%s %s] replaced\n", r->instance ? '-' : '+', r->class_name, r->selector);
	}

#ifdef MH_DYLIB_IN_CACHE
	if (header != NULL && !(header->flags & MH_DYLIB_IN_CACHE)) {
#else
	if (header != NULL) {
#endif
		Dl_info di;
		memset(&di, 0, sizeof(di));
		if (dladdr(header, &di) != 0 && di.dli_fname != NULL) {
			size_t flen = strlen(di.dli_fname);
			static const char suffix[] = "/VirtualAudio";
			size_t slen = sizeof(suffix) - 1;
			if (flen >= slen && strcmp(di.dli_fname + flen - slen, suffix) == 0) {
				va_instrument_image(header, image_slide, di.dli_fname);
			}
		}
	}
}

__attribute__((constructor))
static void
hakios_media_init(void)
{
	const char *name = getprogname();
	size_t length = 0;

	if (name == NULL || strcmp(name, "mediaserverd") != 0) {
		return;
	}
	slide = (uintptr_t)_dyld_get_shared_cache_range(&length) - CACHE_BASE;
	media_install_crash_reporter();
	ca_relax_mlock_handling("ctor");
	torch = open("/dev/hakios-torch", O_WRONLY);
	camera = access("/dev/hakios-camera", F_OK) == 0;
	if (torch >= 0) {
		flashlight_classes();
		say("hakios: mediaserverd: the kernel has a flashlight (/dev/hakios-torch)\n");
	}
	/* 无条件注册软件 H.264 / HEVC 编码器，确保屏幕录制 (replayd) 与视频编码无需 AppleAVE 硬件编码器即可工作 */
	register_hevc_encoder();
	if (camera) {
		say("hakios: mediaserverd: the kernel has a camera (/dev/hakios-camera)\n");
	}
	_dyld_register_func_for_add_image(image_added);         /* also called for every image already there */
}
