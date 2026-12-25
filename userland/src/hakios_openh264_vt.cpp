/*
 * hakios_openh264_vt.cpp — OpenH264 ARM64 NEON 原生 VideoToolbox 'avc1' 编码后端
 *
 * 完整遵守 Apple iOS 16 VideoToolbox 插件 ABI：
 *   - 复用原版 H264VideoEncoder 的 CMBaseObject 与属性管理
 *   - 在 EncodeFrame 中用 OpenH264 (4 线程 + ARM64 NEON) 将原版 886x1920 NV12/BGRA 实时编码为 H.264
 *   - 提取 SPS/PPS 构造官方 CMVideoFormatDescriptionCreateFromH264ParameterSets
 *   - Annex-B 转 4 字节大端 AVCC，打包 CMBlockBuffer + CMSampleBuffer（附带 kCMSampleAttachmentKey_NotSync）
 *   - 直接调用 VideoToolbox 导出函数 VTEncoderSessionEmitEncodedFrame 发射给 AVAssetWriter / replayd
 */
#include "hakios_openh264_vt.h"

#include <arm_neon.h>
#include <dlfcn.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "codec_api.h"
#include "codec_def.h"

namespace {

/* CoreMedia / CoreVideo 精确 ABI 结构体（无需额外 framework 链接依赖） */
struct HakiosCMTime {
	int64_t value;
	int32_t timescale;
	uint32_t flags;
	int64_t epoch;
};

struct HakiosCMSampleTimingInfo {
	HakiosCMTime duration;
	HakiosCMTime presentationTimeStamp;
	HakiosCMTime decodeTimeStamp;
};

static const HakiosCMTime kHakiosCMTimeInvalid = { 0, 0, 0, 0 };

/* 动态解析的 CoreVideo / CoreMedia / VideoToolbox 函数表 */
struct VtRuntimeApi {
	bool inited;
	bool ready;

	/* CoreVideo */
	int32_t (*CVPixelBufferLockBaseAddress)(void *pb, uint64_t flags);
	int32_t (*CVPixelBufferUnlockBaseAddress)(void *pb, uint64_t flags);
	size_t (*CVPixelBufferGetWidth)(void *pb);
	size_t (*CVPixelBufferGetHeight)(void *pb);
	uint32_t (*CVPixelBufferGetPixelFormatType)(void *pb);
	int (*CVPixelBufferIsPlanar)(void *pb);
	void *(*CVPixelBufferGetBaseAddress)(void *pb);
	size_t (*CVPixelBufferGetBytesPerRow)(void *pb);
	void *(*CVPixelBufferGetBaseAddressOfPlane)(void *pb, size_t plane);
	size_t (*CVPixelBufferGetBytesPerRowOfPlane)(void *pb, size_t plane);
	size_t (*CVPixelBufferGetHeightOfPlane)(void *pb, size_t plane);

	/* CoreMedia */
	int32_t (*CMVideoFormatDescriptionCreateFromH264ParameterSets)(
	    CFAllocatorRef alloc, size_t paramCount,
	    const uint8_t *const *paramPointers, const size_t *paramSizes,
	    int nalUnitHeaderLength, void **formatDescOut);
	int32_t (*CMBlockBufferCreateWithMemoryBlock)(
	    CFAllocatorRef structAlloc, void *memoryBlock, size_t blockLength,
	    CFAllocatorRef blockAlloc, const void *customBlockSource,
	    size_t offsetToData, size_t dataLength, uint32_t flags,
	    void **blockBufferOut);
	int32_t (*CMBlockBufferReplaceDataBytes)(
	    const void *sourceBytes, void *destBuffer,
	    size_t offsetIntoDestination, size_t dataLength);
	int32_t (*CMSampleBufferCreateReady)(
	    CFAllocatorRef alloc, void *dataBuffer, void *formatDescription,
	    int64_t numSamples, int64_t numSampleTimingEntries,
	    const HakiosCMSampleTimingInfo *sampleTimingArray,
	    int64_t numSampleSizeEntries, const size_t *sampleSizeArray,
	    void **sampleBufferOut);
	CFArrayRef (*CMSampleBufferGetSampleAttachmentsArray)(void *sbuf, Boolean createIfNecessary);
	CFStringRef kNotSync;
	CFStringRef kDependsOnOthers;

	/* VideoToolbox */
	int32_t (*VTEncoderSessionEnqueuePresentationTimeStamp)(void *session, HakiosCMTime pts);
	int32_t (*VTEncoderSessionDequeueDecodeTimeStamp)(void *session, HakiosCMTime *dtsOut);
	int32_t (*VTEncoderSessionEmitEncodedFrame)(
	    void *session, void *sourceFrameRefCon, int32_t status,
	    uint32_t infoFlags, void *sampleBuffer);
};

static VtRuntimeApi g_api = {};
static pthread_mutex_t g_api_lock = PTHREAD_MUTEX_INITIALIZER;

static hakios_oh264_log_fn g_log_fn = nullptr;
static char g_log_tag[32] = "oh264";

static void
oh_log(const char *fmt, ...)
{
	if (!g_log_fn) {
		return;
	}
	char buf[512];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	g_log_fn("hakios: %s: %s", g_log_tag, buf);
}

static bool
ensure_runtime_api()
{
	if (g_api.inited) {
		return g_api.ready;
	}
	pthread_mutex_lock(&g_api_lock);
	if (!g_api.inited) {
		void *cv = dlopen("/System/Library/Frameworks/CoreVideo.framework/CoreVideo", RTLD_NOW | RTLD_GLOBAL);
		void *cm = dlopen("/System/Library/Frameworks/CoreMedia.framework/CoreMedia", RTLD_NOW | RTLD_GLOBAL);
		void *vt = dlopen("/System/Library/Frameworks/VideoToolbox.framework/VideoToolbox", RTLD_NOW | RTLD_GLOBAL);

		if (cv) {
			g_api.CVPixelBufferLockBaseAddress = reinterpret_cast<decltype(g_api.CVPixelBufferLockBaseAddress)>(
			    dlsym(cv, "CVPixelBufferLockBaseAddress"));
			g_api.CVPixelBufferUnlockBaseAddress = reinterpret_cast<decltype(g_api.CVPixelBufferUnlockBaseAddress)>(
			    dlsym(cv, "CVPixelBufferUnlockBaseAddress"));
			g_api.CVPixelBufferGetWidth = reinterpret_cast<decltype(g_api.CVPixelBufferGetWidth)>(
			    dlsym(cv, "CVPixelBufferGetWidth"));
			g_api.CVPixelBufferGetHeight = reinterpret_cast<decltype(g_api.CVPixelBufferGetHeight)>(
			    dlsym(cv, "CVPixelBufferGetHeight"));
			g_api.CVPixelBufferGetPixelFormatType = reinterpret_cast<decltype(g_api.CVPixelBufferGetPixelFormatType)>(
			    dlsym(cv, "CVPixelBufferGetPixelFormatType"));
			g_api.CVPixelBufferIsPlanar = reinterpret_cast<decltype(g_api.CVPixelBufferIsPlanar)>(
			    dlsym(cv, "CVPixelBufferIsPlanar"));
			g_api.CVPixelBufferGetBaseAddress = reinterpret_cast<decltype(g_api.CVPixelBufferGetBaseAddress)>(
			    dlsym(cv, "CVPixelBufferGetBaseAddress"));
			g_api.CVPixelBufferGetBytesPerRow = reinterpret_cast<decltype(g_api.CVPixelBufferGetBytesPerRow)>(
			    dlsym(cv, "CVPixelBufferGetBytesPerRow"));
			g_api.CVPixelBufferGetBaseAddressOfPlane = reinterpret_cast<decltype(g_api.CVPixelBufferGetBaseAddressOfPlane)>(
			    dlsym(cv, "CVPixelBufferGetBaseAddressOfPlane"));
			g_api.CVPixelBufferGetBytesPerRowOfPlane = reinterpret_cast<decltype(g_api.CVPixelBufferGetBytesPerRowOfPlane)>(
			    dlsym(cv, "CVPixelBufferGetBytesPerRowOfPlane"));
			g_api.CVPixelBufferGetHeightOfPlane = reinterpret_cast<decltype(g_api.CVPixelBufferGetHeightOfPlane)>(
			    dlsym(cv, "CVPixelBufferGetHeightOfPlane"));
		}

		if (cm) {
			g_api.CMVideoFormatDescriptionCreateFromH264ParameterSets =
			    reinterpret_cast<decltype(g_api.CMVideoFormatDescriptionCreateFromH264ParameterSets)>(
			        dlsym(cm, "CMVideoFormatDescriptionCreateFromH264ParameterSets"));
			g_api.CMBlockBufferCreateWithMemoryBlock =
			    reinterpret_cast<decltype(g_api.CMBlockBufferCreateWithMemoryBlock)>(
			        dlsym(cm, "CMBlockBufferCreateWithMemoryBlock"));
			g_api.CMBlockBufferReplaceDataBytes =
			    reinterpret_cast<decltype(g_api.CMBlockBufferReplaceDataBytes)>(
			        dlsym(cm, "CMBlockBufferReplaceDataBytes"));
			g_api.CMSampleBufferCreateReady =
			    reinterpret_cast<decltype(g_api.CMSampleBufferCreateReady)>(
			        dlsym(cm, "CMSampleBufferCreateReady"));
			g_api.CMSampleBufferGetSampleAttachmentsArray =
			    reinterpret_cast<decltype(g_api.CMSampleBufferGetSampleAttachmentsArray)>(
			        dlsym(cm, "CMSampleBufferGetSampleAttachmentsArray"));
			auto *p_ns = reinterpret_cast<CFStringRef *>(dlsym(cm, "kCMSampleAttachmentKey_NotSync"));
			auto *p_dep = reinterpret_cast<CFStringRef *>(dlsym(cm, "kCMSampleAttachmentKey_DependsOnOthers"));
			g_api.kNotSync = p_ns ? *p_ns : nullptr;
			g_api.kDependsOnOthers = p_dep ? *p_dep : nullptr;
		}

		if (vt) {
			g_api.VTEncoderSessionEnqueuePresentationTimeStamp =
			    reinterpret_cast<decltype(g_api.VTEncoderSessionEnqueuePresentationTimeStamp)>(
			        dlsym(vt, "VTEncoderSessionEnqueuePresentationTimeStamp"));
			g_api.VTEncoderSessionDequeueDecodeTimeStamp =
			    reinterpret_cast<decltype(g_api.VTEncoderSessionDequeueDecodeTimeStamp)>(
			        dlsym(vt, "VTEncoderSessionDequeueDecodeTimeStamp"));
			g_api.VTEncoderSessionEmitEncodedFrame =
			    reinterpret_cast<decltype(g_api.VTEncoderSessionEmitEncodedFrame)>(
			        dlsym(vt, "VTEncoderSessionEmitEncodedFrame"));
		}

		g_api.ready =
		    g_api.CVPixelBufferLockBaseAddress &&
		    g_api.CVPixelBufferUnlockBaseAddress &&
		    g_api.CVPixelBufferGetWidth &&
		    g_api.CVPixelBufferGetHeight &&
		    g_api.CVPixelBufferGetPixelFormatType &&
		    g_api.CVPixelBufferIsPlanar &&
		    g_api.CVPixelBufferGetBaseAddressOfPlane &&
		    g_api.CVPixelBufferGetBytesPerRowOfPlane &&
		    g_api.CMVideoFormatDescriptionCreateFromH264ParameterSets &&
		    g_api.CMBlockBufferCreateWithMemoryBlock &&
		    g_api.CMBlockBufferReplaceDataBytes &&
		    g_api.CMSampleBufferCreateReady &&
		    g_api.CMSampleBufferGetSampleAttachmentsArray &&
		    g_api.VTEncoderSessionEmitEncodedFrame;

		g_api.inited = true;
		oh_log("OpenH264 VT runtime API ready=%d (emit=%p fmt=%p)\n",
		    g_api.ready ? 1 : 0,
		    reinterpret_cast<void *>(g_api.VTEncoderSessionEmitEncodedFrame),
		    reinterpret_cast<void *>(g_api.CMVideoFormatDescriptionCreateFromH264ParameterSets));
	}
	pthread_mutex_unlock(&g_api_lock);
	return g_api.ready;
}

struct OH264Instance {
	void *cm_obj;
	pthread_mutex_t lock;
	ISVCEncoder *enc;
	int width;
	int height;
	int target_bitrate;
	float expected_fps;
	int max_keyframe_interval;
	uint64_t frame_count;
	uint64_t idr_count;
	uint64_t emitted_bytes;

	/* 复用的像素转换缓冲区 */
	uint8_t *y_buf;
	size_t y_cap;
	uint8_t *u_buf;
	uint8_t *v_buf;
	size_t uv_cap;

	/* 复用的 AVCC 输出缓冲区 */
	uint8_t *avcc_buf;
	size_t avcc_cap;

	/* 缓存的 SPS / PPS 与 CMVideoFormatDescriptionRef */
	uint8_t sps[256];
	size_t sps_len;
	uint8_t pps[256];
	size_t pps_len;
	void *fmt_desc;
};

static constexpr size_t kMaxInstances = 32;
static OH264Instance *g_instances[kMaxInstances] = {};
static pthread_mutex_t g_table_lock = PTHREAD_MUTEX_INITIALIZER;

static OH264Instance *
alloc_instance(void *cm_obj)
{
	auto *inst = static_cast<OH264Instance *>(calloc(1, sizeof(OH264Instance)));
	if (!inst) {
		return nullptr;
	}
	inst->cm_obj = cm_obj;
	pthread_mutex_init(&inst->lock, nullptr);
	inst->target_bitrate = 8000000;
	inst->expected_fps = 60.0f;
	inst->max_keyframe_interval = 60;
	return inst;
}

static void
destroy_instance(OH264Instance *inst)
{
	if (!inst) {
		return;
	}
	pthread_mutex_lock(&inst->lock);
	if (inst->enc) {
		inst->enc->Uninitialize();
		WelsDestroySVCEncoder(inst->enc);
		inst->enc = nullptr;
	}
	if (inst->fmt_desc) {
		CFRelease(inst->fmt_desc);
		inst->fmt_desc = nullptr;
	}
	free(inst->y_buf);
	free(inst->u_buf);
	free(inst->v_buf);
	free(inst->avcc_buf);
	inst->y_buf = inst->u_buf = inst->v_buf = inst->avcc_buf = nullptr;
	pthread_mutex_unlock(&inst->lock);
	pthread_mutex_destroy(&inst->lock);
	free(inst);
}

static OH264Instance *
find_or_create_instance(void *cm_obj, bool create_if_missing)
{
	if (!cm_obj) {
		return nullptr;
	}
	pthread_mutex_lock(&g_table_lock);
	OH264Instance *found = nullptr;
	size_t free_slot = kMaxInstances;
	for (size_t i = 0; i < kMaxInstances; ++i) {
		if (g_instances[i] && g_instances[i]->cm_obj == cm_obj) {
			found = g_instances[i];
			break;
		}
		if (!g_instances[i] && free_slot == kMaxInstances) {
			free_slot = i;
		}
	}
	if (!found && create_if_missing && free_slot < kMaxInstances) {
		found = alloc_instance(cm_obj);
		g_instances[free_slot] = found;
	}
	pthread_mutex_unlock(&g_table_lock);
	return found;
}

static OH264Instance *
detach_instance(void *cm_obj)
{
	if (!cm_obj) {
		return nullptr;
	}
	pthread_mutex_lock(&g_table_lock);
	OH264Instance *found = nullptr;
	for (size_t i = 0; i < kMaxInstances; ++i) {
		if (g_instances[i] && g_instances[i]->cm_obj == cm_obj) {
			found = g_instances[i];
			g_instances[i] = nullptr;
			break;
		}
	}
	pthread_mutex_unlock(&g_table_lock);
	return found;
}

static bool
ensure_encoder_initialized(OH264Instance *inst, int w, int h)
{
	/* OpenH264 要求偶数尺寸（原版录屏 886x1920 已经是偶数） */
	w &= ~1;
	h &= ~1;
	if (w < 16 || h < 16) {
		return false;
	}
	if (inst->enc && inst->width == w && inst->height == h) {
		return true;
	}
	if (inst->enc) {
		inst->enc->Uninitialize();
		WelsDestroySVCEncoder(inst->enc);
		inst->enc = nullptr;
	}
	if (inst->fmt_desc) {
		CFRelease(inst->fmt_desc);
		inst->fmt_desc = nullptr;
	}
	inst->sps_len = 0;
	inst->pps_len = 0;

	ISVCEncoder *enc = nullptr;
	if (WelsCreateSVCEncoder(&enc) != 0 || !enc) {
		oh_log("OpenH264 WelsCreateSVCEncoder failed\n");
		return false;
	}

	int log_level = WELS_LOG_QUIET;
	enc->SetOption(ENCODER_OPTION_TRACE_LEVEL, &log_level);

	int bitrate = inst->target_bitrate;
	if (bitrate < 1000000) {
		bitrate = 4000000;
	}
	/* r432: 8Mbps 上限兼顾 886x1920 高清画质与软编 CPU/IO 预算，避免重负载抖音并发过载 */
	if (bitrate > 8000000) {
		bitrate = 8000000;
	}
	float fps = inst->expected_fps;
	if (fps < 15.0f || fps > 60.0f) {
		fps = 60.0f;
	}
	/* r432: 关键帧间隔统一拉升至 120 帧（2 秒 1 个 IDR），减半 IDR 算力尖峰并保持相册流畅拖动 */
	int key_int = inst->max_keyframe_interval;
	if (key_int < 120) {
		key_int = 120;
	} else if (key_int > 180) {
		key_int = 180;
	}

	auto try_init = [&](int threads) -> int {
		SEncParamExt param;
		memset(&param, 0, sizeof(param));
		enc->GetDefaultParams(&param);
		param.iUsageType = CAMERA_VIDEO_REAL_TIME;
		param.iPicWidth = w;
		param.iPicHeight = h;
		param.iTargetBitrate = bitrate;
		param.iMaxBitrate = UNSPECIFIED_BIT_RATE;
		param.iRCMode = RC_BITRATE_MODE;
		param.fMaxFrameRate = fps;
		param.iTemporalLayerNum = 1;
		param.iSpatialLayerNum = 1;
		param.uiIntraPeriod = static_cast<unsigned int>(key_int);
		param.eSpsPpsIdStrategy = CONSTANT_ID;
		param.bEnableFrameSkip = false;
		param.iLoopFilterDisableIdc = 1; /* r432: 关闭软编环路滤波，显著降低 1920p@60fps CPU 耗时 */
		param.bEnableDenoise = false;
		param.bEnableBackgroundDetection = false;
		param.bEnableAdaptiveQuant = false;
		param.bEnableSceneChangeDetect = false;
		param.bEnableLongTermReference = false;
		param.iComplexityMode = LOW_COMPLEXITY;
		param.iMultipleThreadIdc = static_cast<unsigned short>(threads);

		param.sSpatialLayers[0].iVideoWidth = w;
		param.sSpatialLayers[0].iVideoHeight = h;
		param.sSpatialLayers[0].fFrameRate = fps;
		param.sSpatialLayers[0].iSpatialBitrate = bitrate;
		param.sSpatialLayers[0].iMaxSpatialBitrate = UNSPECIFIED_BIT_RATE;
		if (threads > 1) {
			param.sSpatialLayers[0].sSliceArgument.uiSliceMode = SM_FIXEDSLCNUM_SLICE;
			param.sSpatialLayers[0].sSliceArgument.uiSliceNum = static_cast<unsigned int>(threads);
		} else {
			param.sSpatialLayers[0].sSliceArgument.uiSliceMode = SM_SINGLE_SLICE;
			param.sSpatialLayers[0].sSliceArgument.uiSliceNum = 1;
		}
		return enc->InitializeExt(&param);
	};

	/* r432: 3 线程软编配合 replayd 2 条带，避免 8 核互踩压榨前台 120Hz 抖音与 backboardd */
	int used_threads = 3;
	int init_rc = try_init(used_threads);
	if (init_rc != cmResultSuccess) {
		used_threads = 1;
		init_rc = try_init(used_threads);
	}
	if (init_rc != cmResultSuccess) {
		oh_log("OpenH264 InitializeExt failed rc=%d (%dx%d br=%d fps=%.1f)\n",
		    init_rc, w, h, bitrate, fps);
		WelsDestroySVCEncoder(enc);
		return false;
	}

	int video_fmt = videoFormatI420;
	enc->SetOption(ENCODER_OPTION_DATAFORMAT, &video_fmt);

	inst->enc = enc;
	inst->width = w;
	inst->height = h;
	oh_log("OpenH264 initialized %dx%d @%.1ffps br=%d idr=%d lf=off threads=%d (stock-config-preserved)\n",
	    w, h, fps, bitrate, key_int, used_threads);
	return true;
}

static bool
ensure_uv_buffers(OH264Instance *inst, size_t uv_plane_bytes)
{
	if (inst->uv_cap >= uv_plane_bytes && inst->u_buf && inst->v_buf) {
		return true;
	}
	uint8_t *nu = static_cast<uint8_t *>(realloc(inst->u_buf, uv_plane_bytes));
	if (!nu) {
		return false;
	}
	inst->u_buf = nu;
	uint8_t *nv = static_cast<uint8_t *>(realloc(inst->v_buf, uv_plane_bytes));
	if (!nv) {
		return false;
	}
	inst->v_buf = nv;
	inst->uv_cap = uv_plane_bytes;
	return true;
}

static bool
ensure_y_buffer(OH264Instance *inst, size_t y_bytes)
{
	if (inst->y_cap >= y_bytes && inst->y_buf) {
		return true;
	}
	uint8_t *ny = static_cast<uint8_t *>(realloc(inst->y_buf, y_bytes));
	if (!ny) {
		return false;
	}
	inst->y_buf = ny;
	inst->y_cap = y_bytes;
	return true;
}

static bool
ensure_avcc_buffer(OH264Instance *inst, size_t needed)
{
	if (inst->avcc_cap >= needed && inst->avcc_buf) {
		return true;
	}
	size_t cap = inst->avcc_cap ? inst->avcc_cap * 2 : 262144;
	while (cap < needed) {
		cap *= 2;
	}
	uint8_t *nb = static_cast<uint8_t *>(realloc(inst->avcc_buf, cap));
	if (!nb) {
		return false;
	}
	inst->avcc_buf = nb;
	inst->avcc_cap = cap;
	return true;
}

/* ARM64 NEON 高速 NV12 UV 交错平面拆分为 I420 U/V 双平面 */
static void
deinterleave_nv12_uv_neon(
    const uint8_t *src_uv, size_t src_stride,
    uint8_t *dst_u, uint8_t *dst_v,
    int half_w, int half_h)
{
	for (int y = 0; y < half_h; ++y) {
		const uint8_t *s = src_uv + static_cast<size_t>(y) * src_stride;
		uint8_t *du = dst_u + static_cast<size_t>(y) * static_cast<size_t>(half_w);
		uint8_t *dv = dst_v + static_cast<size_t>(y) * static_cast<size_t>(half_w);
		int x = 0;
		for (; x + 16 <= half_w; x += 16) {
			uint8x16x2_t uv = vld2q_u8(s + x * 2);
			vst1q_u8(du + x, uv.val[0]);
			vst1q_u8(dv + x, uv.val[1]);
		}
		for (; x < half_w; ++x) {
			du[x] = s[x * 2];
			dv[x] = s[x * 2 + 1];
		}
	}
}

/* 32BGRA -> I420 回退路径（兼容非 NV12 调用方） */
static void
convert_bgra_to_i420(
    const uint8_t *src, size_t src_stride,
    uint8_t *dst_y, uint8_t *dst_u, uint8_t *dst_v,
    int w, int h)
{
	int half_w = w / 2;
	for (int y = 0; y < h; ++y) {
		const uint8_t *row = src + static_cast<size_t>(y) * src_stride;
		uint8_t *dy = dst_y + static_cast<size_t>(y) * static_cast<size_t>(w);
		bool do_uv = ((y & 1) == 0);
		uint8_t *du = do_uv ? (dst_u + static_cast<size_t>(y / 2) * static_cast<size_t>(half_w)) : nullptr;
		uint8_t *dv = do_uv ? (dst_v + static_cast<size_t>(y / 2) * static_cast<size_t>(half_w)) : nullptr;
		for (int x = 0; x < w; ++x) {
			int b = row[x * 4 + 0];
			int g = row[x * 4 + 1];
			int r = row[x * 4 + 2];
			int yv = ((66 * r + 129 * g + 25 * b + 128) >> 8) + 16;
			dy[x] = static_cast<uint8_t>(yv < 0 ? 0 : (yv > 255 ? 255 : yv));
			if (do_uv && ((x & 1) == 0)) {
				int uv = ((-38 * r - 74 * g + 112 * b + 128) >> 8) + 128;
				int vv = ((112 * r - 94 * g - 18 * b + 128) >> 8) + 128;
				du[x / 2] = static_cast<uint8_t>(uv < 0 ? 0 : (uv > 255 ? 255 : uv));
				dv[x / 2] = static_cast<uint8_t>(vv < 0 ? 0 : (vv > 255 ? 255 : vv));
			}
		}
	}
}

static bool
update_format_description(OH264Instance *inst)
{
	if (inst->sps_len == 0 || inst->pps_len == 0) {
		return false;
	}
	const uint8_t *ptrs[2] = { inst->sps, inst->pps };
	const size_t sizes[2] = { inst->sps_len, inst->pps_len };
	void *new_fmt = nullptr;
	int32_t rc = g_api.CMVideoFormatDescriptionCreateFromH264ParameterSets(
	    kCFAllocatorDefault, 2, ptrs, sizes, 4, &new_fmt);
	if (rc != 0 || !new_fmt) {
		oh_log("CMVideoFormatDescriptionCreateFromH264ParameterSets failed rc=%d (sps=%zu pps=%zu)\n",
		    static_cast<int>(rc), inst->sps_len, inst->pps_len);
		return false;
	}
	if (inst->fmt_desc) {
		CFRelease(inst->fmt_desc);
	}
	inst->fmt_desc = new_fmt;
	return true;
}

static bool
check_force_keyframe(CFDictionaryRef frame_props)
{
	if (!frame_props) {
		return false;
	}
	const void *v = CFDictionaryGetValue(frame_props, CFSTR("ForceKeyFrame"));
	if (v == kCFBooleanTrue) {
		return true;
	}
	return false;
}

} /* anonymous namespace */

extern "C" void
hakios_oh264_set_logger(hakios_oh264_log_fn fn, const char *tag)
{
	g_log_fn = fn;
	if (tag && tag[0]) {
		snprintf(g_log_tag, sizeof(g_log_tag), "%s", tag);
	}
}

extern "C" void
hakios_oh264_on_create(void *cm_obj)
{
	if (!cm_obj) {
		return;
	}
	(void)ensure_runtime_api();
	(void)find_or_create_instance(cm_obj, true);
}

extern "C" void
hakios_oh264_on_set_property(void *cm_obj, CFStringRef key, CFTypeRef val)
{
	if (!cm_obj || !key || !val) {
		return;
	}
	OH264Instance *inst = find_or_create_instance(cm_obj, true);
	if (!inst) {
		return;
	}
	if (CFGetTypeID(val) == CFNumberGetTypeID()) {
		if (CFEqual(key, CFSTR("AverageBitRate"))) {
			int64_t br = 0;
			if (CFNumberGetValue(static_cast<CFNumberRef>(val), kCFNumberSInt64Type, &br) && br > 0) {
				pthread_mutex_lock(&inst->lock);
				inst->target_bitrate = static_cast<int>(br > 12000000 ? 12000000 : br);
				pthread_mutex_unlock(&inst->lock);
			}
		} else if (CFEqual(key, CFSTR("ExpectedFrameRate"))) {
			double fps = 0.0;
			if (CFNumberGetValue(static_cast<CFNumberRef>(val), kCFNumberFloat64Type, &fps) && fps >= 10.0) {
				pthread_mutex_lock(&inst->lock);
				inst->expected_fps = static_cast<float>(fps > 60.0 ? 60.0 : fps);
				pthread_mutex_unlock(&inst->lock);
			}
		} else if (CFEqual(key, CFSTR("MaxKeyFrameInterval"))) {
			int32_t kint = 0;
			if (CFNumberGetValue(static_cast<CFNumberRef>(val), kCFNumberSInt32Type, &kint) && kint > 0) {
				pthread_mutex_lock(&inst->lock);
				inst->max_keyframe_interval = kint;
				pthread_mutex_unlock(&inst->lock);
			}
		}
	}
}

extern "C" int32_t
hakios_oh264_encode_frame(
    void *cm_obj,
    void *vt_session,
    void *source_frame_refcon,
    void *image_buffer,
    const void *pts_ptr,
    const void *dur_ptr,
    CFDictionaryRef frame_props,
    uint32_t *info_flags_out)
{
	if (info_flags_out) {
		*info_flags_out = 0;
	}
	if (!ensure_runtime_api() || !cm_obj || !vt_session || !image_buffer) {
		return -12902; /* kVTParameterErr */
	}

	OH264Instance *inst = find_or_create_instance(cm_obj, true);
	if (!inst) {
		return -12901; /* kVTAllocFailedErr */
	}

	HakiosCMTime pts = pts_ptr ? *static_cast<const HakiosCMTime *>(pts_ptr) : kHakiosCMTimeInvalid;
	HakiosCMTime dur = dur_ptr ? *static_cast<const HakiosCMTime *>(dur_ptr) : kHakiosCMTimeInvalid;

	/* 保持与原版 VideoToolbox 队列配对一致：Enqueue PTS，在 Emit 前 Dequeue */
	bool enqueued_pts = false;
	if (g_api.VTEncoderSessionEnqueuePresentationTimeStamp && (pts.flags & 1u)) {
		g_api.VTEncoderSessionEnqueuePresentationTimeStamp(vt_session, pts);
		enqueued_pts = true;
	}

	int32_t lock_rc = g_api.CVPixelBufferLockBaseAddress(image_buffer, 1 /* kCVPixelBufferLock_ReadOnly */);
	if (lock_rc != 0) {
		if (enqueued_pts && g_api.VTEncoderSessionDequeueDecodeTimeStamp) {
			g_api.VTEncoderSessionDequeueDecodeTimeStamp(vt_session, nullptr);
		}
		return lock_rc;
	}

	pthread_mutex_lock(&inst->lock);

	int w = static_cast<int>(g_api.CVPixelBufferGetWidth(image_buffer)) & ~1;
	int h = static_cast<int>(g_api.CVPixelBufferGetHeight(image_buffer)) & ~1;
	uint32_t pixfmt = g_api.CVPixelBufferGetPixelFormatType(image_buffer);

	int32_t ret = 0;
	bool locked_pb = true;
	void *emit_sbuf = nullptr;
	uint32_t emit_flags = 0;

	if (!ensure_encoder_initialized(inst, w, h)) {
		ret = -12912; /* kVTVideoEncoderMalfunctionErr */
		goto cleanup_unlock;
	}

	{
		SSourcePicture pic;
		memset(&pic, 0, sizeof(pic));
		pic.iPicWidth = w;
		pic.iPicHeight = h;
		pic.iColorFormat = videoFormatI420;
		if ((pts.flags & 1u) && pts.timescale > 0) {
			pic.uiTimeStamp = (pts.value * 1000LL) / pts.timescale;
		} else {
			pic.uiTimeStamp = static_cast<long long>(inst->frame_count * 16ULL);
		}

		int half_w = w / 2;
		int half_h = h / 2;
		size_t uv_bytes = static_cast<size_t>(half_w) * static_cast<size_t>(half_h);

		if (pixfmt == 0x34323076u /* '420v' */ || pixfmt == 0x34323066u /* '420f' */) {
			const uint8_t *y_plane = static_cast<const uint8_t *>(g_api.CVPixelBufferGetBaseAddressOfPlane(image_buffer, 0));
			const uint8_t *uv_plane = static_cast<const uint8_t *>(g_api.CVPixelBufferGetBaseAddressOfPlane(image_buffer, 1));
			size_t y_stride = g_api.CVPixelBufferGetBytesPerRowOfPlane(image_buffer, 0);
			size_t uv_stride = g_api.CVPixelBufferGetBytesPerRowOfPlane(image_buffer, 1);
			if (!y_plane || !uv_plane || !ensure_uv_buffers(inst, uv_bytes)) {
				ret = -12902;
				goto cleanup_unlock;
			}
			deinterleave_nv12_uv_neon(uv_plane, uv_stride, inst->u_buf, inst->v_buf, half_w, half_h);
			pic.pData[0] = const_cast<uint8_t *>(y_plane);
			pic.pData[1] = inst->u_buf;
			pic.pData[2] = inst->v_buf;
			pic.iStride[0] = static_cast<int>(y_stride);
			pic.iStride[1] = half_w;
			pic.iStride[2] = half_w;
		} else if (pixfmt == 0x42475241u /* 'BGRA' */) {
			const uint8_t *bgra = static_cast<const uint8_t *>(g_api.CVPixelBufferGetBaseAddress(image_buffer));
			size_t bpr = g_api.CVPixelBufferGetBytesPerRow(image_buffer);
			if (!bgra || !ensure_y_buffer(inst, static_cast<size_t>(w) * static_cast<size_t>(h)) ||
			    !ensure_uv_buffers(inst, uv_bytes)) {
				ret = -12902;
				goto cleanup_unlock;
			}
			convert_bgra_to_i420(bgra, bpr, inst->y_buf, inst->u_buf, inst->v_buf, w, h);
			pic.pData[0] = inst->y_buf;
			pic.pData[1] = inst->u_buf;
			pic.pData[2] = inst->v_buf;
			pic.iStride[0] = w;
			pic.iStride[1] = half_w;
			pic.iStride[2] = half_w;
		} else if (pixfmt == 0x79343230u /* 'y420' */) {
			pic.pData[0] = static_cast<uint8_t *>(g_api.CVPixelBufferGetBaseAddressOfPlane(image_buffer, 0));
			pic.pData[1] = static_cast<uint8_t *>(g_api.CVPixelBufferGetBaseAddressOfPlane(image_buffer, 1));
			pic.pData[2] = static_cast<uint8_t *>(g_api.CVPixelBufferGetBaseAddressOfPlane(image_buffer, 2));
			pic.iStride[0] = static_cast<int>(g_api.CVPixelBufferGetBytesPerRowOfPlane(image_buffer, 0));
			pic.iStride[1] = static_cast<int>(g_api.CVPixelBufferGetBytesPerRowOfPlane(image_buffer, 1));
			pic.iStride[2] = static_cast<int>(g_api.CVPixelBufferGetBytesPerRowOfPlane(image_buffer, 2));
		} else {
			oh_log("OpenH264 unsupported pixel format 0x%08x (%dx%d)\n", pixfmt, w, h);
			ret = -12906; /* kVTPixelTransferNotSupportedErr */
			goto cleanup_unlock;
		}

		if (inst->frame_count == 0 || check_force_keyframe(frame_props)) {
			inst->enc->ForceIntraFrame(true);
		}

		SFrameBSInfo bs_info;
		memset(&bs_info, 0, sizeof(bs_info));
		int enc_rc = inst->enc->EncodeFrame(&pic, &bs_info);
		if (enc_rc != cmResultSuccess) {
			oh_log("OpenH264 EncodeFrame failed rc=%d (frame=%llu)\n",
			    enc_rc, static_cast<unsigned long long>(inst->frame_count));
			ret = -12912;
			goto cleanup_unlock;
		}

		/* 编码完成即可立刻解锁 CVPixelBuffer，减少表面持有时间 */
		g_api.CVPixelBufferUnlockBaseAddress(image_buffer, 1);
		locked_pb = false;

		if (bs_info.eFrameType == videoFrameTypeSkip || bs_info.iLayerNum <= 0) {
			emit_flags = 2u; /* kVTEncodeInfo_FrameDropped */
			goto emit_now;
		}

		/* 计算 AVCC 打包所需最大空间并扫描 NAL 单元 */
		size_t total_est = 0;
		for (int l = 0; l < bs_info.iLayerNum; ++l) {
			const SLayerBSInfo &layer = bs_info.sLayerInfo[l];
			for (int n = 0; n < layer.iNalCount; ++n) {
				total_est += static_cast<size_t>(layer.pNalLengthInByte[n]) + 8;
			}
		}
		if (!ensure_avcc_buffer(inst, total_est + 64)) {
			ret = -12901;
			goto cleanup_unlock;
		}

		size_t avcc_len = 0;
		bool params_changed = false;
		bool is_idr = (bs_info.eFrameType == videoFrameTypeIDR);

		for (int l = 0; l < bs_info.iLayerNum; ++l) {
			const SLayerBSInfo &layer = bs_info.sLayerInfo[l];
			const uint8_t *p = layer.pBsBuf;
			for (int n = 0; n < layer.iNalCount; ++n) {
				int nlen = layer.pNalLengthInByte[n];
				if (nlen <= 0) {
					continue;
				}
				const uint8_t *nal = p;
				int len = nlen;
				p += nlen;

				/* 剥离 Annex-B start code (00 00 00 01 或 00 00 01) */
				if (len >= 4 && nal[0] == 0 && nal[1] == 0 && nal[2] == 0 && nal[3] == 1) {
					nal += 4;
					len -= 4;
				} else if (len >= 3 && nal[0] == 0 && nal[1] == 0 && nal[2] == 1) {
					nal += 3;
					len -= 3;
				}
				if (len <= 0) {
					continue;
				}

				uint8_t nal_type = nal[0] & 0x1Fu;
				if (nal_type == 7 /* SPS */) {
					if (static_cast<size_t>(len) <= sizeof(inst->sps) &&
					    (inst->sps_len != static_cast<size_t>(len) || memcmp(inst->sps, nal, static_cast<size_t>(len)) != 0)) {
						memcpy(inst->sps, nal, static_cast<size_t>(len));
						inst->sps_len = static_cast<size_t>(len);
						params_changed = true;
					}
					continue;
				}
				if (nal_type == 8 /* PPS */) {
					if (static_cast<size_t>(len) <= sizeof(inst->pps) &&
					    (inst->pps_len != static_cast<size_t>(len) || memcmp(inst->pps, nal, static_cast<size_t>(len)) != 0)) {
						memcpy(inst->pps, nal, static_cast<size_t>(len));
						inst->pps_len = static_cast<size_t>(len);
						params_changed = true;
					}
					continue;
				}
				if (nal_type == 5 /* IDR */) {
					is_idr = true;
				}

				/* 写入 4 字节大端 AVCC 长度前缀 + NAL 负载 */
				uint32_t ulen = static_cast<uint32_t>(len);
				inst->avcc_buf[avcc_len + 0] = static_cast<uint8_t>((ulen >> 24) & 0xFFu);
				inst->avcc_buf[avcc_len + 1] = static_cast<uint8_t>((ulen >> 16) & 0xFFu);
				inst->avcc_buf[avcc_len + 2] = static_cast<uint8_t>((ulen >> 8) & 0xFFu);
				inst->avcc_buf[avcc_len + 3] = static_cast<uint8_t>(ulen & 0xFFu);
				memcpy(inst->avcc_buf + avcc_len + 4, nal, static_cast<size_t>(len));
				avcc_len += 4 + static_cast<size_t>(len);
			}
		}

		if ((params_changed || !inst->fmt_desc) && !update_format_description(inst)) {
			ret = -12912;
			goto cleanup_unlock;
		}

		if (avcc_len == 0) {
			emit_flags = 2u; /* kVTEncodeInfo_FrameDropped */
			goto emit_now;
		}

		void *block_buf = nullptr;
		ret = g_api.CMBlockBufferCreateWithMemoryBlock(
		    kCFAllocatorDefault, nullptr, avcc_len,
		    kCFAllocatorDefault, nullptr, 0, avcc_len, 0, &block_buf);
		if (ret != 0 || !block_buf) {
			oh_log("CMBlockBufferCreateWithMemoryBlock failed rc=%d len=%zu\n", static_cast<int>(ret), avcc_len);
			goto cleanup_unlock;
		}

		ret = g_api.CMBlockBufferReplaceDataBytes(inst->avcc_buf, block_buf, 0, avcc_len);
		if (ret != 0) {
			CFRelease(block_buf);
			goto cleanup_unlock;
		}

		HakiosCMSampleTimingInfo timing;
		timing.duration = dur;
		timing.presentationTimeStamp = pts;
		timing.decodeTimeStamp = pts; /* 零 B 帧：DTS == PTS */

		size_t sample_sz = avcc_len;
		ret = g_api.CMSampleBufferCreateReady(
		    kCFAllocatorDefault, block_buf, inst->fmt_desc,
		    1, 1, &timing, 1, &sample_sz, &emit_sbuf);
		CFRelease(block_buf);
		if (ret != 0 || !emit_sbuf) {
			oh_log("CMSampleBufferCreateReady failed rc=%d len=%zu\n", static_cast<int>(ret), avcc_len);
			goto cleanup_unlock;
		}

		CFArrayRef att_arr = g_api.CMSampleBufferGetSampleAttachmentsArray(emit_sbuf, true);
		if (att_arr && CFArrayGetCount(att_arr) > 0) {
			auto dict = reinterpret_cast<CFMutableDictionaryRef>(const_cast<void *>(CFArrayGetValueAtIndex(att_arr, 0)));
			if (dict) {
				if (g_api.kNotSync) {
					CFDictionarySetValue(dict, g_api.kNotSync, is_idr ? kCFBooleanFalse : kCFBooleanTrue);
				}
				if (g_api.kDependsOnOthers) {
					CFDictionarySetValue(dict, g_api.kDependsOnOthers, is_idr ? kCFBooleanFalse : kCFBooleanTrue);
				}
			}
		}

		inst->frame_count++;
		if (is_idr) {
			inst->idr_count++;
		}
		inst->emitted_bytes += avcc_len;

		if (inst->frame_count <= 5 || (inst->frame_count % 60) == 0) {
			oh_log("OpenH264 emitted frame #%llu (%dx%d pix=0x%08x %s avcc=%zuB total=%lluKB)\n",
			    static_cast<unsigned long long>(inst->frame_count),
			    w, h, pixfmt, is_idr ? "IDR" : "P", avcc_len,
			    static_cast<unsigned long long>(inst->emitted_bytes / 1024ULL));
		}
	}

emit_now:
	pthread_mutex_unlock(&inst->lock);
	if (locked_pb) {
		g_api.CVPixelBufferUnlockBaseAddress(image_buffer, 1);
	}
	if (enqueued_pts && g_api.VTEncoderSessionDequeueDecodeTimeStamp) {
		g_api.VTEncoderSessionDequeueDecodeTimeStamp(vt_session, nullptr);
	}
	/* 关键：在锁外调用 VTEncoderSessionEmitEncodedFrame，彻底避免回调重入死锁 */
	g_api.VTEncoderSessionEmitEncodedFrame(vt_session, source_frame_refcon, 0, emit_flags, emit_sbuf);
	if (emit_sbuf) {
		CFRelease(emit_sbuf);
	}
	return 0;

cleanup_unlock:
	pthread_mutex_unlock(&inst->lock);
	if (locked_pb) {
		g_api.CVPixelBufferUnlockBaseAddress(image_buffer, 1);
	}
	if (enqueued_pts && g_api.VTEncoderSessionDequeueDecodeTimeStamp) {
		g_api.VTEncoderSessionDequeueDecodeTimeStamp(vt_session, nullptr);
	}
	return ret;
}

extern "C" int32_t
hakios_oh264_complete_frames(void *cm_obj)
{
	/* OpenH264 采用无 B 帧同步发射，所有已送入帧均已实时输出，直接返回成功 */
	OH264Instance *inst = find_or_create_instance(cm_obj, false);
	if (inst && inst->frame_count > 0) {
		oh_log("OpenH264 CompleteFrames OK (frames=%llu idr=%llu total=%lluKB)\n",
		    static_cast<unsigned long long>(inst->frame_count),
		    static_cast<unsigned long long>(inst->idr_count),
		    static_cast<unsigned long long>(inst->emitted_bytes / 1024ULL));
	}
	return 0;
}

extern "C" void
hakios_oh264_on_finalize(void *cm_obj)
{
	OH264Instance *inst = detach_instance(cm_obj);
	if (inst) {
		if (inst->frame_count > 0) {
			oh_log("OpenH264 Finalize (frames=%llu idr=%llu total=%lluKB)\n",
			    static_cast<unsigned long long>(inst->frame_count),
			    static_cast<unsigned long long>(inst->idr_count),
			    static_cast<unsigned long long>(inst->emitted_bytes / 1024ULL));
		}
		destroy_instance(inst);
	}
}
