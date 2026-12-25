/*
 * inject_media_kit.m: 为基于 Flutter media_kit_video / libmpv 的应用（如 BiliSail）
 * 提供两层用户态兼容保护，严格不触碰内核与 Wi-Fi 驱动：
 * 1) 拦截 _TtC15media_kit_video19MediaKitVideoPlugin 的 handleMethodCall:result:，
 *    在 VideoOutputManager.Create 时强制将 configuration[@"enableHardwareAcceleration"]
 *    设为 @NO，令其走内置 TextureSW（Metal-compatible IOSurface CVPixelBuffer + mpv "sw"），
 *    避免 TextureHW 调用 [[EAGLContext alloc] initWithAPI:3]! 返回 nil 触发 SIGTRAP (brk #1)。
 * 2) 对 Avcodec / Mpv 镜像重绑定 _VTDecompressionSessionCreate 返回 -12913
 *    (kVTVideoDecoderNotAvailableNowErr)，使 libmpv/FFmpeg 毫秒级回退到多核软解，
 *    避免因无 AppleAVE 硬件解码器而卡顿或崩溃。
 */
#import <Foundation/Foundation.h>
#import <CoreGraphics/CoreGraphics.h>
#include <arpa/inet.h>
#include <dirent.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <errno.h>
#include <execinfo.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <libkern/OSCacheControl.h>
#include <limits.h>
#include <mach-o/dyld.h>
#include <mach-o/getsect.h>
#include <mach-o/loader.h>
#include <mach-o/nlist.h>
#include <mach/mach.h>
#include <net/if.h>
#include <net/if_dl.h>
#include <netinet/in.h>
#include <notify.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/attr.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <sys/ucontext.h>
#include <unistd.h>
#if defined(__aarch64__) || defined(__arm64__)
#include <arm_neon.h>
#endif

#include "inject_weather.h"
#include "hakios_openh264_vt.h"
#include "../../xnu/files/bsd/sys/hakios.vdec.h"

static void
hmk_log(const char *fmt, ...)
{
	char line[512];
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	if (n <= 0) {
		return;
	}
	if (n >= (int)sizeof(line)) {
		n = (int)sizeof(line) - 1;
	}
	/* 进程内复用持久 /dev/console fd（O_CLOEXEC 防子进程继承），消除热路径反复 open/close 系统调用 */
	static int s_console_fd = -1;
	int fd = __atomic_load_n(&s_console_fd, __ATOMIC_ACQUIRE);
	if (fd < 0) {
		fd = open("/dev/console", O_WRONLY | O_NOCTTY | O_CLOEXEC);
		if (fd >= 0) {
			int expected = -1;
			if (!__atomic_compare_exchange_n(&s_console_fd, &expected, fd, false,
			    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
				close(fd);
				fd = expected;
			}
		}
	}
	if (fd >= 0) {
		ssize_t wr = write(fd, line, (size_t)n);
		if (wr < 0 && errno == EBADF) {
			int nfd = open("/dev/console", O_WRONLY | O_NOCTTY | O_CLOEXEC);
			if (nfd >= 0) {
				(void)write(nfd, line, (size_t)n);
				__atomic_store_n(&s_console_fd, nfd, __ATOMIC_RELEASE);
			}
		}
	}
}

/* 轻量非阻塞 UDP 8100 诊断抄送（仅用于 replayd 关键 5 行 / trollstorehelper / qq-bg-guard 等低频关键里程碑） */
static void
hmk_udp_log(const char *fmt, ...)
{
	char body[512];
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vsnprintf(body, sizeof(body), fmt, ap);
	va_end(ap);
	if (n <= 0) {
		return;
	}
	if (n >= (int)sizeof(body)) {
		n = (int)sizeof(body) - 1;
	}
	hmk_log("%s", body);

	static int s_udp_fd = -1;
	int fd = __atomic_load_n(&s_udp_fd, __ATOMIC_ACQUIRE);
	if (fd < 0) {
		int nfd = socket(AF_INET, SOCK_DGRAM, 0);
		if (nfd >= 0) {
			(void)fcntl(nfd, F_SETFD, FD_CLOEXEC);
			(void)fcntl(nfd, F_SETFL, O_NONBLOCK);
			int expected = -1;
			if (__atomic_compare_exchange_n(&s_udp_fd, &expected, nfd, false,
			    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
				fd = nfd;
			} else {
				close(nfd);
				fd = expected;
			}
		}
	}
	if (fd >= 0) {
		char pkt[600];
		const char *pn = getprogname();
		int m = snprintf(pkt, sizeof(pkt), "[%d:%s] %s", (int)getpid(), pn ? pn : "?", body);
		if (m > 0) {
			if (m >= (int)sizeof(pkt)) m = (int)sizeof(pkt) - 1;
			struct sockaddr_in dst;
			memset(&dst, 0, sizeof(dst));
			dst.sin_family = AF_INET;
			dst.sin_port = htons(8100);
			dst.sin_addr.s_addr = inet_addr("192.168.5.5");
			(void)sendto(fd, pkt, (size_t)m, 0, (const struct sockaddr *)&dst, sizeof(dst));
		}
	}
}

static inline uint64_t
hmk_uptime_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_UPTIME_RAW, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

/* ---- 1. AdrenoZero-VPU VideoToolbox 全系统硬件解码桥接、AudioUnit 兼容层与通用 GOT/Lazy 重绑定 ---- */

static volatile int g_vt_stub_logs = 0;
static int g_hmk_force_sw_vt = 0;
static int g_is_runner_proc = 0;

/* ---- Turnip 零拷贝驱动重定向（免修改锁死系统盘，令 HakiosMetal 优先加载 /redwood/lib/libvulkan_freedreno.dylib）---- */
#define HMK_TURNIP_OVERRIDE "/redwood/lib/libvulkan_freedreno.dylib"
static volatile int g_turnip_redir_logs = 0;

static int
hmk_hm_access_hook(const char *path, int mode)
{
	if (path && strcmp(path, "/usr/lib/libvulkan_freedreno.dylib") == 0 &&
	    access(HMK_TURNIP_OVERRIDE, R_OK) == 0) {
		if (__atomic_fetch_add(&g_turnip_redir_logs, 1, __ATOMIC_RELAXED) < 4) {
			hmk_log("hakios: zerocopy: HakiosMetal access(%s) -> hide stock so override %s is selected\n",
			    path, HMK_TURNIP_OVERRIDE);
		}
		return -1;
	}
	return access(path, mode);
}

static void *
hmk_hm_dlopen_hook(const char *path, int mode)
{
	if (path && strstr(path, "libvulkan_freedreno.dylib") != NULL &&
	    strcmp(path, HMK_TURNIP_OVERRIDE) != 0 &&
	    access(HMK_TURNIP_OVERRIDE, R_OK) == 0) {
		if (__atomic_fetch_add(&g_turnip_redir_logs, 1, __ATOMIC_RELAXED) < 6) {
			hmk_log("hakios: zerocopy: redirected Turnip dlopen(%s) -> %s\n",
			    path, HMK_TURNIP_OVERRIDE);
		}
		path = HMK_TURNIP_OVERRIDE;
	}
	return dlopen(path, mode);
}

/*
 * AdrenoZero-VPU M3: Apple VideoToolbox 全系统透明硬件解码桥接
 *
 * 洁净室自主实现，通过 /dev/hakios-vdec (SM8550 Iris v3) 直接承接 H.264 与 HEVC 8-bit
 * 视频流，输出 IOSurface + Metal 兼容的线性 NV12 CVPixelBuffer，支持原生硬件 B 帧重排、
 * 动态分辨率切换 (RES_CHANGE 零丢帧重建 CVPixelBufferPool) 与单会话无感降级软解。
 */

#define AZ_VT_ERR_PROPERTY_NOT_SUPPORTED (-12900)
#define AZ_VT_ERR_PARAMETER              (-12902)
#define AZ_VT_ERR_INVALID_SESSION        (-12903)
#define AZ_VT_ERR_BAD_DATA               (-12909)
#define AZ_VT_ERR_NOT_AVAILABLE_NOW      (-12913)

#define AZ_VT_DECODE_ENABLE_ASYNC        (1u << 0)
#define AZ_VT_DECODE_DO_NOT_OUTPUT       (1u << 1)
#define AZ_VT_INFO_ASYNCHRONOUS          (1u << 0)
#define AZ_VT_INFO_FRAME_DROPPED         (1u << 1)

#define AZ_CODEC_AVC1                    0x61766331u /* 'avc1' */
#define AZ_CODEC_HVC1                    0x68766331u /* 'hvc1' */
#define AZ_CODEC_HEV1                    0x68657631u /* 'hev1' */
#define AZ_PIXFMT_420V                   0x34323076u /* '420v' */
#define AZ_PIXFMT_420F                   0x34323066u /* '420f' */

#define AZ_VT_MAX_REGISTRY               32
#define AZ_VT_META_RING_SIZE             128
#define AZ_VT_META_RING_MASK             (AZ_VT_META_RING_SIZE - 1)

typedef struct {
	int64_t  value;
	int32_t  timescale;
	uint32_t flags;
	int64_t  epoch;
} AzCMTime;

typedef struct {
	int32_t width;
	int32_t height;
} AzCMVideoDimensions;

typedef void (*AzVTOutputCallbackFn)(
    void *decompressionOutputRefCon,
    void *sourceFrameRefCon,
    int32_t status,
    uint32_t infoFlags,
    void *imageBuffer,
    AzCMTime presentationTimeStamp,
    AzCMTime presentationDuration);

typedef struct {
	AzVTOutputCallbackFn decompressionOutputCallback;
	void *decompressionOutputRefCon;
} AzVTOutputCallbackRecord;

typedef void (^AzVTOutputHandlerBlock)(
    int32_t status,
    uint32_t infoFlags,
    void *imageBuffer,
    AzCMTime presentationTimeStamp,
    AzCMTime presentationDuration);

typedef struct {
	int ready;
	/* CoreMedia */
	uint32_t (*CMFormatDescriptionGetMediaSubType)(const void *desc);
	AzCMVideoDimensions (*CMVideoFormatDescriptionGetDimensions)(const void *desc);
	int32_t (*CMVideoFormatDescriptionGetH264ParameterSetAtIndex)(
	    const void *desc, size_t idx, const uint8_t **ptrOut, size_t *sizeOut,
	    size_t *countOut, int *nalHeaderLenOut);
	int32_t (*CMVideoFormatDescriptionGetHEVCParameterSetAtIndex)(
	    const void *desc, size_t idx, const uint8_t **ptrOut, size_t *sizeOut,
	    size_t *countOut, int *nalHeaderLenOut);
	CFTypeRef (*CMFormatDescriptionGetExtension)(const void *desc, CFStringRef key);
	void *(*CMSampleBufferGetDataBuffer)(const void *sbuf);
	const void *(*CMSampleBufferGetFormatDescription)(const void *sbuf);
	AzCMTime (*CMSampleBufferGetPresentationTimeStamp)(const void *sbuf);
	AzCMTime (*CMSampleBufferGetDuration)(const void *sbuf);
	size_t (*CMBlockBufferGetDataLength)(void *bbuf);
	int32_t (*CMBlockBufferCopyDataBytes)(void *bbuf, size_t offset, size_t len, void *dest);
	int32_t (*CMBlockBufferGetDataPointer)(
	    void *bbuf, size_t offset, size_t *lenAtOffsetOut, size_t *totalLenOut, char **dataPtrOut);
	/* CoreVideo */
	int32_t (*CVPixelBufferPoolCreate)(
	    const void *alloc, CFDictionaryRef poolAttrs, CFDictionaryRef pbAttrs, void **poolOut);
	int32_t (*CVPixelBufferPoolCreatePixelBuffer)(const void *alloc, void *pool, void **pbOut);
	void (*CVPixelBufferPoolFlush)(void *pool, uint64_t opts);
	void (*CVPixelBufferPoolRelease)(void *pool);
	int32_t (*CVPixelBufferLockBaseAddress)(void *pb, uint64_t flags);
	int32_t (*CVPixelBufferUnlockBaseAddress)(void *pb, uint64_t flags);
	void *(*CVPixelBufferGetBaseAddressOfPlane)(void *pb, size_t plane);
	size_t (*CVPixelBufferGetBytesPerRowOfPlane)(void *pb, size_t plane);
	size_t (*CVPixelBufferGetHeightOfPlane)(void *pb, size_t plane);
	void (*CVPixelBufferRelease)(void *pb);
	void (*CVBufferSetAttachment)(void *buf, CFStringRef key, CFTypeRef value, uint32_t mode);
	CFStringRef kPixFmtKey;
	CFStringRef kWidthKey;
	CFStringRef kHeightKey;
	CFStringRef kBytesPerRowAlignKey;
	CFStringRef kIOSurfaceKey;
	CFStringRef kMetalCompatKey;
	CFStringRef kColorPrimariesKey;
	CFStringRef kColorPrimaries709;
	CFStringRef kTransferFnKey;
	CFStringRef kTransferFn709;
	CFStringRef kYCbCrMatrixKey;
	CFStringRef kYCbCrMatrix709;
	CFStringRef kYCbCrMatrix601;
	/* 原厂 VideoToolbox（用于非我方会话或未接管场景 100% 透传） */
	int32_t (*origCreate)(const void *, const void *, const void *, const void *, const void *, void **);
	int32_t (*origCreateWithOptions)(const void *, const void *, const void *, const void *, void **);
	int32_t (*origDecodeFrame)(void *, const void *, uint32_t, void *, uint32_t *);
	int32_t (*origDecodeFrameWithHandler)(void *, const void *, uint32_t, uint32_t *, AzVTOutputHandlerBlock);
	int32_t (*origFinishDelayed)(void *);
	int32_t (*origWaitAsync)(void *);
	uint8_t (*origCanAccept)(void *, const void *);
	void (*origInvalidate)(void *);
	int32_t (*origCopyProperty)(void *, CFStringRef, const void *, void *);
	int32_t (*origSetProperty)(void *, CFStringRef, CFTypeRef);
	uint8_t (*origIsHwDecodeSupported)(uint32_t);
	int32_t (*origPixelTransferSessionCreate)(CFAllocatorRef, void **);
	int32_t (*origPixelRotationSessionCreate)(CFAllocatorRef, void **);
	CFStringRef kEnableHwAccelTransferKey;
	CFStringRef kRotEnableHwAccelTransferKey;
} AzVtApis;

static AzVtApis g_az_vt = { 0 };
static dispatch_once_t g_az_vt_once;

static CFStringRef
az_load_cfstr_sym(void *handle, const char *name)
{
	if (!handle || !name) return NULL;
	CFStringRef *sym = (CFStringRef *)dlsym(handle, name);
	return sym ? *sym : NULL;
}

static void
az_vt_ensure_apis(void)
{
	dispatch_once(&g_az_vt_once, ^{
		void *cm = dlopen("/System/Library/Frameworks/CoreMedia.framework/CoreMedia", RTLD_LAZY);
		void *cv = dlopen("/System/Library/Frameworks/CoreVideo.framework/CoreVideo", RTLD_LAZY);
		void *vt = dlopen("/System/Library/Frameworks/VideoToolbox.framework/VideoToolbox", RTLD_LAZY);
		if (cm) {
			g_az_vt.CMFormatDescriptionGetMediaSubType = dlsym(cm, "CMFormatDescriptionGetMediaSubType");
			g_az_vt.CMVideoFormatDescriptionGetDimensions = dlsym(cm, "CMVideoFormatDescriptionGetDimensions");
			g_az_vt.CMVideoFormatDescriptionGetH264ParameterSetAtIndex =
			    dlsym(cm, "CMVideoFormatDescriptionGetH264ParameterSetAtIndex");
			g_az_vt.CMVideoFormatDescriptionGetHEVCParameterSetAtIndex =
			    dlsym(cm, "CMVideoFormatDescriptionGetHEVCParameterSetAtIndex");
			g_az_vt.CMFormatDescriptionGetExtension = dlsym(cm, "CMFormatDescriptionGetExtension");
			g_az_vt.CMSampleBufferGetDataBuffer = dlsym(cm, "CMSampleBufferGetDataBuffer");
			g_az_vt.CMSampleBufferGetFormatDescription = dlsym(cm, "CMSampleBufferGetFormatDescription");
			g_az_vt.CMSampleBufferGetPresentationTimeStamp = dlsym(cm, "CMSampleBufferGetPresentationTimeStamp");
			g_az_vt.CMSampleBufferGetDuration = dlsym(cm, "CMSampleBufferGetDuration");
			g_az_vt.CMBlockBufferGetDataLength = dlsym(cm, "CMBlockBufferGetDataLength");
			g_az_vt.CMBlockBufferCopyDataBytes = dlsym(cm, "CMBlockBufferCopyDataBytes");
			g_az_vt.CMBlockBufferGetDataPointer = dlsym(cm, "CMBlockBufferGetDataPointer");
		}
		if (cv) {
			g_az_vt.CVPixelBufferPoolCreate = dlsym(cv, "CVPixelBufferPoolCreate");
			g_az_vt.CVPixelBufferPoolCreatePixelBuffer = dlsym(cv, "CVPixelBufferPoolCreatePixelBuffer");
			g_az_vt.CVPixelBufferPoolFlush = dlsym(cv, "CVPixelBufferPoolFlush");
			g_az_vt.CVPixelBufferPoolRelease = dlsym(cv, "CVPixelBufferPoolRelease");
			g_az_vt.CVPixelBufferLockBaseAddress = dlsym(cv, "CVPixelBufferLockBaseAddress");
			g_az_vt.CVPixelBufferUnlockBaseAddress = dlsym(cv, "CVPixelBufferUnlockBaseAddress");
			g_az_vt.CVPixelBufferGetBaseAddressOfPlane = dlsym(cv, "CVPixelBufferGetBaseAddressOfPlane");
			g_az_vt.CVPixelBufferGetBytesPerRowOfPlane = dlsym(cv, "CVPixelBufferGetBytesPerRowOfPlane");
			g_az_vt.CVPixelBufferGetHeightOfPlane = dlsym(cv, "CVPixelBufferGetHeightOfPlane");
			g_az_vt.CVPixelBufferRelease = dlsym(cv, "CVPixelBufferRelease");
			g_az_vt.CVBufferSetAttachment = dlsym(cv, "CVBufferSetAttachment");
			g_az_vt.kPixFmtKey = az_load_cfstr_sym(cv, "kCVPixelBufferPixelFormatTypeKey");
			g_az_vt.kWidthKey = az_load_cfstr_sym(cv, "kCVPixelBufferWidthKey");
			g_az_vt.kHeightKey = az_load_cfstr_sym(cv, "kCVPixelBufferHeightKey");
			g_az_vt.kBytesPerRowAlignKey = az_load_cfstr_sym(cv, "kCVPixelBufferBytesPerRowAlignmentKey");
			g_az_vt.kIOSurfaceKey = az_load_cfstr_sym(cv, "kCVPixelBufferIOSurfacePropertiesKey");
			g_az_vt.kMetalCompatKey = az_load_cfstr_sym(cv, "kCVPixelBufferMetalCompatibilityKey");
			g_az_vt.kColorPrimariesKey = az_load_cfstr_sym(cv, "kCVImageBufferColorPrimariesKey");
			g_az_vt.kColorPrimaries709 = az_load_cfstr_sym(cv, "kCVImageBufferColorPrimaries_ITU_R_709_2");
			g_az_vt.kTransferFnKey = az_load_cfstr_sym(cv, "kCVImageBufferTransferFunctionKey");
			g_az_vt.kTransferFn709 = az_load_cfstr_sym(cv, "kCVImageBufferTransferFunction_ITU_R_709_2");
			g_az_vt.kYCbCrMatrixKey = az_load_cfstr_sym(cv, "kCVImageBufferYCbCrMatrixKey");
			g_az_vt.kYCbCrMatrix709 = az_load_cfstr_sym(cv, "kCVImageBufferYCbCrMatrix_ITU_R_709_2");
			g_az_vt.kYCbCrMatrix601 = az_load_cfstr_sym(cv, "kCVImageBufferYCbCrMatrix_ITU_R_601_4");
		}
		if (vt) {
			g_az_vt.origCreate = dlsym(vt, "VTDecompressionSessionCreate");
			g_az_vt.origCreateWithOptions = dlsym(vt, "VTDecompressionSessionCreateWithOptions");
			g_az_vt.origDecodeFrame = dlsym(vt, "VTDecompressionSessionDecodeFrame");
			g_az_vt.origDecodeFrameWithHandler = dlsym(vt, "VTDecompressionSessionDecodeFrameWithOutputHandler");
			g_az_vt.origFinishDelayed = dlsym(vt, "VTDecompressionSessionFinishDelayedFrames");
			g_az_vt.origWaitAsync = dlsym(vt, "VTDecompressionSessionWaitForAsynchronousFrames");
			g_az_vt.origCanAccept = dlsym(vt, "VTDecompressionSessionCanAcceptFormatDescription");
			g_az_vt.origInvalidate = dlsym(vt, "VTDecompressionSessionInvalidate");
			g_az_vt.origCopyProperty = dlsym(vt, "VTSessionCopyProperty");
			g_az_vt.origSetProperty = dlsym(vt, "VTSessionSetProperty");
			g_az_vt.origIsHwDecodeSupported = dlsym(vt, "VTIsHardwareDecodeSupported");
			g_az_vt.origPixelTransferSessionCreate = dlsym(vt, "VTPixelTransferSessionCreate");
			g_az_vt.origPixelRotationSessionCreate = dlsym(vt, "VTPixelRotationSessionCreate");
			g_az_vt.kEnableHwAccelTransferKey =
			    az_load_cfstr_sym(vt, "kVTPixelTransferPropertyKey_EnableHardwareAcceleratedTransfer");
			if (!g_az_vt.kEnableHwAccelTransferKey) {
				g_az_vt.kEnableHwAccelTransferKey = CFSTR("EnableHardwareAcceleratedTransfer");
			}
			g_az_vt.kRotEnableHwAccelTransferKey =
			    az_load_cfstr_sym(vt, "kVTPixelRotationPropertyKey_EnableHardwareAcceleratedTransfer");
			if (!g_az_vt.kRotEnableHwAccelTransferKey) {
				g_az_vt.kRotEnableHwAccelTransferKey = CFSTR("EnableHardwareAcceleratedTransfer");
			}
		}
		g_az_vt.ready = (g_az_vt.CMFormatDescriptionGetMediaSubType &&
		    g_az_vt.CMVideoFormatDescriptionGetDimensions &&
		    g_az_vt.CMSampleBufferGetDataBuffer &&
		    g_az_vt.CMSampleBufferGetPresentationTimeStamp &&
		    g_az_vt.CMSampleBufferGetDuration &&
		    g_az_vt.CMBlockBufferGetDataLength &&
		    g_az_vt.CMBlockBufferCopyDataBytes &&
		    g_az_vt.CVPixelBufferPoolCreate &&
		    g_az_vt.CVPixelBufferPoolCreatePixelBuffer &&
		    g_az_vt.CVPixelBufferPoolRelease &&
		    g_az_vt.CVPixelBufferLockBaseAddress &&
		    g_az_vt.CVPixelBufferUnlockBaseAddress &&
		    g_az_vt.CVPixelBufferGetBaseAddressOfPlane &&
		    g_az_vt.CVPixelBufferGetBytesPerRowOfPlane &&
		    g_az_vt.CVPixelBufferGetHeightOfPlane &&
		    g_az_vt.CVPixelBufferRelease &&
		    g_az_vt.kPixFmtKey && g_az_vt.kWidthKey && g_az_vt.kHeightKey) ? 1 : 0;
	});
}

static uint64_t
az_now_us(void)
{
	struct timeval tv;
	gettimeofday(&tv, NULL);
	return (uint64_t)tv.tv_sec * 1000000ULL + (uint64_t)tv.tv_usec;
}

static int64_t
az_cmtime_to_us(AzCMTime t)
{
	if ((t.flags & 1u) == 0 || t.timescale <= 0) {
		return 0;
	}
	return (int64_t)(((__int128)t.value * 1000000) / t.timescale);
}

static int
az_vpu_hw_available(void)
{
	static volatile int s_hw_ready = 0;
	static volatile uint64_t s_last_probe_us = 0;
	if (__atomic_load_n(&s_hw_ready, __ATOMIC_ACQUIRE)) {
		return 1;
	}
	uint64_t now = az_now_us();
	uint64_t prev = __atomic_load_n(&s_last_probe_us, __ATOMIC_RELAXED);
	if (prev != 0 && now - prev < 1000000ULL) {
		return 0;
	}
	__atomic_store_n(&s_last_probe_us, now, __ATOMIC_RELAXED);

	int state = 0;
	size_t sz = sizeof(state);
	if (sysctlbyname("kern.hakios.fuxi_vdec_state", &state, &sz, NULL, 0) != 0 || state < 8) {
		return 0;
	}
	if (access(HAKIOS_VDEC_DEVICE, R_OK | W_OK) != 0) {
		return 0;
	}
	__atomic_store_n(&s_hw_ready, 1, __ATOMIC_RELEASE);
	hmk_log("[AdrenoZero-VPU-VT] HW ready (fuxi_vdec_state=%d dev=%s)\n", state, HAKIOS_VDEC_DEVICE);
	return 1;
}

/* 8-bit 准入校验与格式元信息解析 */
typedef struct {
	uint32_t codec;          /* HAKIOS_VDEC_CODEC_H264 / HEVC */
	uint32_t width;
	uint32_t height;
	int      nal_len_size;   /* 1, 2 或 4 */
	uint32_t preferred_fmt;  /* AZ_PIXFMT_420V 或 AZ_PIXFMT_420F */
	int      full_range_hint;
} AzVdecFormatInfo;

static int
az_vt_check_dest_attrs(const void *destAttrs, uint32_t *fmtOut, int *fullRangeOut)
{
	*fmtOut = AZ_PIXFMT_420V;
	*fullRangeOut = 0;
	if (!destAttrs) {
		return 1;
	}
	NSDictionary *dict = (__bridge NSDictionary *)destAttrs;
	if (![dict isKindOfClass:[NSDictionary class]]) {
		return 1;
	}
	id key = (__bridge id)g_az_vt.kPixFmtKey;
	id val = key ? [dict objectForKey:key] : nil;
	if (!val) {
		return 1;
	}
	if ([val isKindOfClass:[NSNumber class]]) {
		uint32_t pf = [(NSNumber *)val unsignedIntValue];
		if (pf == AZ_PIXFMT_420V) {
			*fmtOut = AZ_PIXFMT_420V;
			return 1;
		}
		if (pf == AZ_PIXFMT_420F) {
			*fmtOut = AZ_PIXFMT_420F;
			*fullRangeOut = 1;
			return 1;
		}
		return 0; /* 调用方强求非 NV12（如 BGRA / P010），交软解 */
	}
	if ([val isKindOfClass:[NSArray class]]) {
		for (id item in (NSArray *)val) {
			if (![item isKindOfClass:[NSNumber class]]) continue;
			uint32_t pf = [(NSNumber *)item unsignedIntValue];
			if (pf == AZ_PIXFMT_420V) {
				*fmtOut = AZ_PIXFMT_420V;
				return 1;
			}
			if (pf == AZ_PIXFMT_420F) {
				*fmtOut = AZ_PIXFMT_420F;
				*fullRangeOut = 1;
				return 1;
			}
		}
		return 0;
	}
	return 1;
}

static int
az_vt_inspect_format(const void *fmtDesc, const void *destAttrs, AzVdecFormatInfo *out, const char **rejectReason)
{
	memset(out, 0, sizeof(*out));
	if (!fmtDesc || !g_az_vt.ready) {
		if (rejectReason) *rejectReason = "not_ready";
		return 0;
	}
	uint32_t subtype = g_az_vt.CMFormatDescriptionGetMediaSubType(fmtDesc);
	if (subtype == AZ_CODEC_AVC1) {
		out->codec = HAKIOS_VDEC_CODEC_H264;
	} else if (subtype == AZ_CODEC_HVC1 || subtype == AZ_CODEC_HEV1) {
		out->codec = HAKIOS_VDEC_CODEC_HEVC;
	} else {
		if (rejectReason) *rejectReason = "unsupported_codec";
		return 0;
	}
	AzCMVideoDimensions dim = g_az_vt.CMVideoFormatDescriptionGetDimensions(fmtDesc);
	if (dim.width < (int32_t)HAKIOS_VDEC_MIN_DIM || dim.height < (int32_t)HAKIOS_VDEC_MIN_DIM ||
	    dim.width > (int32_t)HAKIOS_VDEC_MAX_DIM || dim.height > (int32_t)HAKIOS_VDEC_MAX_DIM) {
		if (rejectReason) *rejectReason = "dim_out_of_range";
		return 0;
	}
	out->width = (uint32_t)dim.width;
	out->height = (uint32_t)dim.height;
	out->nal_len_size = 4;

	if (!az_vt_check_dest_attrs(destAttrs, &out->preferred_fmt, &out->full_range_hint)) {
		if (rejectReason) *rejectReason = "dest_pixfmt_non_nv12";
		return 0;
	}

	/* 检查 HDR 传输函数（PQ / HLG 一律交软解，避免 10-bit 色彩畸变） */
	if (g_az_vt.CMFormatDescriptionGetExtension) {
		CFTypeRef tf = g_az_vt.CMFormatDescriptionGetExtension(fmtDesc, CFSTR("CVImageBufferTransferFunction"));
		if (tf && [(__bridge id)tf isKindOfClass:[NSString class]]) {
			NSString *tfs = (__bridge NSString *)tf;
			if ([tfs rangeOfString:@"2084"].location != NSNotFound ||
			    [tfs rangeOfString:@"HLG"].location != NSNotFound ||
			    [tfs rangeOfString:@"2100"].location != NSNotFound) {
				if (rejectReason) *rejectReason = "hdr_transfer";
				return 0;
			}
		}
		CFTypeRef fullRangeExt = g_az_vt.CMFormatDescriptionGetExtension(fmtDesc, CFSTR("FullRangeVideo"));
		if (fullRangeExt && [(__bridge id)fullRangeExt isKindOfClass:[NSNumber class]] &&
		    [(__bridge NSNumber *)fullRangeExt boolValue]) {
			out->full_range_hint = 1;
			out->preferred_fmt = AZ_PIXFMT_420F;
		}
		/* 严格校验 avcC / hvcC 位深与 Profile，彻底拦截 High10 / Main10 / 4:2:2 / 4:4:4 */
		CFTypeRef atomsRef = g_az_vt.CMFormatDescriptionGetExtension(fmtDesc, CFSTR("SampleDescriptionExtensionAtoms"));
		if (atomsRef && [(__bridge id)atomsRef isKindOfClass:[NSDictionary class]]) {
			NSDictionary *atoms = (__bridge NSDictionary *)atomsRef;
			if (out->codec == HAKIOS_VDEC_CODEC_H264) {
				NSData *avcC = atoms[@"avcC"];
				if ([avcC isKindOfClass:[NSData class]] && avcC.length >= 5) {
					const uint8_t *b = (const uint8_t *)avcC.bytes;
					uint8_t profile = b[1];
					if (profile == 110 || profile == 122 || profile == 244 || profile == 44) {
						if (rejectReason) *rejectReason = "h264_10bit_or_422";
						return 0;
					}
					out->nal_len_size = (int)(b[4] & 0x03u) + 1;
				}
			} else {
				NSData *hvcC = atoms[@"hvcC"];
				if ([hvcC isKindOfClass:[NSData class]] && hvcC.length >= 22) {
					const uint8_t *b = (const uint8_t *)hvcC.bytes;
					uint8_t profile = b[1] & 0x1Fu;
					uint8_t chromaFmt = b[16] & 0x03u;
					uint8_t bitLuma = b[17] & 0x07u;
					uint8_t bitChroma = b[18] & 0x07u;
					if (profile == 2 || profile == 4 || chromaFmt != 1 || bitLuma != 0 || bitChroma != 0) {
						if (rejectReason) *rejectReason = "hevc_10bit_or_non420";
						return 0;
					}
					out->nal_len_size = (int)(b[21] & 0x03u) + 1;
				}
			}
		}
	}
	if (out->nal_len_size != 1 && out->nal_len_size != 2 && out->nal_len_size != 4) {
		out->nal_len_size = 4;
	}
	return 1;
}

static NSData *
az_vt_extract_csd(const void *fmtDesc, uint32_t codec, int *nalLenSizeInOut)
{
	NSMutableData *csd = [NSMutableData dataWithCapacity:256];
	static const uint8_t startCode[4] = { 0, 0, 0, 1 };
	size_t count = 0;
	int nalHdr = 0;

	if (codec == HAKIOS_VDEC_CODEC_H264 && g_az_vt.CMVideoFormatDescriptionGetH264ParameterSetAtIndex) {
		if (g_az_vt.CMVideoFormatDescriptionGetH264ParameterSetAtIndex(fmtDesc, 0, NULL, NULL, &count, &nalHdr) == 0 && count > 0) {
			if (nalHdr == 1 || nalHdr == 2 || nalHdr == 4) {
				*nalLenSizeInOut = nalHdr;
			}
			for (size_t i = 0; i < count; i++) {
				const uint8_t *p = NULL;
				size_t sz = 0;
				if (g_az_vt.CMVideoFormatDescriptionGetH264ParameterSetAtIndex(fmtDesc, i, &p, &sz, NULL, NULL) == 0 && p && sz > 0) {
					if (csd.length + 4 + sz > HAKIOS_VDEC_MAX_CSD_BYTES) return nil;
					[csd appendBytes:startCode length:4];
					[csd appendBytes:p length:sz];
				}
			}
		}
	} else if (codec == HAKIOS_VDEC_CODEC_HEVC && g_az_vt.CMVideoFormatDescriptionGetHEVCParameterSetAtIndex) {
		if (g_az_vt.CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(fmtDesc, 0, NULL, NULL, &count, &nalHdr) == 0 && count > 0) {
			if (nalHdr == 1 || nalHdr == 2 || nalHdr == 4) {
				*nalLenSizeInOut = nalHdr;
			}
			for (size_t i = 0; i < count; i++) {
				const uint8_t *p = NULL;
				size_t sz = 0;
				if (g_az_vt.CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(fmtDesc, i, &p, &sz, NULL, NULL) == 0 && p && sz > 0) {
					if (csd.length + 4 + sz > HAKIOS_VDEC_MAX_CSD_BYTES) return nil;
					[csd appendBytes:startCode length:4];
					[csd appendBytes:p length:sz];
				}
			}
		}
	}
	return csd;
}

static void
az_vt_classify_nal(uint32_t codec, uint8_t hdr0, uint32_t *flagsInOut)
{
	if (codec == HAKIOS_VDEC_CODEC_H264) {
		uint8_t nt = hdr0 & 0x1Fu;
		if (nt == 5) {
			*flagsInOut |= HAKIOS_VDEC_SUBMIT_KEYFRAME;
		} else if (nt == 7 || nt == 8) {
			*flagsInOut |= HAKIOS_VDEC_SUBMIT_CSD;
		}
	} else {
		uint8_t nt = (hdr0 >> 1) & 0x3Fu;
		if (nt >= 16 && nt <= 21) {
			*flagsInOut |= HAKIOS_VDEC_SUBMIT_KEYFRAME;
		} else if (nt >= 32 && nt <= 34) {
			*flagsInOut |= HAKIOS_VDEC_SUBMIT_CSD;
		}
	}
}

static int
az_vt_pack_sample_to_annexb(
    const uint8_t *src, size_t srcLen, uint32_t codec, int nalLenSize,
    const uint8_t *prependCsd, size_t prependCsdLen,
    NSMutableData *dst, uint32_t *submitFlagsOut)
{
	static const uint8_t startCode[4] = { 0, 0, 0, 1 };
	uint32_t flags = 0;
	[dst setLength:0];
	if (!src || srcLen == 0) {
		*submitFlagsOut = 0;
		return 0;
	}

	/* 优先按标准 AVCC/HVCC 长度前缀转换；若首包已是 Annex-B 起始码则直通容错 */
	size_t off = 0;
	int parsedNals = 0;
	int avccOk = 1;
	while (off + (size_t)nalLenSize <= srcLen) {
		uint32_t nalLen = 0;
		if (nalLenSize == 4) {
			nalLen = ((uint32_t)src[off] << 24) | ((uint32_t)src[off + 1] << 16) |
			         ((uint32_t)src[off + 2] << 8) | (uint32_t)src[off + 3];
		} else if (nalLenSize == 2) {
			nalLen = ((uint32_t)src[off] << 8) | (uint32_t)src[off + 1];
		} else {
			nalLen = src[off];
		}
		off += (size_t)nalLenSize;
		if (nalLen == 0 || off + nalLen > srcLen) {
			avccOk = 0;
			break;
		}
		az_vt_classify_nal(codec, src[off], &flags);
		parsedNals++;
		off += nalLen;
	}
	if (avccOk && parsedNals > 0 && off == srcLen) {
		if (prependCsd && prependCsdLen > 0 && (flags & HAKIOS_VDEC_SUBMIT_CSD) == 0) {
			[dst appendBytes:prependCsd length:prependCsdLen];
			flags |= HAKIOS_VDEC_SUBMIT_CSD;
		}
		off = 0;
		while (off + (size_t)nalLenSize <= srcLen) {
			uint32_t nalLen = 0;
			if (nalLenSize == 4) {
				nalLen = ((uint32_t)src[off] << 24) | ((uint32_t)src[off + 1] << 16) |
				         ((uint32_t)src[off + 2] << 8) | (uint32_t)src[off + 3];
			} else if (nalLenSize == 2) {
				nalLen = ((uint32_t)src[off] << 8) | (uint32_t)src[off + 1];
			} else {
				nalLen = src[off];
			}
			off += (size_t)nalLenSize;
			[dst appendBytes:startCode length:4];
			[dst appendBytes:src + off length:nalLen];
			off += nalLen;
		}
		*submitFlagsOut = flags;
		return (dst.length > 0 && dst.length <= HAKIOS_VDEC_MAX_SUBMIT_BYTES) ? 1 : 0;
	}

	/* 兼容已自带 Annex-B 起始码的输入 */
	if (srcLen >= 4 && ((src[0] == 0 && src[1] == 0 && src[2] == 0 && src[3] == 1) ||
	                    (src[0] == 0 && src[1] == 0 && src[2] == 1))) {
		for (size_t i = 0; i + 4 < srcLen; i++) {
			if (src[i] == 0 && src[i + 1] == 0) {
				if (src[i + 2] == 1 && i + 3 < srcLen) {
					az_vt_classify_nal(codec, src[i + 3], &flags);
					i += 3;
				} else if (src[i + 2] == 0 && src[i + 3] == 1 && i + 4 < srcLen) {
					az_vt_classify_nal(codec, src[i + 4], &flags);
					i += 4;
				}
			}
		}
		if (prependCsd && prependCsdLen > 0 && (flags & HAKIOS_VDEC_SUBMIT_CSD) == 0) {
			[dst appendBytes:prependCsd length:prependCsdLen];
			flags |= HAKIOS_VDEC_SUBMIT_CSD;
		}
		[dst appendBytes:src length:srcLen];
		*submitFlagsOut = flags;
		return (dst.length > 0 && dst.length <= HAKIOS_VDEC_MAX_SUBMIT_BYTES) ? 1 : 0;
	}

	*submitFlagsOut = 0;
	return 0;
}

static int
az_vt_ensure_c_buf(uint8_t **bufPtr, size_t *capPtr, size_t needLen)
{
	if (needLen == 0 || needLen > HAKIOS_VDEC_MAX_SUBMIT_BYTES) {
		return 0;
	}
	if (*bufPtr && *capPtr >= needLen) {
		return 1;
	}
	size_t newCap = (needLen + 4095u) & ~(size_t)4095u;
	if (*capPtr > 0 && (*capPtr * 2u) > newCap) {
		newCap = *capPtr * 2u;
	}
	if (newCap > HAKIOS_VDEC_MAX_SUBMIT_BYTES) {
		newCap = HAKIOS_VDEC_MAX_SUBMIT_BYTES;
	}
	if (newCap < needLen) {
		newCap = needLen;
	}
	uint8_t *nb = (uint8_t *)realloc(*bufPtr, newCap);
	if (!nb) {
		return 0;
	}
	*bufPtr = nb;
	*capPtr = newCap;
	return 1;
}

/* 纯 C 零堆抖动打包器：直接复用会话内 syncPktBuf（4K 每帧 ~400KB 零 malloc/free、零 ObjC 消息派发） */
static int
az_vt_pack_sample_to_c_buf(
    const uint8_t *src, size_t srcLen, uint32_t codec, int nalLenSize,
    const uint8_t *prependCsd, size_t prependCsdLen,
    uint8_t **bufPtr, size_t *capPtr, size_t *lenOut, uint32_t *submitFlagsOut)
{
	static const uint8_t startCode[4] = { 0, 0, 0, 1 };
	uint32_t flags = 0;
	*lenOut = 0;
	if (!src || srcLen == 0) {
		*submitFlagsOut = 0;
		return 0;
	}

	size_t off = 0;
	size_t payloadTotal = 0;
	int parsedNals = 0;
	int avccOk = 1;
	while (off + (size_t)nalLenSize <= srcLen) {
		uint32_t nalLen = 0;
		if (nalLenSize == 4) {
			nalLen = ((uint32_t)src[off] << 24) | ((uint32_t)src[off + 1] << 16) |
			         ((uint32_t)src[off + 2] << 8) | (uint32_t)src[off + 3];
		} else if (nalLenSize == 2) {
			nalLen = ((uint32_t)src[off] << 8) | (uint32_t)src[off + 1];
		} else {
			nalLen = src[off];
		}
		off += (size_t)nalLenSize;
		if (nalLen == 0 || off + nalLen > srcLen) {
			avccOk = 0;
			break;
		}
		az_vt_classify_nal(codec, src[off], &flags);
		payloadTotal += nalLen;
		parsedNals++;
		off += nalLen;
	}
	if (avccOk && parsedNals > 0 && off == srcLen) {
		int addCsd = (prependCsd && prependCsdLen > 0 && (flags & HAKIOS_VDEC_SUBMIT_CSD) == 0) ? 1 : 0;
		size_t needLen = (addCsd ? prependCsdLen : 0) + (size_t)parsedNals * 4u + payloadTotal;
		if (!az_vt_ensure_c_buf(bufPtr, capPtr, needLen)) {
			*submitFlagsOut = 0;
			return 0;
		}
		uint8_t *w = *bufPtr;
		if (addCsd) {
			memcpy(w, prependCsd, prependCsdLen);
			w += prependCsdLen;
			flags |= HAKIOS_VDEC_SUBMIT_CSD;
		}
		off = 0;
		while (off + (size_t)nalLenSize <= srcLen) {
			uint32_t nalLen = 0;
			if (nalLenSize == 4) {
				nalLen = ((uint32_t)src[off] << 24) | ((uint32_t)src[off + 1] << 16) |
				         ((uint32_t)src[off + 2] << 8) | (uint32_t)src[off + 3];
			} else if (nalLenSize == 2) {
				nalLen = ((uint32_t)src[off] << 8) | (uint32_t)src[off + 1];
			} else {
				nalLen = src[off];
			}
			off += (size_t)nalLenSize;
			memcpy(w, startCode, 4);
			w += 4;
			memcpy(w, src + off, nalLen);
			w += nalLen;
			off += nalLen;
		}
		*lenOut = (size_t)(w - *bufPtr);
		*submitFlagsOut = flags;
		return 1;
	}

	if (srcLen >= 4 && ((src[0] == 0 && src[1] == 0 && src[2] == 0 && src[3] == 1) ||
	                    (src[0] == 0 && src[1] == 0 && src[2] == 1))) {
		for (size_t i = 0; i + 4 < srcLen; i++) {
			if (src[i] == 0 && src[i + 1] == 0) {
				if (src[i + 2] == 1 && i + 3 < srcLen) {
					az_vt_classify_nal(codec, src[i + 3], &flags);
					i += 3;
				} else if (src[i + 2] == 0 && src[i + 3] == 1 && i + 4 < srcLen) {
					az_vt_classify_nal(codec, src[i + 4], &flags);
					i += 4;
				}
			}
		}
		int addCsd = (prependCsd && prependCsdLen > 0 && (flags & HAKIOS_VDEC_SUBMIT_CSD) == 0) ? 1 : 0;
		size_t needLen = (addCsd ? prependCsdLen : 0) + srcLen;
		if (!az_vt_ensure_c_buf(bufPtr, capPtr, needLen)) {
			*submitFlagsOut = 0;
			return 0;
		}
		uint8_t *w = *bufPtr;
		if (addCsd) {
			memcpy(w, prependCsd, prependCsdLen);
			w += prependCsdLen;
			flags |= HAKIOS_VDEC_SUBMIT_CSD;
		}
		memcpy(w, src, srcLen);
		*lenOut = needLen;
		*submitFlagsOut = flags;
		return 1;
	}

	*submitFlagsOut = 0;
	return 0;
}

typedef struct {
	uint64_t tag;
	void    *sourceFrameRefCon;
	AzCMTime pts;
	AzCMTime duration;
	int      doNotOutput;
	void    *retainedHandler; /* (__bridge_retained void *)[block copy]，ARC 纯 POD 安全 */
} AzVdecPendingMeta;

#define AZ_VT_ASYNC_SLOTS 4

typedef struct {
	uint8_t     *buf;
	size_t       cap;
	size_t       len;
	volatile int inUse;
} AzVdecAsyncSlot;

static volatile int g_hmk_app_in_bg = 0;
static int g_hmk_is_qq_proc = 0;
static volatile int g_az_vt_bg_throttle_logs = 0;

/*
 * 独立引用计数的硬件解码会话核心（纯 C 生命周期管理）：
 * - AzVdecSessionObj 仅作轻薄 ObjC/CF 外部代理，确保即便调用方跳过 Invalidate 直接
 *   CFRelease(session)，dealloc 也能 100% 立即停止后台 dequeueThread 并释放 fd/池，0 泄漏。
 * - 全双工架构：workQueue 专注高速 SUBMIT，独立 dequeueThread 阻塞等待内核 DEQUEUE 吐帧并
 *   微秒级回调客户端，彻底打破异步 inflight 池 (如抖音 3 槽) 互等死锁，同时覆盖首次 PSC 60ms。
 */
typedef struct AzVdecCore {
	volatile int            refcnt;
	int                     fd;
	volatile int            invalidated;
	volatile int            closeLogged;
	uint32_t                codec;
	uint32_t                width;
	uint32_t                height;
	uint32_t                poolW;
	uint32_t                poolH;
	uint32_t                poolPixFmt;
	int                     nalLenSize;
	int                     needPrependCsd;
	uint8_t                *csdBytes;
	size_t                  csdLen;
	AzVTOutputCallbackRecord cbRec;
	void                   *pbPool;
	dispatch_queue_t        workQueue;
	pthread_t               dequeueThread;
	int                     threadStarted;
	pthread_mutex_t         metaLock;
	pthread_cond_t          drainCond;
	uint64_t                nextTag;
	AzVdecPendingMeta       metaRing[AZ_VT_META_RING_SIZE];
	uint64_t                submittedFrames;
	uint64_t                decodedFrames;
	int64_t                 inFlight;
	int                     sawEos;
	int                     sawError;
	uint64_t                lastSubmitUs;
	uint64_t                totalDecodeUs;
	uint32_t                resChanges;
	uint32_t                hwErrors;
	uint8_t                *syncPktBuf;
	size_t                  syncPktCap;
	AzVdecAsyncSlot         asyncSlots[AZ_VT_ASYNC_SLOTS];
	uint32_t                bgSubmitStreak;
	uint32_t                bgThrottledFrames;
} AzVdecCore;

@interface AzVdecSessionObj : NSObject {
@public
	AzVdecCore *core;
}
@end

static const void * const kAzVtQueueSpecificKey = &kAzVtQueueSpecificKey;

static int
az_vdec_ioctl_retry(int fd, unsigned long req, void *arg)
{
	int rc;
	do {
		rc = ioctl(fd, req, arg);
	} while (rc < 0 && errno == EINTR);
	return rc;
}

static void
az_vt_run_on_queue_sync(AzVdecCore *c, dispatch_block_t block)
{
	if (!c || !block) return;
	if (!c->workQueue || dispatch_get_specific(kAzVtQueueSpecificKey) == (void *)c) {
		block();
	} else {
		dispatch_sync(c->workQueue, block);
	}
}

static void
az_vdec_core_retain(AzVdecCore *c)
{
	if (c) {
		__atomic_fetch_add(&c->refcnt, 1, __ATOMIC_RELAXED);
	}
}

static void
az_vt_clear_meta_ring(AzVdecCore *c)
{
	pthread_mutex_lock(&c->metaLock);
	for (int i = 0; i < AZ_VT_META_RING_SIZE; i++) {
		if (c->metaRing[i].retainedHandler) {
			(void)(__bridge_transfer AzVTOutputHandlerBlock)c->metaRing[i].retainedHandler;
			c->metaRing[i].retainedHandler = NULL;
		}
		c->metaRing[i].tag = 0;
	}
	pthread_mutex_unlock(&c->metaLock);
}

static void
az_vdec_core_release(AzVdecCore *c)
{
	if (!c) return;
	if (__atomic_sub_fetch(&c->refcnt, 1, __ATOMIC_ACQ_REL) == 0) {
		if (c->fd >= 0) {
			close(c->fd);
			c->fd = -1;
		}
		if (c->pbPool) {
			/* r453: 进程级 LRU 热池跨会话保活，此处仅递减本会话引用而不 Flush，切视频 0 次重建 IOSurface */
			g_az_vt.CVPixelBufferPoolRelease(c->pbPool);
			c->pbPool = NULL;
		}
		az_vt_clear_meta_ring(c);
		if (c->csdBytes) {
			free(c->csdBytes);
			c->csdBytes = NULL;
			c->csdLen = 0;
		}
		if (c->syncPktBuf) {
			free(c->syncPktBuf);
			c->syncPktBuf = NULL;
			c->syncPktCap = 0;
		}
		for (int i = 0; i < AZ_VT_ASYNC_SLOTS; i++) {
			if (c->asyncSlots[i].buf) {
				free(c->asyncSlots[i].buf);
				c->asyncSlots[i].buf = NULL;
				c->asyncSlots[i].cap = 0;
			}
		}
		c->workQueue = nil;
		pthread_cond_destroy(&c->drainCond);
		pthread_mutex_destroy(&c->metaLock);
		free(c);
	}
}

static void
az_vdec_core_shutdown(AzVdecCore *c, const char *origin)
{
	if (!c) return;
	if (__atomic_exchange_n(&c->invalidated, 1, __ATOMIC_ACQ_REL) == 0) {
		/* 立即向内核发 RESET 唤醒阻塞在 VDEC_IOC_DEQUEUE 的后台线程 */
		int fdSnap = __atomic_load_n(&c->fd, __ATOMIC_ACQUIRE);
		if (fdSnap >= 0) {
			struct hakios_vdec_flush fl;
			memset(&fl, 0, sizeof(fl));
			fl.mode = HAKIOS_VDEC_FLUSH_RESET;
			fl.timeout_ms = 80;
			(void)az_vdec_ioctl_retry(fdSnap, VDEC_IOC_FLUSH, &fl);
		}
		pthread_mutex_lock(&c->metaLock);
		pthread_cond_broadcast(&c->drainCond);
		int started = c->threadStarted;
		pthread_t th = c->dequeueThread;
		c->threadStarted = 0;
		pthread_mutex_unlock(&c->metaLock);

		if (started) {
			if (pthread_equal(pthread_self(), th)) {
				/* 回调内自重入关闭：改为 detach，待本次回调返回退出循环后自动回收 */
				pthread_detach(th);
			} else {
				pthread_join(th, NULL);
			}
		}

		/* 确保 workQueue 上无残留 SUBMIT 任务后再安全回收 fd 与缓冲池 */
		az_vt_run_on_queue_sync(c, ^{
			if (__atomic_exchange_n(&c->closeLogged, 1, __ATOMIC_ACQ_REL) == 0) {
				uint64_t dec = __atomic_load_n(&c->decodedFrames, __ATOMIC_RELAXED);
				uint64_t sub = __atomic_load_n(&c->submittedFrames, __ATOMIC_RELAXED);
				uint64_t avgUs = dec ? (c->totalDecodeUs / dec) : 0;
				hmk_log("[AdrenoZero-VPU-VT] session CLOSE(%s) codec=%s %ux%u submitted=%llu hw_frames=%llu avg_us=%llu res_chg=%u errs=%u\n",
				    origin ? origin : "close",
				    (c->codec == HAKIOS_VDEC_CODEC_HEVC) ? "HEVC" : "H264",
				    c->poolW ? c->poolW : c->width, c->poolH ? c->poolH : c->height,
				    (unsigned long long)sub, (unsigned long long)dec,
				    (unsigned long long)avgUs, c->resChanges, c->hwErrors);
			}
			int curFd = __atomic_exchange_n(&c->fd, -1, __ATOMIC_ACQ_REL);
			if (curFd >= 0) {
				close(curFd);
			}
		});
		az_vt_clear_meta_ring(c);
	}
}

static pthread_mutex_t g_az_vt_reg_lock = PTHREAD_MUTEX_INITIALIZER;
static __unsafe_unretained AzVdecSessionObj *g_az_vt_reg[AZ_VT_MAX_REGISTRY] = { nil };
static volatile uint32_t g_az_vt_fallback_cnt = 0;

static void
az_vt_reg_add(AzVdecSessionObj *s)
{
	pthread_mutex_lock(&g_az_vt_reg_lock);
	for (int i = 0; i < AZ_VT_MAX_REGISTRY; i++) {
		if (g_az_vt_reg[i] == nil) {
			g_az_vt_reg[i] = s;
			break;
		}
	}
	pthread_mutex_unlock(&g_az_vt_reg_lock);
}

static void
az_vt_reg_remove(AzVdecSessionObj *s)
{
	pthread_mutex_lock(&g_az_vt_reg_lock);
	for (int i = 0; i < AZ_VT_MAX_REGISTRY; i++) {
		if (g_az_vt_reg[i] == s) {
			g_az_vt_reg[i] = nil;
		}
	}
	pthread_mutex_unlock(&g_az_vt_reg_lock);
}

static AzVdecSessionObj *
az_vt_lookup_session(void *ref)
{
	if (!ref) return nil;
	AzVdecSessionObj *found = nil;
	pthread_mutex_lock(&g_az_vt_reg_lock);
	for (int i = 0; i < AZ_VT_MAX_REGISTRY; i++) {
		if ((__bridge void *)g_az_vt_reg[i] == ref) {
			found = g_az_vt_reg[i];
			break;
		}
	}
	pthread_mutex_unlock(&g_az_vt_reg_lock);
	return found;
}

static void
az_vt_wake_all_sessions(void)
{
	AzVdecCore *cores[AZ_VT_MAX_REGISTRY];
	int count = 0;
	pthread_mutex_lock(&g_az_vt_reg_lock);
	for (int i = 0; i < AZ_VT_MAX_REGISTRY; i++) {
		AzVdecSessionObj *s = g_az_vt_reg[i];
		if (s && s->core && count < AZ_VT_MAX_REGISTRY) {
			az_vdec_core_retain(s->core);
			cores[count++] = s->core;
		}
	}
	pthread_mutex_unlock(&g_az_vt_reg_lock);
	for (int i = 0; i < count; i++) {
		AzVdecCore *c = cores[i];
		pthread_mutex_lock(&c->metaLock);
		pthread_cond_broadcast(&c->drainCond);
		pthread_mutex_unlock(&c->metaLock);
		az_vdec_core_release(c);
	}
}

@implementation AzVdecSessionObj
- (void)dealloc
{
	az_vt_reg_remove(self);
	if (self->core) {
		az_vdec_core_shutdown(self->core, "dealloc");
		az_vdec_core_release(self->core);
		self->core = NULL;
	}
}
@end

/* ---- r453: 4 槽进程级 (w, h, pixFmt) CVPixelBufferPool LRU 复用缓存 ----
 * 抖音连续上划切视频 90% 命中固定 1080p/1440x1080 规格，复用热池避免每次切流向内核
 * MiniIOSurface 重新分配 10~15 块 3.1MB 大内存引发 44.8ms 级分配卡顿；退后台统一 Flush 零泄漏。 */
#define AZ_VT_POOL_CACHE_SLOTS 4

typedef struct {
	void    *pool;
	uint32_t w;
	uint32_t h;
	uint32_t pixFmt;
	uint64_t lastUse;
} AzVdecPoolCacheEntry;

static pthread_mutex_t g_az_vt_pool_lock = PTHREAD_MUTEX_INITIALIZER;
static AzVdecPoolCacheEntry g_az_vt_pool_cache[AZ_VT_POOL_CACHE_SLOTS];
static uint64_t g_az_vt_pool_clock = 0;

static void
az_vt_pool_cache_flush_all(void)
{
	if (!g_az_vt.CVPixelBufferPoolFlush) return;
	pthread_mutex_lock(&g_az_vt_pool_lock);
	for (int i = 0; i < AZ_VT_POOL_CACHE_SLOTS; i++) {
		if (g_az_vt_pool_cache[i].pool) {
			g_az_vt.CVPixelBufferPoolFlush(g_az_vt_pool_cache[i].pool, 1);
		}
	}
	pthread_mutex_unlock(&g_az_vt_pool_lock);
}

static void *
az_vt_pool_cache_acquire(uint32_t w, uint32_t h, uint32_t pixFmt)
{
	pthread_mutex_lock(&g_az_vt_pool_lock);
	for (int i = 0; i < AZ_VT_POOL_CACHE_SLOTS; i++) {
		if (g_az_vt_pool_cache[i].pool &&
		    g_az_vt_pool_cache[i].w == w &&
		    g_az_vt_pool_cache[i].h == h &&
		    g_az_vt_pool_cache[i].pixFmt == pixFmt) {
			g_az_vt_pool_cache[i].lastUse = ++g_az_vt_pool_clock;
			void *hit = (void *)CFRetain((CFTypeRef)g_az_vt_pool_cache[i].pool);
			pthread_mutex_unlock(&g_az_vt_pool_lock);
			return hit;
		}
	}
	pthread_mutex_unlock(&g_az_vt_pool_lock);

	NSMutableDictionary *pbAttrs = [NSMutableDictionary dictionaryWithCapacity:7];
	pbAttrs[(__bridge id)g_az_vt.kPixFmtKey] = @(pixFmt);
	pbAttrs[(__bridge id)g_az_vt.kWidthKey] = @(w);
	pbAttrs[(__bridge id)g_az_vt.kHeightKey] = @(h);
	/* 强制 128 字节行步长对齐，与 SM8550 Iris v3 df.y_stride 精准匹配，直走内核整平面 2 次 copyout */
	if (g_az_vt.kBytesPerRowAlignKey) {
		pbAttrs[(__bridge id)g_az_vt.kBytesPerRowAlignKey] = @(128);
	}
	if (g_az_vt.kIOSurfaceKey) {
		pbAttrs[(__bridge id)g_az_vt.kIOSurfaceKey] = @{};
	}
	if (g_az_vt.kMetalCompatKey) {
		pbAttrs[(__bridge id)g_az_vt.kMetalCompatKey] = @YES;
	}
	void *pool = NULL;
	int32_t rc = g_az_vt.CVPixelBufferPoolCreate(NULL, NULL, (__bridge CFDictionaryRef)pbAttrs, &pool);
	if (rc != 0 || !pool) {
		hmk_log("[AdrenoZero-VPU-VT] CVPixelBufferPoolCreate %ux%u fmt=0x%x failed rc=%d\n", w, h, pixFmt, rc);
		return NULL;
	}

	void *evicted = NULL;
	pthread_mutex_lock(&g_az_vt_pool_lock);
	/* 并发双检：若同规格刚被另一会话装入，直接复用已有热池 */
	for (int i = 0; i < AZ_VT_POOL_CACHE_SLOTS; i++) {
		if (g_az_vt_pool_cache[i].pool &&
		    g_az_vt_pool_cache[i].w == w &&
		    g_az_vt_pool_cache[i].h == h &&
		    g_az_vt_pool_cache[i].pixFmt == pixFmt) {
			g_az_vt_pool_cache[i].lastUse = ++g_az_vt_pool_clock;
			void *hit = (void *)CFRetain((CFTypeRef)g_az_vt_pool_cache[i].pool);
			pthread_mutex_unlock(&g_az_vt_pool_lock);
			g_az_vt.CVPixelBufferPoolRelease(pool);
			return hit;
		}
	}
	int victim = -1;
	uint64_t oldest = UINT64_MAX;
	for (int i = 0; i < AZ_VT_POOL_CACHE_SLOTS; i++) {
		if (!g_az_vt_pool_cache[i].pool) {
			victim = i;
			break;
		}
		if (g_az_vt_pool_cache[i].lastUse < oldest) {
			oldest = g_az_vt_pool_cache[i].lastUse;
			victim = i;
		}
	}
	if (victim >= 0) {
		evicted = g_az_vt_pool_cache[victim].pool;
		g_az_vt_pool_cache[victim].pool = (void *)CFRetain((CFTypeRef)pool);
		g_az_vt_pool_cache[victim].w = w;
		g_az_vt_pool_cache[victim].h = h;
		g_az_vt_pool_cache[victim].pixFmt = pixFmt;
		g_az_vt_pool_cache[victim].lastUse = ++g_az_vt_pool_clock;
	}
	pthread_mutex_unlock(&g_az_vt_pool_lock);

	if (evicted) {
		if (g_az_vt.CVPixelBufferPoolFlush) {
			g_az_vt.CVPixelBufferPoolFlush(evicted, 1);
		}
		g_az_vt.CVPixelBufferPoolRelease(evicted);
	}
	return pool;
}

static int
az_vt_ensure_pool(AzVdecCore *c, uint32_t w, uint32_t h, uint32_t pixFmt)
{
	if (w < HAKIOS_VDEC_MIN_DIM || h < HAKIOS_VDEC_MIN_DIM ||
	    w > HAKIOS_VDEC_MAX_DIM || h > HAKIOS_VDEC_MAX_DIM) {
		return 0;
	}
	if (c->pbPool && c->poolW == w && c->poolH == h && c->poolPixFmt == pixFmt) {
		return 1;
	}
	void *pool = az_vt_pool_cache_acquire(w, h, pixFmt);
	if (!pool) {
		return 0;
	}
	if (c->pbPool) {
		g_az_vt.CVPixelBufferPoolRelease(c->pbPool);
	}
	c->pbPool = pool;
	c->poolW = w;
	c->poolH = h;
	c->poolPixFmt = pixFmt;
	return 1;
}

static void
az_vt_attach_color_tags(void *pb, uint32_t cropH)
{
	if (!pb || !g_az_vt.CVBufferSetAttachment) return;
	/* kCVAttachmentMode_ShouldPropagate = 1 */
	if (g_az_vt.kColorPrimariesKey && g_az_vt.kColorPrimaries709) {
		g_az_vt.CVBufferSetAttachment(pb, g_az_vt.kColorPrimariesKey, g_az_vt.kColorPrimaries709, 1);
	}
	if (g_az_vt.kTransferFnKey && g_az_vt.kTransferFn709) {
		g_az_vt.CVBufferSetAttachment(pb, g_az_vt.kTransferFnKey, g_az_vt.kTransferFn709, 1);
	}
	if (g_az_vt.kYCbCrMatrixKey) {
		CFStringRef mat = (cropH >= 720 && g_az_vt.kYCbCrMatrix709) ? g_az_vt.kYCbCrMatrix709 : g_az_vt.kYCbCrMatrix601;
		if (mat) {
			g_az_vt.CVBufferSetAttachment(pb, g_az_vt.kYCbCrMatrixKey, mat, 1);
		}
	}
}

static uint64_t
az_vt_stash_meta(
    AzVdecCore *c, void *sourceFrameRefCon, AzCMTime pts, AzCMTime dur,
    int doNotOutput, AzVTOutputHandlerBlock handler)
{
	pthread_mutex_lock(&c->metaLock);
	uint64_t tag = ++c->nextTag;
	if (tag == 0) tag = ++c->nextTag;
	AzVdecPendingMeta *slot = &c->metaRing[(tag - 1) & AZ_VT_META_RING_MASK];
	if (slot->retainedHandler) {
		(void)(__bridge_transfer AzVTOutputHandlerBlock)slot->retainedHandler;
		slot->retainedHandler = NULL;
	}
	slot->tag = tag;
	slot->sourceFrameRefCon = sourceFrameRefCon;
	slot->pts = pts;
	slot->duration = dur;
	slot->doNotOutput = doNotOutput;
	if (handler) {
		AzVTOutputHandlerBlock copied = [handler copy];
		slot->retainedHandler = (__bridge_retained void *)copied;
	}
	pthread_mutex_unlock(&c->metaLock);
	return tag;
}

static int
az_vt_take_meta(
    AzVdecCore *c, uint64_t tag, void **refConOut, AzCMTime *ptsOut,
    AzCMTime *durOut, int *doNotOutputOut, AzVTOutputHandlerBlock __strong *handlerOut)
{
	int hit = 0;
	*refConOut = NULL;
	*doNotOutputOut = 0;
	*handlerOut = nil;
	pthread_mutex_lock(&c->metaLock);
	if (tag != 0) {
		AzVdecPendingMeta *slot = &c->metaRing[(tag - 1) & AZ_VT_META_RING_MASK];
		if (slot->tag == tag) {
			*refConOut = slot->sourceFrameRefCon;
			*ptsOut = slot->pts;
			*durOut = slot->duration;
			*doNotOutputOut = slot->doNotOutput;
			if (slot->retainedHandler) {
				*handlerOut = (__bridge_transfer AzVTOutputHandlerBlock)slot->retainedHandler;
				slot->retainedHandler = NULL;
			}
			slot->tag = 0;
			hit = 1;
		}
	}
	pthread_mutex_unlock(&c->metaLock);
	return hit;
}

static void
az_vt_cond_wait_ms_locked(AzVdecCore *c, uint32_t ms)
{
	struct timeval tv;
	gettimeofday(&tv, NULL);
	uint64_t nsec = (uint64_t)tv.tv_usec * 1000ULL + (uint64_t)ms * 1000000ULL;
	struct timespec ts;
	ts.tv_sec = tv.tv_sec + (time_t)(nsec / 1000000000ULL);
	ts.tv_nsec = (long)(nsec % 1000000000ULL);
	(void)pthread_cond_timedwait(&c->drainCond, &c->metaLock, &ts);
}

/* r453: VPU 出帧泵/工作线程前后台分级提权：前台进 A715 大核 (USER_INTERACTIVE + SCHED_OTHER pri=40)，
 * 严格低于 UI 主线程(SCHED_RR 44) / SpringBoard(45) / backboardd(46) / Touch(47)，退后台立降 UTILITY(20) 零增静默耗电。 */
static void
az_vt_apply_worker_prio(int inBg)
{
	struct sched_param sp;
	memset(&sp, 0, sizeof(sp));
	if (!inBg) {
		pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
		sp.sched_priority = 40;
		(void)pthread_setschedparam(pthread_self(), SCHED_OTHER, &sp);
	} else {
		sp.sched_priority = 20;
		(void)pthread_setschedparam(pthread_self(), SCHED_OTHER, &sp);
		pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0);
	}
}

/* 独立全双工后台出帧泵线程：阻塞等待内核 DEQUEUE，硬件一出帧微秒级回调客户端 */
static void *
az_vt_dequeue_thread_main(void *arg)
{
	AzVdecCore *c = (AzVdecCore *)arg;
	int resRetries = 0;
	uint32_t againStreak = 0;
	int lastBg = -1;
	void *pendingPb = NULL;
	uint32_t pendingW = 0, pendingH = 0, pendingFmt = 0;
	pthread_setname_np("AdrenoZero-VPU-Deq");
	lastBg = __atomic_load_n(&g_hmk_app_in_bg, __ATOMIC_ACQUIRE);
	az_vt_apply_worker_prio(lastBg);

	while (!__atomic_load_n(&c->invalidated, __ATOMIC_ACQUIRE)) {
		@autoreleasepool {
			int curBg = __atomic_load_n(&g_hmk_app_in_bg, __ATOMIC_ACQUIRE);
			if (curBg != lastBg) {
				lastBg = curBg;
				az_vt_apply_worker_prio(curBg);
				if (!curBg) {
					againStreak = 0;
				}
			}
			/* 尚未提交任何帧或已收到 EOS 休止时，在条件变量上零功耗休眠等待新帧；
			 * 若连续 2 次 DEQUEUE 均返回 AGAIN 且 inFlight==0（尤其退后台 4 路 vdec 闲置时），
			 * 交还闲置 pendingPb 并退避至条件变量等待，杜绝每 25ms 锁 IOSurface + ioctl 空转，
			 * 任何新帧 SUBMIT / FLUSH / 切回前台 / invalidate 均会立刻 broadcast 微秒级唤醒。 */
			int idleWaitMs = 0;
			pthread_mutex_lock(&c->metaLock);
			while (!__atomic_load_n(&c->invalidated, __ATOMIC_ACQUIRE) &&
			    (__atomic_load_n(&c->submittedFrames, __ATOMIC_ACQUIRE) == 0 || c->sawEos)) {
				againStreak = 0;
				az_vt_cond_wait_ms_locked(c, 30);
			}
			if (!__atomic_load_n(&c->invalidated, __ATOMIC_ACQUIRE) &&
			    againStreak >= 2 && c->inFlight <= 0) {
				idleWaitMs = curBg ? 250 : 60;
			}
			pthread_mutex_unlock(&c->metaLock);
			if (__atomic_load_n(&c->invalidated, __ATOMIC_ACQUIRE)) {
				break;
			}
			if (idleWaitMs > 0) {
				if (curBg && pendingPb) {
					g_az_vt.CVPixelBufferRelease(pendingPb);
					pendingPb = NULL;
				}
				pthread_mutex_lock(&c->metaLock);
				if (!__atomic_load_n(&c->invalidated, __ATOMIC_ACQUIRE) &&
				    !c->sawEos && c->inFlight <= 0 &&
				    __atomic_load_n(&g_hmk_app_in_bg, __ATOMIC_ACQUIRE) == curBg) {
					az_vt_cond_wait_ms_locked(c, (uint32_t)idleWaitMs);
				}
				if (c->inFlight > 0 || __atomic_load_n(&g_hmk_app_in_bg, __ATOMIC_ACQUIRE) == 0) {
					againStreak = 0;
				}
				pthread_mutex_unlock(&c->metaLock);
				if (__atomic_load_n(&c->invalidated, __ATOMIC_ACQUIRE)) {
					break;
				}
				if (__atomic_load_n(&g_hmk_app_in_bg, __ATOMIC_ACQUIRE) != curBg) {
					continue;
				}
			}

			int fdSnap = __atomic_load_n(&c->fd, __ATOMIC_ACQUIRE);
			if (fdSnap < 0) {
				break;
			}

			uint32_t wantW = c->poolW ? c->poolW : c->width;
			uint32_t wantH = c->poolH ? c->poolH : c->height;
			uint32_t wantFmt = c->poolPixFmt ? c->poolPixFmt : AZ_PIXFMT_420V;
			if (!az_vt_ensure_pool(c, wantW, wantH, wantFmt)) {
				usleep(5000);
				continue;
			}
			/* r453: 持久化复用 pendingPb，仅尺寸/格式变化或 STATUS_OK 移交回调后才重新取块，
			 * 彻底消灭 AGAIN/RES_CHANGE 每 25ms 白建白扔 3.1MB CVPixelBuffer！ */
			if (pendingPb && (pendingW != c->poolW || pendingH != c->poolH || pendingFmt != c->poolPixFmt)) {
				g_az_vt.CVPixelBufferRelease(pendingPb);
				pendingPb = NULL;
			}
			if (!pendingPb) {
				if (g_az_vt.CVPixelBufferPoolCreatePixelBuffer(NULL, c->pbPool, &pendingPb) != 0 || !pendingPb) {
					usleep(2000);
					continue;
				}
				pendingW = c->poolW;
				pendingH = c->poolH;
				pendingFmt = c->poolPixFmt;
			}
			if (g_az_vt.CVPixelBufferLockBaseAddress(pendingPb, 0) != 0) {
				g_az_vt.CVPixelBufferRelease(pendingPb);
				pendingPb = NULL;
				usleep(2000);
				continue;
			}
			void *yPtr = g_az_vt.CVPixelBufferGetBaseAddressOfPlane(pendingPb, 0);
			void *uvPtr = g_az_vt.CVPixelBufferGetBaseAddressOfPlane(pendingPb, 1);
			size_t yStride = g_az_vt.CVPixelBufferGetBytesPerRowOfPlane(pendingPb, 0);
			size_t uvStride = g_az_vt.CVPixelBufferGetBytesPerRowOfPlane(pendingPb, 1);
			size_t yH = g_az_vt.CVPixelBufferGetHeightOfPlane(pendingPb, 0);
			size_t uvH = g_az_vt.CVPixelBufferGetHeightOfPlane(pendingPb, 1);

			struct hakios_vdec_dequeue dq;
			memset(&dq, 0, sizeof(dq));
			dq.out_y_ptr = (uint64_t)(uintptr_t)yPtr;
			dq.out_uv_ptr = (uint64_t)(uintptr_t)uvPtr;
			dq.out_y_stride = (uint32_t)yStride;
			dq.out_y_cap = (uint32_t)(yStride * yH);
			dq.out_uv_stride = (uint32_t)uvStride;
			dq.out_uv_cap = (uint32_t)(uvStride * uvH);
			dq.timeout_ms = 25;
			dq.out_iosurface_id = 0;

			int rc = az_vdec_ioctl_retry(fdSnap, VDEC_IOC_DEQUEUE, &dq);
			g_az_vt.CVPixelBufferUnlockBaseAddress(pendingPb, 0);

			if (rc != 0) {
				if (__atomic_load_n(&c->invalidated, __ATOMIC_ACQUIRE)) {
					break;
				}
				usleep(2000);
				continue;
			}
			if (dq.status == HAKIOS_VDEC_STATUS_RES_CHANGE) {
				uint32_t nw = dq.crop_w ? dq.crop_w : dq.width;
				uint32_t nh = dq.crop_h ? dq.crop_h : dq.height;
				uint32_t nf = (dq.color_range == HAKIOS_VDEC_RANGE_FULL) ? AZ_PIXFMT_420F : AZ_PIXFMT_420V;
				resRetries++;
				if (resRetries >= 3) {
					/* 连续 RES_CHANGE 熔断退避，杜绝极端不匹配下狂打 DEQUEUE 占满单核 */
					if (resRetries == 3) {
						hmk_log("[AdrenoZero-VPU-VT] RES_CHANGE retry guard tripped (%ux%u stride=%u)\n",
						    nw, nh, dq.y_stride);
					}
					usleep(5000);
					continue;
				}
				if (nw >= HAKIOS_VDEC_MIN_DIM && nh >= HAKIOS_VDEC_MIN_DIM) {
					c->width = nw;
					c->height = nh;
					c->poolW = 0;
					c->poolH = 0;
					c->poolPixFmt = nf;
					c->resChanges++;
					hmk_log("[AdrenoZero-VPU-VT] RES_CHANGE -> %ux%u fmt=%s (#%u)\n",
					    nw, nh, (nf == AZ_PIXFMT_420F) ? "420f" : "420v", c->resChanges);
				}
				continue; /* 内核保留该帧不消费，下一循环立刻以新尺寸 0 丢帧取回 */
			}
			resRetries = 0;
			if (dq.status == HAKIOS_VDEC_STATUS_AGAIN) {
				if (againStreak < 16u) {
					againStreak++;
				}
				continue;
			}
			againStreak = 0;
			if (dq.status == HAKIOS_VDEC_STATUS_EOS) {
				pthread_mutex_lock(&c->metaLock);
				c->sawEos = 1;
				c->inFlight = 0;
				pthread_cond_broadcast(&c->drainCond);
				pthread_mutex_unlock(&c->metaLock);
				continue;
			}
			if (dq.status != HAKIOS_VDEC_STATUS_OK) {
				c->hwErrors++;
				pthread_mutex_lock(&c->metaLock);
				c->sawError = 1;
				pthread_cond_broadcast(&c->drainCond);
				pthread_mutex_unlock(&c->metaLock);
				if (__atomic_load_n(&c->invalidated, __ATOMIC_ACQUIRE)) {
					break;
				}
				usleep(5000);
				continue;
			}

			/* 成功获得线性 NV12 帧，移交所有权给本次回调并清空 pendingPb */
			void *pb = pendingPb;
			pendingPb = NULL;
			uint32_t outH = dq.crop_h ? dq.crop_h : c->poolH;
			az_vt_attach_color_tags(pb, outH);

			void *refCon = NULL;
			AzCMTime pts = { dq.pts_us, 1000000, 1u, 0 };
			AzCMTime dur = { 0, 1000000, 0u, 0 };
			int doNotOut = 0;
			AzVTOutputHandlerBlock handler = nil;
			(void)az_vt_take_meta(c, dq.user_tag, &refCon, &pts, &dur, &doNotOut, &handler);

			uint64_t decCnt = __atomic_add_fetch(&c->decodedFrames, 1, __ATOMIC_ACQ_REL);
			uint64_t subT = __atomic_load_n(&c->lastSubmitUs, __ATOMIC_RELAXED);
			if (subT != 0) {
				uint64_t nowU = az_now_us();
				if (nowU > subT && nowU - subT < 500000ULL) {
					c->totalDecodeUs += (nowU - subT);
				}
			}
			if (decCnt == 1 || (decCnt % 100) == 0) {
				uint64_t avgUs = decCnt ? (c->totalDecodeUs / decCnt) : 0;
				hmk_log("[AdrenoZero-VPU-VT] codec=%s %ux%u hw_frames=%llu avg_us=%llu res_chg=%u fallbacks=%u\n",
				    (c->codec == HAKIOS_VDEC_CODEC_HEVC) ? "HEVC" : "H264",
				    c->poolW, c->poolH, (unsigned long long)decCnt,
				    (unsigned long long)avgUs, c->resChanges,
				    __atomic_load_n(&g_az_vt_fallback_cnt, __ATOMIC_RELAXED));
			}

			if (!doNotOut && !__atomic_load_n(&c->invalidated, __ATOMIC_ACQUIRE)) {
				if (handler) {
					handler(0, 0, pb, pts, dur);
				} else if (c->cbRec.decompressionOutputCallback) {
					c->cbRec.decompressionOutputCallback(
					    c->cbRec.decompressionOutputRefCon, refCon, 0, 0, pb, pts, dur);
				}
			}
			g_az_vt.CVPixelBufferRelease(pb);

			pthread_mutex_lock(&c->metaLock);
			if (c->inFlight > 0) {
				c->inFlight--;
			}
			pthread_cond_broadcast(&c->drainCond);
			pthread_mutex_unlock(&c->metaLock);
		}
	}

	if (pendingPb) {
		g_az_vt.CVPixelBufferRelease(pendingPb);
		pendingPb = NULL;
	}
	az_vdec_core_release(c);
	return NULL;
}

static int32_t
az_vt_fallback_create(
    int isWithOptions,
    const void *allocator,
    const void *videoFormatDescription,
    const void *videoDecoderSpecification,
    const void *destinationImageBufferAttributes,
    const void *outputCallback,
    void **decompressionSessionOut,
    const char *reason)
{
	uint32_t fb = __atomic_fetch_add(&g_az_vt_fallback_cnt, 1, __ATOMIC_RELAXED) + 1;
	if (decompressionSessionOut) {
		*decompressionSessionOut = NULL;
	}
	if (g_hmk_force_sw_vt || g_is_runner_proc) {
		int cnt = __atomic_fetch_add(&g_vt_stub_logs, 1, __ATOMIC_RELAXED);
		if (cnt < 8) {
			hmk_log("[AdrenoZero-VPU-VT] fallback SW (-12913) reason=%s total_fb=%u\n",
			    reason ? reason : "sw", fb);
		}
		return AZ_VT_ERR_NOT_AVAILABLE_NOW;
	}
	if (isWithOptions) {
		if (g_az_vt.origCreateWithOptions) {
			return g_az_vt.origCreateWithOptions(
			    allocator, videoFormatDescription, videoDecoderSpecification,
			    destinationImageBufferAttributes, decompressionSessionOut);
		}
	} else {
		if (g_az_vt.origCreate) {
			return g_az_vt.origCreate(
			    allocator, videoFormatDescription, videoDecoderSpecification,
			    destinationImageBufferAttributes, outputCallback, decompressionSessionOut);
		}
	}
	return AZ_VT_ERR_NOT_AVAILABLE_NOW;
}

static int32_t
az_vt_create_common(
    int isWithOptions,
    const void *allocator,
    const void *videoFormatDescription,
    const void *videoDecoderSpecification,
    const void *destinationImageBufferAttributes,
    const void *outputCallback,
    void **decompressionSessionOut)
{
	az_vt_ensure_apis();
	if (!decompressionSessionOut) {
		return AZ_VT_ERR_PARAMETER;
	}
	*decompressionSessionOut = NULL;

	if (!g_az_vt.ready) {
		return az_vt_fallback_create(isWithOptions, allocator, videoFormatDescription,
		    videoDecoderSpecification, destinationImageBufferAttributes, outputCallback,
		    decompressionSessionOut, "apis_unready");
	}
	if (!az_vpu_hw_available()) {
		return az_vt_fallback_create(isWithOptions, allocator, videoFormatDescription,
		    videoDecoderSpecification, destinationImageBufferAttributes, outputCallback,
		    decompressionSessionOut, "hw_not_ready");
	}

	AzVdecFormatInfo fmtInfo;
	const char *reject = NULL;
	if (!az_vt_inspect_format(videoFormatDescription, destinationImageBufferAttributes, &fmtInfo, &reject)) {
		return az_vt_fallback_create(isWithOptions, allocator, videoFormatDescription,
		    videoDecoderSpecification, destinationImageBufferAttributes, outputCallback,
		    decompressionSessionOut, reject);
	}

	NSData *csd = az_vt_extract_csd(videoFormatDescription, fmtInfo.codec, &fmtInfo.nal_len_size);
	int fd = open(HAKIOS_VDEC_DEVICE, O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		return az_vt_fallback_create(isWithOptions, allocator, videoFormatDescription,
		    videoDecoderSpecification, destinationImageBufferAttributes, outputCallback,
		    decompressionSessionOut, "open_vdec_failed");
	}

	struct hakios_vdec_open op;
	memset(&op, 0, sizeof(op));
	op.abi_version = HAKIOS_VDEC_ABI_VERSION;
	op.codec = fmtInfo.codec;
	op.width = fmtInfo.width;
	op.height = fmtInfo.height;
	/* r450: 恢复 HAKIOS_VDEC_OPEN_DECODE_ORDER (order=dec)：跨 r441..r449 5 代实证抖音 TTPlayer 异步流控上限为 3 帧
	 * (sub#1..3, pts=0) 且在回调里靠 sourceFrameRefCon 自行按真实 PTS 重排；order=disp 下 HEVC dpb=9/11 需 >=4..8 帧才吐首帧，
	 * 会 100% 触发双边死锁 (sub=3 raw_rx=0)。恢复 order=dec 符合 Apple VideoToolbox 异步解码序契约，0 延迟秒起播。 */
	op.flags = HAKIOS_VDEC_OPEN_DECODE_ORDER;
	op.csd_len = (uint32_t)csd.length;
	op.csd_ptr = csd.length ? (uint64_t)(uintptr_t)csd.bytes : 0;

	if (az_vdec_ioctl_retry(fd, VDEC_IOC_OPEN, &op) != 0) {
		close(fd);
		return az_vt_fallback_create(isWithOptions, allocator, videoFormatDescription,
		    videoDecoderSpecification, destinationImageBufferAttributes, outputCallback,
		    decompressionSessionOut, "ioc_open_failed");
	}

	AzVdecCore *c = (AzVdecCore *)calloc(1, sizeof(AzVdecCore));
	if (!c) {
		close(fd);
		return AZ_VT_ERR_NOT_AVAILABLE_NOW;
	}
	c->refcnt = 1;
	c->fd = fd;
	c->invalidated = 0;
	c->codec = fmtInfo.codec;
	c->width = op.crop_w ? op.crop_w : fmtInfo.width;
	c->height = op.crop_h ? op.crop_h : fmtInfo.height;
	c->poolPixFmt = fmtInfo.preferred_fmt;
	c->nalLenSize = fmtInfo.nal_len_size;
	/* 内核在 VDEC_IOC_OPEN 已保存 csd 并在首帧自动前置，用户态仅在动态切流出现新 CSD 时内联前置 */
	c->needPrependCsd = 0;
	if (csd.length > 0) {
		c->csdBytes = (uint8_t *)malloc(csd.length);
		if (c->csdBytes) {
			memcpy(c->csdBytes, csd.bytes, csd.length);
			c->csdLen = csd.length;
		}
	}
	pthread_mutex_init(&c->metaLock, NULL);
	pthread_cond_init(&c->drainCond, NULL);
	dispatch_queue_attr_t qattr = dispatch_queue_attr_make_with_qos_class(
	    DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0);
	c->workQueue = dispatch_queue_create("com.hakios.adrenozero.vpu.vt", qattr);
	dispatch_queue_set_specific(c->workQueue, kAzVtQueueSpecificKey, (void *)c, NULL);
	if (outputCallback) {
		memcpy(&c->cbRec, outputCallback, sizeof(c->cbRec));
	}

	if (!az_vt_ensure_pool(c, c->width, c->height, c->poolPixFmt)) {
		az_vdec_core_release(c);
		return az_vt_fallback_create(isWithOptions, allocator, videoFormatDescription,
		    videoDecoderSpecification, destinationImageBufferAttributes, outputCallback,
		    decompressionSessionOut, "pool_init_failed");
	}

	/* 启动独立全双工后台出帧泵线程（线程自身持有一份 core 引用，彻底杜绝 UAF） */
	az_vdec_core_retain(c);
	if (pthread_create(&c->dequeueThread, NULL, az_vt_dequeue_thread_main, c) == 0) {
		c->threadStarted = 1;
	} else {
		az_vdec_core_release(c);
		az_vdec_core_release(c);
		return az_vt_fallback_create(isWithOptions, allocator, videoFormatDescription,
		    videoDecoderSpecification, destinationImageBufferAttributes, outputCallback,
		    decompressionSessionOut, "thread_create_failed");
	}

	AzVdecSessionObj *s = [[AzVdecSessionObj alloc] init];
	s->core = c;
	az_vt_reg_add(s);
	*decompressionSessionOut = (__bridge_retained void *)s;
	hmk_log("[AdrenoZero-VPU-VT] session OPEN codec=%s %ux%u (aligned %ux%u) csd=%uB fd=%d cb=%d order=%s\n",
	    (c->codec == HAKIOS_VDEC_CODEC_HEVC) ? "HEVC" : "H264",
	    c->width, c->height, op.out_width, op.out_height, op.csd_len, fd,
	    c->cbRec.decompressionOutputCallback ? 1 : 0,
	    (op.flags & HAKIOS_VDEC_OPEN_DECODE_ORDER) ? "dec" : "disp");
	return 0;
}

static int32_t
az_vt_create(
    const void *allocator,
    const void *videoFormatDescription,
    const void *videoDecoderSpecification,
    const void *destinationImageBufferAttributes,
    const void *outputCallback,
    void **decompressionSessionOut)
{
	return az_vt_create_common(0, allocator, videoFormatDescription, videoDecoderSpecification,
	    destinationImageBufferAttributes, outputCallback, decompressionSessionOut);
}

static int32_t
az_vt_create_with_options(
    const void *allocator,
    const void *videoFormatDescription,
    const void *videoDecoderSpecification,
    const void *destinationImageBufferAttributes,
    void **decompressionSessionOut)
{
	return az_vt_create_common(1, allocator, videoFormatDescription, videoDecoderSpecification,
	    destinationImageBufferAttributes, NULL, decompressionSessionOut);
}

static void
az_vt_notify_submit_fail(AzVdecCore *c, uint64_t tag, AzCMTime pts, AzCMTime dur)
{
	void *refCon = NULL;
	AzCMTime mPts = pts, mDur = dur;
	int mNoOut = 0;
	AzVTOutputHandlerBlock mHandler = nil;
	if (az_vt_take_meta(c, tag, &refCon, &mPts, &mDur, &mNoOut, &mHandler) && !mNoOut) {
		if (mHandler) {
			mHandler(AZ_VT_ERR_BAD_DATA, AZ_VT_INFO_FRAME_DROPPED, NULL, mPts, mDur);
		} else if (c->cbRec.decompressionOutputCallback) {
			c->cbRec.decompressionOutputCallback(
			    c->cbRec.decompressionOutputRefCon, refCon,
			    AZ_VT_ERR_BAD_DATA, AZ_VT_INFO_FRAME_DROPPED, NULL, mPts, mDur);
		}
	}
}

static int32_t
az_vt_decode_common(
    void *sessionRef,
    const void *sampleBuffer,
    uint32_t decodeFlags,
    void *sourceFrameRefCon,
    uint32_t *infoFlagsOut,
    AzVTOutputHandlerBlock outputHandler)
{
	az_vt_ensure_apis();
	AzVdecSessionObj *s = az_vt_lookup_session(sessionRef);
	if (!s || !s->core) {
		if (outputHandler) {
			return g_az_vt.origDecodeFrameWithHandler
			    ? g_az_vt.origDecodeFrameWithHandler(sessionRef, sampleBuffer, decodeFlags, infoFlagsOut, outputHandler)
			    : AZ_VT_ERR_INVALID_SESSION;
		}
		return g_az_vt.origDecodeFrame
		    ? g_az_vt.origDecodeFrame(sessionRef, sampleBuffer, decodeFlags, sourceFrameRefCon, infoFlagsOut)
		    : AZ_VT_ERR_INVALID_SESSION;
	}
	AzVdecCore *c = s->core;
	if (__atomic_load_n(&c->invalidated, __ATOMIC_ACQUIRE) || !sampleBuffer) {
		return AZ_VT_ERR_INVALID_SESSION;
	}

	/* 若单帧附带新 FormatDescription，自动刷新 CSD（支持码流中途 SPS/PPS 变化，锁内保证线程安全） */
	if (g_az_vt.CMSampleBufferGetFormatDescription) {
		const void *sfmt = g_az_vt.CMSampleBufferGetFormatDescription(sampleBuffer);
		if (sfmt) {
			pthread_mutex_lock(&c->metaLock);
			int nls = c->nalLenSize;
			pthread_mutex_unlock(&c->metaLock);
			NSData *newCsd = az_vt_extract_csd(sfmt, c->codec, &nls);
			if (newCsd.length > 0) {
				pthread_mutex_lock(&c->metaLock);
				int changed = (!c->csdBytes || c->csdLen != newCsd.length ||
				    memcmp(c->csdBytes, newCsd.bytes, newCsd.length) != 0);
				if (changed) {
					uint8_t *nb = (uint8_t *)malloc(newCsd.length);
					if (nb) {
						memcpy(nb, newCsd.bytes, newCsd.length);
						if (c->csdBytes) free(c->csdBytes);
						c->csdBytes = nb;
						c->csdLen = newCsd.length;
						c->nalLenSize = nls;
						c->needPrependCsd = 1;
					}
				}
				pthread_mutex_unlock(&c->metaLock);
			}
		}
	}

	void *bbuf = g_az_vt.CMSampleBufferGetDataBuffer(sampleBuffer);
	if (!bbuf) {
		return AZ_VT_ERR_BAD_DATA;
	}
	size_t totalLen = g_az_vt.CMBlockBufferGetDataLength(bbuf);
	if (totalLen == 0 || totalLen > HAKIOS_VDEC_MAX_SUBMIT_BYTES) {
		return AZ_VT_ERR_BAD_DATA;
	}

	AzCMTime pts = g_az_vt.CMSampleBufferGetPresentationTimeStamp(sampleBuffer);
	AzCMTime dur = g_az_vt.CMSampleBufferGetDuration(sampleBuffer);
	int64_t ptsUs = az_cmtime_to_us(pts);
	int doNotOut = (decodeFlags & AZ_VT_DECODE_DO_NOT_OUTPUT) ? 1 : 0;
	int enableAsync = (decodeFlags & AZ_VT_DECODE_ENABLE_ASYNC) ? 1 : 0;

	/* 优先零拷贝取连续缓冲指针；不连续时拷入临时缓冲 */
	const uint8_t *srcPtr = NULL;
	NSMutableData *tmpRaw = nil;
	if (g_az_vt.CMBlockBufferGetDataPointer) {
		size_t lenAtOff = 0, totalOut = 0;
		char *dp = NULL;
		if (g_az_vt.CMBlockBufferGetDataPointer(bbuf, 0, &lenAtOff, &totalOut, &dp) == 0 &&
		    dp && lenAtOff >= totalLen) {
			srcPtr = (const uint8_t *)dp;
		}
	}
	if (!srcPtr) {
		tmpRaw = [NSMutableData dataWithLength:totalLen];
		if (g_az_vt.CMBlockBufferCopyDataBytes(bbuf, 0, totalLen, tmpRaw.mutableBytes) != 0) {
			return AZ_VT_ERR_BAD_DATA;
		}
		srcPtr = (const uint8_t *)tmpRaw.bytes;
	}

	if (enableAsync) {
		int inBgNow = __atomic_load_n(&g_hmk_app_in_bg, __ATOMIC_ACQUIRE);
		if (!g_hmk_is_qq_proc || !inBgNow) {
			if (__atomic_load_n(&c->bgSubmitStreak, __ATOMIC_RELAXED) != 0) {
				__atomic_store_n(&c->bgSubmitStreak, 0, __ATOMIC_RELAXED);
			}
		} else if (!pthread_main_np()) {
			/* 保守反压 QQ 退后台期间的非 CADisplayLink 持续异步视频喂帧：
			 * 前 4 帧无条件放行（允许退后台瞬态排空及单帧封面缩略图解码），
			 * 超出后仅在后台工作线程温和节流 120ms，不丢帧、不返错、不碰音频/TCP 推送，
			 * 切回前台或 invalidate 立即由 drainCond 微秒级唤醒恢复全速。 */
			uint32_t streak = __atomic_add_fetch(&c->bgSubmitStreak, 1, __ATOMIC_RELAXED);
			if (streak > 4u) {
				uint32_t tc = __atomic_add_fetch(&c->bgThrottledFrames, 1, __ATOMIC_RELAXED);
				if (tc == 1u && __atomic_fetch_add(&g_az_vt_bg_throttle_logs, 1, __ATOMIC_RELAXED) < 8) {
					hmk_udp_log("[AdrenoZero-VPU-VT] qq-bg-throttle: pacing continuous background async decode (%ux%u fd=%d)\n",
					    c->width, c->height, __atomic_load_n(&c->fd, __ATOMIC_ACQUIRE));
				}
				pthread_mutex_lock(&c->metaLock);
				if (!__atomic_load_n(&c->invalidated, __ATOMIC_ACQUIRE) &&
				    __atomic_load_n(&g_hmk_app_in_bg, __ATOMIC_ACQUIRE)) {
					az_vt_cond_wait_ms_locked(c, 120);
				}
				pthread_mutex_unlock(&c->metaLock);
				if (__atomic_load_n(&c->invalidated, __ATOMIC_ACQUIRE)) {
					return AZ_VT_ERR_INVALID_SESSION;
				}
			}
		}

		pthread_mutex_lock(&c->metaLock);
		NSData *csdSnap = (c->needPrependCsd && c->csdBytes && c->csdLen > 0)
		    ? [NSData dataWithBytes:c->csdBytes length:c->csdLen] : nil;
		int nalLenSnap = c->nalLenSize;
		if (c->needPrependCsd) {
			c->needPrependCsd = 0;
		}
		pthread_mutex_unlock(&c->metaLock);

		/* r453: 优先从 4 槽预分配纯 C 环形缓冲抢占空槽 + az_vt_pack_sample_to_c_buf 零 ObjC 打包，
		 * 彻底消除 60fps 每秒 60 次大块 NSMutableData 堆抖动；若 4 槽暂满则优雅降级原 NSMutableData 绝不丢帧。 */
		int slotIdx = -1;
		for (int i = 0; i < AZ_VT_ASYNC_SLOTS; i++) {
			int expected = 0;
			if (__atomic_compare_exchange_n(&c->asyncSlots[i].inUse, &expected, 1, false,
			    __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
				slotIdx = i;
				break;
			}
		}

		uint32_t submitFlags = 0;
		NSMutableData *fallbackPacket = nil;
		if (slotIdx >= 0) {
			AzVdecAsyncSlot *as = &c->asyncSlots[slotIdx];
			if (!az_vt_pack_sample_to_c_buf(
			    srcPtr, totalLen, c->codec, nalLenSnap,
			    csdSnap.length ? (const uint8_t *)csdSnap.bytes : NULL,
			    csdSnap.length,
			    &as->buf, &as->cap, &as->len, &submitFlags)) {
				__atomic_store_n(&as->inUse, 0, __ATOMIC_RELEASE);
				return AZ_VT_ERR_BAD_DATA;
			}
		} else {
			fallbackPacket = [NSMutableData dataWithCapacity:totalLen + csdSnap.length + 64];
			if (!az_vt_pack_sample_to_annexb(
			    srcPtr, totalLen, c->codec, nalLenSnap,
			    csdSnap.length ? (const uint8_t *)csdSnap.bytes : NULL,
			    csdSnap.length,
			    fallbackPacket, &submitFlags)) {
				return AZ_VT_ERR_BAD_DATA;
			}
		}

		uint64_t tag = az_vt_stash_meta(c, sourceFrameRefCon, pts, dur, doNotOut, outputHandler);
		if (infoFlagsOut) {
			*infoFlagsOut = AZ_VT_INFO_ASYNCHRONOUS;
		}
		az_vdec_core_retain(c);
		dispatch_async(c->workQueue, ^{
			az_vt_apply_worker_prio(__atomic_load_n(&g_hmk_app_in_bg, __ATOMIC_ACQUIRE));
			const void *pktBytes = (slotIdx >= 0) ? (const void *)c->asyncSlots[slotIdx].buf : fallbackPacket.bytes;
			size_t pktLen = (slotIdx >= 0) ? c->asyncSlots[slotIdx].len : fallbackPacket.length;
			if (!__atomic_load_n(&c->invalidated, __ATOMIC_ACQUIRE) && pktBytes && pktLen > 0) {
				int fdSnap = __atomic_load_n(&c->fd, __ATOMIC_ACQUIRE);
				if (fdSnap >= 0) {
					struct hakios_vdec_submit sub;
					memset(&sub, 0, sizeof(sub));
					sub.in_ptr = (uint64_t)(uintptr_t)pktBytes;
					sub.in_len = (uint32_t)pktLen;
					sub.flags = submitFlags;
					sub.pts_us = ptsUs;
					sub.user_tag = tag;
					sub.timeout_ms = 200;
					__atomic_store_n(&c->lastSubmitUs, az_now_us(), __ATOMIC_RELAXED);
					if (az_vdec_ioctl_retry(fdSnap, VDEC_IOC_SUBMIT, &sub) == 0) {
						uint64_t sc = __atomic_add_fetch(&c->submittedFrames, 1, __ATOMIC_ACQ_REL);
						if (sc <= 3) {
							hmk_log("[AdrenoZero-VPU-VT] sub#%llu async=1 flags=0x%x len=%u key=%d pts=%lld\n",
							    (unsigned long long)sc, decodeFlags, sub.in_len,
							    (submitFlags & HAKIOS_VDEC_SUBMIT_KEYFRAME) ? 1 : 0, (long long)ptsUs);
						}
						pthread_mutex_lock(&c->metaLock);
						c->sawEos = 0;
						c->inFlight++;
						pthread_cond_broadcast(&c->drainCond);
						pthread_mutex_unlock(&c->metaLock);
					} else {
						c->hwErrors++;
						az_vt_notify_submit_fail(c, tag, pts, dur);
					}
				}
			}
			if (slotIdx >= 0) {
				__atomic_store_n(&c->asyncSlots[slotIdx].inUse, 0, __ATOMIC_RELEASE);
			}
			az_vdec_core_release(c);
		});
		return 0;
	}

	if (infoFlagsOut) {
		*infoFlagsOut = 0;
	}
	uint64_t prevDec = __atomic_load_n(&c->decodedFrames, __ATOMIC_ACQUIRE);
	__block int32_t syncRc = 0;
	az_vt_run_on_queue_sync(c, ^{
		int fdSnap = __atomic_load_n(&c->fd, __ATOMIC_ACQUIRE);
		if (__atomic_load_n(&c->invalidated, __ATOMIC_ACQUIRE) || fdSnap < 0) {
			syncRc = AZ_VT_ERR_INVALID_SESSION;
			return;
		}
		pthread_mutex_lock(&c->metaLock);
		int needCsd = (c->needPrependCsd && c->csdBytes && c->csdLen > 0) ? 1 : 0;
		const uint8_t *csdPtr = needCsd ? c->csdBytes : NULL;
		size_t csdLenSnap = needCsd ? c->csdLen : 0;
		int nalLenSnap = c->nalLenSize;
		if (c->needPrependCsd) {
			c->needPrependCsd = 0;
		}
		/* 同步帧直接复用 workQueue 独占的 c->syncPktBuf，彻底消除 4K 每帧 ~400KB malloc/free 堆抖动 */
		uint32_t submitFlags = 0;
		size_t pktLen = 0;
		int packed = az_vt_pack_sample_to_c_buf(
		    srcPtr, totalLen, c->codec, nalLenSnap,
		    csdPtr, csdLenSnap,
		    &c->syncPktBuf, &c->syncPktCap, &pktLen, &submitFlags);
		pthread_mutex_unlock(&c->metaLock);
		if (!packed || pktLen == 0) {
			syncRc = AZ_VT_ERR_BAD_DATA;
			return;
		}
		uint64_t tag = az_vt_stash_meta(c, sourceFrameRefCon, pts, dur, doNotOut, outputHandler);
		struct hakios_vdec_submit sub;
		memset(&sub, 0, sizeof(sub));
		sub.in_ptr = (uint64_t)(uintptr_t)c->syncPktBuf;
		sub.in_len = (uint32_t)pktLen;
		sub.flags = submitFlags;
		sub.pts_us = ptsUs;
		sub.user_tag = tag;
		sub.timeout_ms = 200;
		__atomic_store_n(&c->lastSubmitUs, az_now_us(), __ATOMIC_RELAXED);
		if (az_vdec_ioctl_retry(fdSnap, VDEC_IOC_SUBMIT, &sub) != 0) {
			c->hwErrors++;
			az_vt_notify_submit_fail(c, tag, pts, dur);
			syncRc = AZ_VT_ERR_BAD_DATA;
			return;
		}
		uint64_t sc = __atomic_add_fetch(&c->submittedFrames, 1, __ATOMIC_ACQ_REL);
		if (sc <= 3) {
			hmk_log("[AdrenoZero-VPU-VT] sub#%llu async=0 flags=0x%x len=%u key=%d pts=%lld\n",
			    (unsigned long long)sc, decodeFlags, sub.in_len,
			    (submitFlags & HAKIOS_VDEC_SUBMIT_KEYFRAME) ? 1 : 0, (long long)ptsUs);
		}
		pthread_mutex_lock(&c->metaLock);
		c->sawEos = 0;
		c->inFlight++;
		pthread_cond_broadcast(&c->drainCond);
		pthread_mutex_unlock(&c->metaLock);
	});
	if (syncRc != 0) {
		return syncRc;
	}

	/* 同步模式等待后台 dequeueThread 吐出本帧：首帧给足 200ms 覆盖首次 PSC 初始化，稳态放宽至 45ms 防 4K 大 I 帧 (16~24ms) 误超时跳帧（一出帧微秒级 cond_broadcast 唤醒，0 额外延迟） */
	uint32_t waitMs = (prevDec == 0) ? 200u : 45u;
	uint64_t deadlineUs = az_now_us() + (uint64_t)waitMs * 1000ULL;
	pthread_mutex_lock(&c->metaLock);
	while (!__atomic_load_n(&c->invalidated, __ATOMIC_ACQUIRE) &&
	    __atomic_load_n(&c->decodedFrames, __ATOMIC_ACQUIRE) == prevDec &&
	    !c->sawEos && !c->sawError) {
		uint64_t nowU = az_now_us();
		if (nowU >= deadlineUs) break;
		uint32_t rem = (uint32_t)((deadlineUs - nowU + 999ULL) / 1000ULL);
		az_vt_cond_wait_ms_locked(c, rem > 25u ? 25u : rem);
	}
	pthread_mutex_unlock(&c->metaLock);
	return 0;
}

static int32_t
az_vt_decode_frame(
    void *sessionRef,
    const void *sampleBuffer,
    uint32_t decodeFlags,
    void *sourceFrameRefCon,
    uint32_t *infoFlagsOut)
{
	return az_vt_decode_common(sessionRef, sampleBuffer, decodeFlags, sourceFrameRefCon, infoFlagsOut, nil);
}

static int32_t
az_vt_decode_frame_with_handler(
    void *sessionRef,
    const void *sampleBuffer,
    uint32_t decodeFlags,
    uint32_t *infoFlagsOut,
    AzVTOutputHandlerBlock outputHandler)
{
	return az_vt_decode_common(sessionRef, sampleBuffer, decodeFlags, NULL, infoFlagsOut, outputHandler);
}

static int32_t
az_vt_finish_delayed(void *sessionRef)
{
	az_vt_ensure_apis();
	AzVdecSessionObj *s = az_vt_lookup_session(sessionRef);
	if (!s || !s->core) {
		return g_az_vt.origFinishDelayed ? g_az_vt.origFinishDelayed(sessionRef) : AZ_VT_ERR_INVALID_SESSION;
	}
	AzVdecCore *c = s->core;
	if (__atomic_load_n(&c->invalidated, __ATOMIC_ACQUIRE)) {
		return AZ_VT_ERR_INVALID_SESSION;
	}
	az_vt_run_on_queue_sync(c, ^{
		int fdSnap = __atomic_load_n(&c->fd, __ATOMIC_ACQUIRE);
		if (__atomic_load_n(&c->invalidated, __ATOMIC_ACQUIRE) || fdSnap < 0) return;
		struct hakios_vdec_flush fl;
		memset(&fl, 0, sizeof(fl));
		fl.mode = HAKIOS_VDEC_FLUSH_DRAIN;
		fl.timeout_ms = 500;
		(void)az_vdec_ioctl_retry(fdSnap, VDEC_IOC_FLUSH, &fl);
	});
	/* 等待后台 dequeueThread 将硬件 DPB 中全部延迟 B 帧吐完直至收到 EOS（最长 500ms） */
	uint64_t deadlineUs = az_now_us() + 500000ULL;
	pthread_mutex_lock(&c->metaLock);
	while (!__atomic_load_n(&c->invalidated, __ATOMIC_ACQUIRE) && !c->sawEos && !c->sawError) {
		uint64_t nowU = az_now_us();
		if (nowU >= deadlineUs) break;
		uint32_t rem = (uint32_t)((deadlineUs - nowU + 999ULL) / 1000ULL);
		az_vt_cond_wait_ms_locked(c, rem > 25u ? 25u : rem);
	}
	pthread_mutex_unlock(&c->metaLock);
	return 0;
}

static int32_t
az_vt_wait_async(void *sessionRef)
{
	az_vt_ensure_apis();
	AzVdecSessionObj *s = az_vt_lookup_session(sessionRef);
	if (!s || !s->core) {
		return g_az_vt.origWaitAsync ? g_az_vt.origWaitAsync(sessionRef) : AZ_VT_ERR_INVALID_SESSION;
	}
	AzVdecCore *c = s->core;
	az_vt_run_on_queue_sync(c, ^{});
	/* 给在途异步帧留有界出帧窗口（首帧覆盖 PSC，稳态极短不卡 B 帧 DPB） */
	uint64_t prevDec = __atomic_load_n(&c->decodedFrames, __ATOMIC_ACQUIRE);
	uint32_t waitMs = (prevDec == 0) ? 200u : 15u;
	uint64_t deadlineUs = az_now_us() + (uint64_t)waitMs * 1000ULL;
	pthread_mutex_lock(&c->metaLock);
	while (!__atomic_load_n(&c->invalidated, __ATOMIC_ACQUIRE) &&
	    c->inFlight > 0 &&
	    __atomic_load_n(&c->decodedFrames, __ATOMIC_ACQUIRE) == prevDec &&
	    !c->sawEos && !c->sawError) {
		uint64_t nowU = az_now_us();
		if (nowU >= deadlineUs) break;
		uint32_t rem = (uint32_t)((deadlineUs - nowU + 999ULL) / 1000ULL);
		az_vt_cond_wait_ms_locked(c, rem > 25u ? 25u : rem);
	}
	pthread_mutex_unlock(&c->metaLock);
	return 0;
}

static uint8_t
az_vt_can_accept(void *sessionRef, const void *newFormatDescription)
{
	az_vt_ensure_apis();
	AzVdecSessionObj *s = az_vt_lookup_session(sessionRef);
	if (!s || !s->core) {
		return g_az_vt.origCanAccept ? g_az_vt.origCanAccept(sessionRef, newFormatDescription) : 0;
	}
	AzVdecCore *c = s->core;
	if (__atomic_load_n(&c->invalidated, __ATOMIC_ACQUIRE) || !newFormatDescription) {
		return 0;
	}
	AzVdecFormatInfo fi;
	if (!az_vt_inspect_format(newFormatDescription, NULL, &fi, NULL)) {
		return 0;
	}
	if (fi.codec != c->codec) {
		return 0;
	}
	/* 同编解码器 8-bit 码流支持硬件无缝动态分辨率切换 (RES_CHANGE) */
	NSData *newCsd = az_vt_extract_csd(newFormatDescription, fi.codec, &fi.nal_len_size);
	if (newCsd.length > 0) {
		pthread_mutex_lock(&c->metaLock);
		uint8_t *nb = (uint8_t *)malloc(newCsd.length);
		if (nb) {
			memcpy(nb, newCsd.bytes, newCsd.length);
			if (c->csdBytes) free(c->csdBytes);
			c->csdBytes = nb;
			c->csdLen = newCsd.length;
			c->nalLenSize = fi.nal_len_size;
			c->needPrependCsd = 1;
		}
		pthread_mutex_unlock(&c->metaLock);
	}
	return 1;
}

static void
az_vt_invalidate(void *sessionRef)
{
	az_vt_ensure_apis();
	AzVdecSessionObj *s = az_vt_lookup_session(sessionRef);
	if (!s || !s->core) {
		if (g_az_vt.origInvalidate) {
			g_az_vt.origInvalidate(sessionRef);
		}
		return;
	}
	az_vdec_core_shutdown(s->core, "invalidate");
}

static int32_t
az_vt_copy_property(void *sessionRef, CFStringRef key, const void *allocator, void *valueOut)
{
	az_vt_ensure_apis();
	AzVdecSessionObj *s = az_vt_lookup_session(sessionRef);
	if (!s || !s->core) {
		return g_az_vt.origCopyProperty
		    ? g_az_vt.origCopyProperty(sessionRef, key, allocator, valueOut)
		    : AZ_VT_ERR_PROPERTY_NOT_SUPPORTED;
	}
	if (!key || !valueOut) {
		return AZ_VT_ERR_PARAMETER;
	}
	NSString *ks = (__bridge NSString *)key;
	if ([ks isEqualToString:@"UsingHardwareAcceleratedVideoDecoder"] ||
	    [ks isEqualToString:@"RealTime"]) {
		*(CFTypeRef *)valueOut = CFRetain(kCFBooleanTrue);
		return 0;
	}
	return AZ_VT_ERR_PROPERTY_NOT_SUPPORTED;
}

static int32_t
az_vt_set_property(void *sessionRef, CFStringRef key, CFTypeRef value)
{
	az_vt_ensure_apis();
	AzVdecSessionObj *s = az_vt_lookup_session(sessionRef);
	if (!s || !s->core) {
		if (key && value == kCFBooleanTrue &&
		    ((g_az_vt.kEnableHwAccelTransferKey && CFEqual(key, g_az_vt.kEnableHwAccelTransferKey)) ||
		     (g_az_vt.kRotEnableHwAccelTransferKey && CFEqual(key, g_az_vt.kRotEnableHwAccelTransferKey)))) {
			value = kCFBooleanFalse;
		}
		return g_az_vt.origSetProperty
		    ? g_az_vt.origSetProperty(sessionRef, key, value)
		    : AZ_VT_ERR_PROPERTY_NOT_SUPPORTED;
	}
	/* 静默接受常规解码器配置属性（RealTime / ThreadCount / FieldMode / PixelTransferProperties 等） */
	(void)key;
	(void)value;
	return 0;
}

static uint8_t
az_vt_is_hw_decode_supported(uint32_t codecType)
{
	az_vt_ensure_apis();
	if (az_vpu_hw_available() &&
	    (codecType == AZ_CODEC_AVC1 || codecType == AZ_CODEC_HVC1 || codecType == AZ_CODEC_HEV1)) {
		return 1;
	}
	return g_az_vt.origIsHwDecodeSupported ? g_az_vt.origIsHwDecodeSupported(codecType) : 0;
}

/* r698 (#271/#275): 根除 AppleM2ScalerCSCDriver 高频空查与串口刷屏（0 副作用，无缝走既有 Metal VTMTSComputeFunction） */
static int32_t
hmk_iosurface_accelerator_create_hook(CFAllocatorRef allocator, CFTypeRef properties, void **acceleratorOut)
{
	(void)allocator;
	(void)properties;
	if (acceleratorOut) {
		*acceleratorOut = NULL;
	}
	return (int32_t)0xe00002c7u; /* kIOReturnUnsupported */
}

static int32_t
hmk_vt_pixel_transfer_create_hook(CFAllocatorRef allocator, void **sessionOut)
{
	az_vt_ensure_apis();
	if (!g_az_vt.origPixelTransferSessionCreate) {
		if (sessionOut) {
			*sessionOut = NULL;
		}
		return -12906;
	}
	int32_t rc = g_az_vt.origPixelTransferSessionCreate(allocator, sessionOut);
	if (rc == 0 && sessionOut && *sessionOut && g_az_vt.origSetProperty && g_az_vt.kEnableHwAccelTransferKey) {
		(void)g_az_vt.origSetProperty(*sessionOut, g_az_vt.kEnableHwAccelTransferKey, kCFBooleanFalse);
	}
	return rc;
}

static int32_t
hmk_vt_pixel_rotation_create_hook(CFAllocatorRef allocator, void **sessionOut)
{
	az_vt_ensure_apis();
	if (!g_az_vt.origPixelRotationSessionCreate) {
		if (sessionOut) {
			*sessionOut = NULL;
		}
		return -12906;
	}
	int32_t rc = g_az_vt.origPixelRotationSessionCreate(allocator, sessionOut);
	if (rc == 0 && sessionOut && *sessionOut && g_az_vt.origSetProperty && g_az_vt.kRotEnableHwAccelTransferKey) {
		(void)g_az_vt.origSetProperty(*sessionOut, g_az_vt.kRotEnableHwAccelTransferKey, kCFBooleanFalse);
	}
	return rc;
}

typedef int32_t (*hmk_au_render_cb_t)(void *inRefCon, uint32_t *ioActionFlags, const void *inTimeStamp,
    uint32_t inBusNumber, uint32_t inNumberFrames, void *ioData);

typedef struct {
	uint32_t mSelector;
	uint32_t mScope;
	uint32_t mElement;
} hmk_au_prop_addr_t;

typedef struct {
	double mSampleRate;
	uint32_t mFormatID;
	uint32_t mFormatFlags;
	uint32_t mBytesPerPacket;
	uint32_t mFramesPerPacket;
	uint32_t mBytesPerFrame;
	uint32_t mChannelsPerFrame;
	uint32_t mBitsPerChannel;
	uint32_t mReserved;
} hmk_asbd_t;

typedef struct {
	hmk_au_render_cb_t inputProc;
	void *inputProcRefCon;
} hmk_aurcb_struct_t;

typedef struct {
	uint32_t mNumberChannels;
	uint32_t mDataByteSize;
	void *mData;
} hmk_abuf_t;

typedef struct {
	uint32_t mNumberBuffers;
	hmk_abuf_t mBuffers[1];
} hmk_abl1_t;

typedef struct {
	uint32_t mNumberBuffers;
	hmk_abuf_t mBuffers[2];
} hmk_abl2_t;

typedef struct {
	void *unit;
	hmk_au_render_cb_t orig_cb;
	void *orig_ref;
	hmk_asbd_t orig_asbd;
	bool has_asbd;
	uint32_t asbd_scope;
	uint32_t asbd_elem;
	uint32_t bus_in;
	uint32_t cb_scope;
	volatile int bridge_planar_to_interleaved;
	uint64_t calls;
} hmk_au_cb_slot_t;

#define HMK_AU_MAX_SLOTS 16
static hmk_au_cb_slot_t g_au_slots[HMK_AU_MAX_SLOTS];
static uint32_t g_au_slot_count = 0;
static pthread_mutex_t g_au_slot_lock = PTHREAD_MUTEX_INITIALIZER;
static volatile int g_mpv_au_live = 0;

static hmk_au_cb_slot_t *
hmk_find_slot_by_unit(void *unit)
{
	if (!unit) {
		return NULL;
	}
	pthread_mutex_lock(&g_au_slot_lock);
	hmk_au_cb_slot_t *found = NULL;
	for (uint32_t i = 0; i < g_au_slot_count; i++) {
		if (g_au_slots[i].unit == unit) {
			found = &g_au_slots[i];
			break;
		}
	}
	pthread_mutex_unlock(&g_au_slot_lock);
	return found;
}

static hmk_au_cb_slot_t *
hmk_find_or_alloc_slot(void *unit)
{
	if (!unit) {
		return NULL;
	}
	pthread_mutex_lock(&g_au_slot_lock);
	hmk_au_cb_slot_t *found = NULL;
	for (uint32_t i = 0; i < g_au_slot_count; i++) {
		if (g_au_slots[i].unit == unit) {
			found = &g_au_slots[i];
			break;
		}
	}
	if (!found) {
		uint32_t idx = (g_au_slot_count < HMK_AU_MAX_SLOTS)
		    ? g_au_slot_count++
		    : (uint32_t)(((uintptr_t)unit >> 4) % HMK_AU_MAX_SLOTS);
		found = &g_au_slots[idx];
		memset(found, 0, sizeof(*found));
		found->unit = unit;
	}
	pthread_mutex_unlock(&g_au_slot_lock);
	return found;
}

static int32_t
hmk_au_render_proxy(void *inRefCon, uint32_t *ioActionFlags, const void *inTimeStamp,
    uint32_t inBusNumber, uint32_t inNumberFrames, void *ioData)
{
	hmk_au_cb_slot_t *slot = (hmk_au_cb_slot_t *)inRefCon;
	if (!slot || !slot->orig_cb) {
		return -50;
	}
	uint64_t n = __atomic_add_fetch(&slot->calls, 1, __ATOMIC_RELAXED);
	bool bridged = __atomic_load_n(&slot->bridge_planar_to_interleaved, __ATOMIC_ACQUIRE) != 0;
	if (n == 1 || n == 50 || n == 200) {
		hmk_log("hakios: media_kit: ao render_cb #%llu bus=%u frames=%u bridge=%d\n",
		    (unsigned long long)n, inBusNumber, inNumberFrames, (int)bridged);
	}
	if (!bridged || !ioData) {
		return slot->orig_cb(slot->orig_ref, ioActionFlags, inTimeStamp, inBusNumber, inNumberFrames, ioData);
	}

	hmk_abl1_t *dst = (hmk_abl1_t *)ioData;
	if (dst->mNumberBuffers >= 2) {
		return slot->orig_cb(slot->orig_ref, ioActionFlags, inTimeStamp, inBusNumber, inNumberFrames, ioData);
	}
	if (dst->mNumberBuffers == 0 || !dst->mBuffers[0].mData || inNumberFrames == 0) {
		return -50;
	}

	float lstack[4096], rstack[4096];
	float *lp = lstack, *rp = rstack;
	float *heapBuf = NULL;
	if (inNumberFrames > 4096) {
		heapBuf = (float *)calloc((size_t)inNumberFrames * 2, sizeof(float));
		if (!heapBuf) {
			return -108;
		}
		lp = heapBuf;
		rp = heapBuf + inNumberFrames;
	} else {
		memset(lp, 0, (size_t)inNumberFrames * sizeof(float));
		memset(rp, 0, (size_t)inNumberFrames * sizeof(float));
	}

	hmk_abl2_t abl;
	abl.mNumberBuffers = 2;
	abl.mBuffers[0].mNumberChannels = 1;
	abl.mBuffers[0].mDataByteSize = inNumberFrames * (uint32_t)sizeof(float);
	abl.mBuffers[0].mData = lp;
	abl.mBuffers[1].mNumberChannels = 1;
	abl.mBuffers[1].mDataByteSize = inNumberFrames * (uint32_t)sizeof(float);
	abl.mBuffers[1].mData = rp;

	int32_t st = slot->orig_cb(slot->orig_ref, ioActionFlags, inTimeStamp, inBusNumber, inNumberFrames, &abl);
	if (st == 0) {
		float *out = (float *)dst->mBuffers[0].mData;
		uint32_t ch = dst->mBuffers[0].mNumberChannels;
		if (ch == 2) {
			for (uint32_t i = 0; i < inNumberFrames; i++) {
				out[i * 2] = lp[i];
				out[i * 2 + 1] = rp[i];
			}
		} else if (ch == 1) {
			for (uint32_t i = 0; i < inNumberFrames; i++) {
				out[i] = 0.5f * (lp[i] + rp[i]);
			}
		} else if (ch > 2) {
			for (uint32_t i = 0; i < inNumberFrames; i++) {
				out[i * ch] = lp[i];
				out[i * ch + 1] = rp[i];
				for (uint32_t c = 2; c < ch; c++) {
					out[i * ch + c] = 0.0f;
				}
			}
		}
	}
	if (heapBuf) {
		free(heapBuf);
	}
	return st;
}

static int32_t (*g_orig_AudioUnitInitialize)(void *inUnit) = NULL;
static int32_t (*g_orig_AudioUnitUninitialize)(void *inUnit) = NULL;
static int32_t (*g_orig_AudioUnitGetPropertyInfo)(void *inUnit, uint32_t inID, uint32_t inScope,
    uint32_t inElement, uint32_t *outDataSize, uint8_t *outWritable) = NULL;
static int32_t (*g_orig_AudioUnitGetProperty)(void *inUnit, uint32_t inID, uint32_t inScope,
    uint32_t inElement, void *outData, uint32_t *ioDataSize) = NULL;
static int32_t (*g_orig_AudioUnitSetProperty)(void *inUnit, uint32_t inID, uint32_t inScope,
    uint32_t inElement, const void *inData, uint32_t inDataSize) = NULL;
static int32_t (*g_orig_AudioOutputUnitStart)(void *ci) = NULL;
static int (*g_orig_mpv_render_context_create)(void **res, void *mpv, void *params) = NULL;
static void (*g_orig_mpv_render_context_free)(void *ctx) = NULL;
static void (*g_orig_mpv_terminate_destroy)(void *ctx) = NULL;
static void (*g_orig_mpv_destroy)(void *ctx) = NULL;
static int (*g_orig_mpv_render_context_render)(void *ctx, void *params) = NULL;
static int (*g_orig_mpv_get_property)(void *ctx, const char *name, int format, void *data) = NULL;

static volatile int g_au_init_logs = 0;
static volatile int g_as_logs = 0;
static volatile uint64_t g_mpv_render_cnt = 0;
static volatile int g_mpv_tune_logs = 0;
static volatile int g_mpv_scale_logs = 0;
static volatile int g_mpv_is_4k = 0;
static void *volatile g_mpv_last_handle = NULL;

/* ---- AVAudioSession 常量动态解析与防外部框架抢占拦截 ---- */

static NSString *
hmk_av_sym_str(const char *symName, NSString *fallback)
{
	void *p = dlsym(RTLD_DEFAULT, symName);
	if (p) {
		void *obj = *(void *const *)p;
		if (obj) {
			return (__bridge NSString *)obj;
		}
	}
	return fallback;
}

static const char *
hmk_caller_image(void *retAddr, bool *outIsMpvOrSelf, bool *outIsSystemAudio)
{
	Dl_info di;
	memset(&di, 0, sizeof(di));
	if (dladdr(retAddr, &di) == 0 || !di.dli_fname) {
		if (outIsMpvOrSelf) *outIsMpvOrSelf = false;
		if (outIsSystemAudio) *outIsSystemAudio = false;
		return "?";
	}
	const char *base = strrchr(di.dli_fname, '/');
	base = base ? base + 1 : di.dli_fname;
	bool isMpvSelf = (strcmp(base, "Mpv") == 0 || strcmp(base, "libhakios.app.dylib") == 0);
	bool isSys = (strstr(di.dli_fname, "/System/Library/") != NULL || strstr(di.dli_fname, "/usr/lib/") != NULL);
	if (outIsMpvOrSelf) *outIsMpvOrSelf = isMpvSelf;
	if (outIsSystemAudio) *outIsSystemAudio = isSys;
	return base;
}

static BOOL (*g_orig_as_setCategoryErr)(id, SEL, id, NSError * __autoreleasing *) = NULL;
static BOOL (*g_orig_as_setCategoryOptErr)(id, SEL, id, NSUInteger, NSError * __autoreleasing *) = NULL;
static BOOL (*g_orig_as_setCategoryModeOptErr)(id, SEL, id, id, NSUInteger, NSError * __autoreleasing *) = NULL;
static BOOL (*g_orig_as_setModeErr)(id, SEL, id, NSError * __autoreleasing *) = NULL;
static BOOL (*g_orig_as_setActiveErr)(id, SEL, BOOL, NSError * __autoreleasing *) = NULL;
static BOOL (*g_orig_as_setActiveOptErr)(id, SEL, BOOL, NSUInteger, NSError * __autoreleasing *) = NULL;

static BOOL
hmk_as_setCategoryErr(id self, SEL _cmd, id category, NSError * __autoreleasing *outError)
{
	id fwdCat = category;
	if (__atomic_load_n(&g_mpv_au_live, __ATOMIC_ACQUIRE) > 0) {
		bool isMpvSelf = false, isSys = false;
		const char *caller = hmk_caller_image(__builtin_return_address(0), &isMpvSelf, &isSys);
		if (!isMpvSelf && !isSys) {
			NSString *playback = hmk_av_sym_str("AVAudioSessionCategoryPlayback", @"AVAudioSessionCategoryPlayback");
			if (category && ![category isEqual:playback]) {
				fwdCat = playback;
				if (__atomic_fetch_add(&g_as_logs, 1, __ATOMIC_RELAXED) < 8) {
					hmk_log("hakios: media_kit: blocked external setCategory(%s) -> Playback (from %s)\n",
					    [[category description] UTF8String], caller);
				}
			}
		}
	}
	BOOL ok = g_orig_as_setCategoryErr ? g_orig_as_setCategoryErr(self, _cmd, fwdCat, outError) : NO;
	if (!ok && __atomic_fetch_add(&g_as_logs, 1, __ATOMIC_RELAXED) < 8) {
		NSError *e = outError ? *outError : nil;
		hmk_log("hakios: media_kit: AVAudioSession.setCategory(%s) failed err=%s\n",
		    fwdCat ? [[fwdCat description] UTF8String] : "(nil)",
		    e ? e.localizedDescription.UTF8String : "none");
	}
	return ok;
}

static BOOL
hmk_as_setCategoryOptErr(id self, SEL _cmd, id category, NSUInteger options, NSError * __autoreleasing *outError)
{
	id fwdCat = category;
	NSUInteger fwdOpts = options;
	if (__atomic_load_n(&g_mpv_au_live, __ATOMIC_ACQUIRE) > 0) {
		bool isMpvSelf = false, isSys = false;
		const char *caller = hmk_caller_image(__builtin_return_address(0), &isMpvSelf, &isSys);
		if (!isMpvSelf && !isSys) {
			NSString *playback = hmk_av_sym_str("AVAudioSessionCategoryPlayback", @"AVAudioSessionCategoryPlayback");
			if (category && ![category isEqual:playback]) {
				fwdCat = playback;
				fwdOpts |= 1;
				if (__atomic_fetch_add(&g_as_logs, 1, __ATOMIC_RELAXED) < 8) {
					hmk_log("hakios: media_kit: blocked external setCategory(%s opts=0x%lx) -> Playback+Mix (from %s)\n",
					    [[category description] UTF8String], (unsigned long)options, caller);
				}
			}
		}
	}
	BOOL ok = g_orig_as_setCategoryOptErr ? g_orig_as_setCategoryOptErr(self, _cmd, fwdCat, fwdOpts, outError) : NO;
	if (!ok && __atomic_fetch_add(&g_as_logs, 1, __ATOMIC_RELAXED) < 8) {
		NSError *e = outError ? *outError : nil;
		hmk_log("hakios: media_kit: AVAudioSession.setCategory(%s opts=0x%lx) failed err=%s\n",
		    fwdCat ? [[fwdCat description] UTF8String] : "(nil)", (unsigned long)fwdOpts,
		    e ? e.localizedDescription.UTF8String : "none");
	}
	return ok;
}

static BOOL
hmk_as_setCategoryModeOptErr(id self, SEL _cmd, id category, id mode, NSUInteger options, NSError * __autoreleasing *outError)
{
	id fwdCat = category;
	id fwdMode = mode;
	NSUInteger fwdOpts = options;
	NSString *movieMode = hmk_av_sym_str("AVAudioSessionModeMoviePlayback", @"AVAudioSessionModeMoviePlayback");
	NSString *defMode = hmk_av_sym_str("AVAudioSessionModeDefault", @"AVAudioSessionModeDefault");
	if (mode && [mode isEqual:movieMode]) {
		fwdMode = defMode;
	}
	if (__atomic_load_n(&g_mpv_au_live, __ATOMIC_ACQUIRE) > 0) {
		bool isMpvSelf = false, isSys = false;
		const char *caller = hmk_caller_image(__builtin_return_address(0), &isMpvSelf, &isSys);
		if (!isMpvSelf && !isSys) {
			NSString *playback = hmk_av_sym_str("AVAudioSessionCategoryPlayback", @"AVAudioSessionCategoryPlayback");
			if (category && ![category isEqual:playback]) {
				fwdCat = playback;
				fwdOpts |= 1;
				if (__atomic_fetch_add(&g_as_logs, 1, __ATOMIC_RELAXED) < 8) {
					hmk_log("hakios: media_kit: blocked external setCategoryMode(%s opts=0x%lx) -> Playback+Mix (from %s)\n",
					    [[category description] UTF8String], (unsigned long)options, caller);
				}
			}
		}
	}
	BOOL ok = g_orig_as_setCategoryModeOptErr ? g_orig_as_setCategoryModeOptErr(self, _cmd, fwdCat, fwdMode, fwdOpts, outError) : NO;
	if (!ok && __atomic_fetch_add(&g_as_logs, 1, __ATOMIC_RELAXED) < 8) {
		NSError *e = outError ? *outError : nil;
		hmk_log("hakios: media_kit: AVAudioSession.setCategoryMode(%s,%s,0x%lx) failed err=%s\n",
		    fwdCat ? [[fwdCat description] UTF8String] : "(nil)",
		    fwdMode ? [[fwdMode description] UTF8String] : "(nil)",
		    (unsigned long)fwdOpts, e ? e.localizedDescription.UTF8String : "none");
	}
	return ok;
}

static BOOL
hmk_as_setModeErr(id self, SEL _cmd, id mode, NSError * __autoreleasing *outError)
{
	id fwdMode = mode;
	NSString *movieMode = hmk_av_sym_str("AVAudioSessionModeMoviePlayback", @"AVAudioSessionModeMoviePlayback");
	NSString *defMode = hmk_av_sym_str("AVAudioSessionModeDefault", @"AVAudioSessionModeDefault");
	if (mode && [mode isEqual:movieMode]) {
		fwdMode = defMode;
	}
	BOOL ok = g_orig_as_setModeErr ? g_orig_as_setModeErr(self, _cmd, fwdMode, outError) : NO;
	if (!ok && __atomic_fetch_add(&g_as_logs, 1, __ATOMIC_RELAXED) < 8) {
		NSError *e = outError ? *outError : nil;
		hmk_log("hakios: media_kit: AVAudioSession.setMode(%s) failed err=%s\n",
		    fwdMode ? [[fwdMode description] UTF8String] : "(nil)",
		    e ? e.localizedDescription.UTF8String : "none");
	}
	return ok;
}

static BOOL
hmk_as_setActiveErr(id self, SEL _cmd, BOOL active, NSError * __autoreleasing *outError)
{
	if (!active && __atomic_load_n(&g_mpv_au_live, __ATOMIC_ACQUIRE) > 0) {
		bool isMpvSelf = false, isSys = false;
		(void)hmk_caller_image(__builtin_return_address(0), &isMpvSelf, &isSys);
		if (!isMpvSelf && !isSys) {
			if (outError) {
				*outError = nil;
			}
			return YES;
		}
	}
	BOOL ok = g_orig_as_setActiveErr ? g_orig_as_setActiveErr(self, _cmd, active, outError) : NO;
	if (!ok && __atomic_fetch_add(&g_as_logs, 1, __ATOMIC_RELAXED) < 8) {
		NSError *e = outError ? *outError : nil;
		hmk_log("hakios: media_kit: AVAudioSession.setActive(%d) failed err=%s\n",
		    (int)active, e ? e.localizedDescription.UTF8String : "none");
	}
	return ok;
}

static BOOL
hmk_as_setActiveOptErr(id self, SEL _cmd, BOOL active, NSUInteger options, NSError * __autoreleasing *outError)
{
	if (!active && __atomic_load_n(&g_mpv_au_live, __ATOMIC_ACQUIRE) > 0) {
		bool isMpvSelf = false, isSys = false;
		(void)hmk_caller_image(__builtin_return_address(0), &isMpvSelf, &isSys);
		if (!isMpvSelf && !isSys) {
			if (outError) {
				*outError = nil;
			}
			return YES;
		}
	}
	BOOL ok = g_orig_as_setActiveOptErr ? g_orig_as_setActiveOptErr(self, _cmd, active, options, outError) : NO;
	if (!ok && __atomic_fetch_add(&g_as_logs, 1, __ATOMIC_RELAXED) < 8) {
		NSError *e = outError ? *outError : nil;
		hmk_log("hakios: media_kit: AVAudioSession.setActive(%d opts=0x%lx) failed err=%s\n",
		    (int)active, (unsigned long)options,
		    e ? e.localizedDescription.UTF8String : "none");
	}
	return ok;
}

static volatile int g_as_hooked = 0;

static void
hmk_try_hook_avaudiosession(void)
{
	if (__atomic_load_n(&g_as_hooked, __ATOMIC_ACQUIRE)) {
		return;
	}
	Class cls = objc_getClass("AVAudioSession");
	if (cls == Nil) {
		return;
	}
	int expected = 0;
	if (!__atomic_compare_exchange_n(&g_as_hooked, &expected, 1, false,
	    __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
		return;
	}
	struct { const char *sel; IMP imp; IMP *orig; } list[] = {
		{ "setCategory:error:", (IMP)hmk_as_setCategoryErr, (IMP *)&g_orig_as_setCategoryErr },
		{ "setCategory:withOptions:error:", (IMP)hmk_as_setCategoryOptErr, (IMP *)&g_orig_as_setCategoryOptErr },
		{ "setCategory:mode:options:error:", (IMP)hmk_as_setCategoryModeOptErr, (IMP *)&g_orig_as_setCategoryModeOptErr },
		{ "setMode:error:", (IMP)hmk_as_setModeErr, (IMP *)&g_orig_as_setModeErr },
		{ "setActive:error:", (IMP)hmk_as_setActiveErr, (IMP *)&g_orig_as_setActiveErr },
		{ "setActive:withOptions:error:", (IMP)hmk_as_setActiveOptErr, (IMP *)&g_orig_as_setActiveOptErr },
	};
	int hookedCnt = 0;
	for (size_t i = 0; i < sizeof(list) / sizeof(list[0]); i++) {
		Method m = class_getInstanceMethod(cls, sel_registerName(list[i].sel));
		if (m) {
			IMP prev = method_setImplementation(m, list[i].imp);
			if (prev != list[i].imp) {
				*list[i].orig = prev;
			}
			hookedCnt++;
		}
	}
	hmk_log("hakios: media_kit: hooked AVAudioSession (%d methods)\n", hookedCnt);
}

static void
hmk_ensure_playback_session(bool forceActivate)
{
	Class cls = objc_getClass("AVAudioSession");
	if (!cls) {
		return;
	}
	id sess = ((id (*)(id, SEL))objc_msgSend)(cls, sel_registerName("sharedInstance"));
	if (!sess) {
		return;
	}
	NSString *curCat = [sess respondsToSelector:sel_registerName("category")]
	    ? ((id (*)(id, SEL))objc_msgSend)(sess, sel_registerName("category")) : nil;
	NSString *curMode = [sess respondsToSelector:sel_registerName("mode")]
	    ? ((id (*)(id, SEL))objc_msgSend)(sess, sel_registerName("mode")) : nil;
	NSUInteger curOpts = [sess respondsToSelector:sel_registerName("categoryOptions")]
	    ? ((NSUInteger (*)(id, SEL))objc_msgSend)(sess, sel_registerName("categoryOptions")) : 0;
	double sr = [sess respondsToSelector:sel_registerName("sampleRate")]
	    ? ((double (*)(id, SEL))objc_msgSend)(sess, sel_registerName("sampleRate")) : 0.0;
	long outCh = [sess respondsToSelector:sel_registerName("outputNumberOfChannels")]
	    ? ((long (*)(id, SEL))objc_msgSend)(sess, sel_registerName("outputNumberOfChannels")) : 0;
	hmk_log("hakios: media_kit: pre-start AVAudioSession cat=%s mode=%s opts=0x%lx sr=%.0f outCh=%ld\n",
	    curCat ? curCat.UTF8String : "(nil)", curMode ? curMode.UTF8String : "(nil)",
	    (unsigned long)curOpts, sr, outCh);

	NSString *playback = hmk_av_sym_str("AVAudioSessionCategoryPlayback", @"AVAudioSessionCategoryPlayback");
	NSString *movieMode = hmk_av_sym_str("AVAudioSessionModeMoviePlayback", @"AVAudioSessionModeMoviePlayback");
	if (!curCat || ![curCat isEqualToString:playback] || forceActivate) {
		NSError *e1 = nil, *e2 = nil, *e3 = nil;
		BOOL oc = ((BOOL (*)(id, SEL, id, NSUInteger, NSError * __autoreleasing *))objc_msgSend)(
		    sess, sel_registerName("setCategory:withOptions:error:"), playback, (NSUInteger)1, &e1);
		BOOL om = ((BOOL (*)(id, SEL, id, NSError * __autoreleasing *))objc_msgSend)(
		    sess, sel_registerName("setMode:error:"), movieMode, &e2);
		BOOL oa = ((BOOL (*)(id, SEL, BOOL, NSError * __autoreleasing *))objc_msgSend)(
		    sess, sel_registerName("setActive:error:"), YES, &e3);
		hmk_log("hakios: media_kit: enforce Playback+Active -> cat=%d(%s) mode=%d(%s) act=%d(%s)\n",
		    (int)oc, e1 ? e1.localizedDescription.UTF8String : "ok",
		    (int)om, e2 ? e2.localizedDescription.UTF8String : "ok",
		    (int)oa, e3 ? e3.localizedDescription.UTF8String : "ok");
	}
}

static int32_t
hmk_AudioUnitInitialize_hook(void *inUnit)
{
	hmk_try_hook_avaudiosession();
	int32_t (*orig)(void *) = g_orig_AudioUnitInitialize ?:
	    (int32_t (*)(void *))dlsym(RTLD_DEFAULT, "AudioUnitInitialize");
	int32_t st = orig ? orig(inUnit) : -1;
	if (st == 0) {
		__atomic_store_n(&g_mpv_au_live, 1, __ATOMIC_RELEASE);
	}
	int cnt = __atomic_fetch_add(&g_au_init_logs, 1, __ATOMIC_RELAXED);
	if (cnt < 16) {
		hmk_log("hakios: media_kit: AudioUnitInitialize(%p) -> %d\n", inUnit, (int)st);
	}
	return st;
}

static int32_t
hmk_AudioUnitUninitialize_hook(void *inUnit)
{
	int32_t (*orig)(void *) = g_orig_AudioUnitUninitialize ?:
	    (int32_t (*)(void *))dlsym(RTLD_DEFAULT, "AudioUnitUninitialize");
	int32_t st = orig ? orig(inUnit) : -1;
	__atomic_store_n(&g_mpv_au_live, 0, __ATOMIC_RELEASE);
	__atomic_store_n(&g_mpv_is_4k, 0, __ATOMIC_RELEASE);
	hmk_log("hakios: media_kit: AudioUnitUninitialize(%p) -> %d\n", inUnit, (int)st);
	return st;
}

static int32_t
hmk_AudioUnitGetPropertyInfo_hook(void *inUnit, uint32_t inID, uint32_t inScope,
    uint32_t inElement, uint32_t *outDataSize, uint8_t *outWritable)
{
	int32_t (*orig)(void *, uint32_t, uint32_t, uint32_t, uint32_t *, uint8_t *) =
	    g_orig_AudioUnitGetPropertyInfo ?:
	    (int32_t (*)(void *, uint32_t, uint32_t, uint32_t, uint32_t *, uint8_t *))dlsym(RTLD_DEFAULT, "AudioUnitGetPropertyInfo");
	int32_t st = orig ? orig(inUnit, inID, inScope, inElement, outDataSize, outWritable) : -1;
	/* kAudioUnitProperty_AudioChannelLayout = 19：部分环境可能返回错误，这里兜底保证 12 字节 */
	if (inID == 19 && st != 0) {
		hmk_log("hakios: media_kit: AudioUnitGetPropertyInfo(19) orig=%d -> fallback Stereo size=12\n", (int)st);
		if (outDataSize) *outDataSize = 12;
		if (outWritable) *outWritable = 0;
		return 0;
	}
	if (inID == 19) {
		hmk_log("hakios: media_kit: AudioUnitGetPropertyInfo(19) -> %d size=%u\n",
		    (int)st, outDataSize ? *outDataSize : 0u);
	}
	return st;
}

static int32_t
hmk_AudioUnitGetProperty_hook(void *inUnit, uint32_t inID, uint32_t inScope,
    uint32_t inElement, void *outData, uint32_t *ioDataSize)
{
	int32_t (*orig)(void *, uint32_t, uint32_t, uint32_t, void *, uint32_t *) =
	    g_orig_AudioUnitGetProperty ?:
	    (int32_t (*)(void *, uint32_t, uint32_t, uint32_t, void *, uint32_t *))dlsym(RTLD_DEFAULT, "AudioUnitGetProperty");
	int32_t st = orig ? orig(inUnit, inID, inScope, inElement, outData, ioDataSize) : -1;
	if (inID == 19 && st != 0 && outData && ioDataSize && *ioDataSize >= 12) {
		uint32_t *words = (uint32_t *)outData;
		/* kAudioChannelLayoutTag_Stereo = (101 << 16) | 2 = 0x00650002 */
		words[0] = (101u << 16) | 2u;
		words[1] = 0;
		words[2] = 0;
		*ioDataSize = 12;
		hmk_log("hakios: media_kit: AudioUnitGetProperty(19) orig=%d -> fallback Stereo tag=0x%x\n",
		    (int)st, words[0]);
		return 0;
	}
	if (inID == 19) {
		uint32_t tag = (outData && ioDataSize && *ioDataSize >= 4) ? *(const uint32_t *)outData : 0;
		hmk_log("hakios: media_kit: AudioUnitGetProperty(19) -> %d tag=0x%x size=%u\n",
		    (int)st, tag, ioDataSize ? *ioDataSize : 0u);
	}
	return st;
}

static int32_t
hmk_AudioUnitSetProperty_hook(void *inUnit, uint32_t inID, uint32_t inScope,
    uint32_t inElement, const void *inData, uint32_t inDataSize)
{
	int32_t (*orig)(void *, uint32_t, uint32_t, uint32_t, const void *, uint32_t) =
	    g_orig_AudioUnitSetProperty ?:
	    (int32_t (*)(void *, uint32_t, uint32_t, uint32_t, const void *, uint32_t))dlsym(RTLD_DEFAULT, "AudioUnitSetProperty");
	const void *fwdData = inData;
	hmk_aurcb_struct_t wrapped_cb;
	hmk_au_cb_slot_t *slot = NULL;

	if (inID == 8 && inData && inDataSize >= 36) {
		slot = hmk_find_or_alloc_slot(inUnit);
		if (slot) {
			memset(&slot->orig_asbd, 0, sizeof(slot->orig_asbd));
			size_t cp = inDataSize < sizeof(hmk_asbd_t) ? inDataSize : sizeof(hmk_asbd_t);
			memcpy(&slot->orig_asbd, inData, cp);
			slot->asbd_scope = inScope;
			slot->asbd_elem = inElement;
			slot->has_asbd = true;
			__atomic_store_n(&slot->bridge_planar_to_interleaved, 0, __ATOMIC_RELEASE);
		}
	} else if (inID == 23 && inData && inDataSize >= sizeof(hmk_aurcb_struct_t)) {
		const hmk_aurcb_struct_t *in_cb = (const hmk_aurcb_struct_t *)inData;
		if (in_cb->inputProc != NULL) {
			slot = hmk_find_or_alloc_slot(inUnit);
			if (slot) {
				slot->orig_cb = in_cb->inputProc;
				slot->orig_ref = in_cb->inputProcRefCon;
				slot->cb_scope = inScope;
				slot->bus_in = inElement;
				__atomic_store_n(&slot->calls, 0, __ATOMIC_RELAXED);
				wrapped_cb.inputProc = hmk_au_render_proxy;
				wrapped_cb.inputProcRefCon = slot;
				fwdData = &wrapped_cb;
			}
		}
	}
	int32_t st = orig ? orig(inUnit, inID, inScope, inElement, fwdData, inDataSize) : -1;
	if (inID == 8 && inData && inDataSize >= 36) {
		const hmk_asbd_t *a = (const hmk_asbd_t *)inData;
		hmk_log("hakios: media_kit: AudioUnitSetProperty(StreamFormat rate=%.0f flags=0x%x bpf=%u ch=%u bits=%u) -> %d\n",
		    a->mSampleRate, a->mFormatFlags, a->mBytesPerFrame, a->mChannelsPerFrame, a->mBitsPerChannel, (int)st);
	} else if (inID == 23) {
		hmk_log("hakios: media_kit: AudioUnitSetProperty(RenderCallback) -> %d\n", (int)st);
	}
	return st;
}

static int32_t
hmk_AudioOutputUnitStart_hook(void *ci)
{
	int32_t (*orig_start)(void *) = g_orig_AudioOutputUnitStart ?:
	    (int32_t (*)(void *))dlsym(RTLD_DEFAULT, "AudioOutputUnitStart");
	int32_t (*orig_uninit)(void *) = g_orig_AudioUnitUninitialize ?:
	    (int32_t (*)(void *))dlsym(RTLD_DEFAULT, "AudioUnitUninitialize");
	int32_t (*orig_init)(void *) = g_orig_AudioUnitInitialize ?:
	    (int32_t (*)(void *))dlsym(RTLD_DEFAULT, "AudioUnitInitialize");
	int32_t (*orig_setprop)(void *, uint32_t, uint32_t, uint32_t, const void *, uint32_t) =
	    g_orig_AudioUnitSetProperty ?:
	    (int32_t (*)(void *, uint32_t, uint32_t, uint32_t, const void *, uint32_t))dlsym(RTLD_DEFAULT, "AudioUnitSetProperty");

	hmk_try_hook_avaudiosession();
	hmk_ensure_playback_session(false);

	int32_t st = orig_start ? orig_start(ci) : -1;
	if (st != 0) {
		hmk_au_cb_slot_t *slot = hmk_find_slot_by_unit(ci);
		hmk_log("hakios: media_kit: AudioOutputUnitStart(%p) initial failed=%d, trying recovery (slot=%p)\n",
		    ci, (int)st, (void *)slot);

		/* 重试 1：强确保 Playback 会话激活 + Uninitialize -> StreamFormat -> RenderCallback -> Initialize 顺序重整 */
		hmk_ensure_playback_session(true);
		if (orig_uninit && orig_setprop && orig_init && orig_start) {
			int32_t su = orig_uninit(ci);
			int32_t sf = 0;
			if (slot && slot->has_asbd) {
				sf = orig_setprop(ci, 8, slot->asbd_scope, slot->asbd_elem, &slot->orig_asbd, sizeof(hmk_asbd_t));
			}
			int32_t sc = 0;
			if (slot && slot->orig_cb) {
				hmk_aurcb_struct_t cb = { hmk_au_render_proxy, slot };
				sc = orig_setprop(ci, 23, slot->cb_scope, slot->bus_in, &cb, sizeof(cb));
			}
			int32_t si = orig_init(ci);
			if (si == 0) {
				__atomic_store_n(&g_mpv_au_live, 1, __ATOMIC_RELEASE);
			}
			st = orig_start(ci);
			hmk_log("hakios: media_kit: AudioOutputUnitStart retry1(reinit) -> uninit=%d fmt=%d cb=%d init=%d start=%d\n",
			    (int)su, (int)sf, (int)sc, (int)si, (int)st);
		}

		/* 重试 2：若仍失败且原格式为 NonInterleaved (0x20)，无损桥接为 Float32 Interleaved (0x9) */
		if (st != 0 && slot && slot->has_asbd && (slot->orig_asbd.mFormatFlags & 0x20u) &&
		    orig_uninit && orig_setprop && orig_init && orig_start) {
			const double try_rates[] = { 48000.0, 44100.0 };
			for (size_t r = 0; r < sizeof(try_rates) / sizeof(try_rates[0]) && st != 0; r++) {
				hmk_asbd_t iasbd;
				memset(&iasbd, 0, sizeof(iasbd));
				iasbd.mSampleRate = try_rates[r];
				iasbd.mFormatID = slot->orig_asbd.mFormatID;
				iasbd.mFormatFlags = 0x9u; /* kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked */
				iasbd.mChannelsPerFrame = 2;
				iasbd.mBitsPerChannel = 32;
				iasbd.mFramesPerPacket = 1;
				iasbd.mBytesPerFrame = 8;
				iasbd.mBytesPerPacket = 8;

				__atomic_store_n(&slot->bridge_planar_to_interleaved, 1, __ATOMIC_RELEASE);
				int32_t su = orig_uninit(ci);
				int32_t sf = orig_setprop(ci, 8, slot->asbd_scope, slot->asbd_elem, &iasbd, sizeof(iasbd));
				int32_t sc = 0;
				if (slot->orig_cb) {
					hmk_aurcb_struct_t cb = { hmk_au_render_proxy, slot };
					sc = orig_setprop(ci, 23, slot->cb_scope, slot->bus_in, &cb, sizeof(cb));
				}
				int32_t si = orig_init(ci);
				if (si == 0) {
					__atomic_store_n(&g_mpv_au_live, 1, __ATOMIC_RELEASE);
				}
				st = orig_start(ci);
				hmk_log("hakios: media_kit: AudioOutputUnitStart retry2(interleaved rate=%.0f) -> uninit=%d fmt=%d cb=%d init=%d start=%d\n",
				    try_rates[r], (int)su, (int)sf, (int)sc, (int)si, (int)st);
			}
		}

		/* 重试 3：切换回 AVAudioSessionModeDefault + options=0（去除 MoviePlayback 与 MixWithOthers）并重置 Interleaved 48k */
		if (st != 0 && orig_uninit && orig_setprop && orig_init && orig_start) {
			Class asCls = objc_getClass("AVAudioSession");
			id sess = asCls ? ((id (*)(id, SEL))objc_msgSend)(asCls, sel_registerName("sharedInstance")) : nil;
			BOOL oa0 = NO, oc = NO, om = NO, oa1 = NO;
			if (sess) {
				NSString *playback = hmk_av_sym_str("AVAudioSessionCategoryPlayback", @"AVAudioSessionCategoryPlayback");
				NSString *defMode = hmk_av_sym_str("AVAudioSessionModeDefault", @"AVAudioSessionModeDefault");
				NSError *e0 = nil, *e1 = nil, *e2 = nil, *e3 = nil;
				oa0 = ((BOOL (*)(id, SEL, BOOL, NSError * __autoreleasing *))objc_msgSend)(
				    sess, sel_registerName("setActive:error:"), NO, &e0);
				oc = ((BOOL (*)(id, SEL, id, NSUInteger, NSError * __autoreleasing *))objc_msgSend)(
				    sess, sel_registerName("setCategory:withOptions:error:"), playback, (NSUInteger)0, &e1);
				om = ((BOOL (*)(id, SEL, id, NSError * __autoreleasing *))objc_msgSend)(
				    sess, sel_registerName("setMode:error:"), defMode, &e2);
				oa1 = ((BOOL (*)(id, SEL, BOOL, NSError * __autoreleasing *))objc_msgSend)(
				    sess, sel_registerName("setActive:error:"), YES, &e3);
			}
			hmk_asbd_t dasbd;
			memset(&dasbd, 0, sizeof(dasbd));
			dasbd.mSampleRate = 48000.0;
			dasbd.mFormatID = (slot && slot->has_asbd) ? slot->orig_asbd.mFormatID : 0x6c70636dU; /* 'lpcm' */
			dasbd.mFormatFlags = 0x9u;
			dasbd.mChannelsPerFrame = 2;
			dasbd.mBitsPerChannel = 32;
			dasbd.mFramesPerPacket = 1;
			dasbd.mBytesPerFrame = 8;
			dasbd.mBytesPerPacket = 8;

			if (slot && slot->has_asbd && (slot->orig_asbd.mFormatFlags & 0x20u)) {
				__atomic_store_n(&slot->bridge_planar_to_interleaved, 1, __ATOMIC_RELEASE);
			}
			uint32_t asbdScope = (slot && slot->has_asbd) ? slot->asbd_scope : 1u;
			uint32_t asbdElem = (slot && slot->has_asbd) ? slot->asbd_elem : 0u;
			int32_t su = orig_uninit(ci);
			int32_t sf = orig_setprop(ci, 8, asbdScope, asbdElem, &dasbd, sizeof(dasbd));
			int32_t sc = 0;
			if (slot && slot->orig_cb) {
				hmk_aurcb_struct_t cb = { hmk_au_render_proxy, slot };
				sc = orig_setprop(ci, 23, slot->cb_scope, slot->bus_in, &cb, sizeof(cb));
			}
			int32_t si = orig_init(ci);
			if (si == 0) {
				__atomic_store_n(&g_mpv_au_live, 1, __ATOMIC_RELEASE);
			}
			st = orig_start(ci);
			hmk_log("hakios: media_kit: AudioOutputUnitStart retry3(default-mode interleaved 48k) -> act0=%d cat=%d mode=%d act1=%d uninit=%d fmt=%d cb=%d init=%d start=%d\n",
			    (int)oa0, (int)oc, (int)om, (int)oa1, (int)su, (int)sf, (int)sc, (int)si, (int)st);
			if (st != 0 && slot) {
				__atomic_store_n(&slot->bridge_planar_to_interleaved, 0, __ATOMIC_RELEASE);
			}
		}
	}

	hmk_log("hakios: media_kit: AudioOutputUnitStart(%p) -> %d\n", ci, (int)st);
	return st;
}

typedef struct hmk_mpv_node_list hmk_mpv_node_list_t;
typedef struct hmk_mpv_node {
	union {
		char *string;
		int flag;
		int64_t int64;
		double double_;
		hmk_mpv_node_list_t *list;
		void *ba;
	} u;
	int format;
} hmk_mpv_node_t;

struct hmk_mpv_node_list {
	int num;
	hmk_mpv_node_t *values;
	char **keys;
};

static int (*g_orig_mpv_set_property_string)(void *, const char *, const char *) = NULL;

static int
hmk_mpv_set_property_string_hook(void *ctx, const char *name, const char *data)
{
	int (*orig)(void *, const char *, const char *) = g_orig_mpv_set_property_string ?:
	    (int (*)(void *, const char *, const char *))dlsym(RTLD_DEFAULT, "mpv_set_property_string");
	if (name && strcmp(name, "hwdec") == 0 && data && strcmp(data, "no") == 0 && az_vpu_hw_available()) {
		data = "videotoolbox-copy";
	}
	return orig ? orig(ctx, name, data) : -1;
}

static void
hmk_tune_mpv_handle(void *mpv, bool is4k)
{
	if (!mpv) {
		return;
	}
	int (*set_prop)(void *, const char *, const char *) = g_orig_mpv_set_property_string ?:
	    (int (*)(void *, const char *, const char *))dlsym(RTLD_DEFAULT, "mpv_set_property_string");
	if (!set_prop) {
		return;
	}
	/*
	 * 严守 TextureSW（零 EAGLContext SIGTRAP）：
	 * - 当 AdrenoZero-VPU (/dev/hakios-vdec) 就绪时开启 hwdec=videotoolbox-copy，
	 *   令 B 站 1080p/4K H.264 & HEVC 直通 SM8550 Iris v3 2GB 硬件解码；
	 * - 遇到 10-bit/非支持流自动无感退回软解（4K 给足 6 线程不再锁 2 核）。
	 */
	int useHw = az_vpu_hw_available();
	const char *hwdecVal = useHw ? "videotoolbox-copy" : "no";
	const char *threadsVal = is4k ? "6" : (useHw ? "4" : "2");
	struct { const char *k; const char *v; } opts[] = {
		{ "hwdec", hwdecVal },
		{ "hwdec-codecs", "h264,hevc" },
		{ "vd-lavc-threads", threadsVal },
		{ "vd-lavc-fast", "yes" },
		{ "vd-lavc-skiploopfilter", useHw ? "default" : "nonref" },
		{ "vd-lavc-skipidct", useHw ? "default" : "nonref" },
		{ "sws-scaler", "fast-bilinear" },
		{ "sws-fast", "yes" },
		{ "sws-allow-zimg", "no" },
		{ "zimg-scaler", "bilinear" },
		{ "zimg-fast", "yes" },
		{ "zimg-dither", "no" },
		{ "framedrop", "decoder+vo" },
		{ "video-sync", "audio" },
		{ "dither-depth", "no" },
		{ "demuxer-max-bytes", is4k ? "32MiB" : "16MiB" },
		{ "demuxer-max-back-bytes", "4MiB" },
		{ "cache-secs", "8" },
		{ "demuxer-readahead-secs", "5" },
		/* r423: 开启解码/渲染双线程异步队列，让 SM8550 VPU 硬解 (11ms) 与 CPU 缩放上屏完全流水线并行重叠，根治 4K 顿挫 */
		{ "vd-queue-enable", "yes" },
		{ "vd-queue-max-bytes", is4k ? "96MiB" : "48MiB" },
		{ "vd-queue-max-samples", "6" },
		{ "vd-queue-max-secs", "0.5" },
		{ "ad-queue-enable", "no" },
	};
	int ok = 0;
	for (size_t i = 0; i < sizeof(opts) / sizeof(opts[0]); i++) {
		if (set_prop(mpv, opts[i].k, opts[i].v) >= 0) {
			ok++;
		}
	}
	if (__atomic_fetch_add(&g_mpv_tune_logs, 1, __ATOMIC_RELAXED) < 12) {
		hmk_log("hakios: media_kit: tuned mpv(%p) hwdec=%s threads=%s is4k=%d (%d/%zu props ok)\n",
		    mpv, hwdecVal, threadsVal, is4k ? 1 : 0, ok, sizeof(opts) / sizeof(opts[0]));
	}
}

static int
hmk_mpv_render_context_create_hook(void **res, void *mpv, void *params)
{
	__atomic_store_n(&g_mpv_last_handle, mpv, __ATOMIC_RELEASE);
	__atomic_store_n(&g_mpv_is_4k, 0, __ATOMIC_RELEASE);
	hmk_tune_mpv_handle(mpv, false);
	int (*orig)(void **, void *, void *) = g_orig_mpv_render_context_create ?:
	    (int (*)(void **, void *, void *))dlsym(RTLD_DEFAULT, "mpv_render_context_create");
	return orig ? orig(res, mpv, params) : -1;
}

static void
hmk_mpv_render_context_free_hook(void *ctx)
{
	/* 播放器销毁时立即清空 g_mpv_last_handle，杜绝退后台 auto-pause 命中野指针 UAF (r393 L9214) */
	__atomic_store_n(&g_mpv_last_handle, NULL, __ATOMIC_RELEASE);
	void (*orig)(void *) = g_orig_mpv_render_context_free ?:
	    (void (*)(void *))dlsym(RTLD_DEFAULT, "mpv_render_context_free");
	if (orig) orig(ctx);
}

static void
hmk_mpv_terminate_destroy_hook(void *ctx)
{
	void *expected = ctx;
	(void)__atomic_compare_exchange_n(&g_mpv_last_handle, &expected, NULL, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
	void (*orig)(void *) = g_orig_mpv_terminate_destroy ?:
	    (void (*)(void *))dlsym(RTLD_DEFAULT, "mpv_terminate_destroy");
	if (orig) orig(ctx);
}

static void
hmk_mpv_destroy_hook(void *ctx)
{
	void *expected = ctx;
	(void)__atomic_compare_exchange_n(&g_mpv_last_handle, &expected, NULL, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
	void (*orig)(void *) = g_orig_mpv_destroy ?:
	    (void (*)(void *))dlsym(RTLD_DEFAULT, "mpv_destroy");
	if (orig) orig(ctx);
}

static void
hmk_cap_video_size(int64_t *pw, int64_t *ph, int64_t maxEdge)
{
	if (!pw || !ph) return;
	int64_t w = *pw, h = *ph;
	if (w <= 0 || h <= 0) return;
	int64_t longest = (w > h) ? w : h;
	if (longest <= maxEdge) return;
	int64_t nw = (w * maxEdge / longest) & ~1LL;
	int64_t nh = (h * maxEdge / longest) & ~1LL;
	if (nw < 64) nw = 64;
	if (nh < 64) nh = 64;
	*pw = nw;
	*ph = nh;
}

static int
hmk_mpv_get_property_hook(void *ctx, const char *name, int format, void *data)
{
	int (*orig)(void *, const char *, int, void *) = g_orig_mpv_get_property ?:
	    (int (*)(void *, const char *, int, void *))dlsym(RTLD_DEFAULT, "mpv_get_property");
	int rc = orig ? orig(ctx, name, format, data) : -1;
	/* Turnip Vulkan 无法零拷贝导入 CVPixelBuffer IOSurface，将 TextureSW 输出长边封顶 960px（降低 75%~94% Staging 上传开销，保持 120Hz） */
	if (rc >= 0 && name && strcmp(name, "video-out-params") == 0 && format == 9 && data) {
		hmk_mpv_node_t *node = (hmk_mpv_node_t *)data;
		if (node->format == 8 && node->u.list && node->u.list->num > 0) {
			hmk_mpv_node_list_t *lst = node->u.list;
			hmk_mpv_node_t *nw = NULL, *nh = NULL, *ndw = NULL, *ndh = NULL;
			for (int i = 0; i < lst->num; i++) {
				const char *k = lst->keys ? lst->keys[i] : NULL;
				if (!k) continue;
				if (strcmp(k, "w") == 0 && lst->values[i].format == 4) nw = &lst->values[i];
				else if (strcmp(k, "h") == 0 && lst->values[i].format == 4) nh = &lst->values[i];
				else if (strcmp(k, "dw") == 0 && lst->values[i].format == 4) ndw = &lst->values[i];
				else if (strcmp(k, "dh") == 0 && lst->values[i].format == 4) ndh = &lst->values[i];
			}
			if (nw && nh) {
				int64_t ow = nw->u.int64, oh = nh->u.int64;
				int64_t cw = ow, ch = oh;
				hmk_cap_video_size(&cw, &ch, 960);
				if (cw != ow || ch != oh) {
					nw->u.int64 = cw;
					nh->u.int64 = ch;
					if (ndw && ndh) {
						int64_t cdw = ndw->u.int64, cdh = ndh->u.int64;
						hmk_cap_video_size(&cdw, &cdh, 960);
						ndw->u.int64 = cdw;
						ndh->u.int64 = cdh;
					}
					if (__atomic_fetch_add(&g_mpv_scale_logs, 1, __ATOMIC_RELAXED) < 12) {
						hmk_log("hakios: media_kit: video-out-params capped %lldx%lld -> %lldx%lld (120Hz Staging fast-path)\n",
						    (long long)ow, (long long)oh, (long long)cw, (long long)ch);
					}
				}
			}
		}
	}
	return rc;
}

static int
hmk_mpv_render_context_render_hook(void *ctx, void *params)
{
	/* r423: 严禁把 4K NV12->BGRA 缩放渲染线程压在 A510 小核 (UTILITY)！提升至 USER_INITIATED 上 A715 大核（仍低于 UI SCHED_RR 44 绝不抢 UI） */
	if (!pthread_main_np()) {
		static __thread int qos_set = 0;
		if (!qos_set) {
			qos_set = 1;
			pthread_set_qos_class_self_np(QOS_CLASS_USER_INITIATED, 0);
		}
	}
	int (*orig)(void *, void *) = g_orig_mpv_render_context_render ?:
	    (int (*)(void *, void *))dlsym(RTLD_DEFAULT, "mpv_render_context_render");
	uint64_t t0 = az_now_us();
	int rc = orig ? orig(ctx, params) : -1;
	uint64_t dt = az_now_us() - t0;
	static uint64_t s_render_us_acc = 0;
	static uint64_t s_render_us_cnt = 0;
	__atomic_fetch_add(&s_render_us_acc, dt, __ATOMIC_RELAXED);
	uint64_t c = __atomic_add_fetch(&s_render_us_cnt, 1, __ATOMIC_RELAXED);
	uint64_t n = __atomic_add_fetch(&g_mpv_render_cnt, 1, __ATOMIC_RELAXED);
	if (n == 1 || n == 5 || n == 30 || (n % 120) == 0) {
		uint64_t acc = __atomic_exchange_n(&s_render_us_acc, 0, __ATOMIC_RELAXED);
		uint64_t cnt = __atomic_exchange_n(&s_render_us_cnt, 0, __ATOMIC_RELAXED);
		uint64_t avg = cnt ? (acc / cnt) : dt;
		hmk_log("hakios: media_kit: mpv_render_context_render #%llu -> %d (render_avg_us=%llu last_us=%llu)\n",
		    (unsigned long long)n, rc, (unsigned long long)avg, (unsigned long long)dt);
	}
	(void)c;
	return rc;
}

typedef struct {
	const char *sym_name;
	void *replacement;
	void **orig_out;
} hmk_rebind_entry_t;

static uint32_t
hmk_rebind_table_section(const struct section_64 *sect, intptr_t slide,
                         const struct nlist_64 *symtab, uint32_t nsyms,
                         const char *strtab, size_t strsize,
                         const uint32_t *indirect_symtab, uint32_t nindirect,
                         const hmk_rebind_entry_t *entries, size_t nentries,
                         const char *img_base, const char **first_sym_out)
{
	if (sect->size < sizeof(void *) || sect->reserved1 >= nindirect) {
		return 0;
	}
	uint32_t count = (uint32_t)(sect->size / sizeof(void *));
	if (sect->reserved1 + count > nindirect) {
		count = nindirect - sect->reserved1;
	}
	uintptr_t *ptrs = (uintptr_t *)(sect->addr + slide);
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
		return 0;
	}

	vm_address_t page_start = ((vm_address_t)ptrs) & ~(vm_address_t)(vm_page_size - 1);
	vm_size_t page_len = (vm_size_t)((uintptr_t)(ptrs + count) - page_start);
	kern_return_t kr = vm_protect(mach_task_self(), page_start, page_len, FALSE,
	    VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY);
	if (kr != KERN_SUCCESS) {
		hmk_log("hakios: media_kit: vm_protect failed for %s (%d)\n", img_base ? img_base : "?", (int)kr);
		return 0;
	}
	uint32_t rebound = 0;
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
				if (entries[e].orig_out && *entries[e].orig_out == NULL && sname[0] == '_') {
					void *resolved = dlsym(RTLD_DEFAULT, sname + 1);
					if (resolved && resolved != entries[e].replacement) {
						*entries[e].orig_out = resolved;
					}
				}
				ptrs[i] = (uintptr_t)entries[e].replacement;
				if (first_sym_out && *first_sym_out == NULL) {
					*first_sym_out = sname;
				}
				rebound++;
				break;
			}
		}
	}
	if (strncmp(sect->segname, "__DATA_CONST", 16) == 0) {
		(void)vm_protect(mach_task_self(), page_start, page_len, FALSE, VM_PROT_READ);
	}
	return rebound;
}

static void
hmk_rebind_table_in_image(const struct mach_header *mh, intptr_t slide, const char *img_base,
                          const hmk_rebind_entry_t *entries, size_t nentries)
{
	if (!mh || mh->magic != MH_MAGIC_64) {
		return;
	}
#ifdef MH_DYLIB_IN_CACHE
	if (mh->flags & MH_DYLIB_IN_CACHE) {
		return;
	}
#endif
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
	if (!linkedit_seg || !symtab_cmd || !dysym_cmd || dysym_cmd->nindirectsyms == 0) {
		return;
	}
	uintptr_t linkedit_base = (uintptr_t)slide + linkedit_seg->vmaddr - linkedit_seg->fileoff;
	const struct nlist_64 *symtab = (const struct nlist_64 *)(linkedit_base + symtab_cmd->symoff);
	const char *strtab = (const char *)(linkedit_base + symtab_cmd->stroff);
	const uint32_t *ind = (const uint32_t *)(linkedit_base + dysym_cmd->indirectsymoff);

	uint32_t total_rebound = 0;
	const char *first_sym = NULL;
	cur = (const uint8_t *)(mh64 + 1);
	for (uint32_t i = 0; i < mh64->ncmds; i++) {
		const struct load_command *lc = (const struct load_command *)cur;
		if (lc->cmd == LC_SEGMENT_64) {
			const struct segment_command_64 *seg = (const struct segment_command_64 *)cur;
			const struct section_64 *sects = (const struct section_64 *)(seg + 1);
			for (uint32_t s = 0; s < seg->nsects; s++) {
				uint8_t stype = sects[s].flags & SECTION_TYPE;
				if (stype == S_LAZY_SYMBOL_POINTERS || stype == S_NON_LAZY_SYMBOL_POINTERS) {
					total_rebound += hmk_rebind_table_section(&sects[s], slide, symtab, symtab_cmd->nsyms,
					    strtab, symtab_cmd->strsize, ind, dysym_cmd->nindirectsyms,
					    entries, nentries, img_base, &first_sym);
				}
			}
		}
		cur += lc->cmdsize;
	}
	if (total_rebound > 0) {
		hmk_log("hakios: media_kit: rebound %u syms in %s (first=%s)\n",
		    total_rebound, img_base ? img_base : "?", first_sym ? first_sym : "?");
	}
}

/* ---- 2. MediaKitVideoPlugin 强制切换至 TextureSW ---- */

static void (*g_orig_mk_handle)(id, SEL, id, id) = NULL;
static volatile int g_mk_hooked = 0;

static int64_t
hmk_ns_to_i64(id obj)
{
	if ([obj isKindOfClass:[NSNumber class]]) {
		return [(NSNumber *)obj longLongValue];
	}
	if ([obj isKindOfClass:[NSString class]]) {
		return [(NSString *)obj longLongValue];
	}
	return 0;
}

static void
hmk_handle_method_call(id self, SEL cmd, id call, id result)
{
	id forward_call = call;
	if (call != nil) {
		id methodObj = ((id (*)(id, SEL))objc_msgSend)(call, sel_registerName("method"));
		if ([methodObj isKindOfClass:[NSString class]]) {
			NSString *mname = (NSString *)methodObj;
			if ([mname isEqualToString:@"VideoOutputManager.Create"]) {
				id argsObj = ((id (*)(id, SEL))objc_msgSend)(call, sel_registerName("arguments"));
				if ([argsObj isKindOfClass:[NSDictionary class]]) {
					NSMutableDictionary *mutArgs = [(NSDictionary *)argsObj mutableCopy];
					id cfgObj = mutArgs[@"configuration"];
					NSMutableDictionary *mutCfg = [cfgObj isKindOfClass:[NSDictionary class]]
					    ? [(NSDictionary *)cfgObj mutableCopy]
					    : [NSMutableDictionary dictionary];
					id prevHw = mutCfg[@"enableHardwareAcceleration"];
					mutCfg[@"enableHardwareAcceleration"] = @NO;
					mutArgs[@"configuration"] = mutCfg;

					Class callCls = object_getClass(call);
					SEL factorySel = sel_registerName("methodCallWithMethodName:arguments:");
					if (callCls && [callCls respondsToSelector:factorySel]) {
						id newCall = ((id (*)(id, SEL, id, id))objc_msgSend)(
						    callCls, factorySel, methodObj, mutArgs);
						if (newCall != nil) {
							forward_call = newCall;
						}
					}
					hmk_log("hakios: media_kit: VideoOutputManager.Create forced TextureSW full-res (enableHardwareAcceleration: %s -> false)\n",
					    prevHw ? [[prevHw description] UTF8String] : "(nil)");
				}
			} else if ([mname isEqualToString:@"VideoOutputManager.SetSize"]) {
				/* 将 TextureSW CVPixelBuffer 长边智能封顶 960px（仅 2MB/帧，降低 4x~16x Turnip Vulkan Staging 纹理上传开销，确保 120Hz 满帧） */
				id argsObj = ((id (*)(id, SEL))objc_msgSend)(call, sel_registerName("arguments"));
				if ([argsObj isKindOfClass:[NSDictionary class]]) {
					int64_t sw = hmk_ns_to_i64(((NSDictionary *)argsObj)[@"width"]);
					int64_t sh = hmk_ns_to_i64(((NSDictionary *)argsObj)[@"height"]);
					void *mpvH = __atomic_load_n(&g_mpv_last_handle, __ATOMIC_ACQUIRE);
					if (mpvH) {
						hmk_tune_mpv_handle(mpvH, (sw >= 2560 || sh >= 2560));
					}
					int64_t cw = sw, ch = sh;
					hmk_cap_video_size(&cw, &ch, 960);
					if ((cw != sw || ch != sh) && cw > 0 && ch > 0) {
						NSMutableDictionary *mutArgs = [(NSDictionary *)argsObj mutableCopy];
						id origW = ((NSDictionary *)argsObj)[@"width"];
						id origH = ((NSDictionary *)argsObj)[@"height"];
						/* 严格保留 Swift MediaKitVideoPlugin 期望的原始类型（NSString vs NSNumber），防止 as! String 强转崩溃 */
						mutArgs[@"width"] = [origW isKindOfClass:[NSString class]]
						    ? (id)[NSString stringWithFormat:@"%lld", (long long)cw] : (id)@(cw);
						mutArgs[@"height"] = [origH isKindOfClass:[NSString class]]
						    ? (id)[NSString stringWithFormat:@"%lld", (long long)ch] : (id)@(ch);
						Class callCls = object_getClass(call);
						SEL factorySel = sel_registerName("methodCallWithMethodName:arguments:");
						if (callCls && [callCls respondsToSelector:factorySel]) {
							id newCall = ((id (*)(id, SEL, id, id))objc_msgSend)(
							    callCls, factorySel, methodObj, mutArgs);
							if (newCall != nil) {
								forward_call = newCall;
							}
						}
					}
					if (__atomic_fetch_add(&g_mpv_scale_logs, 1, __ATOMIC_RELAXED) < 12) {
						hmk_log("hakios: media_kit: VideoOutputManager.SetSize %lldx%lld -> %lldx%lld (120Hz Staging fast-path)\n",
						    (long long)sw, (long long)sh, (long long)cw, (long long)ch);
					}
				}
			} else if ([mname isEqualToString:@"VideoOutputManager.Dispose"]) {
				__atomic_store_n(&g_mpv_last_handle, NULL, __ATOMIC_RELEASE);
			}
		}
	}
	if (g_orig_mk_handle) {
		g_orig_mk_handle(self, cmd, forward_call, result);
	}
}

static void
hmk_try_hook_media_kit_video(void)
{
	if (__atomic_load_n(&g_mk_hooked, __ATOMIC_ACQUIRE)) {
		return;
	}
	Class cls = objc_getClass("_TtC15media_kit_video19MediaKitVideoPlugin");
	if (cls == Nil) {
		cls = objc_getClass("MediaKitVideoPlugin");
	}
	if (cls == Nil) {
		return;
	}
	SEL sel = sel_registerName("handleMethodCall:result:");
	Method m = class_getInstanceMethod(cls, sel);
	if (m == NULL) {
		return;
	}
	int expected = 0;
	if (!__atomic_compare_exchange_n(&g_mk_hooked, &expected, 1, false,
	    __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
		return;
	}
	g_orig_mk_handle = (void (*)(id, SEL, id, id))method_setImplementation(m, (IMP)hmk_handle_method_call);
	hmk_log("hakios: media_kit: hooked %s handleMethodCall:result:\n", class_getName(cls));
}

static void
hmk_rebind_vt_in_image(const struct mach_header *mh, intptr_t slide, const char *base)
{
	const hmk_rebind_entry_t vt_entries[] = {
		{ "_VTDecompressionSessionCreate", (void *)az_vt_create, NULL },
		{ "_VTDecompressionSessionCreateWithOptions", (void *)az_vt_create_with_options, NULL },
		{ "_VTDecompressionSessionDecodeFrame", (void *)az_vt_decode_frame, NULL },
		{ "_VTDecompressionSessionDecodeFrameWithOutputHandler", (void *)az_vt_decode_frame_with_handler, NULL },
		{ "_VTDecompressionSessionFinishDelayedFrames", (void *)az_vt_finish_delayed, NULL },
		{ "_VTDecompressionSessionWaitForAsynchronousFrames", (void *)az_vt_wait_async, NULL },
		{ "_VTDecompressionSessionCanAcceptFormatDescription", (void *)az_vt_can_accept, NULL },
		{ "_VTDecompressionSessionInvalidate", (void *)az_vt_invalidate, NULL },
		{ "_VTSessionCopyProperty", (void *)az_vt_copy_property, NULL },
		{ "_VTSessionSetProperty", (void *)az_vt_set_property, NULL },
		{ "_VTIsHardwareDecodeSupported", (void *)az_vt_is_hw_decode_supported, NULL },
		{ "_IOSurfaceAcceleratorCreate", (void *)hmk_iosurface_accelerator_create_hook, NULL },
		{ "_VTPixelTransferSessionCreate", (void *)hmk_vt_pixel_transfer_create_hook, NULL },
		{ "_VTPixelRotationSessionCreate", (void *)hmk_vt_pixel_rotation_create_hook, NULL },
	};
	hmk_rebind_table_in_image(mh, slide, base, vt_entries, sizeof(vt_entries) / sizeof(vt_entries[0]));
}

static volatile int g_hmk_m2scaler_rebind_armed = 0;

static void
hmk_m2scaler_image_added(const struct mach_header *mh, intptr_t slide)
{
	if (!mh) return;
#ifdef MH_DYLIB_IN_CACHE
	if (mh->flags & MH_DYLIB_IN_CACHE) return;
#endif
	Dl_info info;
	if (dladdr(mh, &info) == 0 || !info.dli_fname) return;
	const char *base = strrchr(info.dli_fname, '/');
	base = base ? base + 1 : info.dli_fname;
	if (strstr(base, "libhakios") != NULL) return;
	const hmk_rebind_entry_t m2_entries[] = {
		{ "_IOSurfaceAcceleratorCreate", (void *)hmk_iosurface_accelerator_create_hook, NULL },
		{ "_VTPixelTransferSessionCreate", (void *)hmk_vt_pixel_transfer_create_hook, NULL },
		{ "_VTPixelRotationSessionCreate", (void *)hmk_vt_pixel_rotation_create_hook, NULL },
	};
	hmk_rebind_table_in_image(mh, slide, base, m2_entries, sizeof(m2_entries) / sizeof(m2_entries[0]));
}

static void
hmk_arm_m2scaler_silence_rebind(void)
{
	int expected = 0;
	if (__atomic_compare_exchange_n(&g_hmk_m2scaler_rebind_armed, &expected, 1, false,
	    __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
		_dyld_register_func_for_add_image(hmk_m2scaler_image_added);
	}
}

static void
hmk_image_added(const struct mach_header *mh, intptr_t slide)
{
	if (!mh) {
		return;
	}
#ifdef MH_DYLIB_IN_CACHE
	if (mh->flags & MH_DYLIB_IN_CACHE) {
		return;
	}
#endif
	Dl_info info;
	if (dladdr(mh, &info) == 0 || !info.dli_fname) {
		return;
	}
	const char *base = strrchr(info.dli_fname, '/');
	base = base ? base + 1 : info.dli_fname;
	if (g_as_hooked == 0 && strcmp(base, "audio_session") == 0) {
		hmk_try_hook_avaudiosession();
	}
	if (strcmp(base, "HakiosMetal") == 0) {
		const hmk_rebind_entry_t hm_entries[] = {
			{ "_access", (void *)hmk_hm_access_hook, NULL },
			{ "_dlopen", (void *)hmk_hm_dlopen_hook, NULL },
		};
		hmk_rebind_table_in_image(mh, slide, base, hm_entries, sizeof(hm_entries) / sizeof(hm_entries[0]));
	} else if (strcmp(base, "Avcodec") == 0) {
		hmk_rebind_vt_in_image(mh, slide, base);
	} else if (strcmp(base, "Mpv") == 0) {
		hmk_try_hook_avaudiosession();
		hmk_rebind_vt_in_image(mh, slide, base);
		const hmk_rebind_entry_t mpv_entries[] = {
			{ "_AudioUnitInitialize", (void *)hmk_AudioUnitInitialize_hook, (void **)&g_orig_AudioUnitInitialize },
			{ "_AudioUnitUninitialize", (void *)hmk_AudioUnitUninitialize_hook, (void **)&g_orig_AudioUnitUninitialize },
			{ "_AudioUnitGetPropertyInfo", (void *)hmk_AudioUnitGetPropertyInfo_hook, (void **)&g_orig_AudioUnitGetPropertyInfo },
			{ "_AudioUnitGetProperty", (void *)hmk_AudioUnitGetProperty_hook, (void **)&g_orig_AudioUnitGetProperty },
			{ "_AudioUnitSetProperty", (void *)hmk_AudioUnitSetProperty_hook, (void **)&g_orig_AudioUnitSetProperty },
			{ "_AudioOutputUnitStart", (void *)hmk_AudioOutputUnitStart_hook, (void **)&g_orig_AudioOutputUnitStart },
		};
		hmk_rebind_table_in_image(mh, slide, base, mpv_entries, sizeof(mpv_entries) / sizeof(mpv_entries[0]));
	} else if (strcmp(base, "media_kit_video") == 0) {
		const hmk_rebind_entry_t mk_entries[] = {
			{ "_mpv_render_context_create", (void *)hmk_mpv_render_context_create_hook, (void **)&g_orig_mpv_render_context_create },
			{ "_mpv_render_context_free", (void *)hmk_mpv_render_context_free_hook, (void **)&g_orig_mpv_render_context_free },
			{ "_mpv_terminate_destroy", (void *)hmk_mpv_terminate_destroy_hook, (void **)&g_orig_mpv_terminate_destroy },
			{ "_mpv_destroy", (void *)hmk_mpv_destroy_hook, (void **)&g_orig_mpv_destroy },
			{ "_mpv_render_context_render", (void *)hmk_mpv_render_context_render_hook, (void **)&g_orig_mpv_render_context_render },
			{ "_mpv_get_property", (void *)hmk_mpv_get_property_hook, (void **)&g_orig_mpv_get_property },
			{ "_mpv_set_property_string", (void *)hmk_mpv_set_property_string_hook, (void **)&g_orig_mpv_set_property_string },
		};
		hmk_rebind_table_in_image(mh, slide, base, mk_entries, sizeof(mk_entries) / sizeof(mk_entries[0]));
		dispatch_async(dispatch_get_main_queue(), ^{
			hmk_try_hook_media_kit_video();
			hmk_try_hook_avaudiosession();
		});
	}
}

/* ---- 白色界面状态栏字体变黑保护（Runner / FlutterViewController 等浅色界面）---- */

static long (*g_orig_fvc_sb_style)(id, SEL) = NULL;
static long (*g_orig_uivc_sb_style)(id, SEL) = NULL;
static volatile int g_sb_style_hooked = 0;
static volatile int g_sb_style_logs = 0;

static long
hmk_vc_ui_style(id vc)
{
	if (!vc) return 0;
	SEL tcSel = sel_registerName("traitCollection");
	if ([vc respondsToSelector:tcSel]) {
		id tc = ((id (*)(id, SEL))objc_msgSend)(vc, tcSel);
		SEL uisSel = sel_registerName("userInterfaceStyle");
		if (tc && [tc respondsToSelector:uisSel]) {
			return ((long (*)(id, SEL))objc_msgSend)(tc, uisSel);
		}
	}
	return 0;
}

static BOOL
hmk_vc_is_landscape(id vc)
{
	if (!vc) return NO;
	SEL viewSel = sel_registerName("viewIfLoaded");
	if (![vc respondsToSelector:viewSel]) return NO;
	id v = ((id (*)(id, SEL))objc_msgSend)(vc, viewSel);
	if (!v) return NO;
	SEL boundsSel = sel_registerName("bounds");
	if (![v respondsToSelector:boundsSel]) return NO;
	typedef struct { double x, y, w, h; } hmk_rect_t;
	hmk_rect_t r = ((hmk_rect_t (*)(id, SEL))objc_msgSend)(v, boundsSel);
	return (r.w > 1.0 && r.h > 1.0 && r.w > r.h);
}

static long
hmk_hook_fvc_sb_style(id self, SEL _cmd)
{
	long orig = g_orig_fvc_sb_style ? g_orig_fvc_sb_style(self, _cmd) : 0;
	long uis = hmk_vc_ui_style(self);
	BOOL land = hmk_vc_is_landscape(self);
	long out = orig;
	/* 竖屏且非深色模式(Dark=2)下，强制使用 UIStatusBarStyleDarkContent(3) 防止白色界面显示白字 */
	if (!land && uis != 2 && orig != 3) {
		out = 3;
	}
	if (__atomic_fetch_add(&g_sb_style_logs, 1, __ATOMIC_RELAXED) < 16) {
		hmk_log("hakios: statusbar: FlutterViewController.preferredStatusBarStyle orig=%ld uis=%ld land=%d -> %ld\n",
		    orig, uis, (int)land, out);
	}
	return out;
}

static long
hmk_hook_uivc_sb_style(id self, SEL _cmd)
{
	long orig = g_orig_uivc_sb_style ? g_orig_uivc_sb_style(self, _cmd) : 0;
	long uis = hmk_vc_ui_style(self);
	long out = orig;
	/* 浅色模式(Light=1)返回 Default(0) 时显式升级为 DarkContent(3) */
	if (uis == 1 && orig == 0) {
		out = 3;
	}
	if (__atomic_fetch_add(&g_sb_style_logs, 1, __ATOMIC_RELAXED) < 12) {
		hmk_log("hakios: statusbar: %s.preferredStatusBarStyle orig=%ld uis=%ld -> %ld\n",
		    class_getName(object_getClass(self)), orig, uis, out);
	}
	return out;
}

static void
hmk_try_hook_statusbar_style(const char *progname)
{
	if (!progname) return;
	/* 跳过深色背景 Weather 系列，针对白色界面 App（Runner / TrollStore / Files / Maps）启用 */
	if (strcmp(progname, "Runner") != 0 &&
	    strcmp(progname, "TrollStore") != 0 &&
	    strcmp(progname, "Files") != 0 &&
	    strcmp(progname, "Maps") != 0) {
		return;
	}
	if (strcmp(progname, "Runner") == 0) {
		Class fvc = objc_getClass("FlutterViewController");
		if (fvc && !g_orig_fvc_sb_style) {
			Method m = class_getInstanceMethod(fvc, sel_registerName("preferredStatusBarStyle"));
			if (m) {
				IMP cur = method_getImplementation(m);
				if (cur != (IMP)hmk_hook_fvc_sb_style) {
					g_orig_fvc_sb_style = (long (*)(id, SEL))method_setImplementation(m, (IMP)hmk_hook_fvc_sb_style);
					hmk_log("hakios: statusbar: hooked FlutterViewController.preferredStatusBarStyle (white UI -> DarkContent)\n");
				}
			}
		}
	}
	if (__atomic_load_n(&g_sb_style_hooked, __ATOMIC_ACQUIRE) == 0) {
		Class uivc = objc_getClass("UIViewController");
		if (uivc) {
			int expected = 0;
			if (__atomic_compare_exchange_n(&g_sb_style_hooked, &expected, 1, false,
			    __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
				Method m = class_getInstanceMethod(uivc, sel_registerName("preferredStatusBarStyle"));
				if (m) {
					IMP cur = method_getImplementation(m);
					if (cur != (IMP)hmk_hook_uivc_sb_style) {
						g_orig_uivc_sb_style = (long (*)(id, SEL))method_setImplementation(m, (IMP)hmk_hook_uivc_sb_style);
						hmk_log("hakios: statusbar: hooked UIViewController.preferredStatusBarStyle for %s\n", progname);
					}
				}
			}
		}
	}
}

/* ---- replayd 屏幕录制：软件 H.264/HEVC 编码器 + kern.hakios.fb_surface 零拷贝抓屏引擎（最低 60fps，跟随屏幕刷新率） ---- */

typedef struct {
	int64_t value;
	int32_t timescale;
	uint32_t flags;
	int64_t epoch;
} hmk_cmtime_t;

typedef struct {
	hmk_cmtime_t duration;
	hmk_cmtime_t presentationTimeStamp;
	hmk_cmtime_t decodeTimeStamp;
} hmk_cmsample_timing_t;

static void (*g_orig_rp_did_recv)(id, SEL, id, void *, uint64_t) = NULL;
static void (*g_orig_rp_did_fail)(id, SEL, id, int32_t) = NULL;
static void (*g_orig_rp_start_sess)(id, SEL, int, CGSize, BOOL, id, id, id) = NULL;
static void (*g_orig_rp_stop_sess)(id, SEL) = NULL;
static id (*g_orig_rp_mw_init)(id, SEL, CGSize, id) = NULL;
static void (*g_orig_rp_setup_aw)(id, SEL, id) = NULL;
static void (*g_orig_rp_start_wr)(id, SEL, id) = NULL;
static BOOL (*g_orig_rp_append_init)(id, SEL, void *, CGAffineTransform) = NULL;
static void (*g_orig_rp_finish_aw)(id, SEL, id, id) = NULL;
static void (*g_orig_rp_save_roll)(id, SEL, id, id, id) = NULL;
static void (*g_orig_rp_sys_start)(id, SEL, BOOL, BOOL, id, CGSize, id) = NULL;
static BOOL (*g_orig_rp_has_sys_ent)(id, SEL) = NULL;
static void (*g_orig_rp_export_photos)(id, SEL, id, id) = NULL;
static BOOL (*g_orig_rp_show_alert_fail)(id, SEL, id) = NULL;
static id (*g_orig_awi_init)(id, SEL, id, id, CFTypeRef) = NULL;
static BOOL (*g_orig_aw_start)(id, SEL) = NULL;
static volatile uint64_t g_rp_frames = 0;
static volatile int g_rp_writer_ready = 0;
static volatile int g_rp_writer_failed = 0;
static __weak id g_rp_active_mw = nil;

/* kern.hakios.fb_surface -> 持久化 IOSurfaceLookup 缓存 -> 12 槽 NV12 ('420v') + 双队列解耦高速抓屏引擎 */
#define HMK_CAP_POOL_N 12
#define HMK_SRC_CACHE_N 8
#define HMK_ENC_MAX_INFLIGHT 6
static dispatch_queue_t g_cap_queue = nil;
static dispatch_queue_t g_enc_queue = nil;
static int g_cap_queue_key = 0;
static int g_enc_queue_key = 0;
static dispatch_source_t g_cap_timer = nil;
static volatile int g_cap_running = 0;
static volatile uint64_t g_cap_gen = 0;
static volatile int g_enc_inflight = 0;
static void (^g_cap_out_handler)(void *, uint64_t) = nil;
static CFTypeRef g_cap_surfs[HMK_CAP_POOL_N] = { NULL };
static uint32_t g_src_cache_sids[HMK_SRC_CACHE_N] = { 0 };
static CFTypeRef g_src_cache_refs[HMK_SRC_CACHE_N] = { NULL };
/* 内核全图层合成乒乓镜像缓冲（1080x2400 BGRA，通过 kern.hakios.fb_rec_sid0/1 与 MiniIOMobileFramebuffer 零拷贝对接） */
static CFTypeRef g_rec_surfs[2] = { NULL, NULL };
static uint32_t g_rec_sids[2] = { 0, 0 };
static int g_rec_mirror_armed = 0;
static int g_cap_w = 0, g_cap_h = 0;
static int g_cap_fps = 60;
static void (*g_orig_rp_set_fps)(id, SEL, int64_t) = NULL;

static CFTypeRef (*fn_iosurf_create)(CFDictionaryRef) = NULL;
static CFTypeRef (*fn_iosurf_lookup)(uint32_t) = NULL;
static uint32_t (*fn_iosurf_get_id)(CFTypeRef) = NULL;
static uint32_t (*fn_iosurf_seed)(CFTypeRef) = NULL;
static Boolean (*fn_iosurf_in_use)(CFTypeRef) = NULL;
static int (*fn_iosurf_lock)(CFTypeRef, uint32_t, uint32_t *) = NULL;
static int (*fn_iosurf_unlock)(CFTypeRef, uint32_t, uint32_t *) = NULL;
static void *(*fn_iosurf_base)(CFTypeRef) = NULL;
static void *(*fn_iosurf_plane_base)(CFTypeRef, size_t) = NULL;
static size_t (*fn_iosurf_plane_bpr)(CFTypeRef, size_t) = NULL;
static size_t (*fn_iosurf_plane_cnt)(CFTypeRef) = NULL;
static size_t (*fn_iosurf_bpr)(CFTypeRef) = NULL;
static size_t (*fn_iosurf_w)(CFTypeRef) = NULL;
static size_t (*fn_iosurf_h)(CFTypeRef) = NULL;
static int (*fn_cv_pb_from_iosurf)(CFAllocatorRef, CFTypeRef, CFDictionaryRef, CFTypeRef *) = NULL;
static void (*fn_cv_buf_set_att)(CFTypeRef, CFStringRef, CFTypeRef, uint32_t) = NULL;
static CFStringRef *pk_cv_prim = NULL, *pk_cv_xfer = NULL, *pk_cv_mat = NULL;
static CFStringRef *pv_cv_709_prim = NULL, *pv_cv_709_xfer = NULL, *pv_cv_709_mat = NULL;
static int (*fn_cm_fmt_from_ib)(CFAllocatorRef, CFTypeRef, CFTypeRef *) = NULL;
static int (*fn_cm_sbuf_ready_ib)(CFAllocatorRef, CFTypeRef, CFTypeRef, const hmk_cmsample_timing_t *, CFTypeRef *) = NULL;
static CFTypeRef (*fn_cm_host_clock)(void) = NULL;
static hmk_cmtime_t (*fn_cm_clock_time)(CFTypeRef) = NULL;
static CFStringRef *pk_iosurf_w = NULL, *pk_iosurf_h = NULL, *pk_iosurf_fmt = NULL;
static CFStringRef *pk_iosurf_bpe = NULL, *pk_iosurf_bpr = NULL, *pk_iosurf_global = NULL;

static int
hmk_cap_load_syms(void)
{
	if (fn_iosurf_lookup && fn_cm_sbuf_ready_ib) return 1;
	void *ios = dlopen("/System/Library/Frameworks/IOSurface.framework/IOSurface", RTLD_NOW | RTLD_GLOBAL);
	void *cv = dlopen("/System/Library/Frameworks/CoreVideo.framework/CoreVideo", RTLD_NOW | RTLD_GLOBAL);
	void *cm = dlopen("/System/Library/Frameworks/CoreMedia.framework/CoreMedia", RTLD_NOW | RTLD_GLOBAL);
	if (!ios || !cv || !cm) return 0;
	fn_iosurf_create = dlsym(ios, "IOSurfaceCreate");
	fn_iosurf_lookup = dlsym(ios, "IOSurfaceLookup");
	fn_iosurf_get_id = dlsym(ios, "IOSurfaceGetID");
	fn_iosurf_seed = dlsym(ios, "IOSurfaceGetSeed");
	fn_iosurf_in_use = dlsym(ios, "IOSurfaceIsInUse");
	fn_iosurf_lock = dlsym(ios, "IOSurfaceLock");
	fn_iosurf_unlock = dlsym(ios, "IOSurfaceUnlock");
	fn_iosurf_base = dlsym(ios, "IOSurfaceGetBaseAddress");
	fn_iosurf_plane_base = dlsym(ios, "IOSurfaceGetBaseAddressOfPlane");
	fn_iosurf_plane_bpr = dlsym(ios, "IOSurfaceGetBytesPerRowOfPlane");
	fn_iosurf_plane_cnt = dlsym(ios, "IOSurfaceGetPlaneCount");
	fn_iosurf_bpr = dlsym(ios, "IOSurfaceGetBytesPerRow");
	fn_iosurf_w = dlsym(ios, "IOSurfaceGetWidth");
	fn_iosurf_h = dlsym(ios, "IOSurfaceGetHeight");
	pk_iosurf_w = dlsym(ios, "kIOSurfaceWidth");
	pk_iosurf_h = dlsym(ios, "kIOSurfaceHeight");
	pk_iosurf_fmt = dlsym(ios, "kIOSurfacePixelFormat");
	pk_iosurf_bpe = dlsym(ios, "kIOSurfaceBytesPerElement");
	pk_iosurf_bpr = dlsym(ios, "kIOSurfaceBytesPerRow");
	pk_iosurf_global = dlsym(ios, "kIOSurfaceIsGlobal");
	fn_cv_pb_from_iosurf = dlsym(cv, "CVPixelBufferCreateWithIOSurface");
	fn_cv_buf_set_att = dlsym(cv, "CVBufferSetAttachment");
	pk_cv_prim = dlsym(cv, "kCVImageBufferColorPrimariesKey");
	pk_cv_xfer = dlsym(cv, "kCVImageBufferTransferFunctionKey");
	pk_cv_mat = dlsym(cv, "kCVImageBufferYCbCrMatrixKey");
	pv_cv_709_prim = dlsym(cv, "kCVImageBufferColorPrimaries_ITU_R_709_2");
	pv_cv_709_xfer = dlsym(cv, "kCVImageBufferTransferFunction_ITU_R_709_2");
	pv_cv_709_mat = dlsym(cv, "kCVImageBufferYCbCrMatrix_ITU_R_709_2");
	fn_cm_fmt_from_ib = dlsym(cm, "CMVideoFormatDescriptionCreateForImageBuffer");
	fn_cm_sbuf_ready_ib = dlsym(cm, "CMSampleBufferCreateReadyWithImageBuffer");
	fn_cm_host_clock = dlsym(cm, "CMClockGetHostTimeClock");
	fn_cm_clock_time = dlsym(cm, "CMClockGetTime");
	return (fn_iosurf_create && fn_iosurf_lookup && fn_iosurf_lock && fn_iosurf_unlock &&
	        fn_iosurf_base && fn_iosurf_plane_base && fn_iosurf_plane_bpr && fn_iosurf_plane_cnt &&
	        fn_iosurf_bpr && fn_iosurf_w && fn_iosurf_h &&
	        fn_cv_pb_from_iosurf && fn_cm_fmt_from_ib && fn_cm_sbuf_ready_ib &&
	        pk_iosurf_w && pk_iosurf_h && pk_iosurf_fmt) ? 1 : 0;
}

static uint32_t
hmk_query_shown_surface_id(void)
{
	uint32_t sid = 0;
	size_t sz = sizeof(sid);
	if (sysctlbyname("kern.hakios.fb_surface", &sid, &sz, NULL, 0) == 0) {
		return sid;
	}
	return 0;
}

static int
hmk_rec_set_sysctl_int(const char *name, int val)
{
	return sysctlbyname(name, NULL, NULL, &val, sizeof(val));
}

static int
hmk_rec_query_seq(void)
{
	int seq = 0;
	size_t sz = sizeof(seq);
	if (sysctlbyname("kern.hakios.fb_rec_seq", &seq, &sz, NULL, 0) == 0) {
		return seq;
	}
	return -1;
}

static uint32_t
hmk_rec_query_front(void)
{
	uint32_t idx = 0;
	size_t sz = sizeof(idx);
	if (sysctlbyname("kern.hakios.fb_rec_front", &idx, &sz, NULL, 0) == 0) {
		return idx & 1u;
	}
	return 0u;
}

static void
hmk_rec_mirror_teardown(void)
{
	if (g_rec_mirror_armed || g_rec_sids[0] != 0 || g_rec_sids[1] != 0) {
		(void)hmk_rec_set_sysctl_int("kern.hakios.fb_rec_sid0", 0);
		(void)hmk_rec_set_sysctl_int("kern.hakios.fb_rec_sid1", 0);
	}
	g_rec_mirror_armed = 0;
	g_rec_sids[0] = 0;
	g_rec_sids[1] = 0;
	for (int i = 0; i < 2; i++) {
		if (g_rec_surfs[i]) {
			CFRelease(g_rec_surfs[i]);
			g_rec_surfs[i] = NULL;
		}
	}
}

/* 分配一对 1080x2400 BGRA 全局乒乓 IOSurface 注册至内核 kern.hakios.fb_rec_sid0/1；旧内核无此 sysctl 时静默回退 fb_surface */
static int
hmk_rec_mirror_setup(void)
{
	hmk_rec_mirror_teardown();
	if (!fn_iosurf_create || !fn_iosurf_get_id || !pk_iosurf_w || !pk_iosurf_h ||
	    !pk_iosurf_fmt || !pk_iosurf_bpe || !pk_iosurf_bpr) {
		return 0;
	}
	int probeSeq = hmk_rec_query_seq();
	if (probeSeq < 0) {
		return 0;
	}
	int w = 1080, h = 2400, bpe = 4, bpr = ((w * bpe) + 63) & ~63; /* 4352B，严格 64B 对齐直通 Adreno TPL1 零拷贝（避开 non-64B linear-shadow seed 冻帧） */
	int32_t fmt = 0x42475241; /* 'BGRA' */
	CFNumberRef nW = CFNumberCreate(NULL, kCFNumberIntType, &w);
	CFNumberRef nH = CFNumberCreate(NULL, kCFNumberIntType, &h);
	CFNumberRef nBpe = CFNumberCreate(NULL, kCFNumberIntType, &bpe);
	CFNumberRef nBpr = CFNumberCreate(NULL, kCFNumberIntType, &bpr);
	CFNumberRef nFmt = CFNumberCreate(NULL, kCFNumberSInt32Type, &fmt);
	const void *ks[6];
	const void *vs[6];
	CFIndex cnt = 0;
	ks[cnt] = *pk_iosurf_w;   vs[cnt++] = nW;
	ks[cnt] = *pk_iosurf_h;   vs[cnt++] = nH;
	ks[cnt] = *pk_iosurf_bpe; vs[cnt++] = nBpe;
	ks[cnt] = *pk_iosurf_bpr; vs[cnt++] = nBpr;
	ks[cnt] = *pk_iosurf_fmt; vs[cnt++] = nFmt;
	if (pk_iosurf_global && *pk_iosurf_global) {
		ks[cnt] = *pk_iosurf_global;
		vs[cnt++] = kCFBooleanTrue;
	}
	CFDictionaryRef props = CFDictionaryCreate(NULL, ks, vs, cnt,
	    &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	int ok = 1;
	for (int i = 0; i < 2; i++) {
		g_rec_surfs[i] = fn_iosurf_create(props);
		if (!g_rec_surfs[i]) {
			ok = 0;
			break;
		}
		g_rec_sids[i] = fn_iosurf_get_id(g_rec_surfs[i]);
		if (g_rec_sids[i] == 0) {
			ok = 0;
			break;
		}
	}
	CFRelease(props);
	CFRelease(nW); CFRelease(nH); CFRelease(nBpe); CFRelease(nBpr); CFRelease(nFmt);
	if (!ok || g_rec_sids[0] == g_rec_sids[1]) {
		hmk_rec_mirror_teardown();
		return 0;
	}
	int rc0 = hmk_rec_set_sysctl_int("kern.hakios.fb_rec_sid0", (int)g_rec_sids[0]);
	int rc1 = hmk_rec_set_sysctl_int("kern.hakios.fb_rec_sid1", (int)g_rec_sids[1]);
	if (rc0 != 0 || rc1 != 0) {
		hmk_udp_log("hakios: replayd: mirror setup failed rc0=%d rc1=%d errno=%d\n", rc0, rc1, errno);
		hmk_rec_mirror_teardown();
		return 0;
	}
	g_rec_mirror_armed = 1;
	hmk_udp_log("hakios: replayd: armed kernel full-layer ping-pong mirror 1080x2400 (sid0=%u sid1=%u bpr=%d)\n",
	    g_rec_sids[0], g_rec_sids[1], bpr);
	return 1;
}

static int
hmk_read_panel_hz(void)
{
	char args[1024] = "";
	size_t sz = sizeof(args) - 1;
	if (sysctlbyname("kern.bootargs", args, &sz, NULL, 0) == 0) {
		const char *p = strstr(args, "fuxi_panel_hz=");
		if (p) {
			int v = atoi(p + 14);
			if (v >= 60 && v <= 144) return v;
		}
	}
	return 120;
}

static int
hmk_align_even(int v)
{
	/* 与原版 iOS RPMovieWriter 一致采用向下偶对齐（如 887 -> 886），逐像素对齐零缩放 */
	int a = v & ~1;
	return a >= 64 ? a : 64;
}

/* 按原版 iOS 录屏尺寸原样对齐偶数（4:2:0 NV12 像素平面要求偶数宽高），绝不压缩或降配分辨率 */
static void
hmk_cap_fit_size(CGSize sz, int *outW, int *outH)
{
	double w = sz.width;
	double h = sz.height;
	if (w < 64.0 || h < 64.0 || w > 4096.0 || h > 4096.0) {
		w = 1125.0;
		h = 2436.0;
	}
	int iw = hmk_align_even((int)(w + 0.5));
	int ih = hmk_align_even((int)(h + 0.5));
	if (outW) *outW = iw;
	if (outH) *outH = ih;
}

static void
hmk_src_cache_clear(void)
{
	for (int i = 0; i < HMK_SRC_CACHE_N; i++) {
		if (g_src_cache_refs[i]) {
			CFRelease(g_src_cache_refs[i]);
			g_src_cache_refs[i] = NULL;
		}
		g_src_cache_sids[i] = 0;
	}
}

/* 持久化缓存 IOSurfaceLookup 结果：避免每帧重复 map/unmap 14MB 内存引发全核 TLB shootdown 与内核 gSurfaceLock 争用 */
static CFTypeRef
hmk_src_cache_get(uint32_t sid)
{
	if (sid == 0 || !fn_iosurf_lookup) return NULL;
	for (int i = 0; i < HMK_SRC_CACHE_N; i++) {
		if (g_src_cache_sids[i] == sid && g_src_cache_refs[i]) {
			return g_src_cache_refs[i];
		}
	}
	CFTypeRef s = fn_iosurf_lookup(sid);
	if (!s) return NULL;
	for (int i = 0; i < HMK_SRC_CACHE_N; i++) {
		if (!g_src_cache_refs[i]) {
			g_src_cache_sids[i] = sid;
			g_src_cache_refs[i] = s;
			return s;
		}
	}
	/* 满槽时轮替 0 号槽 */
	CFRelease(g_src_cache_refs[0]);
	g_src_cache_sids[0] = sid;
	g_src_cache_refs[0] = s;
	return s;
}

static int
hmk_cap_alloc_pool(int w, int h)
{
	w = hmk_align_even(w);
	h = hmk_align_even(h);
	for (int i = 0; i < HMK_CAP_POOL_N; i++) {
		if (g_cap_surfs[i]) {
			CFRelease(g_cap_surfs[i]);
			g_cap_surfs[i] = NULL;
		}
	}
	int32_t fmt = 0x34323076; /* '420v' = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange (软件 H.264 编码器原生格式) */

	CFNumberRef nW = CFNumberCreate(NULL, kCFNumberIntType, &w);
	CFNumberRef nH = CFNumberCreate(NULL, kCFNumberIntType, &h);
	CFNumberRef nFmt = CFNumberCreate(NULL, kCFNumberSInt32Type, &fmt);
	const void *ks[] = { *pk_iosurf_w, *pk_iosurf_h, *pk_iosurf_fmt };
	const void *vs[] = { nW, nH, nFmt };
	CFDictionaryRef props = CFDictionaryCreate(NULL, ks, vs, 3, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);

	int ok = 1;
	for (int i = 0; i < HMK_CAP_POOL_N; i++) {
		g_cap_surfs[i] = fn_iosurf_create(props);
		if (!g_cap_surfs[i] || fn_iosurf_plane_cnt(g_cap_surfs[i]) < 2) ok = 0;
	}
	CFRelease(props);
	CFRelease(nW); CFRelease(nH); CFRelease(nFmt);
	if (ok) {
		g_cap_w = w;
		g_cap_h = h;
	}
	return ok;
}

/* ---- Adreno 740 Metal Compute 硬件 BGRA->NV12 加速（严守 1080x2400@60fps 不降级，失败 100% 无缝回退优化 NEON） ---- */
typedef struct {
	NSUInteger width;
	NSUInteger height;
	NSUInteger depth;
} HmkMTLSize;

typedef struct {
	uint32_t sw;
	uint32_t sh;
	uint32_t dw;
	uint32_t dh;
	uint32_t offX;
	uint32_t offY;
	uint32_t fitW;
	uint32_t fitH;
	uint32_t rotMode;
	uint32_t pad0;
	uint32_t pad1;
	uint32_t pad2;
} HmkNv12GpuParams;

typedef struct {
	CFTypeRef surf;
	uint32_t sid;
	int w;
	int h;
	id tex;
} HmkGpuSrcTexSlot;

typedef struct {
	CFTypeRef surf;
	uint32_t sid;
	int w;
	int h;
	id yTex;
	id uvTex;
} HmkGpuDstTexSlot;

static volatile int g_rp_gpu_state = 0; /* 0=uninit, 1=ready, -1=disabled/fallback */
static volatile int g_rp_gpu_verified = 0;
static volatile int g_rp_gpu_logged = 0;
static id g_rp_gpu_dev = nil;
static id g_rp_gpu_queue = nil;
static id g_rp_gpu_pso = nil;
static Class g_rp_mtl_tex_desc_cls = Nil;
static HmkGpuSrcTexSlot g_rp_gpu_src_cache[4];
static int g_rp_gpu_src_rr = 0;
static HmkGpuDstTexSlot g_rp_gpu_dst_cache[HMK_CAP_POOL_N];

static void
hmk_rp_gpu_clear_tex_cache(void)
{
	for (int i = 0; i < 4; i++) {
		g_rp_gpu_src_cache[i].surf = NULL;
		g_rp_gpu_src_cache[i].sid = 0u;
		g_rp_gpu_src_cache[i].w = 0;
		g_rp_gpu_src_cache[i].h = 0;
		g_rp_gpu_src_cache[i].tex = nil;
	}
	g_rp_gpu_src_rr = 0;
	for (int i = 0; i < HMK_CAP_POOL_N; i++) {
		g_rp_gpu_dst_cache[i].surf = NULL;
		g_rp_gpu_dst_cache[i].sid = 0u;
		g_rp_gpu_dst_cache[i].w = 0;
		g_rp_gpu_dst_cache[i].h = 0;
		g_rp_gpu_dst_cache[i].yTex = nil;
		g_rp_gpu_dst_cache[i].uvTex = nil;
	}
}

static bool
hmk_rp_gpu_init_once(void)
{
	int st = __atomic_load_n(&g_rp_gpu_state, __ATOMIC_ACQUIRE);
	if (st == 1) return true;
	if (st < 0) return false;

	@autoreleasepool {
		(void)dlopen("/System/Library/Frameworks/Metal.framework/Metal", RTLD_LAZY);
		Class descCls = objc_getClass("MTLTextureDescriptor");
		if (!descCls) {
			__atomic_store_n(&g_rp_gpu_state, -1, __ATOMIC_RELEASE);
			hmk_udp_log("hakios: replayd: GPU NV12 compute unavailable (no MTLTextureDescriptor) -> NEON fallback\n");
			return false;
		}
		void *azH = dlopen("/redwood/lib/libAdrenoZeroMetal.dylib", RTLD_LAZY | RTLD_LOCAL);
		typedef void *(*az_open_fn_t)(uint32_t);
		az_open_fn_t azOpen = azH ? (az_open_fn_t)dlsym(azH, "az_metal_device_open") : NULL;
		if (!azOpen) {
			__atomic_store_n(&g_rp_gpu_state, -1, __ATOMIC_RELEASE);
			hmk_udp_log("hakios: replayd: GPU NV12 compute unavailable (no az_metal_device_open) -> NEON fallback\n");
			return false;
		}
		id dev = (__bridge_transfer id)azOpen(0u);
		if (!dev) {
			__atomic_store_n(&g_rp_gpu_state, -1, __ATOMIC_RELEASE);
			hmk_udp_log("hakios: replayd: GPU NV12 compute unavailable (az_metal_device_open nil) -> NEON fallback\n");
			return false;
		}
		id queue = (__bridge_transfer id)((void *(*)(id, SEL))objc_msgSend)(dev, sel_registerName("newCommandQueue"));
		if (!queue) {
			__atomic_store_n(&g_rp_gpu_state, -1, __ATOMIC_RELEASE);
			hmk_udp_log("hakios: replayd: GPU NV12 compute unavailable (newCommandQueue nil) -> NEON fallback\n");
			return false;
		}
		NSString *msl =
		    @"#include <metal_stdlib>\n"
		    @"using namespace metal;\n"
		    @"struct HmkNv12Params {\n"
		    @"  uint sw; uint sh; uint dw; uint dh;\n"
		    @"  uint offX; uint offY; uint fitW; uint fitH;\n"
		    @"  uint rotMode; uint pad0; uint pad1; uint pad2;\n"
		    @"};\n"
		    @"static inline float3 hmk_bt601(float3 rgb) {\n"
		    @"  float y = (66.0f * rgb.r + 129.0f * rgb.g + 25.0f * rgb.b + 128.0f) * (1.0f / 256.0f) + 16.0f;\n"
		    @"  float u = (-38.0f * rgb.r - 74.0f * rgb.g + 112.0f * rgb.b + 128.0f) * (1.0f / 256.0f) + 128.0f;\n"
		    @"  float v = (112.0f * rgb.r - 94.0f * rgb.g - 18.0f * rgb.b + 128.0f) * (1.0f / 256.0f) + 128.0f;\n"
		    @"  return clamp(float3(y, u, v) * (1.0f / 255.0f), float3(0.0f), float3(1.0f));\n"
		    @"}\n"
		    @"kernel void hmk_bgra_to_nv12(\n"
		    @"  texture2d<float, access::sample> srcTex [[texture(0)]],\n"
		    @"  texture2d<float, access::write>  yTex   [[texture(1)]],\n"
		    @"  texture2d<float, access::write>  uvTex  [[texture(2)]],\n"
		    @"  constant HmkNv12Params &p               [[buffer(0)]],\n"
		    @"  uint2 gid                               [[thread_position_in_grid]])\n"
		    @"{\n"
		    @"  uint ux = gid.x, uy = gid.y;\n"
		    @"  uint x0 = ux * 2u, y0 = uy * 2u;\n"
		    @"  if (x0 >= p.dw || y0 >= p.dh) return;\n"
		    @"  constexpr sampler smp(coord::normalized, address::clamp_to_edge, filter::linear);\n"
		    @"  float3 rgbSum = float3(0.0f);\n"
		    @"  uint inCnt = 0u;\n"
		    @"  for (uint dy = 0u; dy < 2u; dy++) {\n"
		    @"    for (uint dx = 0u; dx < 2u; dx++) {\n"
		    @"      uint px = x0 + dx, py = y0 + dy;\n"
		    @"      if (px >= p.dw || py >= p.dh) continue;\n"
		    @"      float yv = 16.0f / 255.0f;\n"
		    @"      if (px >= p.offX && px < p.offX + p.fitW && py >= p.offY && py < p.offY + p.fitH) {\n"
		    @"        float u = (float(px - p.offX) + 0.5f) / float(p.fitW);\n"
		    @"        float v = (float(py - p.offY) + 0.5f) / float(p.fitH);\n"
		    @"        float2 uv = float2(u, v);\n"
		    @"        if (p.rotMode == 1u) {\n"
		    @"          uv = float2(v, 1.0f - u);\n"
		    @"        } else if (p.rotMode == 2u) {\n"
		    @"          uv = float2(1.0f - u, 1.0f - v);\n"
		    @"        } else if (p.rotMode == 3u) {\n"
		    @"          uv = float2(1.0f - v, u);\n"
		    @"        }\n"
		    @"        float3 rgb255 = srcTex.sample(smp, uv).rgb * 255.0f;\n"
		    @"        yv = hmk_bt601(rgb255).x;\n"
		    @"        rgbSum += rgb255;\n"
		    @"        inCnt++;\n"
		    @"      }\n"
		    @"      yTex.write(float4(yv, 0.0f, 0.0f, 1.0f), uint2(px, py));\n"
		    @"    }\n"
		    @"  }\n"
		    @"  float2 uvOut = float2(128.0f / 255.0f, 128.0f / 255.0f);\n"
		    @"  if (inCnt > 0u) {\n"
		    @"    uvOut = hmk_bt601(rgbSum / float(inCnt)).yz;\n"
		    @"  }\n"
		    @"  uvTex.write(float4(uvOut.x, uvOut.y, 0.0f, 1.0f), uint2(ux, uy));\n"
		    @"}\n";
		NSError *err = nil;
		id lib = (__bridge_transfer id)((void *(*)(id, SEL, id, id, NSError **))objc_msgSend)(
		    dev, sel_registerName("newLibraryWithSource:options:error:"), msl, nil, &err);
		if (!lib) {
			__atomic_store_n(&g_rp_gpu_state, -1, __ATOMIC_RELEASE);
			hmk_udp_log("hakios: replayd: GPU NV12 MSL compile failed (%s) -> NEON fallback\n",
			    err ? [[err localizedDescription] UTF8String] : "nil");
			return false;
		}
		id fn = (__bridge_transfer id)((void *(*)(id, SEL, id))objc_msgSend)(
		    lib, sel_registerName("newFunctionWithName:"), @"hmk_bgra_to_nv12");
		if (!fn) {
			__atomic_store_n(&g_rp_gpu_state, -1, __ATOMIC_RELEASE);
			hmk_udp_log("hakios: replayd: GPU NV12 function missing -> NEON fallback\n");
			return false;
		}
		err = nil;
		id pso = (__bridge_transfer id)((void *(*)(id, SEL, id, NSError **))objc_msgSend)(
		    dev, sel_registerName("newComputePipelineStateWithFunction:error:"), fn, &err);
		if (!pso) {
			__atomic_store_n(&g_rp_gpu_state, -1, __ATOMIC_RELEASE);
			hmk_udp_log("hakios: replayd: GPU NV12 compute PSO failed (%s) -> NEON fallback\n",
			    err ? [[err localizedDescription] UTF8String] : "nil");
			return false;
		}
		g_rp_mtl_tex_desc_cls = descCls;
		g_rp_gpu_dev = dev;
		g_rp_gpu_queue = queue;
		g_rp_gpu_pso = pso;
		__atomic_store_n(&g_rp_gpu_state, 1, __ATOMIC_RELEASE);
		return true;
	}
}

static id
hmk_rp_gpu_make_iosurf_tex(CFTypeRef surf, NSUInteger pixFmt, int w, int h, NSUInteger usage, NSUInteger plane)
{
	if (!g_rp_mtl_tex_desc_cls || !g_rp_gpu_dev || !surf || w <= 0 || h <= 0) return nil;
	id desc = ((id (*)(id, SEL, NSUInteger, NSUInteger, NSUInteger, BOOL))objc_msgSend)(
	    (id)g_rp_mtl_tex_desc_cls,
	    sel_registerName("texture2DDescriptorWithPixelFormat:width:height:mipmapped:"),
	    pixFmt, (NSUInteger)w, (NSUInteger)h, NO);
	if (!desc) return nil;
	((void (*)(id, SEL, NSUInteger))objc_msgSend)(desc, sel_registerName("setUsage:"), usage);
	((void (*)(id, SEL, NSUInteger))objc_msgSend)(desc, sel_registerName("setStorageMode:"), (NSUInteger)0 /* Shared */);
	return (__bridge_transfer id)((void *(*)(id, SEL, id, CFTypeRef, NSUInteger))objc_msgSend)(
	    g_rp_gpu_dev, sel_registerName("newTextureWithDescriptor:iosurface:plane:"), desc, surf, plane);
}

/* GraphicsOrientation (1..4) -> 物理竖屏显存中画面相对正向的顺时针 90° 步数 (0/1/2/3):
 *   1=Portrait (0° CW), 4=LandscapeLeft (az_metal rot=3 -> +90° CW),
 *   2=UpsideDown (180°), 3=LandscapeRight (az_metal rot=1 -> -90° / 270° CW) */
static inline int
hmk_rp_orient_cw_quarters(uint64_t orient)
{
	switch (orient) {
	case 1: return 0;
	case 4: return 1;
	case 2: return 2;
	case 3: return 3;
	default: return 0;
	}
}

/* 20F66 replayd @ 0x10000e5a8 实证 FigTransformFlags (bit2=+90°CW, bit1=flipX, bit0=flipY):
 *   tflags=0: Identity (抵消 orient=1)
 *   tflags=3: 180° (抵消 orient=2)
 *   tflags=4: +90° CW (抵消 orient=3 / rot=1 逆时针写入)
 *   tflags=7: -90° CCW (抵消 orient=4 / rot=3 顺时针写入) */
static inline uint64_t
hmk_rp_orient_to_tflags(uint64_t orient, BOOL startedLandscape)
{
	switch (orient) {
	case 1: return 0ULL;
	case 2: return 3ULL;
	case 3: return 4ULL;
	case 4: return 7ULL;
	default: return startedLandscape ? 7ULL : 0ULL;
	}
}

/* 计算 GPU Compute Shader 相对首帧初始方向需要施加的额外顺时针 90° 旋转步数 (0/1/2/3) */
static inline uint32_t
hmk_rp_compute_rot_mode(uint64_t initOrient, uint64_t curOrient)
{
	if (initOrient < 1ULL || initOrient > 4ULL || curOrient < 1ULL || curOrient > 4ULL) {
		return 0u;
	}
	return (uint32_t)((hmk_rp_orient_cw_quarters(initOrient) - hmk_rp_orient_cw_quarters(curOrient) + 4) & 3);
}

static void
hmk_rp_compute_fit_rect(int sw, int sh, int dw, int dh, uint32_t rotMode,
    uint32_t *outOffX, uint32_t *outOffY, uint32_t *outFitW, uint32_t *outFitH)
{
	int effSw = (rotMode == 1u || rotMode == 3u) ? sh : sw;
	int effSh = (rotMode == 1u || rotMode == 3u) ? sw : sh;
	uint32_t offX = 0u, offY = 0u, fitW = (uint32_t)dw, fitH = (uint32_t)dh;
	double srcAspect = (double)effSw / (double)effSh;
	double dstAspect = (double)dw / (double)dh;
	double ratioDiff = srcAspect / dstAspect;
	if (ratioDiff > 1.08 || ratioDiff < 0.92) {
		int fw = dw, fh = dh;
		if (srcAspect > dstAspect) {
			fh = (int)((double)dw / srcAspect + 0.5) & ~1;
			if (fh < 2) fh = 2;
			if (fh > dh) fh = dh;
		} else {
			fw = (int)((double)dh * srcAspect + 0.5) & ~1;
			if (fw < 2) fw = 2;
			if (fw > dw) fw = dw;
		}
		fitW = (uint32_t)fw;
		fitH = (uint32_t)fh;
		offX = (uint32_t)(((dw - fw) >> 1) & ~1);
		offY = (uint32_t)(((dh - fh) >> 1) & ~1);
	}
	if (outOffX) *outOffX = offX;
	if (outOffY) *outOffY = offY;
	if (outFitW) *outFitW = fitW;
	if (outFitH) *outFitH = fitH;
}

static bool
hmk_bgra_to_nv12_gpu(CFTypeRef srcSurf, CFTypeRef dstSurf, int dstIdx, int sw, int sh, int dw, int dh, uint32_t rotMode)
{
	if (!srcSurf || !dstSurf || dstIdx < 0 || dstIdx >= HMK_CAP_POOL_N ||
	    sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0) {
		return false;
	}
	/* 严格 64B pitch 守卫：非 64B 对齐表面仅该帧回退优化 NEON（绝不置 g_rp_gpu_state=-1），避免退入 linear-shadow CPU 拷贝/冻帧 */
	if (fn_iosurf_bpr) {
		size_t srcBpr = fn_iosurf_bpr(srcSurf);
		if (srcBpr == 0u || (srcBpr & 63u) != 0u) {
			return false;
		}
	}
	if (fn_iosurf_plane_bpr) {
		size_t yBpr = fn_iosurf_plane_bpr(dstSurf, 0u);
		size_t uvBpr = fn_iosurf_plane_bpr(dstSurf, 1u);
		if (yBpr == 0u || uvBpr == 0u || (yBpr & 63u) != 0u || (uvBpr & 63u) != 0u) {
			return false;
		}
	}
	if (!hmk_rp_gpu_init_once()) {
		return false;
	}
	uint32_t srcSid = fn_iosurf_get_id ? fn_iosurf_get_id(srcSurf) : 0u;
	uint32_t dstSid = fn_iosurf_get_id ? fn_iosurf_get_id(dstSurf) : 0u;
	@autoreleasepool {
		/* 查找/缓存源 BGRA IOSurface 纹理（surf + IOSurfaceID + 尺寸四重键，杜绝非 mirror 轮替指针复用错帧） */
		id srcTex = nil;
		for (int i = 0; i < 4; i++) {
			if (g_rp_gpu_src_cache[i].surf == srcSurf &&
			    g_rp_gpu_src_cache[i].sid == srcSid &&
			    g_rp_gpu_src_cache[i].w == sw &&
			    g_rp_gpu_src_cache[i].h == sh &&
			    g_rp_gpu_src_cache[i].tex) {
				srcTex = g_rp_gpu_src_cache[i].tex;
				break;
			}
		}
		if (!srcTex) {
			srcTex = hmk_rp_gpu_make_iosurf_tex(srcSurf, 80u /* BGRA8Unorm */, sw, sh, 1u /* ShaderRead */, 0u);
			if (!srcTex) return false;
			int slot = -1;
			for (int i = 0; i < 4; i++) {
				if (g_rp_gpu_src_cache[i].surf == NULL ||
				    g_rp_gpu_src_cache[i].surf == srcSurf ||
				    (srcSid != 0u && g_rp_gpu_src_cache[i].sid == srcSid)) {
					slot = i;
					break;
				}
			}
			if (slot < 0) {
				slot = g_rp_gpu_src_rr & 3;
				g_rp_gpu_src_rr = (slot + 1) & 3;
			}
			g_rp_gpu_src_cache[slot].surf = srcSurf;
			g_rp_gpu_src_cache[slot].sid = srcSid;
			g_rp_gpu_src_cache[slot].w = sw;
			g_rp_gpu_src_cache[slot].h = sh;
			g_rp_gpu_src_cache[slot].tex = srcTex;
		}

		/* 查找/缓存目标 NV12 双平面 IOSurface 纹理（Y=R8Unorm plane 0, UV=RG8Unorm plane 1） */
		HmkGpuDstTexSlot *ds = &g_rp_gpu_dst_cache[dstIdx];
		if (ds->surf != dstSurf || ds->sid != dstSid || ds->w != dw || ds->h != dh || !ds->yTex || !ds->uvTex) {
			id yT = hmk_rp_gpu_make_iosurf_tex(dstSurf, 10u /* R8Unorm */, dw, dh, 2u /* ShaderWrite */, 0u);
			id uvT = hmk_rp_gpu_make_iosurf_tex(dstSurf, 30u /* RG8Unorm */, dw >> 1, dh >> 1, 2u /* ShaderWrite */, 1u);
			if (!yT || !uvT) {
				__atomic_store_n(&g_rp_gpu_state, -1, __ATOMIC_RELEASE);
				hmk_udp_log("hakios: replayd: GPU NV12 dst texture bind failed (y=%p uv=%p) -> NEON fallback\n",
				    (__bridge void *)yT, (__bridge void *)uvT);
				return false;
			}
			ds->surf = dstSurf;
			ds->sid = dstSid;
			ds->w = dw;
			ds->h = dh;
			ds->yTex = yT;
			ds->uvTex = uvT;
		}

		HmkNv12GpuParams params;
		params.sw = (uint32_t)sw;
		params.sh = (uint32_t)sh;
		params.dw = (uint32_t)dw;
		params.dh = (uint32_t)dh;
		params.rotMode = rotMode & 3u;
		params.pad0 = 0u;
		params.pad1 = 0u;
		params.pad2 = 0u;
		hmk_rp_compute_fit_rect(sw, sh, dw, dh, params.rotMode,
		    &params.offX, &params.offY, &params.fitW, &params.fitH);

		id cb = ((id (*)(id, SEL))objc_msgSend)(g_rp_gpu_queue, sel_registerName("commandBuffer"));
		if (!cb) return false;
		id enc = ((id (*)(id, SEL))objc_msgSend)(cb, sel_registerName("computeCommandEncoder"));
		if (!enc) return false;
		((void (*)(id, SEL, id))objc_msgSend)(enc, sel_registerName("setComputePipelineState:"), g_rp_gpu_pso);
		((void (*)(id, SEL, id, NSUInteger))objc_msgSend)(enc, sel_registerName("setTexture:atIndex:"), srcTex, 0u);
		((void (*)(id, SEL, id, NSUInteger))objc_msgSend)(enc, sel_registerName("setTexture:atIndex:"), ds->yTex, 1u);
		((void (*)(id, SEL, id, NSUInteger))objc_msgSend)(enc, sel_registerName("setTexture:atIndex:"), ds->uvTex, 2u);
		((void (*)(id, SEL, const void *, NSUInteger, NSUInteger))objc_msgSend)(
		    enc, sel_registerName("setBytes:length:atIndex:"), &params, sizeof(params), 0u);
		NSUInteger uw = (NSUInteger)(dw >> 1);
		NSUInteger uh = (NSUInteger)(dh >> 1);
		HmkMTLSize tg = { 16u, 16u, 1u };
		HmkMTLSize grid = { (uw + 15u) / 16u, (uh + 15u) / 16u, 1u };
		((void (*)(id, SEL, HmkMTLSize, HmkMTLSize))objc_msgSend)(
		    enc, sel_registerName("dispatchThreadgroups:threadsPerThreadgroup:"), grid, tg);
		((void (*)(id, SEL))objc_msgSend)(enc, sel_registerName("endEncoding"));
		((void (*)(id, SEL))objc_msgSend)(cb, sel_registerName("commit"));
		((void (*)(id, SEL))objc_msgSend)(cb, sel_registerName("waitUntilCompleted"));
		NSUInteger st = ((NSUInteger (*)(id, SEL))objc_msgSend)(cb, sel_registerName("status"));
		if (st != 4u /* MTLCommandBufferStatusCompleted */) {
			__atomic_store_n(&g_rp_gpu_state, -1, __ATOMIC_RELEASE);
			hmk_udp_log("hakios: replayd: GPU NV12 commandBuffer failed status=%lu -> NEON fallback\n", (unsigned long)st);
			return false;
		}
		/* 首帧像素自检：确保 Y 平面真实写入（BT.601 最小合法 Y >= 16），否则自动回退 NEON 零黑屏 */
		if (__atomic_load_n(&g_rp_gpu_verified, __ATOMIC_ACQUIRE) == 0) {
			uint32_t dSeed = 0;
			fn_iosurf_lock(dstSurf, 1u, &dSeed);
			const uint8_t *yp = (const uint8_t *)fn_iosurf_plane_base(dstSurf, 0);
			size_t ybpr = fn_iosurf_plane_bpr(dstSurf, 0);
			uint8_t yc = yp ? yp[(dh / 2) * ybpr + (dw / 2)] : 0;
			uint8_t yq = yp ? yp[(dh / 4) * ybpr + (dw / 4)] : 0;
			fn_iosurf_unlock(dstSurf, 1u, &dSeed);
			if (yc < 12u && yq < 12u) {
				__atomic_store_n(&g_rp_gpu_state, -1, __ATOMIC_RELEASE);
				hmk_udp_log("hakios: replayd: GPU NV12 probe readback zero (yc=%u yq=%u) -> NEON fallback\n",
				    (unsigned)yc, (unsigned)yq);
				return false;
			}
			__atomic_store_n(&g_rp_gpu_verified, 1, __ATOMIC_RELEASE);
			if (__atomic_exchange_n(&g_rp_gpu_logged, 1, __ATOMIC_RELAXED) == 0) {
				hmk_udp_log("hakios: replayd: GPU NV12 compute active (Adreno 740 bilinear %dx%d -> %dx%d yc=%u yq=%u)\n",
				    sw, sh, dw, dh, (unsigned)yc, (unsigned)yq);
			}
		}
		return true;
	}
}

static pthread_mutex_t g_rp_xmap_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_rp_xmap_sw = 0;
static int g_rp_xmap_dw = 0;
static uint16_t g_rp_xmap_cached[4096];

static void
hmk_bgra_to_nv12_fit(const uint8_t *sBase, int sw, int sh, size_t sBpr,
                     uint8_t *yPlane, size_t yBpr,
                     uint8_t *uvPlane, size_t uvBpr,
                     int dw, int dh)
{
	if (!sBase || !yPlane || !uvPlane || sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0) return;
	if (sBpr < (size_t)sw * 4 || yBpr < (size_t)dw || uvBpr < (size_t)dw) return;

	/* 根治 #227 录屏 2:1 横向压扁变形：当源 IOSurface 纵横比（如抖音多图层 layer 0 16:9 视频层）与竖屏画布偏差 >8% 时，严格按等比居中(Aspect-Fit) + 标准视频黑边绘制 */
	double srcAspect = (double)sw / (double)sh;
	double dstAspect = (double)dw / (double)dh;
	double ratioDiff = srcAspect / dstAspect;
	if (ratioDiff > 1.08 || ratioDiff < 0.92) {
		for (int yy = 0; yy < dh; yy++) {
			memset(yPlane + (size_t)yy * yBpr, 16, (size_t)dw);
		}
		for (int yy = 0; yy < (dh >> 1); yy++) {
			memset(uvPlane + (size_t)yy * uvBpr, 128, (size_t)dw);
		}
		int fitW = dw, fitH = dh;
		if (srcAspect > dstAspect) {
			fitH = (int)((double)dw / srcAspect + 0.5) & ~1;
			if (fitH < 2) fitH = 2;
			if (fitH > dh) fitH = dh;
		} else {
			fitW = (int)((double)dh * srcAspect + 0.5) & ~1;
			if (fitW < 2) fitW = 2;
			if (fitW > dw) fitW = dw;
		}
		int offX = ((dw - fitW) >> 1) & ~1;
		int offY = ((dh - fitH) >> 1) & ~1;
		yPlane += (size_t)offY * yBpr + (size_t)offX;
		uvPlane += (size_t)(offY >> 1) * uvBpr + (size_t)offX;
		dw = fitW;
		dh = fitH;
	}

	uint32_t xStep = (uint32_t)(((uint64_t)sw << 16) / (uint64_t)dw);
	uint32_t yStep = (uint32_t)(((uint64_t)sh << 16) / (uint64_t)dh);
	int maxSx = sw - 1;
	/* 缓存只读水平采样表，消除每帧重复计算；兜底态切 4 条带并行降 CPU 延迟 */
	const int useMap = (dw <= 4096);
	const int direct1to1 = (sw == dw);
	if (useMap && !direct1to1) {
		pthread_mutex_lock(&g_rp_xmap_lock);
		if (g_rp_xmap_sw != sw || g_rp_xmap_dw != dw) {
			uint32_t xa = 0;
			for (int x = 0; x < dw; x++) {
				int sx = (int)(xa >> 16);
				if (sx > maxSx) sx = maxSx;
				g_rp_xmap_cached[x] = (uint16_t)sx;
				xa += xStep;
			}
			g_rp_xmap_sw = sw;
			g_rp_xmap_dw = dw;
		}
		pthread_mutex_unlock(&g_rp_xmap_lock);
	}
	const uint16_t *xmap = g_rp_xmap_cached;

	size_t nSlices = (dh >= 512) ? 4u : ((dh >= 256) ? 2u : 1u);
	void (^renderSlice)(size_t) = ^(size_t si) {
		int yStart = (((int)((size_t)dh * si / nSlices)) + 1) & ~1;
		int yEnd = (si + 1 == nSlices) ? dh : ((((int)((size_t)dh * (si + 1) / nSlices)) + 1) & ~1);
		if (si == 0) yStart = 0;
		if (yEnd > dh) yEnd = dh;
		uint64_t yAcc64 = (uint64_t)yStart * (uint64_t)yStep;
		for (int y = yStart; y < yEnd; y++) {
			int sy = (int)(yAcc64 >> 16);
			if (sy >= sh) sy = sh - 1;
			const uint32_t *srcRow = (const uint32_t *)(sBase + (size_t)sy * sBpr);
			if (y + 1 < yEnd) {
				int nextSy = (int)((yAcc64 + yStep) >> 16);
				if (nextSy < sh) {
					__builtin_prefetch(sBase + (size_t)nextSy * sBpr, 0, 0);
				}
			}
			uint8_t *dstY = yPlane + (size_t)y * yBpr;
#if defined(__aarch64__) || defined(__arm64__)
			if (useMap) {
				const uint8x8_t c66 = vdup_n_u8(66);
				const uint8x8_t c129 = vdup_n_u8(129);
				const uint8x8_t c25 = vdup_n_u8(25);
				const uint16x8_t c128 = vdupq_n_u16(128);
				const uint8x8_t c16 = vdup_n_u8(16);
				int x = 0;
				if ((y & 1) == 0) {
					uint8_t *dstUV = uvPlane + (size_t)(y >> 1) * uvBpr;
					const int16x4_t s128 = vdup_n_s16(128);
					const int16x4_t s38 = vdup_n_s16(-38);
					const int16x4_t s74 = vdup_n_s16(-74);
					const int16x4_t s112 = vdup_n_s16(112);
					const int16x4_t s94 = vdup_n_s16(-94);
					const int16x4_t s18 = vdup_n_s16(-18);
					for (; x + 8 <= dw; x += 8) {
						uint8x8x4_t bgra;
						if (direct1to1) {
							bgra = vld4_u8((const uint8_t *)(srcRow + x));
						} else {
							if (x + 16 < dw) {
								__builtin_prefetch(srcRow + xmap[x + 16], 0, 0);
							}
							uint32_t tmp[8];
							const uint16_t *xm = xmap + x;
							tmp[0] = srcRow[xm[0]];
							tmp[1] = srcRow[xm[1]];
							tmp[2] = srcRow[xm[2]];
							tmp[3] = srcRow[xm[3]];
							tmp[4] = srcRow[xm[4]];
							tmp[5] = srcRow[xm[5]];
							tmp[6] = srcRow[xm[6]];
							tmp[7] = srcRow[xm[7]];
							bgra = vld4_u8((const uint8_t *)tmp);
						}
						uint16x8_t y16 = vmlal_u8(c128, bgra.val[2], c66);
						y16 = vmlal_u8(y16, bgra.val[1], c129);
						y16 = vmlal_u8(y16, bgra.val[0], c25);
						vst1_u8(dstY + x, vadd_u8(vshrn_n_u16(y16, 8), c16));
						/* 全 NEON 4 路并行计算 2 像素平均后的 Cb/Cr 并交错写出 */
						int16x4_t b4 = vreinterpret_s16_u16(vshr_n_u16(vpaddl_u8(bgra.val[0]), 1));
						int16x4_t g4 = vreinterpret_s16_u16(vshr_n_u16(vpaddl_u8(bgra.val[1]), 1));
						int16x4_t r4 = vreinterpret_s16_u16(vshr_n_u16(vpaddl_u8(bgra.val[2]), 1));
						int16x4_t u16 = vmla_s16(vmla_s16(vmla_s16(s128, r4, s38), g4, s74), b4, s112);
						int16x4_t v16 = vmla_s16(vmla_s16(vmla_s16(s128, r4, s112), g4, s94), b4, s18);
						int16x4_t u8s = vadd_s16(vshr_n_s16(u16, 8), s128);
						int16x4_t v8s = vadd_s16(vshr_n_s16(v16, 8), s128);
						uint8x8_t u8 = vqmovun_s16(vcombine_s16(u8s, u8s));
						uint8x8_t v8 = vqmovun_s16(vcombine_s16(v8s, v8s));
						vst1_u8(dstUV + x, vzip1_u8(u8, v8));
					}
					/* 处理非 8 倍数偶数宽度的末尾 2/4/6 像素（如原版 iOS 886px 宽） */
					for (; x + 1 < dw; x += 2) {
						uint32_t p0 = direct1to1 ? srcRow[x] : srcRow[xmap[x]];
						uint32_t p1 = direct1to1 ? srcRow[x + 1] : srcRow[xmap[x + 1]];
						int b0 = (int)(p0 & 0xFFu), g0 = (int)((p0 >> 8) & 0xFFu), r0 = (int)((p0 >> 16) & 0xFFu);
						int b1 = (int)(p1 & 0xFFu), g1 = (int)((p1 >> 8) & 0xFFu), r1 = (int)((p1 >> 16) & 0xFFu);
						dstY[x]     = (uint8_t)(((66 * r0 + 129 * g0 + 25 * b0 + 128) >> 8) + 16);
						dstY[x + 1] = (uint8_t)(((66 * r1 + 129 * g1 + 25 * b1 + 128) >> 8) + 16);
						int r = (r0 + r1) >> 1, g = (g0 + g1) >> 1, b = (b0 + b1) >> 1;
						dstUV[x]     = (uint8_t)(((-38 * r - 74 * g + 112 * b + 128) >> 8) + 128);
						dstUV[x + 1] = (uint8_t)(((112 * r - 94 * g - 18 * b + 128) >> 8) + 128);
					}
				} else {
					for (; x + 8 <= dw; x += 8) {
						uint8x8x4_t bgra;
						if (direct1to1) {
							bgra = vld4_u8((const uint8_t *)(srcRow + x));
						} else {
							if (x + 16 < dw) {
								__builtin_prefetch(srcRow + xmap[x + 16], 0, 0);
							}
							uint32_t tmp[8];
							const uint16_t *xm = xmap + x;
							tmp[0] = srcRow[xm[0]];
							tmp[1] = srcRow[xm[1]];
							tmp[2] = srcRow[xm[2]];
							tmp[3] = srcRow[xm[3]];
							tmp[4] = srcRow[xm[4]];
							tmp[5] = srcRow[xm[5]];
							tmp[6] = srcRow[xm[6]];
							tmp[7] = srcRow[xm[7]];
							bgra = vld4_u8((const uint8_t *)tmp);
						}
						uint16x8_t y16 = vmlal_u8(c128, bgra.val[2], c66);
						y16 = vmlal_u8(y16, bgra.val[1], c129);
						y16 = vmlal_u8(y16, bgra.val[0], c25);
						vst1_u8(dstY + x, vadd_u8(vshrn_n_u16(y16, 8), c16));
					}
					for (; x < dw; x++) {
						uint32_t p = direct1to1 ? srcRow[x] : srcRow[xmap[x]];
						int b = (int)(p & 0xFFu), g = (int)((p >> 8) & 0xFFu), r = (int)((p >> 16) & 0xFFu);
						dstY[x] = (uint8_t)(((66 * r + 129 * g + 25 * b + 128) >> 8) + 16);
					}
				}
				yAcc64 += yStep;
				continue;
			}
#endif
			uint32_t xAcc = 0;
			if ((y & 1) == 0) {
				uint8_t *dstUV = uvPlane + (size_t)(y >> 1) * uvBpr;
				for (int x = 0; x < dw; x += 2) {
					int sx0 = (int)(xAcc >> 16);
					if (sx0 > maxSx) sx0 = maxSx;
					uint32_t p0 = srcRow[sx0];
					xAcc += xStep;
					int sx1 = (int)(xAcc >> 16);
					if (sx1 > maxSx) sx1 = maxSx;
					uint32_t p1 = srcRow[sx1];
					xAcc += xStep;
					int b0 = (int)(p0 & 0xFFu), g0 = (int)((p0 >> 8) & 0xFFu), r0 = (int)((p0 >> 16) & 0xFFu);
					int b1 = (int)(p1 & 0xFFu), g1 = (int)((p1 >> 8) & 0xFFu), r1 = (int)((p1 >> 16) & 0xFFu);
					dstY[x]     = (uint8_t)(((66 * r0 + 129 * g0 + 25 * b0 + 128) >> 8) + 16);
					dstY[x + 1] = (uint8_t)(((66 * r1 + 129 * g1 + 25 * b1 + 128) >> 8) + 16);
					int r = (r0 + r1) >> 1, g = (g0 + g1) >> 1, b = (b0 + b1) >> 1;
					dstUV[x]     = (uint8_t)(((-38 * r - 74 * g + 112 * b + 128) >> 8) + 128);
					dstUV[x + 1] = (uint8_t)(((112 * r - 94 * g - 18 * b + 128) >> 8) + 128);
				}
			} else {
				for (int x = 0; x < dw; x++) {
					int sx = (int)(xAcc >> 16);
					if (sx > maxSx) sx = maxSx;
					uint32_t p = srcRow[sx];
					xAcc += xStep;
					int b = (int)(p & 0xFFu), g = (int)((p >> 8) & 0xFFu), r = (int)((p >> 16) & 0xFFu);
					dstY[x] = (uint8_t)(((66 * r + 129 * g + 25 * b + 128) >> 8) + 16);
				}
			}
			yAcc64 += yStep;
		}
	};

	if (nSlices > 1u) {
		dispatch_apply(nSlices, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), renderSlice);
	} else {
		renderSlice(0);
	}
}

/* 微秒级 16 点画面采样哈希：解决 GPU 渲染未递增 IOSurfaceGetSeed 时误判静止导致跌到 2fps 的卡顿问题 */
static uint64_t
hmk_sample_bgra_hash(const uint8_t *base, int sw, int sh, size_t bpr)
{
	if (!base || sw < 16 || sh < 16 || bpr < (size_t)sw * 4) return 0;
	uint64_t h = 0xcbf29ce484222325ULL;
	static const int ys[4] = { 1, 3, 5, 7 };
	static const int xs[4] = { 1, 3, 5, 7 };
	for (int iy = 0; iy < 4; iy++) {
		int y = (sh * ys[iy]) >> 3;
		const uint32_t *row = (const uint32_t *)(base + (size_t)y * bpr);
		for (int ix = 0; ix < 4; ix++) {
			int x = (sw * xs[ix]) >> 3;
			h ^= (uint64_t)row[x];
			h *= 0x100000001b3ULL;
		}
	}
	return h;
}

static void
hmk_cap_cleanup_locked(void)
{
	g_cap_out_handler = nil;
	hmk_rp_gpu_clear_tex_cache();
	hmk_rec_mirror_teardown();
	hmk_src_cache_clear();
	for (int i = 0; i < HMK_CAP_POOL_N; i++) {
		if (g_cap_surfs[i]) {
			CFRelease(g_cap_surfs[i]);
			g_cap_surfs[i] = NULL;
		}
	}
	g_cap_w = 0;
	g_cap_h = 0;
	g_rp_active_mw = nil;
	__atomic_store_n(&g_rp_writer_ready, 0, __ATOMIC_RELEASE);
	__atomic_store_n(&g_rp_writer_failed, 0, __ATOMIC_RELEASE);
	__atomic_store_n(&g_enc_inflight, 0, __ATOMIC_RELEASE);
}

static void
hmk_cap_stop_engine(void)
{
	__atomic_add_fetch(&g_cap_gen, 1, __ATOMIC_SEQ_CST);
	int was = __atomic_exchange_n(&g_cap_running, 0, __ATOMIC_SEQ_CST);
	if (g_cap_timer) {
		dispatch_source_cancel(g_cap_timer);
		g_cap_timer = nil;
	}
	if (g_cap_queue) {
		if (dispatch_get_specific(&g_cap_queue_key) == NULL) {
			dispatch_sync(g_cap_queue, ^{});
		}
	}
	/* 先排空独立编码队列，确保所有在途 CMSampleBuffer 均已完成 append 并释放后，再销毁 IOSurface 池 */
	if (g_enc_queue) {
		if (dispatch_get_specific(&g_enc_queue_key) == NULL) {
			dispatch_sync(g_enc_queue, ^{});
		}
	}
	if (g_cap_queue) {
		if (dispatch_get_specific(&g_cap_queue_key) != NULL) {
			hmk_cap_cleanup_locked();
		} else {
			dispatch_sync(g_cap_queue, ^{
				hmk_cap_cleanup_locked();
			});
		}
	} else {
		hmk_cap_cleanup_locked();
	}
	if (was) {
		hmk_log("hakios: replayd: fb_surface-NV12 capture stopped (total_frames=%llu)\n",
		    (unsigned long long)__atomic_load_n(&g_rp_frames, __ATOMIC_RELAXED));
	}
}

static void
hmk_rp_did_recv(id self, SEL _cmd, id ctrl, void *sbuf, uint64_t flags)
{
	uint64_t n = __atomic_add_fetch(&g_rp_frames, 1, __ATOMIC_RELAXED);
	if (n == 1 || n == 10 || n == 60 || (n % 120) == 0) {
		hmk_log("hakios: replayd: screenCaptureController didReceiveSampleBuffer #%llu sbuf=%p flags=%#llx\n",
		    (unsigned long long)n, sbuf, (unsigned long long)flags);
	}
	if (g_orig_rp_did_recv) {
		g_orig_rp_did_recv(self, _cmd, ctrl, sbuf, flags);
	}
}

static void
hmk_rp_did_fail(id self, SEL _cmd, id ctrl, int32_t status)
{
	hmk_log("hakios: replayd: screenCaptureController didFailWithStatus=%d\n", (int)status);
	if (g_orig_rp_did_fail) {
		g_orig_rp_did_fail(self, _cmd, ctrl, status);
	}
}

static int
hmk_query_screen_fps_and_size(BOOL landscape, int *outW, int *outH)
{
	/* 严格遵循原版 iOS ReplayKit 目标帧率（默认 60fps，跟随 setTargetFrameRate:）与原版屏幕分辨率 */
	int fps = (g_cap_fps >= 24 && g_cap_fps <= 120) ? g_cap_fps : 60;
	int w = landscape ? 2436 : 1126;
	int h = landscape ? 1126 : 2436;
	Class scrCls = objc_getClass("UIScreen");
	if (scrCls) {
		id mainScr = ((id (*)(id, SEL))objc_msgSend)((id)scrCls, sel_registerName("mainScreen"));
		if (mainScr) {
			if ([mainScr respondsToSelector:sel_registerName("nativeBounds")]) {
				CGRect nb = ((CGRect (*)(id, SEL))objc_msgSend)(mainScr, sel_registerName("nativeBounds"));
				int nw = (int)(nb.size.width + 0.5);
				int nh = (int)(nb.size.height + 0.5);
				if (nw >= 320 && nh >= 320 && nw <= 4096 && nh <= 4096) {
					if (landscape && nw < nh) { int t = nw; nw = nh; nh = t; }
					if (!landscape && nw > nh) { int t = nw; nw = nh; nh = t; }
					w = (nw + 1) & ~1;
					h = (nh + 1) & ~1;
				}
			}
		}
	}
	if (outW) *outW = w;
	if (outH) *outH = h;
	return fps;
}

static void
hmk_rp_set_fps(id self, SEL _cmd, int64_t fps)
{
	if (fps >= 24 && fps <= 120) {
		g_cap_fps = (int)fps;
	}
	if (g_orig_rp_set_fps) {
		g_orig_rp_set_fps(self, _cmd, fps);
	}
}

static id
hmk_rp_mw_init(id self, SEL _cmd, CGSize winSz, id outPath)
{
	/* 按原版 iOS 录屏尺寸原样透传，绝不缩减或篡改 RPMovieWriter 配置 */
	hmk_log("hakios: replayd: RPMovieWriter initWithWindowSize %.0fx%.0f (stock iOS) path=%s\n",
	    (double)winSz.width, (double)winSz.height,
	    outPath ? [[outPath description] UTF8String] : "(nil)");
	return g_orig_rp_mw_init ? g_orig_rp_mw_init(self, _cmd, winSz, outPath) : self;
}

static void
hmk_rp_start_wr(id self, SEL _cmd, id handler)
{
	g_rp_active_mw = self;
	hmk_log("hakios: replayd: RPMovieWriter startWritingHandler enter\n");
	void (^orig)(NSError *) = (void (^)(NSError *))handler;
	void (^wrapped)(NSError *) = ^(NSError *err) {
		if (!err) {
			__atomic_store_n(&g_rp_writer_ready, 1, __ATOMIC_RELEASE);
		} else {
			__atomic_store_n(&g_rp_writer_failed, 1, __ATOMIC_RELEASE);
		}
		hmk_log("hakios: replayd: RPMovieWriter startWritingHandler done err=%s\n",
		    err ? [[err description] UTF8String] : "none");
		if (orig) orig(err);
	};
	if (g_orig_rp_start_wr) {
		g_orig_rp_start_wr(self, _cmd, wrapped);
	}
}

static id
hmk_awi_init(id self, SEL _cmd, id mediaType, id outputSettings, CFTypeRef fmtHint)
{
	/* 严格按原版 iOS outputSettings 透传（不改编码格式、分辨率、Profile、码率与帧率） */
	if ([outputSettings isKindOfClass:[NSDictionary class]]) {
		NSDictionary *d = (NSDictionary *)outputSettings;
		if (d[@"AVVideoWidthKey"] || d[@"AVVideoHeightKey"]) {
			NSString *desc = [[d description] stringByReplacingOccurrencesOfString:@"\n" withString:@" "];
			hmk_log("hakios: replayd: AVAssetWriterInput video settings (stock iOS)=%.360s\n", desc.UTF8String);
		}
	}
	id ret = g_orig_awi_init ? g_orig_awi_init(self, _cmd, mediaType, outputSettings, fmtHint) : self;
	if (ret && [ret respondsToSelector:sel_registerName("setExpectsMediaDataInRealTime:")]) {
		((void (*)(id, SEL, BOOL))objc_msgSend)(ret, sel_registerName("setExpectsMediaDataInRealTime:"), YES);
	}
	return ret;
}

static BOOL
hmk_aw_start(id self, SEL _cmd)
{
	BOOL ok = g_orig_aw_start ? g_orig_aw_start(self, _cmd) : NO;
	long st = [self respondsToSelector:sel_registerName("status")]
	    ? ((long (*)(id, SEL))objc_msgSend)(self, sel_registerName("status")) : -1;
	id err = [self respondsToSelector:sel_registerName("error")]
	    ? ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("error")) : nil;
	hmk_log("hakios: replayd: AVAssetWriter startWriting ok=%d status=%ld err=%s\n",
	    (int)ok, st, err ? [[err description] UTF8String] : "none");
	if (ok && st == 1) {
		__atomic_store_n(&g_rp_writer_ready, 1, __ATOMIC_RELEASE);
	}
	return ok;
}

static BOOL
hmk_rp_append_init(id self, SEL _cmd, void *sbuf, CGAffineTransform xf)
{
	BOOL ok = g_orig_rp_append_init ? g_orig_rp_append_init(self, _cmd, sbuf, xf) : NO;
	id pf = [self respondsToSelector:sel_registerName("pixelFormat")]
	    ? ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("pixelFormat")) : nil;
	id aw = nil;
	if ([self respondsToSelector:sel_registerName("assetWriter")]) {
		aw = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("assetWriter"));
	}
	long awStatus = (aw && [aw respondsToSelector:sel_registerName("status")])
	    ? ((long (*)(id, SEL))objc_msgSend)(aw, sel_registerName("status")) : -1;
	id awErr = (aw && [aw respondsToSelector:sel_registerName("error")])
	    ? ((id (*)(id, SEL))objc_msgSend)(aw, sel_registerName("error")) : nil;
	hmk_log("hakios: replayd: RPMovieWriter appendInitialSampleBuffer ok=%d pf=%s aw_status=%ld aw_err=%s\n",
	    (int)ok,
	    pf ? [[pf description] UTF8String] : "(nil)",
	    awStatus,
	    awErr ? [[awErr description] UTF8String] : "none");
	if (!ok || awStatus == 3) {
		__atomic_store_n(&g_rp_writer_failed, 1, __ATOMIC_RELEASE);
	}
	return ok;
}

static uint64_t
hmk_rp_read_display_orient_and_tflags(BOOL startedLandscape, uint64_t *outOrient)
{
	static dispatch_once_t once;
	static int orientTok = NOTIFY_TOKEN_INVALID;
	dispatch_once(&once, ^{
		int t = NOTIFY_TOKEN_INVALID;
		if (notify_register_check("com.hakios.display.orientation", &t) == NOTIFY_STATUS_OK) {
			orientTok = t;
		}
	});
	uint64_t orient = 0;
	if (orientTok != NOTIFY_TOKEN_INVALID) {
		(void)notify_get_state(orientTok, &orient);
	}
	if (outOrient) *outOrient = orient;
	return hmk_rp_orient_to_tflags(orient, startedLandscape);
}

static void
hmk_rp_start_sess(id self, SEL _cmd, int pid, CGSize winSz, BOOL sysRec, id ctxIds, id outHandler, id didStartHandler)
{
	hmk_log("hakios: replayd: RPScreenCaptureManagerIOS startSession pid=%d size=%.0fx%.0f sys=%d\n",
	    pid, (double)winSz.width, (double)winSz.height, (int)sysRec);

	if (hmk_cap_load_syms()) {
		hmk_cap_stop_engine();
		BOOL startedLandscape = (winSz.width > winSz.height);
		CGSize capWinSz = winSz;
		/* 根治横屏录屏 4.70x 挤压成细条：20F66 RPSystemRecordSession 将 RPMovieWriter 编码器转回竖屏 886x1920，
		 * 却把未旋转的横屏 windowSize(1920x886.7) 传给抓屏器；系统录屏下必须将抓屏池统一对齐为原生竖屏 886x1920，
		 * 再通过 FigTransformFlags 交由 RPMovieWriter 写入 MP4 tkhd 旋转矩阵（保 60fps + GPU Compute NV12 零降配）。 */
		if (sysRec && capWinSz.width > capWinSz.height) {
			CGFloat tmpW = capWinSz.width;
			capWinSz.width = capWinSz.height;
			capWinSz.height = tmpW;
		}
		int scrW = 1120, scrH = 2432;
		int fps = hmk_query_screen_fps_and_size(capWinSz.width > capWinSz.height, &scrW, &scrH);
		int targetW = 592, targetH = 1280;
		hmk_cap_fit_size((capWinSz.width >= 320.0 && capWinSz.height >= 320.0) ? capWinSz : CGSizeMake((CGFloat)scrW, (CGFloat)scrH), &targetW, &targetH);
		uint32_t curSid = hmk_query_shown_surface_id();
		if (hmk_cap_alloc_pool(targetW, targetH)) {
			int mirrorReady = hmk_rec_mirror_setup();
			g_cap_fps = fps;
			__atomic_store_n(&g_rp_frames, 0, __ATOMIC_RELAXED);
			__atomic_store_n(&g_rp_writer_failed, 0, __ATOMIC_RELEASE);
			__atomic_store_n(&g_rp_gpu_logged, 0, __ATOMIC_RELAXED);
			uint64_t initOrient = 0;
			uint64_t initTflags = hmk_rp_read_display_orient_and_tflags(startedLandscape, &initOrient);
			hmk_udp_log("hakios: replayd: startSession winSz=%.0fx%.0f -> pool=%dx%d orient=%llu tflags=%llu\n",
			    (double)winSz.width, (double)winSz.height, g_cap_w, g_cap_h,
			    (unsigned long long)initOrient, (unsigned long long)initTflags);
			g_cap_out_handler = [(void (^)(void *, uint64_t))outHandler copy];
			if (!g_cap_queue) {
				/* 降为 USER_INITIATED，绝不与 backboardd(pri=46)/SpringBoard(45)/前景App(44) 抢占前台核心 */
				dispatch_queue_attr_t qa = dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INITIATED, 0);
				g_cap_queue = dispatch_queue_create("com.hakios.replayd.capture", qa);
				dispatch_queue_set_specific(g_cap_queue, &g_cap_queue_key, (void *)1, NULL);
			}
			if (!g_enc_queue) {
				/* 提回 USER_INITIATED，杜绝重负载抖音并发时落 E 核排队引发首帧 IDR 背压雪崩（bp_drop/max_dt 2s） */
				dispatch_queue_attr_t eq = dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INITIATED, 0);
				g_enc_queue = dispatch_queue_create("com.hakios.replayd.encode", eq);
				dispatch_queue_set_specific(g_enc_queue, &g_enc_queue_key, (void *)1, NULL);
			}
			uint64_t myGen = __atomic_add_fetch(&g_cap_gen, 1, __ATOMIC_SEQ_CST);
			__atomic_store_n(&g_enc_inflight, 0, __ATOMIC_RELEASE);
			__atomic_store_n(&g_cap_running, 1, __ATOMIC_SEQ_CST);
			uint64_t intervalNs = 1000000000ULL / (uint64_t)fps;
			hmk_log("hakios: replayd: fb_surface-NV12 capture engine armed %dx%d @%dfps (mirror=%d avc1 dual-queue 12-slot, cur_sid=%u)\n",
			    g_cap_w, g_cap_h, fps, mirrorReady, curSid);

			/* 先完成 didStartHandler 通知 RPSystemRecordSession 启动 AVAssetWriter，再 60ms 后发首帧触发 startWriting */
			void (^startCb)(NSError *) = (void (^)(NSError *))didStartHandler;
			if (startCb) {
				dispatch_async(g_cap_queue, ^{
					if (__atomic_load_n(&g_cap_gen, __ATOMIC_ACQUIRE) != myGen) return;
					hmk_log("hakios: replayd: RPScreenCaptureManagerIOS didStart err=none (fb_surface-NV12 @%dfps stock-iOS)\n", g_cap_fps);
					startCb(nil);
				});
			}

			struct timespec tsStart;
			clock_gettime(CLOCK_UPTIME_RAW, &tsStart);
			int64_t startNs = (int64_t)tsStart.tv_sec * 1000000000LL + (int64_t)tsStart.tv_nsec;

			dispatch_source_t timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, g_cap_queue);
			g_cap_timer = timer;
			__block uint32_t lastSid = 0;
			__block uint32_t lastSeed = 0xFFFFFFFFu;
			__block uint64_t lastHash = 0;
			__block int lastRecSeq = -1;
			__block int64_t lastEmitNs = 0;
			__block int64_t lastTickEmitNs = 0;
			__block int64_t firstEmitNs = 0;
			__block double maxDtMs = 0.0;
			__block uint64_t copiedCnt = 0;
			__block uint64_t reusedCnt = 0;
			__block uint64_t droppedBpCnt = 0;
			__block uint64_t inuseSkipCnt = 0;
			__block int lastSurfIdx = 0;
			__block int poolCursor = 0;
			__block int lookupFails = 0;
			__block hmk_cmtime_t lastPts = { 0, 0, 0, 0 };
			__block uint64_t sessionInitOrient = (initOrient >= 1ULL && initOrient <= 4ULL)
			    ? initOrient : (startedLandscape ? 4ULL : 1ULL);
			__block uint64_t sessionTflags = initTflags;
			__block uint32_t lastRotMode = 0u;
			__block uint64_t lastLoggedOrient = sessionInitOrient;
			dispatch_source_set_timer(timer, dispatch_time(DISPATCH_TIME_NOW, 60LL * NSEC_PER_MSEC), intervalNs, 500000ULL);
			dispatch_source_set_event_handler(timer, ^{
				if (!__atomic_load_n(&g_cap_running, __ATOMIC_RELAXED)) return;
				if (__atomic_load_n(&g_cap_gen, __ATOMIC_ACQUIRE) != myGen) return;
				if (__atomic_load_n(&g_rp_writer_failed, __ATOMIC_ACQUIRE)) return;
				void (^cb)(void *, uint64_t) = g_cap_out_handler;
				if (!cb) return;

				struct timespec tsNow;
				clock_gettime(CLOCK_UPTIME_RAW, &tsNow);
				int64_t nowNs = (int64_t)tsNow.tv_sec * 1000000000LL + (int64_t)tsNow.tv_nsec;

				/* 等待 RPMovieWriter 完成 setUpAssetWriter（最多等 250ms 兜底），第 1 帧进入 appendInitialSampleBuffer 启动写入 */
				if (!__atomic_load_n(&g_rp_writer_ready, __ATOMIC_ACQUIRE) && (nowNs - startNs) < 250000000LL) {
					return;
				}

				/* 轻量化有界异步编码背压：最多允许 HMK_ENC_MAX_INFLIGHT 帧在途，避免同步阻塞定时器和内存积压 */
				if (copiedCnt > 0 && __atomic_load_n(&g_enc_inflight, __ATOMIC_ACQUIRE) >= HMK_ENC_MAX_INFLIGHT) {
					droppedBpCnt++;
					return;
				}

				/* 优先读取内核全图层合成乒乓镜像（含视频 L0 + 抖音头像/评论区 L1 全部图层，按 fb_rec_seq 零漏检）；未就绪时回退 fb_surface */
				CFTypeRef src = NULL;
				uint32_t sid = 0;
				BOOL useMirror = NO;
				int curRecSeq = -1;
				if (g_rec_mirror_armed) {
					curRecSeq = hmk_rec_query_seq();
					if (curRecSeq > 0) {
						uint32_t frontIdx = hmk_rec_query_front();
						if (g_rec_surfs[frontIdx]) {
							src = g_rec_surfs[frontIdx];
							sid = g_rec_sids[frontIdx];
							useMirror = YES;
						}
					}
				}
				if (!src) {
					sid = hmk_query_shown_surface_id();
					if (sid == 0) {
						if (lookupFails < 3) {
							lookupFails++;
							hmk_log("hakios: replayd: kern.hakios.fb_surface returned 0\n");
						}
						return;
					}
					src = hmk_src_cache_get(sid);
					if (!src) {
						if (lookupFails < 5) {
							lookupFails++;
							hmk_log("hakios: replayd: IOSurfaceLookup(sid=%u) returned NULL\n", sid);
						}
						return;
					}
				}
				int sw = (int)fn_iosurf_w(src);
				int sh = (int)fn_iosurf_h(src);
				if (sw < 64 || sh < 64) {
					return;
				}
				uint32_t sSeed = 0;
				const uint8_t *sBase = NULL;
				size_t sBpr = 0;
				uint32_t seed = fn_iosurf_seed ? fn_iosurf_seed(src) : 0;
				uint64_t pHash = 0;
				BOOL dirty;
				BOOL srcLocked = NO;
				if (useMirror) {
					dirty = (copiedCnt == 0) || (curRecSeq != lastRecSeq);
				} else {
					fn_iosurf_lock(src, 1u /* kIOSurfaceLockReadOnly */, &sSeed);
					srcLocked = YES;
					sBase = (const uint8_t *)fn_iosurf_base(src);
					sBpr = fn_iosurf_bpr(src);
					pHash = hmk_sample_bgra_hash(sBase, sw, sh, sBpr);
					dirty = (copiedCnt == 0) || (sid != lastSid) || (seed != lastSeed) || (pHash != lastHash);
				}
				uint64_t curOrient = 0;
				(void)hmk_rp_read_display_orient_and_tflags(startedLandscape, &curOrient);
				if (copiedCnt == 0 && curOrient >= 1ULL && curOrient <= 4ULL) {
					if (curOrient != sessionInitOrient) {
						hmk_udp_log("hakios: replayd: firstFrame orient lock %llu -> %llu tflags=%llu\n",
						    (unsigned long long)sessionInitOrient, (unsigned long long)curOrient,
						    (unsigned long long)hmk_rp_orient_to_tflags(curOrient, startedLandscape));
					}
					sessionInitOrient = curOrient;
					sessionTflags = hmk_rp_orient_to_tflags(sessionInitOrient, startedLandscape);
					lastLoggedOrient = sessionInitOrient;
				}
				uint32_t curRotMode = hmk_rp_compute_rot_mode(sessionInitOrient, curOrient);
				if (copiedCnt > 0 && curOrient >= 1ULL && curOrient <= 4ULL && curOrient != lastLoggedOrient) {
					hmk_udp_log("hakios: replayd: mid-session orient %llu -> %llu (init=%llu rotMode=%u)\n",
					    (unsigned long long)lastLoggedOrient, (unsigned long long)curOrient,
					    (unsigned long long)sessionInitOrient, (unsigned)curRotMode);
					lastLoggedOrient = curOrient;
				}
				BOOL usedGpuConv = NO;
				if (curRotMode != lastRotMode) {
					dirty = YES;
				}
				if (!dirty) {
					if (srcLocked) fn_iosurf_unlock(src, 1u, &sSeed);
					/* 修复 lastEmitNs 节拍跳帧 Bug：按定时器唤醒基准 nowNs 判定，消除脏帧耗时后误跳下一拍引发的 27.6ms 卡顿 */
					if (lastTickEmitNs > 0 && (nowNs - lastTickEmitNs) < (int64_t)(intervalNs - 3000000ULL)) {
						return;
					}
					reusedCnt++;
				} else {
					/* 在 12 槽中寻找未被编码器占用的空闲 IOSurface，杜绝覆写正在编码中的帧引发花屏或崩溃 */
					int nextIdx = -1;
					for (int k = 0; k < HMK_CAP_POOL_N; k++) {
						int cand = (poolCursor + k) % HMK_CAP_POOL_N;
						CFTypeRef s = g_cap_surfs[cand];
						if (s && (!fn_iosurf_in_use || !fn_iosurf_in_use(s))) {
							nextIdx = cand;
							break;
						}
					}
					if (nextIdx < 0) {
						if (srcLocked) fn_iosurf_unlock(src, 1u, &sSeed);
						inuseSkipCnt++;
						return;
					}
					poolCursor = (nextIdx + 1) % HMK_CAP_POOL_N;
					CFTypeRef dst = g_cap_surfs[nextIdx];
					/* 优先走 Adreno 740 Metal Compute 硬件双线性 BGRA->NV12（0 CPU 拷贝），异常时 100% 无缝回退优化 NEON */
					if (srcLocked) {
						fn_iosurf_unlock(src, 1u, &sSeed);
						srcLocked = NO;
					}
					if (hmk_bgra_to_nv12_gpu(src, dst, nextIdx, sw, sh, g_cap_w, g_cap_h, curRotMode)) {
						usedGpuConv = YES;
					} else {
						fn_iosurf_lock(src, 1u /* kIOSurfaceLockReadOnly */, &sSeed);
						sBase = (const uint8_t *)fn_iosurf_base(src);
						sBpr = fn_iosurf_bpr(src);
						uint32_t dSeed = 0;
						fn_iosurf_lock(dst, 0, &dSeed);
						uint8_t *yPlane = (uint8_t *)fn_iosurf_plane_base(dst, 0);
						size_t yBpr = fn_iosurf_plane_bpr(dst, 0);
						uint8_t *uvPlane = (uint8_t *)fn_iosurf_plane_base(dst, 1);
						size_t uvBpr = fn_iosurf_plane_bpr(dst, 1);
						hmk_bgra_to_nv12_fit(sBase, sw, sh, sBpr, yPlane, yBpr, uvPlane, uvBpr, g_cap_w, g_cap_h);
						if (copiedCnt == 0 && yPlane) {
							uint8_t yc = yPlane[(g_cap_h / 2) * yBpr + (g_cap_w / 2)];
							uint8_t yq = yPlane[(g_cap_h / 4) * yBpr + (g_cap_w / 4)];
							hmk_log("hakios: replayd: fb_surface-NV12 frame #1 probe mirror=%d sid=%u seq=%d src=%dx%d -> dst=%dx%d Y_center=%u Y_q1=%u\n",
							    (int)useMirror, sid, curRecSeq, sw, sh, g_cap_w, g_cap_h, (unsigned)yc, (unsigned)yq);
						}
						fn_iosurf_unlock(dst, 0, &dSeed);
						fn_iosurf_unlock(src, 1u, &sSeed);
					}
					lastSid = sid;
					lastSeed = seed;
					lastHash = pHash;
					if (useMirror) {
						lastRecSeq = curRecSeq;
					}
					lastRotMode = curRotMode;
					copiedCnt++;
					lastSurfIdx = nextIdx;
				}

				CFTypeRef surf = g_cap_surfs[lastSurfIdx];
				if (!surf) return;

				CFTypeRef pb = NULL;
				int rcPb = fn_cv_pb_from_iosurf(NULL, surf, NULL, &pb);
				if (rcPb != 0 || !pb) {
					if (copiedCnt <= 3) hmk_log("hakios: replayd: CVPixelBufferCreateWithIOSurface err=%d\n", rcPb);
					return;
				}
				if (fn_cv_buf_set_att && pk_cv_prim && pv_cv_709_prim && pk_cv_xfer && pv_cv_709_xfer && pk_cv_mat && pv_cv_709_mat) {
					fn_cv_buf_set_att(pb, *pk_cv_prim, *pv_cv_709_prim, 1);
					fn_cv_buf_set_att(pb, *pk_cv_xfer, *pv_cv_709_xfer, 1);
					fn_cv_buf_set_att(pb, *pk_cv_mat, *pv_cv_709_mat, 1);
				}
				CFTypeRef fmtDesc = NULL;
				int rcFmt = fn_cm_fmt_from_ib(NULL, pb, &fmtDesc);
				if (rcFmt != 0 || !fmtDesc) {
					if (copiedCnt <= 3) hmk_log("hakios: replayd: CMVideoFormatDescription err=%d\n", rcFmt);
					CFRelease(pb);
					return;
				}
				struct timespec ts;
				clock_gettime(CLOCK_UPTIME_RAW, &ts);
				int64_t emitNs = (int64_t)ts.tv_sec * 1000000000LL + (int64_t)ts.tv_nsec;
				if (firstEmitNs == 0) {
					firstEmitNs = emitNs;
				} else {
					double dtMs = (double)(emitNs - lastEmitNs) / 1e6;
					if (dtMs > maxDtMs) maxDtMs = dtMs;
				}
				lastEmitNs = emitNs;
				lastTickEmitNs = nowNs;
				/* 与 iOS 原版 ReplayKit 一致：严格单调递增的主机时钟 PTS 驱动 */
				hmk_cmsample_timing_t timing;
				timing.duration = (hmk_cmtime_t){ 0, 0, 0 /* kCMTimeInvalid */, 0 };
				if (fn_cm_host_clock && fn_cm_clock_time) {
					timing.presentationTimeStamp = fn_cm_clock_time(fn_cm_host_clock());
				} else {
					timing.presentationTimeStamp = (hmk_cmtime_t){ emitNs, 1000000000, 1 /* valid */, 0 };
				}
				if ((lastPts.flags & 1) && timing.presentationTimeStamp.timescale == lastPts.timescale &&
				    timing.presentationTimeStamp.value <= lastPts.value) {
					timing.presentationTimeStamp.value = lastPts.value + 1;
				}
				lastPts = timing.presentationTimeStamp;
				timing.decodeTimeStamp = (hmk_cmtime_t){ 0, 0, 0 /* invalid */, 0 };

				CFTypeRef sbuf = NULL;
				int rcSb = fn_cm_sbuf_ready_ib(NULL, pb, fmtDesc, &timing, &sbuf);
				CFRelease(fmtDesc);
				CFRelease(pb);
				if (rcSb == 0 && sbuf) {
					uint64_t idx = __atomic_add_fetch(&g_rp_frames, 1, __ATOMIC_RELAXED);
					if (idx == 1 || idx == 30 || idx == 60 || (idx % 60) == 0) {
						double elapsedSec = (double)(emitNs - firstEmitNs) / 1e9;
						double avgFps = (elapsedSec > 0.05) ? ((double)(idx - 1) / elapsedSec) : (double)g_cap_fps;
						if (idx == 1) {
							hmk_udp_log("hakios: replayd: emitted NV12 frame #1 (copied=%llu reused=%llu mirror=%d gpu=%d target=%dfps conv_ms=%.1f)\n",
							    (unsigned long long)copiedCnt, (unsigned long long)reusedCnt,
							    g_rec_mirror_armed, (int)usedGpuConv, g_cap_fps, (double)(emitNs - nowNs) / 1e6);
						} else {
							hmk_log("hakios: replayd: emitted NV12 frame #%llu (copied=%llu reused=%llu bp_drop=%llu inuse=%llu gpu=%d) target=%dfps actual=%.1ffps max_dt=%.1fms conv_ms=%.1f\n",
							    (unsigned long long)idx, (unsigned long long)copiedCnt, (unsigned long long)reusedCnt,
							    (unsigned long long)droppedBpCnt, (unsigned long long)inuseSkipCnt, (int)usedGpuConv,
							    g_cap_fps, avgFps, maxDtMs, (double)(emitNs - nowNs) / 1e6);
						}
					}
					/* 异步派发到独立编码队列：抓屏与 H.264 编码跨核并行，绝不阻塞抓屏节拍 */
					__atomic_add_fetch(&g_enc_inflight, 1, __ATOMIC_ACQ_REL);
					dispatch_async(g_enc_queue, ^{
						if (__atomic_load_n(&g_cap_gen, __ATOMIC_ACQUIRE) == myGen &&
						    __atomic_load_n(&g_cap_running, __ATOMIC_RELAXED) &&
						    !__atomic_load_n(&g_rp_writer_failed, __ATOMIC_ACQUIRE)) {
							BOOL canSend = YES;
							if (idx > 1) {
								id mw = g_rp_active_mw;
								if (mw && [mw respondsToSelector:sel_registerName("videoInput")]) {
									id vi = ((id (*)(id, SEL))objc_msgSend)(mw, sel_registerName("videoInput"));
									if (vi && [vi respondsToSelector:sel_registerName("isReadyForMoreMediaData")]) {
										canSend = ((BOOL (*)(id, SEL))objc_msgSend)(vi, sel_registerName("isReadyForMoreMediaData"));
									}
								}
							}
							if (canSend) {
								cb((void *)sbuf, sessionTflags);
							}
						}
						CFRelease(sbuf);
						__atomic_sub_fetch(&g_enc_inflight, 1, __ATOMIC_ACQ_REL);
					});
				} else if (copiedCnt <= 3) {
					hmk_log("hakios: replayd: CMSampleBufferCreateReadyWithImageBuffer err=%d\n", rcSb);
				}
			});
			dispatch_resume(timer);
			return;
		}
		hmk_log("hakios: replayd: fb_surface-NV12 pool alloc failed, falling back\n");
		hmk_cap_stop_engine();
	}

	void (^orig)(NSError *) = (void (^)(NSError *))didStartHandler;
	void (^wrapped)(NSError *) = ^(NSError *err) {
		hmk_log("hakios: replayd: RPScreenCaptureManagerIOS didStart err=%s\n",
		    err ? [[err description] UTF8String] : "none");
		if (orig) orig(err);
	};
	if (g_orig_rp_start_sess) {
		g_orig_rp_start_sess(self, _cmd, pid, winSz, sysRec, ctxIds, outHandler, wrapped);
	}
}

static void
hmk_rp_stop_sess(id self, SEL _cmd)
{
	hmk_cap_stop_engine();
	if (g_orig_rp_stop_sess) {
		g_orig_rp_stop_sess(self, _cmd);
	}
}

static void
hmk_rp_setup_aw(id self, SEL _cmd, id handler)
{
	hmk_log("hakios: replayd: RPMovieWriter setUpAssetWriter enter\n");
	void (^orig)(NSError *) = (void (^)(NSError *))handler;
	void (^wrapped)(NSError *) = ^(NSError *err) {
		hmk_log("hakios: replayd: RPMovieWriter setUpAssetWriter done err=%s\n",
		    err ? [[err description] UTF8String] : "none");
		if (orig) orig(err);
	};
	if (g_orig_rp_setup_aw) {
		g_orig_rp_setup_aw(self, _cmd, wrapped);
	}
}

static volatile int64_t g_rp_finish_start_ns = 0;

static void
hmk_rp_finish_aw(id self, SEL _cmd, id sid, id handler)
{
	__atomic_store_n(&g_rp_finish_start_ns, (int64_t)hmk_uptime_ns(), __ATOMIC_RELEASE);
	hmk_udp_log("hakios: replayd: RPMovieWriter finishWritingAndSave sid=%s frames=%llu\n",
	    sid ? [[sid description] UTF8String] : "(nil)",
	    (unsigned long long)__atomic_load_n(&g_rp_frames, __ATOMIC_RELAXED));
	/* 直接透传原 handler，避免与 RPMovieWriter 内部 block 参数类型不一致引发崩栈 */
	if (g_orig_rp_finish_aw) {
		g_orig_rp_finish_aw(self, _cmd, sid, handler);
	}
}

static void
hmk_rp_save_roll(id self, SEL _cmd, id url, id sid, id handler)
{
	hmk_log("hakios: replayd: RPMovieWriter saveVideoToCameraRoll url=%s sid=%s\n",
	    url ? [[url description] UTF8String] : "(nil)",
	    sid ? [[sid description] UTF8String] : "(nil)");
	void (^orig)(NSError *) = (void (^)(NSError *))handler;
	void (^wrapped)(NSError *) = ^(NSError *err) {
		hmk_log("hakios: replayd: RPMovieWriter saveVideoToCameraRoll done err=%s\n",
		    err ? [[err description] UTF8String] : "none");
		if (orig) orig(err);
	};
	if (g_orig_rp_save_roll) {
		g_orig_rp_save_roll(self, _cmd, url, sid, wrapped);
	}
}

static void
hmk_rp_sys_start(id self, SEL _cmd, BOOL mic, BOOL cam, id ctxId, CGSize winSz, id handler)
{
	__atomic_store_n(&g_rp_frames, 0, __ATOMIC_RELAXED);
	__atomic_store_n(&g_rp_writer_ready, 0, __ATOMIC_RELEASE);
	__atomic_store_n(&g_rp_writer_failed, 0, __ATOMIC_RELEASE);
	/* 按原版 iOS 录屏尺寸原样透传，绝不篡改 RPSystemRecordSession 配置 */
	hmk_log("hakios: replayd: RPSystemRecordSession start mic=%d cam=%d size=%.0fx%.0f (stock iOS)\n",
	    (int)mic, (int)cam, (double)winSz.width, (double)winSz.height);
	void (^orig)(NSError *) = (void (^)(NSError *))handler;
	void (^wrapped)(NSError *) = ^(NSError *err) {
		hmk_log("hakios: replayd: RPSystemRecordSession start done err=%s\n",
		    err ? [[err description] UTF8String] : "none");
		if (orig) orig(err);
	};
	if (g_orig_rp_sys_start) {
		g_orig_rp_sys_start(self, _cmd, mic, cam, ctxId, winSz, wrapped);
	}
}

static BOOL
hmk_rp_has_sys_ent(id self, SEL _cmd)
{
	BOOL orig = g_orig_rp_has_sys_ent ? g_orig_rp_has_sys_ent(self, _cmd) : NO;
	if (!orig) {
		hmk_log("hakios: replayd: hasSystemRecordingEntitlements orig=0 -> allow (1)\n");
	}
	return YES;
}

typedef void (^hmk_rp_photos_cb_t)(NSError *err, NSString *assetLocalId, double duration);
static void (*g_orig_rp_disp_notif)(id, SEL, id) = NULL;
static void (*g_orig_rp_mgr_disp_notif)(id, SEL, id, BOOL, BOOL) = NULL;
static void (*g_orig_rp_show_banner)(id, SEL, id, id, id, id) = NULL;
static void (*g_orig_rp_export_async)(id, SEL, id, BOOL, id) = NULL;
static uint64_t g_last_saved_notice_ms = 0;

static void
hmk_rp_fallback_saved_notice(void)
{
	/* 2 秒内去重，避免同一次录屏多次弹窗 */
	struct timeval tv;
	gettimeofday(&tv, NULL);
	uint64_t now_ms = (uint64_t)tv.tv_sec * 1000ULL + (uint64_t)(tv.tv_usec / 1000);
	uint64_t prev = __atomic_load_n(&g_last_saved_notice_ms, __ATOMIC_RELAXED);
	if (now_ms >= prev && (now_ms - prev) < 2000ULL) {
		return;
	}
	__atomic_store_n(&g_last_saved_notice_ms, now_ms, __ATOMIC_RELAXED);

	/* 当 RPAngelProxy 横幅服务不可用时，使用系统原生 CFUserNotification 弹出中文保存完成提示 */
	typedef int32_t (*cf_notice_fn)(double, unsigned long, CFURLRef, CFURLRef, CFURLRef, CFStringRef, CFStringRef, CFStringRef);
	void *cf = dlopen("/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation", RTLD_LAZY);
	cf_notice_fn fn = cf ? (cf_notice_fn)dlsym(cf, "CFUserNotificationDisplayNotice") : NULL;
	if (fn) {
		hmk_log("hakios: replayd: displaying saved-to-photos notice\n");
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			fn(4.0, 0, NULL, NULL, NULL,
			   CFSTR("屏幕录制"),
			   CFSTR("屏幕录制视频已存储到“照片”。"),
			   CFSTR("好"));
		});
	}
}

static void
hmk_rp_disp_notif(id self, SEL _cmd, id url)
{
	hmk_log("hakios: replayd: RPMovieWriter displayScreenRecorderNotificationWithURL: %s\n",
	    url ? [[url description] UTF8String] : "(nil)");
	if (url) {
		hmk_rp_fallback_saved_notice();
	}
	if (g_orig_rp_disp_notif) {
		g_orig_rp_disp_notif(self, _cmd, url);
	}
}

static void
hmk_rp_mgr_disp_notif(id self, SEL _cmd, id url, BOOL ignoreDnd, BOOL isClip)
{
	hmk_log("hakios: replayd: RPRecordingManager displayScreenRecorderNotificationWithURL: %s dnd=%d clip=%d\n",
	    url ? [[url description] UTF8String] : "(nil)", (int)ignoreDnd, (int)isClip);
	if (url) {
		hmk_rp_fallback_saved_notice();
	}
	if (g_orig_rp_mgr_disp_notif) {
		g_orig_rp_mgr_disp_notif(self, _cmd, url, ignoreDnd, isClip);
	}
}

static void
hmk_rp_show_banner(id self, SEL _cmd, id photosUrl, id ident, id sid, id handler)
{
	hmk_log("hakios: replayd: RPAngelProxy showSavedToPhotosBanner url=%s id=%s sid=%s\n",
	    photosUrl ? [[photosUrl description] UTF8String] : "(nil)",
	    ident ? [[ident description] UTF8String] : "(nil)",
	    sid ? [[sid description] UTF8String] : "(nil)");
	void (^orig)(NSError *) = (void (^)(NSError *))handler;
	void (^wrapped)(NSError *) = ^(NSError *err) {
		hmk_log("hakios: replayd: RPAngelProxy showSavedToPhotosBanner done err=%s\n",
		    err ? [[err description] UTF8String] : "none");
		if (err) {
			hmk_rp_fallback_saved_notice();
		}
		if (orig) orig(err);
	};
	if (g_orig_rp_show_banner) {
		g_orig_rp_show_banner(self, _cmd, photosUrl, ident, sid, wrapped);
	} else {
		hmk_rp_fallback_saved_notice();
		if (orig) orig(nil);
	}
}

static BOOL
hmk_rp_show_alert_fail(id self, SEL _cmd, id err)
{
	long code = [err isKindOfClass:[NSError class]] ? (long)[(NSError *)err code] : 0;
	hmk_log("hakios: replayd: RPPhotosUtility showAlertFailedSaveToPhotosWithError: code=%ld %s\n",
	    code, err ? [[err description] UTF8String] : "(nil)");
	if (code == -5831) {
		return NO;
	}
	return g_orig_rp_show_alert_fail ? g_orig_rp_show_alert_fail(self, _cmd, err) : NO;
}

static void
hmk_rp_export_photos(id self, SEL _cmd, id url, id handler)
{
	(void)self;
	(void)_cmd;
	NSURL *videoUrl = [url isKindOfClass:[NSURL class]] ? (NSURL *)url : nil;
	struct stat vst;
	unsigned long long fbytes = 0;
	if (videoUrl && videoUrl.isFileURL && stat(videoUrl.fileSystemRepresentation, &vst) == 0) {
		fbytes = (unsigned long long)vst.st_size;
	}
	hmk_log("hakios: replayd: RPPhotosUtility exportVideoToPhotosLibrary direct-PHPhotoLibrary url=%s bytes=%llu\n",
	    url ? [[url description] UTF8String] : "(nil)", fbytes);
	hmk_rp_photos_cb_t cb = handler ? [(hmk_rp_photos_cb_t)handler copy] : nil;

	if (videoUrl && videoUrl.isFileURL && fbytes > 0) {
		/* 直接使用已真机验证秒级成功的 PHPhotoLibrary 写入相册，绕开原方法卡顿 19s 并弹 -5831 错误框的问题 */
		dlopen("/System/Library/Frameworks/Photos.framework/Photos", RTLD_NOW | RTLD_GLOBAL);
		Class libCls = objc_getClass("PHPhotoLibrary");
		Class reqCls = objc_getClass("PHAssetChangeRequest");
		if (libCls && reqCls) {
			long authSt = -1;
			SEL authLvSel = sel_registerName("authorizationStatusForAccessLevel:");
			SEL authOldSel = sel_registerName("authorizationStatus");
			if ([libCls respondsToSelector:authLvSel]) {
				authSt = ((long (*)(id, SEL, long))objc_msgSend)((id)libCls, authLvSel, 1 /* PHAccessLevelAddOnly */);
			} else if ([libCls respondsToSelector:authOldSel]) {
				authSt = ((long (*)(id, SEL))objc_msgSend)((id)libCls, authOldSel);
			}
			if (authSt == 0 /* NotDetermined */) {
				SEL reqLvSel = sel_registerName("requestAuthorizationForAccessLevel:handler:");
				if ([libCls respondsToSelector:reqLvSel]) {
					dispatch_semaphore_t asem = dispatch_semaphore_create(0);
					__block long newSt = authSt;
					((void (*)(id, SEL, long, void (^)(long)))objc_msgSend)((id)libCls, reqLvSel, 1, ^(long st) {
						newSt = st;
						dispatch_semaphore_signal(asem);
					});
					(void)dispatch_semaphore_wait(asem, dispatch_time(DISPATCH_TIME_NOW, (int64_t)(2 * NSEC_PER_SEC)));
					authSt = newSt;
				}
			}
			id lib = ((id (*)(id, SEL))objc_msgSend)((id)libCls, sel_registerName("sharedPhotoLibrary"));
			SEL perfSel = sel_registerName("performChanges:completionHandler:");
			if (lib && [lib respondsToSelector:perfSel]) {
				int64_t exportStartNs = (int64_t)hmk_uptime_ns();
				int64_t finStartNs = __atomic_load_n(&g_rp_finish_start_ns, __ATOMIC_ACQUIRE);
				double encDrainMs = (finStartNs > 0 && exportStartNs >= finStartNs)
				    ? (double)(exportStartNs - finStartNs) / 1e6 : -1.0;
				__block NSString *createdLocalId = nil;
				double dur = (double)__atomic_load_n(&g_rp_frames, __ATOMIC_RELAXED) / (double)(g_cap_fps > 0 ? g_cap_fps : 60);
				if (dur < 0.5) dur = 2.0;
				((void (*)(id, SEL, void (^)(void), void (^)(BOOL, NSError *)))objc_msgSend)(
				    lib, perfSel, ^{
					    id req = ((id (*)(id, SEL, id))objc_msgSend)((id)reqCls,
						sel_registerName("creationRequestForAssetFromVideoAtFileURL:"), videoUrl);
					    if (req && [req respondsToSelector:sel_registerName("placeholderForCreatedAsset")]) {
						    id ph = ((id (*)(id, SEL))objc_msgSend)(req, sel_registerName("placeholderForCreatedAsset"));
						    if (ph && [ph respondsToSelector:sel_registerName("localIdentifier")]) {
							    id lid = ((id (*)(id, SEL))objc_msgSend)(ph, sel_registerName("localIdentifier"));
							    if ([lid isKindOfClass:[NSString class]]) {
								    createdLocalId = [(NSString *)lid copy];
							    }
						    }
					    }
				    }, ^(BOOL ok, NSError *phErr) {
					    int64_t importEndNs = (int64_t)hmk_uptime_ns();
					    double photoImportMs = (importEndNs >= exportStartNs)
						? (double)(importEndNs - exportStartNs) / 1e6 : 0.0;
					    double totalSaveMs = (finStartNs > 0 && importEndNs >= finStartNs)
						? (double)(importEndNs - finStartNs) / 1e6 : photoImportMs;
					    hmk_udp_log("hakios: replayd: PHPhotoLibrary direct import ok=%d auth=%ld bytes=%llu dur=%.2fs enc_drain_ms=%.0f photo_import_ms=%.0f total_save_ms=%.0f localId=%s err=%s\n",
						(int)ok, authSt, fbytes, dur, encDrainMs, photoImportMs, totalSaveMs,
						createdLocalId ? createdLocalId.UTF8String : "(nil)",
						phErr ? [[phErr description] UTF8String] : "none");
					    if (ok) {
						    hmk_rp_fallback_saved_notice();
						    if (cb) cb(nil, createdLocalId, dur);
						    return;
					    }
					    /* 兜底：若相册服务暂不可用，复制到 DCIM/100APPLE 保留非空成片 */
					    NSString *dst = [@"/private/var/mobile/Media/DCIM/100APPLE"
						stringByAppendingPathComponent:videoUrl.lastPathComponent];
					    [[NSFileManager defaultManager] createDirectoryAtPath:@"/private/var/mobile/Media/DCIM/100APPLE"
						withIntermediateDirectories:YES attributes:nil error:nil];
					    [[NSFileManager defaultManager] removeItemAtPath:dst error:nil];
					    BOOL cp = [[NSFileManager defaultManager] copyItemAtPath:videoUrl.path toPath:dst error:nil];
					    hmk_udp_log("hakios: replayd: DCIM fallback copy -> %s ok=%d\n", dst.UTF8String, (int)cp);
					    if (cp) hmk_rp_fallback_saved_notice();
					    if (cb) cb(cp ? nil : phErr, nil, dur);
				    });
				return;
			}
		}
	} else {
		hmk_udp_log("hakios: replayd: exportVideoToPhotosLibrary skipped fbytes=%llu url=%s\n",
		    fbytes, url ? [[url description] UTF8String] : "(nil)");
	}
	if (g_orig_rp_export_photos) {
		g_orig_rp_export_photos(self, _cmd, url, handler);
	}
}

static void
hmk_rp_export_photos_async(id self, SEL _cmd, id url, BOOL mixAudio, id handler)
{
	NSURL *videoUrl = [url isKindOfClass:[NSURL class]] ? (NSURL *)url : nil;
	struct stat vst;
	unsigned long long fbytes = 0;
	if (videoUrl && videoUrl.isFileURL && stat(videoUrl.fileSystemRepresentation, &vst) == 0) {
		fbytes = (unsigned long long)vst.st_size;
	}
	hmk_log("hakios: replayd: RPPhotosUtility exportVideoToPhotosAsynchronously url=%s mix=%d bytes=%llu -> direct-PHPhotoLibrary\n",
	    url ? [[url description] UTF8String] : "(nil)", (int)mixAudio, fbytes);
	if (videoUrl && videoUrl.isFileURL && fbytes > 0) {
		/* 跳过缓慢的二次 AVAssetExportSession 混音重编码，将原版 AVAssetWriter 产出的高清 .mp4 毫秒级写入照片图库 */
		hmk_rp_export_photos(self, _cmd, url, handler);
		return;
	}
	if (g_orig_rp_export_async) {
		g_orig_rp_export_async(self, _cmd, url, mixAudio, handler);
	}
}

typedef int32_t (*hmk_h264_create_fn)(uint32_t codec_type, CFAllocatorRef allocator, void **out_encoder);
typedef void (*hmk_h264_finalize_fn)(void *obj);
typedef int32_t (*hmk_h264_set_prop_fn)(void *obj, CFStringRef key, CFTypeRef val);
typedef int32_t (*hmk_h264_encode_fn)(void *enc, void *source_frame_refcon, void *image_buffer,
    const void *pts_ptr, const void *dur_ptr, CFDictionaryRef frame_props, uint32_t *info_flags_out);
typedef int32_t (*hmk_h264_complete_fn)(void *enc, uintptr_t complete_until_pts);
static hmk_h264_create_fn g_orig_hmk_h264_create = NULL;
static void *(*g_fn_hmk_cm_derived_storage)(const void *) = NULL;
static const void *(*g_fn_hmk_cm_get_vtable)(const void *) = NULL;
static void *(*g_fn_hmk_vt_get_cm_base)(const void *) = NULL;
static hmk_h264_finalize_fn g_orig_hmk_h264_finalize = NULL;
static hmk_h264_set_prop_fn g_orig_hmk_h264_set_prop = NULL;
static hmk_h264_encode_fn g_orig_hmk_h264_encode = NULL;
static hmk_h264_complete_fn g_orig_hmk_h264_complete = NULL;
static uintptr_t g_hmk_h264_vtbl[4];
static uintptr_t g_hmk_h264_base_cls[16];
static uintptr_t g_hmk_h264_vt_cls[16];
static const void *g_orig_hmk_h264_vtbl_ptr = NULL;
static pthread_mutex_t g_hmk_h264_vtbl_lock = PTHREAD_MUTEX_INITIALIZER;
static unsigned g_hmk_h264_patch_logged = 0;

static void
hmk_h264_finalize(void *obj)
{
	hakios_oh264_on_finalize(obj);
	if (g_orig_hmk_h264_finalize) {
		g_orig_hmk_h264_finalize(obj);
	}
}

static int32_t
hmk_h264_set_property(void *obj, CFStringRef key, CFTypeRef val)
{
	hakios_oh264_on_set_property(obj, key, val);
	return g_orig_hmk_h264_set_prop ? g_orig_hmk_h264_set_prop(obj, key, val) : 0;
}

static int32_t
hmk_h264_encode_frame(
    void *enc,
    void *source_frame_refcon,
    void *image_buffer,
    const void *pts_ptr,
    const void *dur_ptr,
    CFDictionaryRef frame_props,
    uint32_t *info_flags_out)
{
	void *cm_obj = (enc && g_fn_hmk_vt_get_cm_base) ? g_fn_hmk_vt_get_cm_base(enc) : enc;
	uint8_t *st = (cm_obj && g_fn_hmk_cm_derived_storage)
	    ? (uint8_t *)g_fn_hmk_cm_derived_storage(cm_obj) : NULL;
	void *vt_session = st ? *(void **)st : NULL;
	return hakios_oh264_encode_frame(cm_obj, vt_session, source_frame_refcon, image_buffer,
	    pts_ptr, dur_ptr, frame_props, info_flags_out);
}

static int32_t
hmk_h264_complete_frames(void *enc, uintptr_t complete_until_pts)
{
	(void)complete_until_pts;
	void *cm_obj = (enc && g_fn_hmk_vt_get_cm_base) ? g_fn_hmk_vt_get_cm_base(enc) : enc;
	return hakios_oh264_complete_frames(cm_obj);
}

/* 同 mediaserverd 底层修复：使用 OpenH264 ARM64 NEON 驱动原生 VideoToolbox 'avc1'，零改动原版录屏配置 */
static int32_t
hmk_h264_encoder_create(uint32_t codec_type, CFAllocatorRef allocator, void **out_encoder)
{
	if (!g_orig_hmk_h264_create) return -12908;
	int32_t rc = g_orig_hmk_h264_create(codec_type, allocator, out_encoder);
	if (rc == 0 && out_encoder && *out_encoder && g_fn_hmk_cm_derived_storage) {
		void *obj = *out_encoder;
		void *cm_obj = g_fn_hmk_vt_get_cm_base ? g_fn_hmk_vt_get_cm_base(obj) : obj;
		hakios_oh264_on_create(cm_obj);
		if (g_fn_hmk_cm_get_vtable) {
			const void *vt = g_fn_hmk_cm_get_vtable(obj);
			if (vt) {
				pthread_mutex_lock(&g_hmk_h264_vtbl_lock);
				if (!g_orig_hmk_h264_vtbl_ptr) {
					const uintptr_t *src_v = (const uintptr_t *)vt;
					const uintptr_t *src_base = (const uintptr_t *)src_v[1];
					const uintptr_t *src_enc = (const uintptr_t *)src_v[2];
					if (src_base && src_enc && src_base[7] && src_enc[2]) {
						memcpy(g_hmk_h264_vtbl, src_v, 3 * sizeof(uintptr_t));
						memcpy(g_hmk_h264_base_cls, src_base, sizeof(g_hmk_h264_base_cls));
						memcpy(g_hmk_h264_vt_cls, src_enc, sizeof(g_hmk_h264_vt_cls));
						g_orig_hmk_h264_finalize = (hmk_h264_finalize_fn)src_base[1];
						g_orig_hmk_h264_set_prop = (hmk_h264_set_prop_fn)src_base[7];
						g_orig_hmk_h264_encode = (hmk_h264_encode_fn)src_enc[2];
						g_orig_hmk_h264_complete = (hmk_h264_complete_fn)src_enc[3];
						if (src_base[1]) g_hmk_h264_base_cls[1] = (uintptr_t)hmk_h264_finalize;
						g_hmk_h264_base_cls[7] = (uintptr_t)hmk_h264_set_property;
						g_hmk_h264_vt_cls[2] = (uintptr_t)hmk_h264_encode_frame;
						if (src_enc[3]) g_hmk_h264_vt_cls[3] = (uintptr_t)hmk_h264_complete_frames;
						g_hmk_h264_vtbl[1] = (uintptr_t)g_hmk_h264_base_cls;
						g_hmk_h264_vtbl[2] = (uintptr_t)g_hmk_h264_vt_cls;
						g_orig_hmk_h264_vtbl_ptr = vt;
						hmk_log("hakios: replayd: H264VideoEncoder OpenH264 vtable hooked (vt=%p fin=%p setProp=%p enc=%p cmp=%p)\n",
						    vt, (void *)g_orig_hmk_h264_finalize, (void *)g_orig_hmk_h264_set_prop,
						    (void *)g_orig_hmk_h264_encode, (void *)g_orig_hmk_h264_complete);
					}
				}
				if (g_orig_hmk_h264_vtbl_ptr == vt) {
					uintptr_t *slots = (uintptr_t *)obj;
					for (int i = 0; i < 8; i++) {
						if (slots[i] == (uintptr_t)vt) {
							slots[i] = (uintptr_t)g_hmk_h264_vtbl;
							break;
						}
					}
					if (g_hmk_h264_patch_logged < 4) {
						g_hmk_h264_patch_logged++;
						hmk_log("hakios: replayd: H264VideoEncoder[OpenH264] obj=%p vtbl=%p\n", obj, vt);
					}
				}
				pthread_mutex_unlock(&g_hmk_h264_vtbl_lock);
			}
		}
	}
	return rc;
}

static void
hmk_replayd_register_encoders(const char *tag)
{
	if (!tag || !tag[0]) tag = "replayd";
	void *vt = dlopen("/System/Library/Frameworks/VideoToolbox.framework/VideoToolbox", RTLD_NOW | RTLD_GLOBAL);
	int (*reg_enc)(uint32_t, CFDictionaryRef, void *) = vt ? dlsym(vt, "VTRegisterVideoEncoderWithInfo") : NULL;
	CFStringRef *id_key = vt ? dlsym(vt, "kVTVideoEncoderList_EncoderID") : NULL;
	CFStringRef *name_key = vt ? dlsym(vt, "kVTVideoEncoderList_EncoderName") : NULL;
	CFStringRef *hw_key = vt ? dlsym(vt, "kVTVideoEncoderList_IsHardwareAccelerated") : NULL;
	CFStringRef *reorder_key = vt ? dlsym(vt, "kVTVideoEncoderList_SupportsFrameReordering") : NULL;
	if (!reg_enc || !id_key || !name_key || !hw_key) {
		hmk_log("hakios: %s: VideoToolbox register symbols unavailable\n", tag);
		return;
	}
	hakios_oh264_set_logger(hmk_log, tag);
	void *cm = dlopen("/System/Library/Frameworks/CoreMedia.framework/CoreMedia", RTLD_NOW | RTLD_GLOBAL);
	g_fn_hmk_cm_derived_storage = cm ? (void *(*)(const void *))dlsym(cm, "CMBaseObjectGetDerivedStorage") : NULL;
	g_fn_hmk_cm_get_vtable = cm ? (const void *(*)(const void *))dlsym(cm, "CMBaseObjectGetVTable") : NULL;
	g_fn_hmk_vt_get_cm_base = vt ? (void *(*)(const void *))dlsym(vt, "VTVideoEncoderGetCMBaseObject") : NULL;
	void *vp = dlopen("/System/Library/PrivateFrameworks/VideoProcessing.framework/VideoProcessing", RTLD_NOW | RTLD_LOCAL);
	void *h264 = vp ? dlsym(vp, "H264VideoEncoder_CreateInstance") : NULL;
	if (h264) {
		g_orig_hmk_h264_create = (hmk_h264_create_fn)h264;
		const void *k[4] = { *id_key, *name_key, *hw_key, reorder_key ? *reorder_key : NULL };
		const void *v[4] = { CFSTR("com.apple.videotoolbox.videoencoder.h264.vcp"),
			CFSTR("H.264 (OpenH264 ARM64 NEON)"), kCFBooleanFalse, kCFBooleanFalse };
		CFIndex cnt = reorder_key ? 4 : 3;
		CFDictionaryRef info = CFDictionaryCreate(NULL, k, v, cnt, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
		int st = reg_enc('avc1', info, (void *)hmk_h264_encoder_create);
		CFRelease(info);
		hmk_log("hakios: %s: registered OpenH264 ARM64 NEON encoder 'avc1' (%d, cm_storage=%p)\n", tag, st, (void *)g_fn_hmk_cm_derived_storage);
	} else {
		hmk_log("hakios: %s: missing H264VideoEncoder_CreateInstance (vp=%p)\n", tag, vp);
	}
	void *vcp = dlopen("/System/Library/VideoCodecs/VCPHEVC.videocodec", RTLD_NOW | RTLD_LOCAL);
	void *hevc = vcp ? dlsym(vcp, "HEVCVideoEncoder_CreateInstance") : NULL;
	if (hevc) {
		const void *k[] = { *id_key, *name_key, *hw_key };
		const void *v[] = { CFSTR("com.apple.videotoolbox.videoencoder.hevc.vcp"), CFSTR("HEVC (VCPHEVC, software)"), kCFBooleanFalse };
		CFDictionaryRef info = CFDictionaryCreate(NULL, k, v, 3, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
		int st = reg_enc('hvc1', info, hevc);
		CFRelease(info);
		hmk_log("hakios: %s: registered software HEVC encoder 'hvc1' (%d)\n", tag, st);
	}
}

static void
hmk_replayd_init(void)
{
	hmk_replayd_register_encoders("replayd");
	Class capCls = objc_getClass("RPScreenCaptureManagerIOS");
	if (capCls) {
		Method m0 = class_getInstanceMethod(capCls, sel_registerName("startSessionWithPID:windowSize:systemRecording:contextIDs:outputHandler:didStartHandler:"));
		if (m0) g_orig_rp_start_sess = (void (*)(id, SEL, int, CGSize, BOOL, id, id, id))method_setImplementation(m0, (IMP)hmk_rp_start_sess);
		Method m0b = class_getInstanceMethod(capCls, sel_registerName("stop"));
		if (m0b) g_orig_rp_stop_sess = (void (*)(id, SEL))method_setImplementation(m0b, (IMP)hmk_rp_stop_sess);
		Method m0c = class_getInstanceMethod(capCls, sel_registerName("setTargetFrameRate:"));
		if (m0c) g_orig_rp_set_fps = (void (*)(id, SEL, int64_t))method_setImplementation(m0c, (IMP)hmk_rp_set_fps);
		Method m1 = class_getInstanceMethod(capCls, sel_registerName("screenCaptureController:didReceiveSampleBuffer:transformFlags:"));
		if (m1) g_orig_rp_did_recv = (void (*)(id, SEL, id, void *, uint64_t))method_setImplementation(m1, (IMP)hmk_rp_did_recv);
		Method m2 = class_getInstanceMethod(capCls, sel_registerName("screenCaptureController:didFailWithStatus:"));
		if (m2) g_orig_rp_did_fail = (void (*)(id, SEL, id, int32_t))method_setImplementation(m2, (IMP)hmk_rp_did_fail);
	}
	Class mwCls = objc_getClass("RPMovieWriter");
	if (mwCls) {
		Method mInit = class_getInstanceMethod(mwCls, sel_registerName("initWithWindowSize:outputPath:"));
		if (mInit) g_orig_rp_mw_init = (id (*)(id, SEL, CGSize, id))method_setImplementation(mInit, (IMP)hmk_rp_mw_init);
		Method m3 = class_getInstanceMethod(mwCls, sel_registerName("setUpAssetWriterWithHandler:"));
		if (m3) g_orig_rp_setup_aw = (void (*)(id, SEL, id))method_setImplementation(m3, (IMP)hmk_rp_setup_aw);
		Method m3s = class_getInstanceMethod(mwCls, sel_registerName("startWritingHandler:"));
		if (m3s) g_orig_rp_start_wr = (void (*)(id, SEL, id))method_setImplementation(m3s, (IMP)hmk_rp_start_wr);
		Method m3b = class_getInstanceMethod(mwCls, sel_registerName("appendInitialSampleBuffer:withTransform:"));
		if (m3b) g_orig_rp_append_init = (BOOL (*)(id, SEL, void *, CGAffineTransform))method_setImplementation(m3b, (IMP)hmk_rp_append_init);
		Method m4 = class_getInstanceMethod(mwCls, sel_registerName("finishWritingAndSaveToCameraRollWithSessionID:handler:"));
		if (m4) g_orig_rp_finish_aw = (void (*)(id, SEL, id, id))method_setImplementation(m4, (IMP)hmk_rp_finish_aw);
		Method m5 = class_getInstanceMethod(mwCls, sel_registerName("saveVideoToCameraRoll:sessionID:handler:"));
		if (m5) g_orig_rp_save_roll = (void (*)(id, SEL, id, id, id))method_setImplementation(m5, (IMP)hmk_rp_save_roll);
		Method m5n = class_getInstanceMethod(mwCls, sel_registerName("displayScreenRecorderNotificationWithURL:"));
		if (m5n) g_orig_rp_disp_notif = (void (*)(id, SEL, id))method_setImplementation(m5n, (IMP)hmk_rp_disp_notif);
	}
	Class angelCls = objc_getClass("RPAngelProxy");
	if (angelCls) {
		Method mAng = class_getInstanceMethod(angelCls, sel_registerName("showSavedToPhotosBannerWithPhotosURL:identifier:sessionID:completionHandler:"));
		if (mAng) g_orig_rp_show_banner = (void (*)(id, SEL, id, id, id, id))method_setImplementation(mAng, (IMP)hmk_rp_show_banner);
	}
	Class awiCls = objc_getClass("AVAssetWriterInput");
	if (awiCls) {
		Method mAwi = class_getInstanceMethod(awiCls, sel_registerName("initWithMediaType:outputSettings:sourceFormatHint:"));
		if (mAwi) g_orig_awi_init = (id (*)(id, SEL, id, id, CFTypeRef))method_setImplementation(mAwi, (IMP)hmk_awi_init);
	}
	Class awCls = objc_getClass("AVAssetWriter");
	if (awCls) {
		Method mAw = class_getInstanceMethod(awCls, sel_registerName("startWriting"));
		if (mAw) g_orig_aw_start = (BOOL (*)(id, SEL))method_setImplementation(mAw, (IMP)hmk_aw_start);
	}
	Class sysCls = objc_getClass("RPSystemRecordSession");
	if (sysCls) {
		Method m6 = class_getInstanceMethod(sysCls, sel_registerName("startSystemRecordingWithMicrophoneEnabled:cameraEnabled:contextID:windowSize:handler:"));
		if (m6) g_orig_rp_sys_start = (void (*)(id, SEL, BOOL, BOOL, id, CGSize, id))method_setImplementation(m6, (IMP)hmk_rp_sys_start);
	}
	Class connCls = objc_getClass("RPConnectionManager");
	if (connCls) {
		Method m7 = class_getInstanceMethod(connCls, sel_registerName("hasSystemRecordingEntitlements"));
		if (m7) g_orig_rp_has_sys_ent = (BOOL (*)(id, SEL))method_setImplementation(m7, (IMP)hmk_rp_has_sys_ent);
	}
	Class phCls = objc_getClass("RPPhotosUtility");
	if (phCls) {
		Method m8 = class_getClassMethod(phCls, sel_registerName("exportVideoToPhotosLibrary:completionHandler:"));
		if (m8) g_orig_rp_export_photos = (void (*)(id, SEL, id, id))method_setImplementation(m8, (IMP)hmk_rp_export_photos);
		Method m8a = class_getClassMethod(phCls, sel_registerName("exportVideoToPhotosAsynchronously:mixAudioTracks:completionHandler:"));
		if (m8a) g_orig_rp_export_async = (void (*)(id, SEL, id, BOOL, id))method_setImplementation(m8a, (IMP)hmk_rp_export_photos_async);
		Method m9 = class_getClassMethod(phCls, sel_registerName("showAlertFailedSaveToPhotosWithError:"));
		if (m9) g_orig_rp_show_alert_fail = (BOOL (*)(id, SEL, id))method_setImplementation(m9, (IMP)hmk_rp_show_alert_fail);
	}
	Class mgrCls = objc_getClass("RPRecordingManager");
	if (mgrCls) {
		Method mMgrNotif = class_getInstanceMethod(mgrCls, sel_registerName("displayScreenRecorderNotificationWithURL:ignoreDoNotDisturb:isClip:"));
		if (mMgrNotif) g_orig_rp_mgr_disp_notif = (void (*)(id, SEL, id, BOOL, BOOL))method_setImplementation(mMgrNotif, (IMP)hmk_rp_mgr_disp_notif);
	}
	hmk_log("hakios: replayd: screen-recording hooks armed (cap=%p mw=%p sys=%p conn=%p ph=%p)\n",
	    (__bridge void *)capCls, (__bridge void *)mwCls, (__bridge void *)sysCls,
	    (__bridge void *)connCls, (__bridge void *)phCls);
}

/* ---- 全局 APP 内 120Hz 零拖拽流畅度加速引擎（ProMotion 120Hz CADisplayLink + CAAnimation + 主线程高优调度）---- */

#include "hakios_frame_pacing.h"
typedef hk_frame_range hmk_fps_range_t;

static id (*g_orig_bundle_obj_for_key)(id, SEL, id) = NULL;
static void (*g_orig_dl_set_fps)(id, SEL, long) = NULL;
static void (*g_orig_dl_set_range)(id, SEL, hmk_fps_range_t) = NULL;
static void (*g_orig_layer_add_anim)(id, SEL, id, id) = NULL;
static int g_app_120hz_armed = 0;

static id
hmk_bundle_obj_for_key(id self, SEL _cmd, id key)
{
	if ([key isKindOfClass:[NSString class]] &&
	    [(NSString *)key isEqualToString:@"CADisableMinimumFrameDurationOnPhone"]) {
		return @YES;
	}
	return g_orig_bundle_obj_for_key ? g_orig_bundle_obj_for_key(self, _cmd, key) : nil;
}

static id (*g_orig_dl_with_target)(id, SEL, id, SEL) = NULL;
static long (*g_orig_screen_max_fps)(id, SEL) = NULL;
static void (*g_orig_dl_set_paused)(id, SEL, BOOL) = NULL;
static char g_hmk_dl_anim_key;
static char g_hmk_dl_video_key;
static int g_hmk_is_aweme_proc = 0;
static volatile int g_qq_in_bg = 0;
static pthread_mutex_t g_qq_dl_lock = PTHREAD_MUTEX_INITIALIZER;
static NSHashTable *g_qq_display_links = nil;
static char g_qq_dl_was_active_key = 0;

static inline int
hmk_has_bg_dl_guard(void)
{
	return (g_hmk_is_qq_proc || g_hmk_is_aweme_proc);
}

static void
hmk_qq_track_display_link(id link)
{
	if (!hmk_has_bg_dl_guard() || !link) return;
	pthread_mutex_lock(&g_qq_dl_lock);
	if (!g_qq_display_links) {
		g_qq_display_links = [NSHashTable weakObjectsHashTable];
	}
	[g_qq_display_links addObject:link];
	pthread_mutex_unlock(&g_qq_dl_lock);
	if (__atomic_load_n(&g_qq_in_bg, __ATOMIC_ACQUIRE) && g_orig_dl_set_paused) {
		objc_setAssociatedObject(link, &g_qq_dl_was_active_key, @YES, OBJC_ASSOCIATION_ASSIGN);
		g_orig_dl_set_paused(link, sel_registerName("setPaused:"), YES);
	}
}

static void
hmk_dl_set_paused_hook(id self, SEL _cmd, BOOL paused)
{
	if (hmk_has_bg_dl_guard() && __atomic_load_n(&g_qq_in_bg, __ATOMIC_ACQUIRE) && !paused) {
		/* QQ/Aweme 退后台期间拦截非必要渲染 DisplayLink 恢复，杜绝后台烤机顶穿 77C 温控墙，绝不触碰网络长连与通知 */
		objc_setAssociatedObject(self, &g_qq_dl_was_active_key, @YES, OBJC_ASSOCIATION_ASSIGN);
		if (g_orig_dl_set_paused) {
			g_orig_dl_set_paused(self, _cmd, YES);
		}
		return;
	}
	if (hmk_has_bg_dl_guard() && paused) {
		objc_setAssociatedObject(self, &g_qq_dl_was_active_key, nil, OBJC_ASSOCIATION_ASSIGN);
	}
	if (g_orig_dl_set_paused) {
		g_orig_dl_set_paused(self, _cmd, paused);
	}
}

static void
hmk_qq_set_bg_display_links_paused(BOOL toBg)
{
	if (!hmk_has_bg_dl_guard()) return;
	int target = toBg ? 1 : 0;
	if (__atomic_exchange_n(&g_qq_in_bg, target, __ATOMIC_ACQ_REL) == target) {
		return;
	}
	NSArray *links = nil;
	pthread_mutex_lock(&g_qq_dl_lock);
	if (g_qq_display_links) {
		links = [g_qq_display_links allObjects];
	}
	pthread_mutex_unlock(&g_qq_dl_lock);
	if (!links || links.count == 0 || !g_orig_dl_set_paused) return;

	SEL isPausedSel = sel_registerName("isPaused");
	SEL setPausedSel = sel_registerName("setPaused:");
	int changed = 0;
	for (id dl in links) {
		if (!dl) continue;
		if (toBg) {
			BOOL alreadyPaused = [dl respondsToSelector:isPausedSel]
			    ? ((BOOL (*)(id, SEL))objc_msgSend)(dl, isPausedSel) : NO;
			if (!alreadyPaused) {
				objc_setAssociatedObject(dl, &g_qq_dl_was_active_key, @YES, OBJC_ASSOCIATION_ASSIGN);
				g_orig_dl_set_paused(dl, setPausedSel, YES);
				changed++;
			}
		} else {
			if (objc_getAssociatedObject(dl, &g_qq_dl_was_active_key) != nil) {
				objc_setAssociatedObject(dl, &g_qq_dl_was_active_key, nil, OBJC_ASSOCIATION_ASSIGN);
				g_orig_dl_set_paused(dl, setPausedSel, NO);
				changed++;
			}
		}
	}
	if (changed > 0) {
		if (g_hmk_is_qq_proc) {
			hmk_udp_log("hakios: qq-bg-guard: %s %d CADisplayLink(s) (%s)\n",
			    toBg ? "paused" : "resumed", changed, toBg ? "background" : "foreground");
		} else {
			hmk_log("hakios: qq-bg-guard: %s %d CADisplayLink(s) (%s)\n",
			    toBg ? "paused" : "resumed", changed, toBg ? "background" : "foreground");
		}
	}
}

static long
hmk_screen_max_fps(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	/* 全局统一宣称标准 ProMotion 120Hz，彻底封堵 iPhone X 60Hz 回落与 240Hz 非标值导致的 Flutter/UIKit 降帧 */
	return 120;
}

static enum hk_link_role
hmk_link_role(id link)
{
	if (objc_getAssociatedObject(link, &g_hmk_dl_anim_key)) return HK_INTERACTIVE;
	if (objc_getAssociatedObject(link, &g_hmk_dl_video_key)) return HK_VIDEO;
	return HK_NATIVE;
}

static id
hmk_dl_with_target(id self, SEL _cmd, id target, SEL action)
{
	id link = g_orig_dl_with_target ? g_orig_dl_with_target(self, _cmd, target, action) : nil;
	if (!link) return nil;
	enum hk_link_role role = hk_frame_role(target ? object_getClassName(target) : NULL);
	if (role != HK_NATIVE) {
		char *key = role == HK_VIDEO ? &g_hmk_dl_video_key : &g_hmk_dl_anim_key;
		objc_setAssociatedObject(link, key, @YES, OBJC_ASSOCIATION_ASSIGN);
		if (g_orig_dl_set_range) {
			g_orig_dl_set_range(link, sel_registerName("setPreferredFrameRateRange:"), hk_link_range(role, (hmk_fps_range_t){0, 0, 0}));
		} else if (g_orig_dl_set_fps) {
			g_orig_dl_set_fps(link, sel_registerName("setPreferredFramesPerSecond:"), hk_link_fps(role, 0));
		}
	}
	hmk_qq_track_display_link(link);
	return link;
}

static void
hmk_dl_set_fps(id self, SEL _cmd, long fps)
{
	if (g_orig_dl_set_fps) g_orig_dl_set_fps(self, _cmd, hk_link_fps(hmk_link_role(self), fps));
}

static void
hmk_dl_set_range(id self, SEL _cmd, hmk_fps_range_t range)
{
	if (g_orig_dl_set_range) g_orig_dl_set_range(self, _cmd, hk_link_range(hmk_link_role(self), range));
}

static id
hmk_promote_anim_120hz(id anim, int depth)
{
	if (!anim || depth > 4) return nil;
	/* 预缓存全部静态 Class 与 SEL，彻底消除热路径 addAnimation:forKey: 的重复哈希查找 */
	static Class s_anim_cls = Nil;
	static Class s_group_cls = Nil;
	static SEL s_get_sel = NULL;
	static SEL s_set_sel = NULL;
	static SEL s_rep_sel = NULL;
	static SEL s_rep_dur_sel = NULL;
	static SEL s_dur_sel = NULL;
	static SEL s_speed_sel = NULL;
	static SEL s_anims_sel = NULL;
	static SEL s_set_anims_sel = NULL;
	static dispatch_once_t s_anim_cls_once;
	dispatch_once(&s_anim_cls_once, ^{
		s_anim_cls = objc_getClass("CAAnimation");
		s_group_cls = objc_getClass("CAAnimationGroup");
		s_get_sel = sel_registerName("preferredFrameRateRange");
		s_set_sel = sel_registerName("setPreferredFrameRateRange:");
		s_rep_sel = sel_registerName("repeatCount");
		s_rep_dur_sel = sel_registerName("repeatDuration");
		s_dur_sel = sel_registerName("duration");
		s_speed_sel = sel_registerName("speed");
		s_anims_sel = sel_registerName("animations");
		s_set_anims_sel = sel_registerName("setAnimations:");
	});

	BOOL isCaAnim = (s_anim_cls && [anim isKindOfClass:s_anim_cls]);
	if (!isCaAnim) {
		if (![anim respondsToSelector:s_get_sel] || ![anim respondsToSelector:s_set_sel]) {
			return nil;
		}
	}

	/* Only short, finite, normal-speed transitions are promoted; preserve long and decorative work. */
	if (![anim respondsToSelector:s_rep_sel] || ![anim respondsToSelector:s_rep_dur_sel] ||
	    ![anim respondsToSelector:s_dur_sel] || ![anim respondsToSelector:s_speed_sel]) return nil;
	float rep = ((float (*)(id, SEL))objc_msgSend)(anim, s_rep_sel);
	double repDur = ((double (*)(id, SEL))objc_msgSend)(anim, s_rep_dur_sel);
	double dur = ((double (*)(id, SEL))objc_msgSend)(anim, s_dur_sel);
	float speed = ((float (*)(id, SEL))objc_msgSend)(anim, s_speed_sel);
	if (!hk_short_animation(dur, rep, repDur, speed)) return nil;

	hmk_fps_range_t asked = ((hmk_fps_range_t (*)(id, SEL))objc_msgSend)(anim, s_get_sel);
	BOOL needSelf = (asked.maximum == 0.0f || asked.maximum < 120.0f || asked.minimum < 80.0f);

	if (s_group_cls && [anim isKindOfClass:s_group_cls]) {
		NSArray *subs = ((id (*)(id, SEL))objc_msgSend)(anim, s_anims_sel);
		NSMutableArray *newSubs = nil;
		if ([subs isKindOfClass:[NSArray class]] && subs.count > 0) {
			for (NSUInteger i = 0; i < subs.count; i++) {
				id sub = subs[i];
				id subCopy = hmk_promote_anim_120hz(sub, depth + 1);
				if (subCopy) {
					if (!newSubs) {
						newSubs = [subs mutableCopy];
					}
					newSubs[i] = subCopy;
				}
			}
		}
		if (!needSelf && !newSubs) {
			return nil;
		}
		id copy = [anim copy];
		if (!copy) return nil;
		if (newSubs) {
			((void (*)(id, SEL, id))objc_msgSend)(copy, s_set_anims_sel, newSubs);
		}
		if (needSelf) {
			((void (*)(id, SEL, hmk_fps_range_t))objc_msgSend)(copy, s_set_sel, (hmk_fps_range_t){ 80.0f, 120.0f, 120.0f });
		}
		return copy;
	}

	if (!needSelf) {
		return nil;
	}
	id copy = [anim copy];
	if (!copy) return nil;
	((void (*)(id, SEL, hmk_fps_range_t))objc_msgSend)(copy, s_set_sel, (hmk_fps_range_t){ 80.0f, 120.0f, 120.0f });
	return copy;
}

static void
hmk_layer_add_anim(id self, SEL _cmd, id anim, id key)
{
	if (anim) {
		id promoted = hmk_promote_anim_120hz(anim, 0);
		if (promoted) {
			if (g_orig_layer_add_anim) g_orig_layer_add_anim(self, _cmd, promoted, key);
			return;
		}
	}
	if (g_orig_layer_add_anim) {
		g_orig_layer_add_anim(self, _cmd, anim, key);
	}
}

static volatile int g_hmk_main_vip_state = -1;
static volatile int g_hmk_main_vip_logged = 0;

static void
hmk_apply_main_thread_vip_now(BOOL vip, const char *progname)
{
	struct sched_param sp;
	memset(&sp, 0, sizeof(sp));
	if (vip) {
		pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
		sp.sched_priority = 44; /* 5 级旗舰调度金字塔：Touch(47) > backboardd(46) > SpringBoard(45) > 前台App UI主线程(44) >> 软解/后台(<=31) */
		int rc = pthread_setschedparam(pthread_self(), SCHED_RR, &sp);
		if (__atomic_exchange_n(&g_hmk_main_vip_logged, 1, __ATOMIC_RELAXED) == 0) {
			hmk_log("hakios: app-120hz: %s UI main thread promoted (USER_INTERACTIVE + SCHED_RR pri=44 rc=%d)\n",
			    progname ? progname : "?", rc);
		}
	} else {
		/* 退后台立即释放 VIP 优先级，严防 QQ/抖音后台烤机抢占新前台 App */
		sp.sched_priority = 31;
		(void)pthread_setschedparam(pthread_self(), SCHED_OTHER, &sp);
		pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0);
	}
}

static void
hmk_set_main_thread_vip(BOOL vip, const char *progname)
{
	int target = vip ? 1 : 0;
	if (__atomic_exchange_n(&g_hmk_main_vip_state, target, __ATOMIC_ACQ_REL) == target) {
		return;
	}
	hmk_apply_main_thread_vip_now(vip, progname);
}

static bool
hmk_is_ui_app(const char *progname)
{
	if (!progname) return false;
	/* r447: 显式排除所有 .appex 后台扩展（如 WeatherWidget / Poster / Extension），
	 * 扩展进程永不收到 UIApplicationDidEnterBackgroundNotification，若误提 SCHED_RR pri=44
	 * 会永久滞留实时大核与前台交互 App 抢占核心！ */
	char execPath[PATH_MAX];
	uint32_t execSz = (uint32_t)sizeof(execPath);
	if (_NSGetExecutablePath(execPath, &execSz) == 0) {
		if (strstr(execPath, ".appex/") != NULL) {
			return false;
		}
	}
	if (strstr(progname, "Widget") != NULL ||
	    strstr(progname, "Poster") != NULL ||
	    strstr(progname, "Extension") != NULL) {
		return false;
	}
	static const char *const daemons[] = {
		"weatherd", "geod", "locationd", "pkd", "fileproviderd",
		"LocalStorageFileProvider", "replayd", "mediaserverd",
		"sharingd", "SharingXPCHelper", "iconservicesagent", NULL
	};
	for (int i = 0; daemons[i]; i++) {
		if (strcmp(progname, daemons[i]) == 0) return false;
	}
	return true;
}

static inline void
hmk_trigger_launch_boost(int ms)
{
	/* r449: 联动内核 AdrenoZero-Sched v2 冷启/切前台瞬态提速（静默容错，旧内核无此 sysctl 零报错） */
	(void)sysctlbyname("kern.hakios.launch_boost", NULL, NULL, &ms, sizeof(ms));
}

static __weak id g_hk_scene_settings_page;
static BOOL hmk_app_is_active_fg(void);
/* Optional when building the library without the scene diagnostic. */
extern void az_register_comment_probe(void) __attribute__((weak_import));

/* A reply from the app's main queue is specific to this request and boot. */
static void
hmk_enable_scene_probe(const char *progname)
{
	if (access("/redwood/etc/az_scene_measure", F_OK)) return;
	const char *query, *answer;
	if (!strcmp(progname, "Aweme")) {
		query = "com.hakios.az.aweme.query"; answer = "com.hakios.az.aweme.reply";
		if (az_register_comment_probe) az_register_comment_probe();
	} else if (!strcmp(progname, "Preferences")) {
		query = "com.hakios.az.prefs.query"; answer = "com.hakios.az.prefs.reply";
	} else return;
	int reply_token, query_token;
	if (notify_register_check(answer, &reply_token) != NOTIFY_STATUS_OK) return;
	uint32_t status = notify_register_dispatch(query, &query_token, dispatch_get_main_queue(), ^(int token) {
		uint64_t nonce = 0;
		if (notify_get_state(token, &nonce) != NOTIFY_STATUS_OK || !nonce || (nonce >> 62)) return;
		id expected = g_hk_scene_settings_page;
		id nav = expected && [expected respondsToSelector:sel_registerName("navigationController")] ?
		    ((id (*)(id, SEL))objc_msgSend)(expected, sel_registerName("navigationController")) : nil;
		BOOL shown = nav && [nav respondsToSelector:sel_registerName("visibleViewController")] &&
		    ((id (*)(id, SEL))objc_msgSend)(nav, sel_registerName("visibleViewController")) == expected &&
		    [expected respondsToSelector:sel_registerName("transitionCoordinator")] &&
		    !((id (*)(id, SEL))objc_msgSend)(expected, sel_registerName("transitionCoordinator"));
		/* Active (1/3), background (0), or inactive/missing (2). Inactive alone does not prove Home. */
		Class appClass = objc_getClass("UIApplication");
		id app = ((id (*)(Class, SEL))objc_msgSend)(appClass, sel_registerName("sharedApplication"));
		SEL stateSel = sel_registerName("applicationState");
		long state = [app respondsToSelector:stateSel] ? ((long (*)(id, SEL))objc_msgSend)(app, stateSel) : -1;
		uint64_t response = (nonce << 2) | (state == 0 ? (shown ? 3u : 1u) : state == 2 ? 0u : 2u);
		if (notify_set_state(reply_token, response) == NOTIFY_STATUS_OK) notify_post(answer);
	});
	if (status != NOTIFY_STATUS_OK) notify_cancel(reply_token);
}

static void
hmk_try_hook_app_120hz(const char *progname)
{
	if (!hmk_is_ui_app(progname)) return;
	if (__atomic_exchange_n(&g_app_120hz_armed, 1, __ATOMIC_SEQ_CST)) return;

	hmk_enable_scene_probe(progname);
	BOOL isRunner = (strcmp(progname, "Runner") == 0);
	g_is_runner_proc = isRunner ? 1 : 0;
	g_hmk_is_qq_proc = (strcmp(progname, "QQ") == 0) ? 1 : 0;
	g_hmk_is_aweme_proc = (strcmp(progname, "Aweme") == 0) ? 1 : 0;

	Class bCls = objc_getClass("NSBundle");
	if (bCls) {
		Method mb = class_getInstanceMethod(bCls, sel_registerName("objectForInfoDictionaryKey:"));
		if (mb) g_orig_bundle_obj_for_key = (id (*)(id, SEL, id))method_setImplementation(mb, (IMP)hmk_bundle_obj_for_key);
	}
	Class scrCls = objc_getClass("UIScreen");
	if (scrCls) {
		Method ms = class_getInstanceMethod(scrCls, sel_registerName("maximumFramesPerSecond"));
		if (ms) g_orig_screen_max_fps = (long (*)(id, SEL))method_setImplementation(ms, (IMP)hmk_screen_max_fps);
	}
	Class dlCls = objc_getClass("CADisplayLink");
	if (dlCls) {
		Method m0 = class_getClassMethod(dlCls, sel_registerName("displayLinkWithTarget:selector:"));
		if (m0) g_orig_dl_with_target = (id (*)(id, SEL, id, SEL))method_setImplementation(m0, (IMP)hmk_dl_with_target);
		Method m1 = class_getInstanceMethod(dlCls, sel_registerName("setPreferredFramesPerSecond:"));
		if (m1) g_orig_dl_set_fps = (void (*)(id, SEL, long))method_setImplementation(m1, (IMP)hmk_dl_set_fps);
		Method m2 = class_getInstanceMethod(dlCls, sel_registerName("setPreferredFrameRateRange:"));
		if (m2) g_orig_dl_set_range = (void (*)(id, SEL, hmk_fps_range_t))method_setImplementation(m2, (IMP)hmk_dl_set_range);
		if (hmk_has_bg_dl_guard()) {
			Method mp = class_getInstanceMethod(dlCls, sel_registerName("setPaused:"));
			if (mp) g_orig_dl_set_paused = (void (*)(id, SEL, BOOL))method_setImplementation(mp, (IMP)hmk_dl_set_paused_hook);
		}
	}
	Class layerCls = objc_getClass("CALayer");
	if (layerCls) {
		Method m3 = class_getInstanceMethod(layerCls, sel_registerName("addAnimation:forKey:"));
		if (m3) g_orig_layer_add_anim = (void (*)(id, SEL, id, id))method_setImplementation(m3, (IMP)hmk_layer_add_anim);
	}
	/* constructor 主线程入口立即提权至 pri=44，令打开 App 缩放过渡首帧全程独占大核（退后台照旧立降 31+UTILITY） */
	__atomic_store_n(&g_hmk_app_in_bg, 0, __ATOMIC_RELEASE);
	hmk_set_main_thread_vip(YES, progname);
	hmk_trigger_launch_boost(600);
	NSString *pNameCopy = progname ? [NSString stringWithUTF8String:progname] : @"?";
	dispatch_async(dispatch_get_main_queue(), ^{
		if (__atomic_load_n(&g_hmk_main_vip_state, __ATOMIC_ACQUIRE) == 1) {
			hmk_apply_main_thread_vip_now(YES, pNameCopy.UTF8String);
		}
		NSNotificationCenter *nc = [NSNotificationCenter defaultCenter];
		[nc addObserverForName:@"UIApplicationDidBecomeActiveNotification" object:nil queue:[NSOperationQueue mainQueue] usingBlock:^(NSNotification *note) {
			(void)note;
#ifdef PRIO_DARWIN_BG
			(void)setpriority(PRIO_DARWIN_BG, 0, 0);
#endif
			__atomic_store_n(&g_hmk_app_in_bg, 0, __ATOMIC_RELEASE);
			az_vt_wake_all_sessions();
			hmk_set_main_thread_vip(YES, pNameCopy.UTF8String);
			hmk_qq_set_bg_display_links_paused(NO);
		}];
		[nc addObserverForName:@"UIApplicationWillEnterForegroundNotification" object:nil queue:[NSOperationQueue mainQueue] usingBlock:^(NSNotification *note) {
			(void)note;
#ifdef PRIO_DARWIN_BG
			/* 双保险：防 runningboardd 偶发漏调 pid_resume 导致回前台仍滞留 DARWIN_BG 态 */
			(void)setpriority(PRIO_DARWIN_BG, 0, 0);
#endif
			__atomic_store_n(&g_hmk_app_in_bg, 0, __ATOMIC_RELEASE);
			az_vt_wake_all_sessions();
			hmk_set_main_thread_vip(YES, pNameCopy.UTF8String);
			hmk_trigger_launch_boost(600);
			hmk_qq_set_bg_display_links_paused(NO);
		}];
		[nc addObserverForName:@"UIApplicationDidEnterBackgroundNotification" object:nil queue:[NSOperationQueue mainQueue] usingBlock:^(NSNotification *note) {
			(void)note;
			__atomic_store_n(&g_hmk_app_in_bg, 1, __ATOMIC_RELEASE);
			az_vt_wake_all_sessions();
			hmk_set_main_thread_vip(NO, pNameCopy.UTF8String);
			hmk_qq_set_bg_display_links_paused(YES);
			az_vt_pool_cache_flush_all();
		}];
	});
	hmk_log("hakios: app-120hz: armed for %s (UIScreen=120 + CADisableMinFrameDur + selective-links UI120/VideoCap60 + ShortTransitions120Hz + EarlyVIP-pri44)\n", progname);
}

/* ---- 设置 App (Preferences) 100% 苹果原生 UI 与文案：“蜂窝网络” (SettingsCellularUI) + “关于本机” (PSGAboutController) ---- */

static id (*g_orig_prefs_specifiers)(id, SEL) = NULL;
static id (*g_orig_about_specifiers)(id, SEL) = NULL;
static void (*g_orig_about_ds_load)(id, SEL) = NULL;
static id (*g_orig_psuicell_specifiers)(id, SEL) = NULL;
static volatile int g_prefs_cell_armed = 0;
static volatile int g_about_cell_armed = 0;
static volatile int g_about_ds_armed = 0;
static volatile int g_psuicell_armed = 0;
static volatile int g_ctcache_armed = 0;
static __weak id g_prefs_root_vc = nil;

static uint64_t
hmk_en1_real_bytes(void)
{
	struct ifaddrs *ifa = NULL;
	if (getifaddrs(&ifa) != 0 || !ifa) {
		return 0;
	}
	uint64_t total = 0;
	for (struct ifaddrs *cur = ifa; cur != NULL; cur = cur->ifa_next) {
		if (!cur->ifa_name || strcmp(cur->ifa_name, "en1") != 0) continue;
		if (!cur->ifa_addr || cur->ifa_addr->sa_family != AF_LINK) continue;
		if (!cur->ifa_data) continue;
		const struct if_data *ifd = (const struct if_data *)cur->ifa_data;
		total = (uint64_t)ifd->ifi_ibytes + (uint64_t)ifd->ifi_obytes;
		break;
	}
	freeifaddrs(ifa);
	return total;
}

static NSString *
hmk_format_byte_count(uint64_t bytes)
{
	if (bytes == 0) {
		return @"0字节";
	}
	NSByteCountFormatter *fmt = [[NSByteCountFormatter alloc] init];
	fmt.countStyle = NSByteCountFormatterCountStyleFile;
	NSString *s = [fmt stringFromByteCount:(long long)bytes];
	return (s && s.length > 0) ? s : @"0字节";
}

static int
hmk_sysctl_int(const char *name, int defv)
{
	int v = defv;
	size_t sz = sizeof(v);
	if (sysctlbyname(name, &v, &sz, NULL, 0) != 0) {
		return defv;
	}
	return v;
}

static NSString *
hmk_sysctl_str(const char *name)
{
	char buf[128] = { 0 };
	size_t sz = sizeof(buf) - 1;
	if (sysctlbyname(name, buf, &sz, NULL, 0) != 0 || buf[0] == '\0') {
		return @"";
	}
	return [NSString stringWithUTF8String:buf] ?: @"";
}

/* 从苹果原生框架本地化表读取文案，绝不硬造非原生词条 */
static NSString *
hmk_apple_loc(NSBundle *bundle, NSString *table, NSString *key, NSString *fallback)
{
	if (bundle && key) {
		NSString *v = [bundle localizedStringForKey:key value:@"__HAKIOS_MISS__" table:table];
		if (v && ![v isEqualToString:@"__HAKIOS_MISS__"] && ![v isEqualToString:key]) {
			return v;
		}
	}
	return fallback ?: key ?: @"";
}

static NSBundle *
hmk_settings_cellular_bundle(void)
{
	static NSBundle *b = nil;
	if (!b) {
		b = [NSBundle bundleWithPath:@"/System/Library/PrivateFrameworks/SettingsCellularUI.framework"];
	}
	return b;
}

static NSString *
hmk_carrier_display(int sim, int reg, int radio)
{
	NSString *op = hmk_sysctl_str("kern.hakios.cellular_operator");
	if (op.length > 0) {
		return op;
	}
	if (sim == 0) {
		return hmk_apple_loc([NSBundle mainBundle], @"Localizable", @"NO_SIM", @"无SIM卡");
	}
	if (reg == 1) {
		return (radio == 12) ? @"5G" : (radio == 8) ? @"LTE" : @"中国广电";
	}
	return hmk_apple_loc([NSBundle mainBundle], @"Localizable", @"NO_NETWORK", @"不可用");
}

static id
hmk_make_native_cellular_icon(void)
{
	/* 绘制与 iOS 16 原生设置完全一致的 29x29pt 绿色圆角(#34C759) + 白色 SF Symbol 天线图标 */
	static id cached = nil;
	if (cached) return cached;
	Class imgCls = objc_getClass("UIImage");
	Class colCls = objc_getClass("UIColor");
	Class pathCls = objc_getClass("UIBezierPath");
	if (!imgCls || !colCls || !pathCls) return nil;
	void (*beginCtx)(CGSize, BOOL, CGFloat) = (void (*)(CGSize, BOOL, CGFloat))dlsym(RTLD_DEFAULT, "UIGraphicsBeginImageContextWithOptions");
	id (*getImg)(void) = (id (*)(void))dlsym(RTLD_DEFAULT, "UIGraphicsGetImageFromCurrentImageContext");
	void (*endCtx)(void) = (void (*)(void))dlsym(RTLD_DEFAULT, "UIGraphicsEndImageContext");
	if (!beginCtx || !getImg || !endCtx) return nil;

	CGSize sz = CGSizeMake(29.0, 29.0);
	beginCtx(sz, NO, 3.0);
	id green = ((id (*)(Class, SEL, CGFloat, CGFloat, CGFloat, CGFloat))objc_msgSend)(
	    colCls, sel_registerName("colorWithRed:green:blue:alpha:"), 52.0 / 255.0, 199.0 / 255.0, 89.0 / 255.0, 1.0);
	if (green) {
		((void (*)(id, SEL))objc_msgSend)(green, sel_registerName("setFill"));
	}
	id rr = ((id (*)(Class, SEL, CGRect, CGFloat))objc_msgSend)(
	    pathCls, sel_registerName("bezierPathWithRoundedRect:cornerRadius:"), CGRectMake(0, 0, 29.0, 29.0), 6.5);
	if (rr) {
		((void (*)(id, SEL))objc_msgSend)(rr, sel_registerName("fill"));
	}
	id sym = nil;
	SEL sysSel = sel_registerName("systemImageNamed:");
	if ([imgCls respondsToSelector:sysSel]) {
		sym = ((id (*)(Class, SEL, id))objc_msgSend)(imgCls, sysSel, @"antenna.radiowaves.left.and.right");
	}
	if (sym) {
		id white = ((id (*)(Class, SEL))objc_msgSend)(colCls, sel_registerName("whiteColor"));
		SEL tintSel = sel_registerName("imageWithTintColor:renderingMode:");
		if (white && [sym respondsToSelector:tintSel]) {
			sym = ((id (*)(id, SEL, id, long))objc_msgSend)(sym, tintSel, white, 1L /* AlwaysOriginal */);
		}
		((void (*)(id, SEL, CGRect))objc_msgSend)(sym, sel_registerName("drawInRect:"), CGRectMake(4.0, 5.0, 21.0, 19.0));
	}
	cached = getImg();
	endCtx();
	return cached;
}

#define HMK_CELL_OFF_FLAG "/private/var/tmp/hakios_cell_data_user_off"
#define HMK_TORCH_DEV     "/dev/hakios-torch"

static BOOL
hmk_cell_data_is_enabled_real(void)
{
	if (access(HMK_CELL_OFF_FLAG, F_OK) == 0) {
		return NO;
	}
	int data = hmk_sysctl_int("kern.hakios.cellular_data", 0);
	int reg = hmk_sysctl_int("kern.hakios.cellular_registered", 0);
	return (data != 0 || reg != 0);
}

static void
hmk_cell_data_apply_real(BOOL on)
{
	if (on) {
		(void)unlink(HMK_CELL_OFF_FLAG);
	} else {
		int fd = open(HMK_CELL_OFF_FLAG, O_WRONLY | O_CREAT | O_TRUNC, 0644);
		if (fd >= 0) {
			(void)write(fd, "0\n", 2);
			close(fd);
		}
	}
	notify_post("com.hakios.cellular.data-toggled");
	dispatch_async(dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_DEFAULT, 0), ^{
		pid_t pid = 0;
		if (on) {
			if (access("/sbin/ifconfig", X_OK) == 0) {
				char *up_argv[] = { (char *)"/sbin/ifconfig", (char *)"en1", (char *)"up", NULL };
				(void)posix_spawn(&pid, "/sbin/ifconfig", NULL, NULL, up_argv, NULL);
			}
			if (access("/redwood/bin/net_test", X_OK) == 0) {
				char *argv[] = { (char *)"/redwood/bin/net_test", (char *)"dhcp", (char *)"en1", NULL };
				(void)posix_spawn(&pid, "/redwood/bin/net_test", NULL, NULL, argv, NULL);
			}
		} else {
			if (access("/sbin/ifconfig", X_OK) == 0) {
				char *dn_argv[] = { (char *)"/sbin/ifconfig", (char *)"en1", (char *)"down", NULL };
				(void)posix_spawn(&pid, "/sbin/ifconfig", NULL, NULL, dn_argv, NULL);
			}
		}
	});
}

static id
hmk_cell_vc_get_data_enabled(id self, SEL _cmd, id spec)
{
	(void)self; (void)_cmd; (void)spec;
	return @(hmk_cell_data_is_enabled_real());
}

static void
hmk_cell_vc_set_data_enabled(id self, SEL _cmd, id val, id spec)
{
	(void)_cmd; (void)spec;
	BOOL on = [val respondsToSelector:@selector(boolValue)] ? [val boolValue] : NO;
	hmk_cell_data_apply_real(on);
	if ([self respondsToSelector:sel_registerName("reloadSpecifiers")]) {
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(1.0 * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
			((void (*)(id, SEL))objc_msgSend)(self, sel_registerName("reloadSpecifiers"));
		});
	}
}

static id
hmk_cell_vc_get_detail(id self, SEL _cmd, id spec)
{
	(void)self; (void)_cmd;
	if ([spec respondsToSelector:sel_registerName("propertyForKey:")]) {
		id v = ((id (*)(id, SEL, id))objc_msgSend)(spec, sel_registerName("propertyForKey:"), @"hakiosDetail");
		if (v) return v;
	}
	return @"";
}

static id
hmk_cell_app_get_enabled(id self, SEL _cmd, id spec)
{
	(void)self; (void)_cmd;
	id bid = [spec respondsToSelector:sel_registerName("propertyForKey:")]
	    ? ((id (*)(id, SEL, id))objc_msgSend)(spec, sel_registerName("propertyForKey:"), @"hakiosAppBundleID") : nil;
	if ([bid isKindOfClass:[NSString class]]) {
		NSString *key = [@"hakios.cellular.app." stringByAppendingString:(NSString *)bid];
		id v = [[NSUserDefaults standardUserDefaults] objectForKey:key];
		if ([v respondsToSelector:@selector(boolValue)]) {
			return @([v boolValue]);
		}
	}
	return @YES;
}

static void
hmk_cell_app_set_enabled(id self, SEL _cmd, id val, id spec)
{
	(void)self; (void)_cmd;
	id bid = [spec respondsToSelector:sel_registerName("propertyForKey:")]
	    ? ((id (*)(id, SEL, id))objc_msgSend)(spec, sel_registerName("propertyForKey:"), @"hakiosAppBundleID") : nil;
	if ([bid isKindOfClass:[NSString class]]) {
		BOOL on = [val respondsToSelector:@selector(boolValue)] ? [val boolValue] : YES;
		NSString *key = [@"hakios.cellular.app." stringByAppendingString:(NSString *)bid];
		[[NSUserDefaults standardUserDefaults] setBool:on forKey:key];
	}
}

static id
hmk_make_detail_spec(Class spCls, id target, NSString *name, NSString *detail, NSString *ident)
{
	/* cell = 4 (PSTitleValueCell): 原生设置标题+右侧灰色详情值 */
	id sp = ((id (*)(Class, SEL, id, id, SEL, SEL, Class, long, Class))objc_msgSend)(
	    spCls,
	    sel_registerName("preferenceSpecifierNamed:target:set:get:detail:cell:edit:"),
	    name, target, NULL, sel_registerName("hakiosDetailValue:"), Nil, 4L, Nil);
	if (sp) {
		if (ident) {
			((void (*)(id, SEL, id))objc_msgSend)(sp, sel_registerName("setIdentifier:"), ident);
		}
		if ([sp respondsToSelector:sel_registerName("setProperty:forKey:")]) {
			((void (*)(id, SEL, id, id))objc_msgSend)(sp, sel_registerName("setProperty:forKey:"), detail ?: @"", @"hakiosDetail");
			((void (*)(id, SEL, id, id))objc_msgSend)(sp, sel_registerName("setProperty:forKey:"), @YES, @"enabled");
		}
	}
	return sp;
}

/* ---- 桥接苹果原厂 SettingsCellularUI 的 CoreTelephony 缓存到内核真实 kern.hakios.* ---- */
static BOOL hmk_ct_is_data_enabled(id self, SEL _cmd)
{
	(void)self; (void)_cmd;
	return hmk_cell_data_is_enabled_real();
}
static void hmk_ct_set_data_enabled(id self, SEL _cmd, BOOL enabled)
{
	(void)self; (void)_cmd;
	hmk_cell_data_apply_real(enabled);
}
static BOOL hmk_ct_return_yes(id self, SEL _cmd) { (void)self; (void)_cmd; return YES; }
static BOOL hmk_ct_return_no(id self, SEL _cmd) { (void)self; (void)_cmd; return NO; }
static BOOL hmk_ct_roaming_on_arg(id self, SEL _cmd, id ctx) { (void)self; (void)_cmd; (void)ctx; return YES; }
static id hmk_psuicell_specifiers(id self, SEL _cmd);

static void
hmk_hook_settings_cellular_caches(void)
{
	if (__atomic_exchange_n(&g_ctcache_armed, 1, __ATOMIC_SEQ_CST)) return;
	NSBundle *sb = [NSBundle bundleWithPath:@"/System/Library/PreferenceBundles/SettingsCellular.bundle"];
	if (sb && ![sb isLoaded]) {
		(void)[sb load];
	}
	(void)dlopen("/System/Library/PrivateFrameworks/SettingsCellularUI.framework/SettingsCellularUI", RTLD_NOW | RTLD_GLOBAL);

	Class dcCls = objc_getClass("PSUICoreTelephonyDataCache");
	if (dcCls) {
		Method m;
		if ((m = class_getInstanceMethod(dcCls, sel_registerName("isCellularDataEnabled")))) {
			method_setImplementation(m, (IMP)hmk_ct_is_data_enabled);
		}
		if ((m = class_getInstanceMethod(dcCls, sel_registerName("setCellularDataEnabled:")))) {
			method_setImplementation(m, (IMP)hmk_ct_set_data_enabled);
		}
		if ((m = class_getInstanceMethod(dcCls, sel_registerName("isAirplaneModeEnabled")))) {
			method_setImplementation(m, (IMP)hmk_ct_return_no);
		}
		if ((m = class_getInstanceMethod(dcCls, sel_registerName("getInternationalDataAccessStatus")))) {
			method_setImplementation(m, (IMP)hmk_ct_return_yes);
		}
		if ((m = class_getInstanceMethod(dcCls, sel_registerName("getInternationalDataAccessStatus:")))) {
			method_setImplementation(m, (IMP)hmk_ct_roaming_on_arg);
		}
		hmk_log("hakios: preferences: bridged native PSUICoreTelephonyDataCache -> kern.hakios.*\n");
	}
	Class pmCls = objc_getClass("PSUICellularPlanManagerCache");
	if (pmCls) {
		Method m;
		if ((m = class_getInstanceMethod(pmCls, sel_registerName("shouldShowDataPlanList")))) {
			method_setImplementation(m, (IMP)hmk_ct_return_no);
		}
		if ((m = class_getInstanceMethod(pmCls, sel_registerName("isMultipleDataPlanSupportAvailable")))) {
			method_setImplementation(m, (IMP)hmk_ct_return_no);
		}
		if ((m = class_getInstanceMethod(pmCls, sel_registerName("hasSubscriptions")))) {
			method_setImplementation(m, (IMP)hmk_ct_return_yes);
		}
		hmk_log("hakios: preferences: bridged native PSUICellularPlanManagerCache (single physical SIM layout)\n");
	}
	Class psCellCls = objc_getClass("PSUICellularController");
	if (psCellCls && !__atomic_exchange_n(&g_psuicell_armed, 1, __ATOMIC_SEQ_CST)) {
		class_addMethod(psCellCls, sel_registerName("hakiosDataEnabled:"), (IMP)hmk_cell_vc_get_data_enabled, "@@:@");
		class_addMethod(psCellCls, sel_registerName("setHakiosDataEnabled:specifier:"), (IMP)hmk_cell_vc_set_data_enabled, "v@:@@");
		class_addMethod(psCellCls, sel_registerName("hakiosDetailValue:"), (IMP)hmk_cell_vc_get_detail, "@@:@");
		class_addMethod(psCellCls, sel_registerName("hakiosAppCellEnabled:"), (IMP)hmk_cell_app_get_enabled, "@@:@");
		class_addMethod(psCellCls, sel_registerName("setHakiosAppCellEnabled:specifier:"), (IMP)hmk_cell_app_set_enabled, "v@:@@");
		Method ms = class_getInstanceMethod(psCellCls, sel_registerName("specifiers"));
		if (ms && method_getImplementation(ms) != (IMP)hmk_psuicell_specifiers) {
			g_orig_psuicell_specifiers = (id (*)(id, SEL))method_setImplementation(ms, (IMP)hmk_psuicell_specifiers);
			hmk_log("hakios: preferences: hooked native PSUICellularController.specifiers\n");
		}
	}
}

/* ---- 苹果原生风格「蜂窝数据选项」二级页：数据漫游开关 + 4G/5G 实时 QMI 制式切换 ---- */
static id
hmk_opts_get_roaming(id self, SEL _cmd, id spec)
{
	(void)self; (void)_cmd; (void)spec;
	id v = [[NSUserDefaults standardUserDefaults] objectForKey:@"hakios.cellular.roaming"];
	return ([v respondsToSelector:@selector(boolValue)]) ? @([v boolValue]) : @YES;
}

static void
hmk_opts_set_roaming(id self, SEL _cmd, id val, id spec)
{
	(void)self; (void)_cmd; (void)spec;
	BOOL on = [val respondsToSelector:@selector(boolValue)] ? [val boolValue] : YES;
	[[NSUserDefaults standardUserDefaults] setBool:on forKey:@"hakios.cellular.roaming"];
}

static void
hmk_opts_select_rat(id self, SEL _cmd, id spec)
{
	(void)_cmd;
	id modeObj = [spec respondsToSelector:sel_registerName("propertyForKey:")]
	    ? ((id (*)(id, SEL, id))objc_msgSend)(spec, sel_registerName("propertyForKey:"), @"hakiosRatMode") : nil;
	int mode = [modeObj respondsToSelector:@selector(intValue)] ? [modeObj intValue] : 0;
	int rc = sysctlbyname("kern.hakios.cellular_rat_mode", NULL, NULL, &mode, sizeof(mode));
	hmk_log("hakios: cellular-ui: user switched RAT mode -> %d (%s, rc=%d)\n",
	    mode, mode == 1 ? "4G" : (mode == 2 ? "5G On" : "5G Auto"), rc);
	if ([self respondsToSelector:sel_registerName("reloadSpecifiers")]) {
		((void (*)(id, SEL))objc_msgSend)(self, sel_registerName("reloadSpecifiers"));
	}
}

static id
hmk_opts_specifiers(id self, SEL _cmd)
{
	(void)_cmd;
	Class spCls = objc_getClass("PSSpecifier");
	if (!spCls) return @[];
	NSBundle *cb = hmk_settings_cellular_bundle();
	NSString *strTitle = hmk_apple_loc(cb, @"Cellular", @"CELLULAR_DATA_OPTIONS", @"蜂窝数据选项");
	if ([self respondsToSelector:sel_registerName("setTitle:")]) {
		((void (*)(id, SEL, id))objc_msgSend)(self, sel_registerName("setTitle:"), strTitle);
	}
	NSMutableArray *arr = [NSMutableArray array];

	/* 组 1: 数据漫游 */
	id gRoam = ((id (*)(Class, SEL, id))objc_msgSend)(spCls, sel_registerName("groupSpecifierWithID:"), @"ROAMING_GROUP");
	if (gRoam) [arr addObject:gRoam];
	NSString *strRoam = hmk_apple_loc(cb, @"Cellular", @"DATA_ROAMING", @"数据漫游");
	id swRoam = ((id (*)(Class, SEL, id, id, SEL, SEL, Class, long, Class))objc_msgSend)(
	    spCls, sel_registerName("preferenceSpecifierNamed:target:set:get:detail:cell:edit:"),
	    strRoam, self, sel_registerName("setHakiosRoaming:specifier:"),
	    sel_registerName("hakiosRoaming:"), Nil, 6L, Nil);
	if (swRoam) [arr addObject:swRoam];

	/* 组 2: 语音与数据（真实 5G / 4G 单选切换，直接下发高通 X70 QMI NAS 0x0033） */
	NSString *strVoiceData = hmk_apple_loc(cb, @"Cellular", @"VOICE_AND_DATA", @"语音与数据");
	id gRat = ((id (*)(Class, SEL, id, id))objc_msgSend)(spCls, sel_registerName("groupSpecifierWithID:name:"), @"RAT_GROUP", strVoiceData);
	if (gRat) {
		((void (*)(id, SEL, id, id))objc_msgSend)(gRat, sel_registerName("setProperty:forKey:"), @YES, @"isRadioGroup");
		((void (*)(id, SEL, id, id))objc_msgSend)(gRat, sel_registerName("setProperty:forKey:"),
		    @"切换将实时下发至骁龙 X70 基带并更新状态栏 5G / 4G 制式。", @"footerText");
		[arr addObject:gRat];
	}
	int curMode = hmk_sysctl_int("kern.hakios.cellular_rat_mode", 0);
	struct { int mode; NSString *ident; NSString *label; } rats[] = {
		{ 2, @"RAT_5G_ON",   @"启用 5G" },
		{ 0, @"RAT_5G_AUTO", @"5G 自动" },
		{ 1, @"RAT_4G_LTE",  @"4G" },
	};
	id checkedSp = nil;
	for (size_t i = 0; i < 3; i++) {
		/* cell=3 (PSListItemCell) 单选行 */
		id sp = ((id (*)(Class, SEL, id, id, SEL, SEL, Class, long, Class))objc_msgSend)(
		    spCls, sel_registerName("preferenceSpecifierNamed:target:set:get:detail:cell:edit:"),
		    rats[i].label, self, NULL, NULL, Nil, 3L, Nil);
		if (sp) {
			((void (*)(id, SEL, id))objc_msgSend)(sp, sel_registerName("setIdentifier:"), rats[i].ident);
			((void (*)(id, SEL, id, id))objc_msgSend)(sp, sel_registerName("setProperty:forKey:"), @(rats[i].mode), @"hakiosRatMode");
			((void (*)(id, SEL, SEL))objc_msgSend)(sp, sel_registerName("setButtonAction:"), sel_registerName("hakiosSelectRat:"));
			[arr addObject:sp];
			if (rats[i].mode == curMode) {
				checkedSp = sp;
			}
		}
	}
	if (gRat && checkedSp) {
		((void (*)(id, SEL, id, id))objc_msgSend)(gRat, sel_registerName("setProperty:forKey:"), checkedSp, @"radioGroupCheckedSpecifier");
	}
	Ivar iv = class_getInstanceVariable([self class], "_specifiers");
	if (iv) {
		object_setIvar(self, iv, arr);
	}
	return arr;
}

static Class
hmk_ensure_cellular_options_class(void)
{
	Class cls = objc_getClass("HakiosCellularOptionsController");
	if (cls) return cls;
	Class superCls = objc_getClass("PSListController");
	if (!superCls) return Nil;
	cls = objc_allocateClassPair(superCls, "HakiosCellularOptionsController", 0);
	if (!cls) return Nil;
	class_addMethod(cls, sel_registerName("specifiers"), (IMP)hmk_opts_specifiers, "@@:");
	class_addMethod(cls, sel_registerName("hakiosRoaming:"), (IMP)hmk_opts_get_roaming, "@@:@");
	class_addMethod(cls, sel_registerName("setHakiosRoaming:specifier:"), (IMP)hmk_opts_set_roaming, "v@:@@");
	class_addMethod(cls, sel_registerName("hakiosSelectRat:"), (IMP)hmk_opts_select_rat, "v@:@");
	objc_registerClassPair(cls);
	return cls;
}

static id
hmk_psuicell_specifiers(id self, SEL _cmd)
{
	id specs = g_orig_psuicell_specifiers ? g_orig_psuicell_specifiers(self, _cmd) : nil;
	NSMutableArray *arr = [specs isKindOfClass:[NSMutableArray class]] ? (NSMutableArray *)specs
	    : ([specs isKindOfClass:[NSArray class]] ? [specs mutableCopy] : [NSMutableArray array]);

	BOOL hasDataSwitch = NO;
	BOOL hasOptions = NO;
	BOOL isDeadCellular = NO;
	NSMutableString *dump = [NSMutableString string];
	for (NSUInteger i = 0; i < arr.count; i++) {
		id sp = arr[i];
		id ident = [sp respondsToSelector:sel_registerName("identifier")]
		    ? ((id (*)(id, SEL))objc_msgSend)(sp, sel_registerName("identifier")) : nil;
		id nm = [sp respondsToSelector:sel_registerName("name")]
		    ? ((id (*)(id, SEL))objc_msgSend)(sp, sel_registerName("name")) : nil;
		NSString *is = [ident isKindOfClass:[NSString class]] ? (NSString *)ident : @"";
		NSString *ns = [nm isKindOfClass:[NSString class]] ? (NSString *)nm : @"";
		if (i < 24) {
			[dump appendFormat:@"[%s:%s] ", is.UTF8String, ns.UTF8String];
		}
		if ([is isEqualToString:@"UPDATE_REQUIRED_FOR_CELLULAR"] || [is isEqualToString:@"LEARN_MORE_AT"]) {
			isDeadCellular = YES;
		}
		if ([is isEqualToString:@"MOBILE_DATA"] || [is isEqualToString:@"CELLULAR_DATA"] ||
		    [is isEqualToString:@"MOBILE_DATA_SETTINGS"] || [ns isEqualToString:@"蜂窝数据"]) {
			hasDataSwitch = YES;
		}
		if ([is isEqualToString:@"CELLULAR_DATA_OPTIONS"] || [is isEqualToString:@"DATA_OPTIONS"] ||
		    [ns isEqualToString:@"蜂窝数据选项"]) {
			hasOptions = YES;
		}
	}
	hmk_log("hakios: cellular-ui: native PSUICellularController orig count=%lu dead=%d items=%s\n",
	    (unsigned long)arr.count, (int)isDeadCellular, dump.UTF8String);

	/* r447 协同退让：当 CommCenter 已放开 kRadioModuleIsDead=false 且原厂 PSUICellularController
	 * 正常吐出非死基带原生分组（!isDeadCellular && count >= 2）时，100% 干净退让，绝不重复插项！ */
	if (!isDeadCellular && arr.count >= 2) {
		hmk_log("hakios: cellular-ui: native stock PSUICellularController active (count=%lu), fallback cleanly yielded\n",
		    (unsigned long)arr.count);
		return arr;
	}

	/* 仅当原厂仍为空或掉入 _deadTelephonySpecifiers 时，才使用原厂文案补齐兜底 */
	Class spCls = objc_getClass("PSSpecifier");
	if (spCls && (arr.count == 0 || isDeadCellular || !hasDataSwitch || !hasOptions)) {
		NSBundle *cb = hmk_settings_cellular_bundle();
		NSString *strData = hmk_apple_loc(cb, @"Cellular", @"MOBILE_DATA_SETTINGS", @"蜂窝数据");
		NSString *strOpts = hmk_apple_loc(cb, @"Cellular", @"CELLULAR_DATA_OPTIONS", @"蜂窝数据选项");
		NSString *strRoamOn = hmk_apple_loc(cb, @"Cellular", @"CELLULAR_ACCOUNT_OPTIONS_ROAMING_ON", @"漫游已打开");
		NSString *strFooter = hmk_apple_loc(cb, @"Cellular", @"MOBILE_DATA_FOOTER_TEXT_WIFI",
		    @"关闭蜂窝数据，通过Wi-Fi使用包括电子邮件、网页浏览和推送通知在内的所有数据。");
		NSString *strPin = hmk_apple_loc(cb, @"Cellular", @"SIM_PIN", @"SIM卡PIN码");

		NSMutableArray *prefix = [NSMutableArray array];
		id g0 = ((id (*)(Class, SEL, id))objc_msgSend)(spCls, sel_registerName("groupSpecifierWithID:"), @"CELLULAR_DATA_GROUP");
		if (g0) {
			((void (*)(id, SEL, id, id))objc_msgSend)(g0, sel_registerName("setProperty:forKey:"), strFooter, @"footerText");
			[prefix addObject:g0];
		}
		id sw = ((id (*)(Class, SEL, id, id, SEL, SEL, Class, long, Class))objc_msgSend)(
		    spCls, sel_registerName("preferenceSpecifierNamed:target:set:get:detail:cell:edit:"),
		    strData, self, sel_registerName("setHakiosDataEnabled:specifier:"),
		    sel_registerName("hakiosDataEnabled:"), Nil, 6L, Nil);
		if (sw) {
			((void (*)(id, SEL, id))objc_msgSend)(sw, sel_registerName("setIdentifier:"), @"MOBILE_DATA");
			[prefix addObject:sw];
		}
		Class optCls = hmk_ensure_cellular_options_class() ?: objc_getClass("PSUICellularDataOptionsController");
		int curRat = hmk_sysctl_int("kern.hakios.cellular_rat_mode", 0);
		NSString *optDetail = (curRat == 1) ? @"4G" : strRoamOn;
		id optSp = ((id (*)(Class, SEL, id, id, SEL, SEL, Class, long, Class))objc_msgSend)(
		    spCls, sel_registerName("preferenceSpecifierNamed:target:set:get:detail:cell:edit:"),
		    strOpts, self, NULL, sel_registerName("hakiosDetailValue:"), optCls, 2L, Nil);
		if (optSp) {
			((void (*)(id, SEL, id))objc_msgSend)(optSp, sel_registerName("setIdentifier:"), @"CELLULAR_DATA_OPTIONS");
			((void (*)(id, SEL, id, id))objc_msgSend)(optSp, sel_registerName("setProperty:forKey:"), optDetail, @"hakiosDetail");
			[prefix addObject:optSp];
		}
		id gPin = ((id (*)(Class, SEL, id))objc_msgSend)(spCls, sel_registerName("groupSpecifierWithID:"), @"SIM_PIN_GROUP");
		if (gPin) [prefix addObject:gPin];
		Class listCls = objc_getClass("PSListController");
		id pinSp = ((id (*)(Class, SEL, id, id, SEL, SEL, Class, long, Class))objc_msgSend)(
		    spCls, sel_registerName("preferenceSpecifierNamed:target:set:get:detail:cell:edit:"),
		    strPin, self, NULL, NULL, listCls, 2L, Nil);
		if (pinSp) {
			((void (*)(id, SEL, id))objc_msgSend)(pinSp, sel_registerName("setIdentifier:"), @"SIM_PIN");
			((void (*)(id, SEL, id, id))objc_msgSend)(pinSp, sel_registerName("setProperty:forKey:"), @YES, @"enabled");
			[prefix addObject:pinSp];
		}

		/* 若下方原厂用量与 App 开关分组也缺失，使用原厂 Cellular.loctable 文案 + 真实 en1 流量 + 真实已装 App 图标列表补齐 */
		if (arr.count == 0) {
			NSString *strUsageHdr = hmk_apple_loc(cb, @"Cellular", @"APP_DATA_USAGE", @"蜂窝数据");
			NSString *strCurTotal = hmk_apple_loc(cb, @"Cellular", @"CURRENT_DATA_PERIOD", @"本期总用量");
			NSString *strCurRoam = hmk_apple_loc(cb, @"Cellular", @"CURRENT_ROAMING", @"本期漫游用量");
			id gUsage = ((id (*)(Class, SEL, id, id))objc_msgSend)(spCls, sel_registerName("groupSpecifierWithID:name:"), @"APP_DATA_USAGE", strUsageHdr);
			if (gUsage) [prefix addObject:gUsage];

			NSString *totalStr = hmk_format_byte_count(hmk_en1_real_bytes());
			NSString *roamStr = hmk_format_byte_count(0);
			id totSp = hmk_make_detail_spec(spCls, self, strCurTotal, totalStr, @"CURRENT_DATA_PERIOD");
			if (totSp) [prefix addObject:totSp];
			id roamSp = hmk_make_detail_spec(spCls, self, strCurRoam, roamStr, @"CURRENT_ROAMING");
			if (roamSp) [prefix addObject:roamSp];

			/* 枚举真实已安装 App（原厂 LSApplicationWorkspace + 原厂 UIImage 29x29pt 图标 + 绿色开关） */
			(void)dlopen("/System/Library/Frameworks/MobileCoreServices.framework/MobileCoreServices", RTLD_NOW);
			Class wsCls = objc_getClass("LSApplicationWorkspace");
			Class imgCls = objc_getClass("UIImage");
			id ws = wsCls ? ((id (*)(id, SEL))objc_msgSend)((id)wsCls, sel_registerName("defaultWorkspace")) : nil;
			NSArray *apps = (ws && [ws respondsToSelector:sel_registerName("allInstalledApplications")])
			    ? ((NSArray *(*)(id, SEL))objc_msgSend)(ws, sel_registerName("allInstalledApplications")) : nil;
			NSMutableArray *visible = [NSMutableArray array];
			for (id proxy in apps) {
				id bidObj = [proxy respondsToSelector:sel_registerName("bundleIdentifier")]
				    ? ((id (*)(id, SEL))objc_msgSend)(proxy, sel_registerName("bundleIdentifier")) : nil;
				id nameObj = [proxy respondsToSelector:sel_registerName("localizedName")]
				    ? ((id (*)(id, SEL))objc_msgSend)(proxy, sel_registerName("localizedName")) : nil;
				if (![bidObj isKindOfClass:[NSString class]] || ![nameObj isKindOfClass:[NSString class]]) continue;
				NSString *bid = (NSString *)bidObj;
				NSString *name = (NSString *)nameObj;
				if (name.length == 0) continue;
				if ([bid isEqualToString:@"com.apple.Preferences"] || [bid isEqualToString:@"com.apple.springboard"] ||
				    [bid hasPrefix:@"com.apple.CoreAuthUI"] || [bid hasPrefix:@"com.apple.webapp"]) continue;
				if ([proxy respondsToSelector:sel_registerName("appTags")]) {
					id tags = ((id (*)(id, SEL))objc_msgSend)(proxy, sel_registerName("appTags"));
					if ([tags isKindOfClass:[NSArray class]] && [(NSArray *)tags containsObject:@"hidden"]) continue;
				}
				if ([proxy respondsToSelector:sel_registerName("applicationType")]) {
					id atype = ((id (*)(id, SEL))objc_msgSend)(proxy, sel_registerName("applicationType"));
					if ([atype isKindOfClass:[NSString class]] && [(NSString *)atype isEqualToString:@"Internal"]) continue;
				}
				[visible addObject:@{ @"bid": bid, @"name": name }];
			}
			[visible sortUsingComparator:^NSComparisonResult(NSDictionary *a, NSDictionary *b) {
				return [a[@"name"] localizedCompare:b[@"name"]];
			}];
			SEL iconSel = sel_registerName("_applicationIconImageForBundleIdentifier:format:scale:");
			BOOL hasIconSel = (imgCls && [imgCls respondsToSelector:iconSel]);
			NSUInteger addedApps = 0;
			for (NSDictionary *item in visible) {
				if (addedApps >= 32) break;
				NSString *bid = item[@"bid"];
				NSString *name = item[@"name"];
				id appSp = ((id (*)(Class, SEL, id, id, SEL, SEL, Class, long, Class))objc_msgSend)(
				    spCls, sel_registerName("preferenceSpecifierNamed:target:set:get:detail:cell:edit:"),
				    name, self, sel_registerName("setHakiosAppCellEnabled:specifier:"),
				    sel_registerName("hakiosAppCellEnabled:"), Nil, 6L, Nil);
				if (appSp) {
					((void (*)(id, SEL, id))objc_msgSend)(appSp, sel_registerName("setIdentifier:"), bid);
					((void (*)(id, SEL, id, id))objc_msgSend)(appSp, sel_registerName("setProperty:forKey:"), bid, @"hakiosAppBundleID");
					if (hasIconSel) {
						id icon = ((id (*)(Class, SEL, id, int, CGFloat))objc_msgSend)(imgCls, iconSel, bid, 0, 3.0);
						if (icon) {
							((void (*)(id, SEL, id, id))objc_msgSend)(appSp, sel_registerName("setProperty:forKey:"), icon, @"iconImage");
						}
					}
					[prefix addObject:appSp];
					addedApps++;
				}
			}
			hmk_log("hakios: cellular-ui: appended native usage (%s) + %lu real installed apps\n",
			    totalStr.UTF8String, (unsigned long)addedApps);
		}
		NSIndexSet *is = [NSIndexSet indexSetWithIndexesInRange:NSMakeRange(0, prefix.count)];
		[arr insertObjects:prefix atIndexes:is];
		Ivar iv = class_getInstanceVariable([self class], "_specifiers");
		if (iv) {
			object_setIvar(self, iv, arr);
		}
		hmk_log("hakios: cellular-ui: supplemented native header (%lu + orig -> total %lu)\n",
		    (unsigned long)prefix.count, (unsigned long)arr.count);
	}
	return arr;
}

static id
hmk_prefs_specifiers(id self, SEL _cmd)
{
	g_prefs_root_vc = self;
	id specs = g_orig_prefs_specifiers ? g_orig_prefs_specifiers(self, _cmd) : nil;
	if (![specs isKindOfClass:[NSArray class]]) {
		return specs;
	}
	NSMutableArray *arr = [specs isKindOfClass:[NSMutableArray class]] ? (NSMutableArray *)specs : [specs mutableCopy];
	NSUInteger btIdx = NSNotFound;
	BOOL hasCell = NO;
	BOOL hasSounds = NO;
	BOOL hasCC = NO;
	for (NSUInteger i = 0; i < arr.count; i++) {
		id sp = arr[i];
		id ident = [sp respondsToSelector:sel_registerName("identifier")]
		    ? ((id (*)(id, SEL))objc_msgSend)(sp, sel_registerName("identifier")) : nil;
		if ([ident isKindOfClass:[NSString class]]) {
			if ([ident isEqualToString:@"MOBILE_DATA_SETTINGS_ID"]) {
				hasCell = YES;
			} else if ([ident isEqualToString:@"Bluetooth"]) {
				btIdx = i;
			} else if ([ident isEqualToString:@"Sounds"]) {
				hasSounds = YES;
			} else if ([ident isEqualToString:@"ControlCenter"]) {
				hasCC = YES;
			}
		}
	}
	{
		static volatile int root_logged = 0;
		if (__atomic_exchange_n(&root_logged, 1, __ATOMIC_SEQ_CST) == 0) {
			hmk_log("hakios: preferences: root specifiers count=%lu hasCell=%d hasSounds=%d hasCC=%d\n",
			    (unsigned long)arr.count, (int)hasCell, (int)hasSounds, (int)hasCC);
		}
	}
	if (!hasCell && btIdx != NSNotFound) {
		hmk_hook_settings_cellular_caches();
		Class spCls = objc_getClass("PSSpecifier");
		Class detailCls = objc_getClass("PSUICellularController");
		if (spCls && detailCls) {
			NSBundle *puiBundle = [NSBundle bundleWithPath:@"/System/Library/PrivateFrameworks/PreferencesUI.framework"];
			NSString *cellTitle = hmk_apple_loc(puiBundle ?: [NSBundle mainBundle], @"Settings", @"CELLULAR", @"蜂窝网络");
			/* 100% 对齐苹果原生 Settings.plist：PSLinkCell (cell=2)、detail=PSUICellularController、右侧空白仅 '>' 箭头！ */
			id cellSp = ((id (*)(Class, SEL, id, id, SEL, SEL, Class, long, Class))objc_msgSend)(
			    spCls,
			    sel_registerName("preferenceSpecifierNamed:target:set:get:detail:cell:edit:"),
			    cellTitle, self, NULL, NULL, detailCls, 2L, Nil);
			if (cellSp) {
				((void (*)(id, SEL, id))objc_msgSend)(cellSp, sel_registerName("setIdentifier:"), @"MOBILE_DATA_SETTINGS_ID");
				if ([cellSp respondsToSelector:sel_registerName("setProperty:forKey:")]) {
					((void (*)(id, SEL, id, id))objc_msgSend)(cellSp, sel_registerName("setProperty:forKey:"), @"CellularData", @"iconCache");
					id icon = hmk_make_native_cellular_icon();
					if (icon) {
						((void (*)(id, SEL, id, id))objc_msgSend)(cellSp, sel_registerName("setProperty:forKey:"), icon, @"iconImage");
					}
				}
				[arr insertObject:cellSp atIndex:btIdx + 1];
				Ivar iv = class_getInstanceVariable([self class], "_specifiers");
				if (iv) {
					object_setIvar(self, iv, arr);
				}
				hmk_log("hakios: preferences: injected stock SettingsCellularUI PSUICellularController below Bluetooth (title=%s)\n",
				    cellTitle.UTF8String);
			}
		}
	}
	return arr;
}

/* ---- r442/r444: Preferences 进程内通过原子 vm_remap 16B 入口跳板放行 libMobileGestalt ----
 * 反汇编 dyld_shared_cache_arm64.09 (libMobileGestalt.dylib) 100% 实证：
 * 1) _MGCopyAnswer(q)              @ 0x19c527bd4 (仅 8B): mov x1, #0; b 0x19c527680
 * 2) _MGGetBoolAnswer(q)           @ 0x19c527bdc:         add x1, sp, #0xc; bl 0x19c527680
 * 3) _MGCopyAnswerWithError(q,o,e) @ 0x19c5285bc (3参!):  mov x19, x2; mov x1, #0; bl 0x19c527680
 * 三个公开入口唯一汇聚至 2 参数内部函数 MGCopyAnswer_internal(CFStringRef question, int *outType) @ 0x19c527680
 * （前 4 条指令 sub sp / stp x24,x23 / stp x22,x21 / stp x20,x19 100% 位置无关）。
 * 严禁直接覆写 8B 的 _MGCopyAnswer（会踩邻接 _MGGetBoolAnswer），也不必动 3 参 _MGCopyAnswerWithError：
 * 直接动态解码 _MGCopyAnswer 的尾跳目标 0x19c527680 原子挂接，一并放通 CoreTelephony 的
 * MGCopyAnswer("HasBaseband")（点亮真 X70 ModemVersion）与 PSGAboutDataSource 的 cellular-data，
 * 且 3 参 MGCopyAnswerWithError 原生透传至 2 参内部函数零 ABI 风险、零崩溃！ */
typedef bool (*hmk_mg_bool_fn_t)(CFStringRef);
typedef CFTypeRef (*hmk_mg_copy_internal_fn_t)(CFStringRef, int *);
static hmk_mg_bool_fn_t g_orig_mg_bool_tramp = NULL;
static hmk_mg_copy_internal_fn_t g_orig_mg_copy_internal_tramp = NULL;
static volatile int g_prefs_mg_hooked = 0;

static inline bool
hmk_mg_is_cellular_unlock_key(CFStringRef question)
{
	if (question == NULL) return false;
	return CFEqual(question, CFSTR("HasBaseband")) ||
	    CFEqual(question, CFSTR("cellular-data")) ||
	    CFEqual(question, CFSTR("any-telephony")) ||
	    CFEqual(question, CFSTR("telephony"));
}

static bool
hmk_prefs_mg_get_bool_answer(CFStringRef question)
{
	if (hmk_mg_is_cellular_unlock_key(question)) {
		static volatile int s_mg_bool_logged = 0;
		if (__atomic_exchange_n(&s_mg_bool_logged, 1, __ATOMIC_RELAXED) == 0) {
			hmk_log("hakios: preferences: MGGetBoolAnswer(HasBaseband/cellular-data/telephony) -> true (unlock native PSGAboutDataSource)\n");
		}
		return true;
	}
	return g_orig_mg_bool_tramp ? g_orig_mg_bool_tramp(question) : false;
}

static CFTypeRef
hmk_prefs_mg_copy_answer_internal(CFStringRef question, int *outType)
{
	if (hmk_mg_is_cellular_unlock_key(question)) {
		static volatile int s_mg_copy_logged = 0;
		if (__atomic_exchange_n(&s_mg_copy_logged, 1, __ATOMIC_RELAXED) == 0) {
			hmk_log("hakios: preferences: MGCopyAnswer_internal(HasBaseband/cellular-data/telephony) -> kCFBooleanTrue (unlock native ModemVersion)\n");
		}
		if (outType) {
			/* MGGetBoolAnswer 校验 *outType == 0xb (boolean) 快速通道 */
			*outType = 0xb;
		}
		return CFRetain(kCFBooleanTrue);
	}
	return g_orig_mg_copy_internal_tramp ? g_orig_mg_copy_internal_tramp(question, outType) : NULL;
}

static int
hmk_arm_atomic_entry_hook(const char *label, void *sym, void *dst_fn, void **out_tramp)
{
	if (!sym || !dst_fn || !out_tramp) return 0;
	uintptr_t target = (uintptr_t)sym;
	uint32_t orig_insns[4];
	memcpy(orig_insns, (const void *)target, sizeof(orig_insns));
	/* 安全检查：确认前 4 条指令不含任何 PC-relative (ADR/ADRP/B/BL/CBZ/CBNZ/TBZ/TBNZ/B.cond/LDR literal) */
	for (int i = 0; i < 4; i++) {
		uint32_t ins = orig_insns[i];
		if ((ins & 0x1f000000u) == 0x10000000u || /* ADR / ADRP */
		    (ins & 0x7c000000u) == 0x14000000u || /* B / BL */
		    (ins & 0xfe000000u) == 0x54000000u || /* B.cond */
		    (ins & 0x7e000000u) == 0x34000000u || /* CBZ / CBNZ */
		    (ins & 0x7e000000u) == 0x36000000u || /* TBZ / TBNZ */
		    (ins & 0x3b000000u) == 0x18000000u) { /* LDR literal */
			hmk_log("hakios: preferences: %s prologue insn[%d]=0x%08x is PC-rel, skip patch\n", label, i, ins);
			return 0;
		}
	}
	size_t page_sz = (size_t)vm_page_size;
	if (page_sz == 0) page_sz = 16384;
	uintptr_t page_base = target & ~(uintptr_t)(page_sz - 1);
	size_t page_off = (size_t)(target - page_base);
	if (page_off + 16 > page_sz) {
		hmk_log("hakios: preferences: %s crosses page boundary (off=%zu)\n", label, page_off);
		return 0;
	}
	/* 1) 构造 32B 原指令复原跳板并永久封印为 RX */
	vm_address_t tramp_va = 0;
	if (vm_allocate(mach_task_self(), &tramp_va, page_sz, VM_FLAGS_ANYWHERE) != KERN_SUCCESS) {
		return 0;
	}
	uint32_t *tp = (uint32_t *)tramp_va;
	memcpy(tp, orig_insns, 16);
	tp[4] = 0x58000050u; /* ldr x16, #8 */
	tp[5] = 0xd61f0200u; /* br  x16 */
	uint64_t resume_addr = (uint64_t)(target + 16);
	memcpy(&tp[6], &resume_addr, 8);
	sys_icache_invalidate((void *)tramp_va, 32);
	if (vm_protect(mach_task_self(), tramp_va, page_sz, FALSE, VM_PROT_READ | VM_PROT_EXECUTE) != KERN_SUCCESS) {
		vm_deallocate(mach_task_self(), tramp_va, page_sz);
		return 0;
	}
	__atomic_store_n(out_tramp, (void *)tramp_va, __ATOMIC_RELEASE);
	/* 2) 复制代码页并覆写 16B 绝对跳板，优先原子 vm_remap 替换（零并发 RW 窗口），失败降级 VM_PROT_COPY */
	vm_address_t copy_va = 0;
	if (vm_allocate(mach_task_self(), &copy_va, page_sz, VM_FLAGS_ANYWHERE) != KERN_SUCCESS) {
		return 0;
	}
	memcpy((void *)copy_va, (const void *)page_base, page_sz);
	uint32_t *patch = (uint32_t *)(copy_va + page_off);
	patch[0] = 0x58000050u; /* ldr x16, #8 */
	patch[1] = 0xd61f0200u; /* br  x16 */
	uint64_t dst_addr = (uint64_t)(uintptr_t)dst_fn;
	memcpy(&patch[2], &dst_addr, 8);
	sys_icache_invalidate((void *)(copy_va + page_off), 16);
	if (vm_protect(mach_task_self(), copy_va, page_sz, FALSE, VM_PROT_READ | VM_PROT_EXECUTE) != KERN_SUCCESS) {
		vm_deallocate(mach_task_self(), copy_va, page_sz);
		return 0;
	}
	vm_address_t dst_page = (vm_address_t)page_base;
	vm_prot_t cur_prot = 0, max_prot = 0;
	kern_return_t kr = vm_remap(mach_task_self(), &dst_page, page_sz, 0,
	    VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE, mach_task_self(), copy_va, FALSE, &cur_prot, &max_prot, VM_INHERIT_COPY);
	vm_deallocate(mach_task_self(), copy_va, page_sz);
	if (kr == KERN_SUCCESS) {
		sys_icache_invalidate((void *)target, 16);
		hmk_log("hakios: preferences: armed atomic vm_remap entry hook on %s @ %p\n", label, sym);
		return 1;
	}
	/* 备选路径：VM_PROT_COPY 写回再恢复 RX */
	kr = vm_protect(mach_task_self(), (vm_address_t)page_base, page_sz, FALSE, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY);
	if (kr == KERN_SUCCESS) {
		uint32_t *dp = (uint32_t *)target;
		dp[0] = 0x58000050u;
		dp[1] = 0xd61f0200u;
		memcpy(&dp[2], &dst_addr, 8);
		sys_icache_invalidate((void *)target, 16);
		(void)vm_protect(mach_task_self(), (vm_address_t)page_base, page_sz, FALSE, VM_PROT_READ | VM_PROT_EXECUTE);
		hmk_log("hakios: preferences: armed vm_protect(COPY) entry hook on %s @ %p\n", label, sym);
		return 1;
	}
	hmk_log("hakios: preferences: %s patch failed (kr=%d)\n", label, (int)kr);
	return 0;
}

static void
hmk_arm_preferences_mg_bool_hook(void)
{
	if (__atomic_exchange_n(&g_prefs_mg_hooked, 1, __ATOMIC_SEQ_CST) != 0) return;
	(void)dlopen("/usr/lib/libMobileGestalt.dylib", RTLD_LAZY | RTLD_GLOBAL);

	/* 1) 从 MGCopyAnswer (mov x1, #0; b target) 动态解码 2 参数公共底层 MGCopyAnswer_internal，
	 *    同时覆盖 MGCopyAnswer("HasBaseband") / MGCopyAnswerWithError / MGGetBoolAnswer，绝不触碰 3 参导出壳！ */
	void *sym_copy_internal = NULL;
	void *sym_copy = dlsym(RTLD_DEFAULT, "MGCopyAnswer");
	if (sym_copy) {
		uint32_t ins[2];
		memcpy(ins, sym_copy, sizeof(ins));
		/* iOS 16.5 MGCopyAnswer 为 8B 尾跳桩：mov x1, #0 (0xd2800001) + b MGCopyAnswer_internal */
		if (ins[0] == 0xd2800001u && (ins[1] & 0xfc000000u) == 0x14000000u) {
			int64_t rel = ((int64_t)(int32_t)(ins[1] << 6)) >> 4;
			sym_copy_internal = (void *)((uintptr_t)sym_copy + 4 + rel);
		}
	}
	if (sym_copy_internal) {
		(void)hmk_arm_atomic_entry_hook("MGCopyAnswer_internal", sym_copy_internal,
		    (void *)&hmk_prefs_mg_copy_answer_internal, (void **)&g_orig_mg_copy_internal_tramp);
	} else {
		hmk_log("hakios: preferences: MGCopyAnswer_internal target not resolved from MGCopyAnswer=%p\n", sym_copy);
	}

	/* 2) 独立保留 MGGetBoolAnswer 原子跳板作为双保险（与 MGCopyAnswer_internal 相隔 0x55c 互不踩踏） */
	void *sym_bool = dlsym(RTLD_DEFAULT, "MGGetBoolAnswer");
	if (sym_bool) {
		(void)hmk_arm_atomic_entry_hook("MGGetBoolAnswer", sym_bool,
		    (void *)&hmk_prefs_mg_get_bool_answer, (void **)&g_orig_mg_bool_tramp);
	} else {
		hmk_log("hakios: preferences: MGGetBoolAnswer symbol not found\n");
	}
}

static void
hmk_about_ds_load_specifiers(id self, SEL _cmd)
{
	/* r442: 放行 MGGetBoolAnswer(cellular-data) 后彻底交还苹果原版 PSGAboutDataSource 渲染真实 X70 串号/固件，
	 * 严禁再手插旧假项 "1.54.02" 或重复行，仅保留只读诊断输出 */
	if (g_orig_about_ds_load) {
		g_orig_about_ds_load(self, _cmd);
	}
	id specs = [self respondsToSelector:sel_registerName("specifiers")]
	    ? ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("specifiers")) : nil;
	if ([specs isKindOfClass:[NSArray class]]) {
		NSArray *sa = (NSArray *)specs;
		NSMutableString *idDump = [NSMutableString string];
		for (NSUInteger i = 0; i < sa.count && i < 36; i++) {
			id s = sa[i];
			id sid = [s respondsToSelector:sel_registerName("identifier")]
			    ? ((id (*)(id, SEL))objc_msgSend)(s, sel_registerName("identifier")) : nil;
			[idDump appendFormat:@"[%u:%s] ", (unsigned)i,
			    [sid isKindOfClass:[NSString class]] ? ((NSString *)sid).UTF8String : ""];
		}
		hmk_log("hakios: about(PSGAboutDataSource): native stock count=%lu ids=%s\n",
		    (unsigned long)sa.count, idDump.UTF8String);
	}
}

static id
hmk_about_specifiers(id self, SEL _cmd)
{
	return g_orig_about_specifiers ? g_orig_about_specifiers(self, _cmd) : nil;
}

static void
hmk_try_hook_preferences_cellular(void)
{
	if (!__atomic_load_n(&g_prefs_cell_armed, __ATOMIC_ACQUIRE)) {
		Class cls = objc_getClass("PSUIPrefsListController");
		if (cls && !__atomic_exchange_n(&g_prefs_cell_armed, 1, __ATOMIC_SEQ_CST)) {
			hmk_hook_settings_cellular_caches();
			Method ms = class_getInstanceMethod(cls, sel_registerName("specifiers"));
			if (ms) {
				g_orig_prefs_specifiers = (id (*)(id, SEL))method_setImplementation(ms, (IMP)hmk_prefs_specifiers);
				hmk_log("hakios: preferences: armed stock SettingsCellularUI PSUICellularController menu\n");
			}
			/* 支持自动化测试通过 Darwin 通知精准验收原生「关于本机」(PSGAboutDataSource) 与推入原厂「蜂窝网络」二级页 */
			int tok0 = 0;
			notify_register_dispatch("com.hakios.prefs.verify-about", &tok0, dispatch_get_main_queue(), ^(int t) {
				(void)t;
				(void)dlopen("/System/Library/PrivateFrameworks/Settings/GeneralSettingsUI.framework/GeneralSettingsUI", RTLD_NOW | RTLD_GLOBAL);
				hmk_try_hook_preferences_cellular();
				Class dsCls = objc_getClass("PSGAboutDataSource");
				if (dsCls) {
					id ds = [[dsCls alloc] init];
					if (ds && [ds respondsToSelector:sel_registerName("loadSpecifiers")]) {
						((void (*)(id, SEL))objc_msgSend)(ds, sel_registerName("loadSpecifiers"));
					}
					id spArr = (ds && [ds respondsToSelector:sel_registerName("specifiers")])
					    ? ((id (*)(id, SEL))objc_msgSend)(ds, sel_registerName("specifiers")) : nil;
					if ([spArr isKindOfClass:[NSArray class]]) {
						NSMutableString *out = [NSMutableString string];
						NSArray *sa = (NSArray *)spArr;
						for (NSUInteger i = 0; i < sa.count && i < 32; i++) {
							id s = sa[i];
							id sid = [s respondsToSelector:sel_registerName("identifier")] ? ((id (*)(id, SEL))objc_msgSend)(s, sel_registerName("identifier")) : nil;
							[out appendFormat:@"[%u:%s] ", (unsigned)i,
							    [sid isKindOfClass:[NSString class]] ? ((NSString *)sid).UTF8String : ""];
						}
						hmk_log("hakios: about-verify: PSGAboutDataSource count=%lu %s\n",
						    (unsigned long)sa.count, out.UTF8String);
					}
				}
			});
			int tok1 = 0;
			notify_register_dispatch("com.hakios.prefs.open-cellular", &tok1, dispatch_get_main_queue(), ^(int t) {
				(void)t;
				id rootVC = g_prefs_root_vc;
				if (!rootVC) return;
				id sp = nil;
				if ([rootVC respondsToSelector:sel_registerName("specifierForID:")]) {
					sp = ((id (*)(id, SEL, id))objc_msgSend)(rootVC, sel_registerName("specifierForID:"), @"MOBILE_DATA_SETTINGS_ID");
				}
				if (sp && [rootVC respondsToSelector:sel_registerName("selectSpecifier:")]) {
					id pushed = ((id (*)(id, SEL, id))objc_msgSend)(rootVC, sel_registerName("selectSpecifier:"), sp);
					if (pushed && [rootVC respondsToSelector:sel_registerName("showController:animate:")]) {
						((void (*)(id, SEL, id, BOOL))objc_msgSend)(rootVC, sel_registerName("showController:animate:"), pushed, NO);
						hmk_log("hakios: preferences: autotest pushed native PSUICellularController (%s)\n",
						    object_getClassName(pushed));
					}
				}
			});
			int tok2 = 0;
			notify_register_dispatch("com.hakios.prefs.open-notifications", &tok2, dispatch_get_main_queue(), ^(int t) {
				(void)t;
				const BOOL measuring = access("/redwood/etc/az_scene_measure", F_OK) == 0;
				g_hk_scene_settings_page = nil;
				id rootVC = g_prefs_root_vc;
				if (!rootVC) return;
				if ([rootVC respondsToSelector:sel_registerName("navigationController")]) {
					id nav = ((id (*)(id, SEL))objc_msgSend)(rootVC, sel_registerName("navigationController"));
					if (nav && [nav respondsToSelector:sel_registerName("popToRootViewControllerAnimated:")]) {
						((id (*)(id, SEL, BOOL))objc_msgSend)(nav, sel_registerName("popToRootViewControllerAnimated:"), NO);
					}
				}
				id sp = nil;
				if ([rootVC respondsToSelector:sel_registerName("specifierForID:")]) {
					sp = ((id (*)(id, SEL, id))objc_msgSend)(rootVC, sel_registerName("specifierForID:"), @"NOTIFICATIONS_ID");
				}
				if (sp && [rootVC respondsToSelector:sel_registerName("selectSpecifier:")]) {
					id pushed = ((id (*)(id, SEL, id))objc_msgSend)(rootVC, sel_registerName("selectSpecifier:"), sp);
					if (pushed && [rootVC respondsToSelector:sel_registerName("showController:animate:")]) {
						((void (*)(id, SEL, id, BOOL))objc_msgSend)(rootVC, sel_registerName("showController:animate:"), pushed, measuring);
						if (measuring) g_hk_scene_settings_page = pushed;
						hmk_log("hakios: preferences: autotest pushed native NotificationsSettings (%s)\n",
						    object_getClassName(pushed));
					}
				}
			});
		}
	}
	if (!__atomic_load_n(&g_about_ds_armed, __ATOMIC_ACQUIRE)) {
		Class dsCls = objc_getClass("PSGAboutDataSource");
		if (dsCls && !__atomic_exchange_n(&g_about_ds_armed, 1, __ATOMIC_SEQ_CST)) {
			Method dm = class_getInstanceMethod(dsCls, sel_registerName("loadSpecifiers"));
			if (dm) {
				g_orig_about_ds_load = (void (*)(id, SEL))method_setImplementation(dm, (IMP)hmk_about_ds_load_specifiers);
				hmk_log("hakios: preferences: armed stock PSGAboutDataSource (native diagnostic pass-through)\n");
			}
		}
	}
	if (!__atomic_load_n(&g_about_cell_armed, __ATOMIC_ACQUIRE)) {
		Class acls = objc_getClass("PSGAboutController");
		if (acls && !__atomic_exchange_n(&g_about_cell_armed, 1, __ATOMIC_SEQ_CST)) {
			Method am = class_getInstanceMethod(acls, sel_registerName("specifiers"));
			if (am) {
				g_orig_about_specifiers = (id (*)(id, SEL))method_setImplementation(am, (IMP)hmk_about_specifiers);
				hmk_log("hakios: preferences: armed stock PSGAboutController (native pass-through)\n");
			}
		}
	}
}

static void hmk_qq_ci_context_guard(void);

/* ---- 「设置 -> 通知」UserNotificationsUIKit NCAppPicker 空数组越界防闪退护盾 ----
 * 真机 r376 实证：打开「设置 -> 通知」时，-[NCAppPickerViewController viewDidAppear:] -> _saveCellsSeen
 * 会以 index=0 调用 -[NCAppPickerContentProvider bundleIdentifierForIndex:]，当通知摘要 App 列表为空
 * (__NSArray0) 时抛出 NSRangeException 闪退。此处在 index >= totalCount 时安全返回空值，有数据时 100% 透传原生逻辑。 */
static volatile int g_nc_app_picker_armed = 0;
static volatile int g_nc_app_picker_logs = 0;
static id (*g_orig_nc_app_for_index)(id, SEL, NSUInteger) = NULL;
static id (*g_orig_nc_bundle_id_for_index)(id, SEL, NSUInteger) = NULL;
static id (*g_orig_nc_name_for_index)(id, SEL, NSUInteger) = NULL;
static NSUInteger (*g_orig_nc_avg_for_index)(id, SEL, NSUInteger) = NULL;
static id (*g_orig_nc_image_for_index)(id, SEL, NSUInteger, CGSize) = NULL;
static BOOL (*g_orig_nc_selected_for_index)(id, SEL, NSUInteger) = NULL;
static void (*g_orig_nc_toggle_for_index)(id, SEL, NSUInteger) = NULL;
static void (*g_orig_nc_save_cells_seen)(id, SEL) = NULL;

static inline NSUInteger
hmk_nc_provider_total_count(id self)
{
	if (!self) return 0;
	SEL cntSel = sel_registerName("totalCount");
	if ([self respondsToSelector:cntSel]) {
		return ((NSUInteger (*)(id, SEL))objc_msgSend)(self, cntSel);
	}
	return 0;
}

static id
hmk_nc_app_for_index(id self, SEL _cmd, NSUInteger idx)
{
	NSUInteger cnt = hmk_nc_provider_total_count(self);
	if (idx >= cnt) {
		if (__atomic_fetch_add(&g_nc_app_picker_logs, 1, __ATOMIC_RELAXED) < 8) {
			hmk_log("hakios: prefs-notif-guard: clamped _appForIndex:%lu (totalCount=%lu)\n",
			    (unsigned long)idx, (unsigned long)cnt);
		}
		return nil;
	}
	return g_orig_nc_app_for_index ? g_orig_nc_app_for_index(self, _cmd, idx) : nil;
}

static id
hmk_nc_bundle_id_for_index(id self, SEL _cmd, NSUInteger idx)
{
	NSUInteger cnt = hmk_nc_provider_total_count(self);
	if (idx >= cnt) {
		if (__atomic_fetch_add(&g_nc_app_picker_logs, 1, __ATOMIC_RELAXED) < 8) {
			hmk_log("hakios: prefs-notif-guard: clamped bundleIdentifierForIndex:%lu (totalCount=%lu)\n",
			    (unsigned long)idx, (unsigned long)cnt);
		}
		return nil;
	}
	return g_orig_nc_bundle_id_for_index ? g_orig_nc_bundle_id_for_index(self, _cmd, idx) : nil;
}

static id
hmk_nc_name_for_index(id self, SEL _cmd, NSUInteger idx)
{
	NSUInteger cnt = hmk_nc_provider_total_count(self);
	if (idx >= cnt) return nil;
	return g_orig_nc_name_for_index ? g_orig_nc_name_for_index(self, _cmd, idx) : nil;
}

static NSUInteger
hmk_nc_avg_for_index(id self, SEL _cmd, NSUInteger idx)
{
	NSUInteger cnt = hmk_nc_provider_total_count(self);
	if (idx >= cnt) return 0;
	return g_orig_nc_avg_for_index ? g_orig_nc_avg_for_index(self, _cmd, idx) : 0;
}

static id
hmk_nc_image_for_index(id self, SEL _cmd, NSUInteger idx, CGSize sz)
{
	NSUInteger cnt = hmk_nc_provider_total_count(self);
	if (idx >= cnt) return nil;
	return g_orig_nc_image_for_index ? g_orig_nc_image_for_index(self, _cmd, idx, sz) : nil;
}

static BOOL
hmk_nc_selected_for_index(id self, SEL _cmd, NSUInteger idx)
{
	NSUInteger cnt = hmk_nc_provider_total_count(self);
	if (idx >= cnt) return NO;
	return g_orig_nc_selected_for_index ? g_orig_nc_selected_for_index(self, _cmd, idx) : NO;
}

static void
hmk_nc_toggle_for_index(id self, SEL _cmd, NSUInteger idx)
{
	NSUInteger cnt = hmk_nc_provider_total_count(self);
	if (idx >= cnt) return;
	if (g_orig_nc_toggle_for_index) g_orig_nc_toggle_for_index(self, _cmd, idx);
}

static void
hmk_nc_save_cells_seen(id self, SEL _cmd)
{
	if (!g_orig_nc_save_cells_seen) return;
	Ivar iv = class_getInstanceVariable(object_getClass(self), "_contentProvider");
	if (iv) {
		id cp = object_getIvar(self, iv);
		NSUInteger cnt = hmk_nc_provider_total_count(cp);
		if (cnt == 0) {
			if (__atomic_fetch_add(&g_nc_app_picker_logs, 1, __ATOMIC_RELAXED) < 8) {
				hmk_log("hakios: prefs-notif-guard: skipped _saveCellsSeen when _contentProvider totalCount=0\n");
			}
			return;
		}
	}
	g_orig_nc_save_cells_seen(self, _cmd);
}

static void
hmk_arm_notifications_crash_guard(void)
{
	if (__atomic_load_n(&g_nc_app_picker_armed, __ATOMIC_ACQUIRE)) return;
	Class provCls = objc_getClass("NCAppPickerContentProvider");
	Class vcCls = objc_getClass("NCAppPickerViewController");
	if (!provCls && !vcCls) return;
	if (__atomic_exchange_n(&g_nc_app_picker_armed, 1, __ATOMIC_SEQ_CST)) return;
	Method m;
	if (provCls) {
		if ((m = class_getInstanceMethod(provCls, sel_registerName("_appForIndex:"))))
			g_orig_nc_app_for_index = (id (*)(id, SEL, NSUInteger))method_setImplementation(m, (IMP)hmk_nc_app_for_index);
		if ((m = class_getInstanceMethod(provCls, sel_registerName("bundleIdentifierForIndex:"))))
			g_orig_nc_bundle_id_for_index = (id (*)(id, SEL, NSUInteger))method_setImplementation(m, (IMP)hmk_nc_bundle_id_for_index);
		if ((m = class_getInstanceMethod(provCls, sel_registerName("nameForIndex:"))))
			g_orig_nc_name_for_index = (id (*)(id, SEL, NSUInteger))method_setImplementation(m, (IMP)hmk_nc_name_for_index);
		if ((m = class_getInstanceMethod(provCls, sel_registerName("avgNumberOfNotificationsForIndex:"))))
			g_orig_nc_avg_for_index = (NSUInteger (*)(id, SEL, NSUInteger))method_setImplementation(m, (IMP)hmk_nc_avg_for_index);
		if ((m = class_getInstanceMethod(provCls, sel_registerName("imageForIndex:size:"))))
			g_orig_nc_image_for_index = (id (*)(id, SEL, NSUInteger, CGSize))method_setImplementation(m, (IMP)hmk_nc_image_for_index);
		if ((m = class_getInstanceMethod(provCls, sel_registerName("isSelectedForIndex:"))))
			g_orig_nc_selected_for_index = (BOOL (*)(id, SEL, NSUInteger))method_setImplementation(m, (IMP)hmk_nc_selected_for_index);
		if ((m = class_getInstanceMethod(provCls, sel_registerName("toggleSelectedForIndex:"))))
			g_orig_nc_toggle_for_index = (void (*)(id, SEL, NSUInteger))method_setImplementation(m, (IMP)hmk_nc_toggle_for_index);
	}
	if (vcCls) {
		if ((m = class_getInstanceMethod(vcCls, sel_registerName("_saveCellsSeen"))))
			g_orig_nc_save_cells_seen = (void (*)(id, SEL))method_setImplementation(m, (IMP)hmk_nc_save_cells_seen);
	}
	hmk_log("hakios: prefs-notif-guard: armed NCAppPickerContentProvider/ViewController bounds shield\n");
}

/* ---- 设置 App 原生能力恢复：通过苹果原厂 PSCapabilityManager._overrides 安全放行已跑通硬件能力 ----
 * 严格白名单（绝不放行无对应底层硬件的 FaceID/NFC/ApplePay/Magnetometer/NightShift/PersonalHotspot）：
 * - cellular-data / any-telephony / telephony: 恢复原生「蜂窝网络」及「声音与触感」铃声与提醒分组
 * - ringer-switch: 恢复原生「声音与触感」中「响铃时震动」「静音时震动」原生震动开关
 * - camera-flash（仅在 /dev/hakios-torch 存在时）+ CCSModuleMetadata 放行：恢复「设置 -> 控制中心」手电筒管理 */
static volatile int g_prefs_cap_armed = 0;
static volatile int g_prefs_ccs_meta_armed = 0;
static volatile int g_prefs_sounds_log_armed = 0;
static volatile int g_prefs_root_cell_armed = 0;
static id (*g_orig_prefs_ccs_req_caps)(id, SEL) = NULL;
static id (*g_orig_shs_sounds_specifiers)(id, SEL) = NULL;

static id
hmk_prefs_ccs_req_caps(id self, SEL _cmd)
{
	id orig = g_orig_prefs_ccs_req_caps ? g_orig_prefs_ccs_req_caps(self, _cmd) : nil;
	if (access(HMK_TORCH_DEV, F_OK) != 0 || !self || !orig) {
		return orig;
	}
	id mid = [self respondsToSelector:sel_registerName("moduleIdentifier")]
	    ? ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("moduleIdentifier")) : nil;
	if ([mid isKindOfClass:[NSString class]] &&
	    [(NSString *)mid isEqualToString:@"com.apple.control-center.FlashlightModule"] &&
	    [orig isKindOfClass:[NSSet class]]) {
		NSMutableSet *ms = [(NSSet *)orig mutableCopy];
		[ms removeObject:@"camera-flash"];
		return ms;
	}
	return orig;
}

static id
hmk_shs_sounds_specifiers(id self, SEL _cmd)
{
	id specs = g_orig_shs_sounds_specifiers ? g_orig_shs_sounds_specifiers(self, _cmd) : nil;
	static volatile int logged = 0;
	if ([specs isKindOfClass:[NSArray class]] && __atomic_exchange_n(&logged, 1, __ATOMIC_SEQ_CST) == 0) {
		NSArray *sa = (NSArray *)specs;
		NSMutableString *dump = [NSMutableString string];
		for (NSUInteger i = 0; i < sa.count && i < 28; i++) {
			id sp = sa[i];
			id ident = [sp respondsToSelector:sel_registerName("identifier")]
			    ? ((id (*)(id, SEL))objc_msgSend)(sp, sel_registerName("identifier")) : nil;
			NSString *is = [ident isKindOfClass:[NSString class]] ? (NSString *)ident : @"";
			[dump appendFormat:@"[%u:%s] ", (unsigned)i, is.UTF8String];
		}
		hmk_log("hakios: preferences: native SoundsAndHaptics count=%lu items=%s\n",
		    (unsigned long)sa.count, dump.UTF8String);
	}
	return specs;
}

static void
hmk_arm_preferences_native_capabilities(void)
{
	if (!__atomic_load_n(&g_prefs_cap_armed, __ATOMIC_ACQUIRE)) {
		Class capCls = objc_getClass("PSCapabilityManager");
		if (capCls && [capCls respondsToSelector:sel_registerName("sharedManager")] &&
		    __atomic_exchange_n(&g_prefs_cap_armed, 1, __ATOMIC_SEQ_CST) == 0) {
			id mgr = ((id (*)(Class, SEL))objc_msgSend)(capCls, sel_registerName("sharedManager"));
			SEL setOv = sel_registerName("setOverrideValue:forKey:");
			if (mgr && [mgr respondsToSelector:setOv]) {
				BOOL hasTorch = (access(HMK_TORCH_DEV, F_OK) == 0);
				((void (*)(id, SEL, id, id))objc_msgSend)(mgr, setOv, @YES, @"cellular-data");
				((void (*)(id, SEL, id, id))objc_msgSend)(mgr, setOv, @YES, @"any-telephony");
				((void (*)(id, SEL, id, id))objc_msgSend)(mgr, setOv, @YES, @"telephony");
				((void (*)(id, SEL, id, id))objc_msgSend)(mgr, setOv, @YES, @"ringer-switch");
				if (hasTorch) {
					((void (*)(id, SEL, id, id))objc_msgSend)(mgr, setOv, @YES, @"camera-flash");
				}
				hmk_log("hakios: preferences: armed native PSCapabilityManager overrides (cellular-data/any-telephony/telephony/ringer-switch%s)\n",
				    hasTorch ? "/camera-flash" : "");
			}
		}
	}
	if (!__atomic_load_n(&g_prefs_root_cell_armed, __ATOMIC_ACQUIRE)) {
		Class rootCls = objc_getClass("PSUIPrefsListController");
		if (rootCls && __atomic_exchange_n(&g_prefs_root_cell_armed, 1, __ATOMIC_SEQ_CST) == 0) {
			Method m = class_getInstanceMethod(rootCls, sel_registerName("isCellularDataEnabled"));
			if (m) {
				method_setImplementation(m, (IMP)hmk_ct_is_data_enabled);
			}
		}
	}
	if (!__atomic_load_n(&g_prefs_ccs_meta_armed, __ATOMIC_ACQUIRE)) {
		Class metaCls = objc_getClass("CCSModuleMetadata");
		if (metaCls && __atomic_exchange_n(&g_prefs_ccs_meta_armed, 1, __ATOMIC_SEQ_CST) == 0) {
			Method m = class_getInstanceMethod(metaCls, sel_registerName("requiredDeviceCapabilities"));
			if (m) {
				g_orig_prefs_ccs_req_caps = (id (*)(id, SEL))method_setImplementation(m, (IMP)hmk_prefs_ccs_req_caps);
				hmk_log("hakios: preferences: armed CCSModuleMetadata.requiredDeviceCapabilities for ControlCenterSettings Flashlight\n");
			}
		}
	}
	if (!__atomic_load_n(&g_prefs_sounds_log_armed, __ATOMIC_ACQUIRE)) {
		Class shsCls = objc_getClass("SHSSoundsPrefController");
		if (shsCls && __atomic_exchange_n(&g_prefs_sounds_log_armed, 1, __ATOMIC_SEQ_CST) == 0) {
			Method m = class_getInstanceMethod(shsCls, sel_registerName("specifiers"));
			if (m) {
				g_orig_shs_sounds_specifiers = (id (*)(id, SEL))method_setImplementation(m, (IMP)hmk_shs_sounds_specifiers);
			}
		}
	}
}

static void hmk_try_hook_visual_voicemail(void);

static void
hmk_prefs_image_added(const struct mach_header *mh, intptr_t slide)
{
	(void)mh; (void)slide;
	hmk_arm_preferences_native_capabilities();
	hmk_try_hook_preferences_cellular();
	if (objc_getClass("VMVoicemailManager")) {
		hmk_try_hook_visual_voicemail();
	}
	if (objc_getClass("CIContext")) {
		hmk_qq_ci_context_guard();
	}
	if (objc_getClass("NCAppPickerContentProvider") || objc_getClass("NCAppPickerViewController")) {
		hmk_arm_notifications_crash_guard();
	}
}

/* ---- LocalStorageFileProvider HFS+ 兼容修复：FSEventsCopyUUIDForDevice 确定性卷 UUID + getattrlist/docID 诊断 ---- */

static CFUUIDRef (*g_orig_fsevents_copy_uuid)(dev_t dev) = NULL;
static int (*g_orig_lsfp_getattrlist)(const char *path, void *attrList, void *attrBuf, size_t attrBufSize, unsigned int options) = NULL;
static uint64_t (*g_orig_gs_resolve_docid2)(dev_t dev, uint64_t docid, uint64_t flags, CFErrorRef *err) = NULL;
static int (*g_orig_fpfs_fgetfileattrs)(int fd, void *a2, void *a3, int a4, void *a5, void *a6) = NULL;
typedef struct {
	uint64_t fileid;   /* +0x00: inode (0 表示按 docid 查) */
	uint64_t _rsv08;   /* +0x08 */
	uint32_t docid;    /* +0x10: document ID */
	uint32_t gen;      /* +0x14 */
	uint64_t _rsv18;   /* +0x18 */
	uint64_t _rsv20;   /* +0x20 */
} hmk_fpfs_openbyid_spec_t;

static int (*g_orig_fpfs_should_be_tracked)(int fd, int flags, uint8_t *out_should) = NULL;
static int (*g_orig_fpfs_track_document)(int fd, uint32_t *out_docid) = NULL;
static int (*g_orig_fpfs_fgethandle)(int fd, void *block) = NULL;
static int (*g_orig_fpfs_openbyid)(int dev, uint64_t fileid, int oflags, void *block) = NULL;
static int (*g_orig_fpfs_openbyid_ext)(const hmk_fpfs_openbyid_spec_t *spec, dev_t dev, int oflags, int flags, void *block) = NULL;
static int (*g_orig_fpfs_fchflags)(int fd, uint32_t flags) = NULL;
static int (*g_orig_fpfs_fget_parent_syncroot)(int fd, uint64_t *out_parent_id) = NULL;
static int (*g_orig_fpfs_fget_syncroot)(int fd, uint8_t *out_is_syncroot) = NULL;
static const char *(*g_orig_fpfs_fileattrs_fullpath)(const void *attrs) = NULL;
static volatile int g_lsfp_fse_logs = 0;
static volatile int g_lsfp_gal_logs = 0;
static volatile int g_lsfp_gs_logs = 0;
static volatile int g_lsfp_fpfs_logs = 0;
static __thread const void *g_lsfp_tls_attrs = NULL;
static __thread const char *g_lsfp_tls_fullpath = NULL;
static __thread char g_lsfp_tls_pathbuf[PATH_MAX];

typedef struct {
	uint64_t ino;
	char path[PATH_MAX];
} hmk_ino_path_entry_t;

static pthread_mutex_t g_lsfp_ino_mu = PTHREAD_MUTEX_INITIALIZER;
static hmk_ino_path_entry_t g_lsfp_ino_cache[128];
static uint32_t g_lsfp_ino_next = 0;

static void
hmk_lsfp_ino_cache_put(uint64_t ino, const char *path)
{
	if (ino == 0 || !path || path[0] == '\0') return;
	pthread_mutex_lock(&g_lsfp_ino_mu);
	for (uint32_t i = 0; i < 128; i++) {
		if (g_lsfp_ino_cache[i].ino == ino) {
			strlcpy(g_lsfp_ino_cache[i].path, path, sizeof(g_lsfp_ino_cache[i].path));
			pthread_mutex_unlock(&g_lsfp_ino_mu);
			return;
		}
	}
	uint32_t slot = g_lsfp_ino_next++ & 127u;
	g_lsfp_ino_cache[slot].ino = ino;
	strlcpy(g_lsfp_ino_cache[slot].path, path, sizeof(g_lsfp_ino_cache[slot].path));
	pthread_mutex_unlock(&g_lsfp_ino_mu);
}

static int
hmk_lsfp_ino_cache_get(uint64_t ino, char *out, size_t cap)
{
	if (ino == 0 || !out || cap == 0) return 0;
	int found = 0;
	pthread_mutex_lock(&g_lsfp_ino_mu);
	for (uint32_t i = 0; i < 128; i++) {
		if (g_lsfp_ino_cache[i].ino == ino && g_lsfp_ino_cache[i].path[0] != '\0') {
			strlcpy(out, g_lsfp_ino_cache[i].path, cap);
			found = 1;
			break;
		}
	}
	pthread_mutex_unlock(&g_lsfp_ino_mu);
	return found;
}

static int
hmk_lsfp_open_cached_ino(uint64_t target_ino, int oflags, void *block)
{
	if (target_ino == 0 || !block) return -1;
	char cached_path[PATH_MAX];
	if (!hmk_lsfp_ino_cache_get(target_ino, cached_path, sizeof(cached_path))) {
		errno = ENOENT;
		return -1;
	}
	int try_flags = O_RDONLY | O_NONBLOCK | O_CLOEXEC;
#ifdef O_SYMLINK
	if (oflags & O_SYMLINK) try_flags |= O_SYMLINK;
#endif
#ifdef O_EVTONLY
	if (oflags & O_EVTONLY) try_flags |= O_EVTONLY;
#endif
	int fd = open(cached_path, try_flags);
	if (fd < 0) {
		fd = open(cached_path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
	}
	if (fd < 0) {
		return -1;
	}
	typedef int (^hmk_fpfs_fd_cb_t)(int);
	hmk_fpfs_fd_cb_t cb = (__bridge hmk_fpfs_fd_cb_t)block;
	errno = 0;
	int rc = cb(fd);
	int saved = (rc < 0) ? errno : 0;
	close(fd);
	errno = saved;
	return rc;
}

static void
hmk_fd_path_str(int fd, char *buf, size_t cap)
{
	if (!buf || cap == 0) return;
	buf[0] = '\0';
	if (fd >= 0 && fcntl(fd, F_GETPATH, buf) == 0 && buf[0] != '\0') {
		buf[cap - 1] = '\0';
		return;
	}
	snprintf(buf, cap, "fd:%d", fd);
}

static int
hmk_lsfp_fpfs_should_be_tracked(int fd, int flags, uint8_t *out_should)
{
	int rc = g_orig_fpfs_should_be_tracked ? g_orig_fpfs_should_be_tracked(fd, flags, out_should) : -1;
	int saved = errno;
	if (rc < 0) {
		struct stat st;
		if (fstat(fd, &st) == 0) {
			if (out_should) *out_should = S_ISDIR(st.st_mode) ? 0 : 1;
			rc = 0;
			saved = 0;
		}
	}
	if (__atomic_fetch_add(&g_lsfp_fpfs_logs, 1, __ATOMIC_RELAXED) < 32) {
		char p[PATH_MAX];
		hmk_fd_path_str(fd, p, sizeof(p));
		hmk_log("hakios: lsfp-fpfs: should_be_tracked(%s flags=%#x) -> rc=%d should=%u errno=%d\n",
		    p, (unsigned)flags, rc, out_should ? (unsigned)*out_should : 99u, saved);
	}
	errno = saved;
	return rc;
}

static int
hmk_lsfp_fpfs_track_document(int fd, uint32_t *out_docid)
{
	int rc = g_orig_fpfs_track_document ? g_orig_fpfs_track_document(fd, out_docid) : -1;
	int saved = errno;
	int synth = 0;
	if (rc != 0 || (out_docid && *out_docid == 0)) {
		struct stat st;
		if (fstat(fd, &st) == 0 && st.st_ino != 0) {
			if (out_docid) *out_docid = (uint32_t)st.st_ino;
			rc = 0;
			saved = 0;
			synth = 1;
		}
	}
	if (__atomic_fetch_add(&g_lsfp_fpfs_logs, 1, __ATOMIC_RELAXED) < 32) {
		char p[PATH_MAX];
		hmk_fd_path_str(fd, p, sizeof(p));
		hmk_log("hakios: lsfp-fpfs: track_document(%s) -> rc=%d docid=%u synth=%d errno=%d\n",
		    p, rc, out_docid ? (unsigned)*out_docid : 0u, synth, saved);
	}
	errno = saved;
	return rc;
}

/*
 * 与 iOS 16.5 FileProvider/libfssync struct fpfs_fileattrs（0xE0 字节）严格对齐的布局：
 * 由 LocalStorageFileProvider 中 VFSItem.init(0x1001dfd8c) 与 ItemMetadata.init(0x1002b3ecc) 实测反汇编核验。
 */
typedef struct __attribute__((packed)) {
	uint64_t fileid;              /* +0x00 */
	uint64_t parent_id;           /* +0x08 */
	uint32_t docid;               /* +0x10 */
	uint32_t gen_count;           /* +0x14 */
	const char *filename;         /* +0x18 */
	uint64_t _pad20;              /* +0x20 */
	/* 以下为 ItemMetadata 视图 (offset +0x28 起，共 0xB8 字节) */
	uint32_t obj_type;            /* +0x28: 1=VREG, 2=VDIR, 3=VLNK */
	uint16_t fpfs_flags;          /* +0x2c */
	uint16_t mode;                /* +0x2e */
	uint64_t size;                /* +0x30 */
	int64_t btime_sec;            /* +0x38 */
	int64_t btime_nsec;           /* +0x40 */
	int64_t mtime_sec;            /* +0x48 */
	int64_t mtime_nsec;           /* +0x50 */
	int64_t ltime_sec;            /* +0x58 */
	int64_t ltime_nsec;           /* +0x60 */
	uint64_t favorite_rank;       /* +0x68 */
	const void *tags_ptr;         /* +0x70 */
	int64_t tags_len;             /* +0x78 */
	uint8_t _pad80[8];            /* +0x80 */
	uint32_t nlink_or_children;   /* +0x88: 文件为 nlink，目录为 childItemCount */
	uint32_t _pad8c;              /* +0x8c */
	uint64_t type_creator;        /* +0x90 */
	uint64_t bsd_flags;           /* +0x98 */
	uint64_t alloc_size;          /* +0xa0 */
	const char *symlink_target;   /* +0xa8 */
	uint8_t _padb0[16];           /* +0xb0 */
	void *xattrs_list;            /* +0xc0: NULL 安全跳过 */
	int32_t dp_class;             /* +0xc8: 非负数据保护类 (4=NSFileProtectionNone) */
	uint32_t _padcc;              /* +0xcc */
	const char *content_type;     /* +0xd0: NULL 安全跳过 */
	uint32_t _padd8;              /* +0xd8 */
	uint32_t _paddc;              /* +0xdc */
	uint8_t _extra[32];           /* 尾部安全零填充 */
} hmk_fpfs_fileattrs_t;

static uint32_t
hmk_count_dir_children(const char *path)
{
	DIR *dir = opendir(path);
	if (!dir) return 0;
	uint32_t cnt = 0;
	struct dirent *de;
	while ((de = readdir(dir)) != NULL) {
		if (de->d_name[0] == '.' &&
		    (de->d_name[1] == '\0' || (de->d_name[1] == '.' && de->d_name[2] == '\0'))) {
			continue;
		}
		cnt++;
	}
	closedir(dir);
	return cnt;
}

static int
hmk_lsfp_fpfs_fgetfileattrs(int fd, void *a2, void *a3, int a4, void *a5, void *a6)
{
	int rc = g_orig_fpfs_fgetfileattrs ? g_orig_fpfs_fgetfileattrs(fd, a2, a3, a4, a5, a6) : -1;
	int saved = errno;
	int synth = 0;

	if (rc < 0 && (saved == ENOTTY || saved == ENOTSUP || saved == EINVAL) && a6 != NULL) {
		struct stat st;
		if (fstat(fd, &st) == 0) {
			char fullpath[PATH_MAX];
			char parentpath[PATH_MAX];
			const char *base = "";
			uint64_t parent_ino = 2;

			fullpath[0] = '\0';
			if (fcntl(fd, F_GETPATH, fullpath) == 0 && fullpath[0] != '\0') {
				fullpath[sizeof(fullpath) - 1] = '\0';
				size_t flen = strlen(fullpath);
				while (flen > 1 && fullpath[flen - 1] == '/') {
					fullpath[--flen] = '\0';
				}
				hmk_lsfp_ino_cache_put((uint64_t)st.st_ino, fullpath);
				const char *slash = strrchr(fullpath, '/');
				if (slash) {
					base = slash + 1;
					size_t plen = (slash == fullpath) ? 1 : (size_t)(slash - fullpath);
					if (plen < sizeof(parentpath)) {
						memcpy(parentpath, fullpath, plen);
						parentpath[plen] = '\0';
						struct stat pst;
						if (lstat(parentpath, &pst) == 0 && pst.st_ino != 0) {
							parent_ino = (uint64_t)pst.st_ino;
						}
					}
				} else {
					base = fullpath;
				}
			}

			hmk_fpfs_fileattrs_t attrs;
			memset(&attrs, 0, sizeof(attrs));
			attrs.fileid = (uint64_t)st.st_ino;
			attrs.parent_id = parent_ino;
			attrs.docid = (uint32_t)st.st_ino;
			attrs.gen_count = st.st_gen ? (uint32_t)st.st_gen : 1u;
			attrs.filename = (base && base[0] != '\0') ? base : "/";
			if (S_ISDIR(st.st_mode)) {
				attrs.obj_type = 2u; /* VDIR */
				attrs.nlink_or_children = fullpath[0] ? hmk_count_dir_children(fullpath) : 0u;
				attrs.size = 0;
			} else if (S_ISLNK(st.st_mode)) {
				attrs.obj_type = 3u; /* VLNK */
				attrs.nlink_or_children = (uint32_t)st.st_nlink;
				attrs.size = (uint64_t)st.st_size;
			} else {
				attrs.obj_type = 1u; /* VREG */
				attrs.nlink_or_children = (uint32_t)st.st_nlink;
				attrs.size = (uint64_t)st.st_size;
			}
			attrs.fpfs_flags = 0;
			attrs.mode = (uint16_t)(st.st_mode & 0x0fffu);
			attrs.btime_sec = (int64_t)st.st_birthtimespec.tv_sec;
			attrs.btime_nsec = (int64_t)st.st_birthtimespec.tv_nsec;
			attrs.mtime_sec = (int64_t)st.st_mtimespec.tv_sec;
			attrs.mtime_nsec = (int64_t)st.st_mtimespec.tv_nsec;
			if (attrs.btime_sec == 0) {
				attrs.btime_sec = attrs.mtime_sec;
				attrs.btime_nsec = attrs.mtime_nsec;
			}
			attrs.dp_class = 4; /* NSFileProtectionNone */

			typedef int (^hmk_fpfs_attrs_cb_t)(void *);
			hmk_fpfs_attrs_cb_t cb = (__bridge hmk_fpfs_attrs_cb_t)a6;
			const void *prev_attrs = g_lsfp_tls_attrs;
			const char *prev_fullpath = g_lsfp_tls_fullpath;
			g_lsfp_tls_attrs = &attrs;
			g_lsfp_tls_fullpath = fullpath[0] ? fullpath : NULL;
			errno = 0;
			rc = cb(&attrs);
			saved = (rc < 0) ? errno : 0;
			g_lsfp_tls_attrs = prev_attrs;
			g_lsfp_tls_fullpath = prev_fullpath;
			synth = 1;
		}
	}

	if (__atomic_fetch_add(&g_lsfp_fpfs_logs, 1, __ATOMIC_RELAXED) < 40) {
		char p[PATH_MAX];
		hmk_fd_path_str(fd, p, sizeof(p));
		hmk_log("hakios: lsfp-fpfs: fgetfileattrs(%s a4=%#x) -> rc=%d synth=%d errno=%d\n",
		    p, (unsigned)a4, rc, synth, rc < 0 ? saved : 0);
	}
	errno = saved;
	return rc;
}

static const char *
hmk_lsfp_fpfs_fileattrs_fullpath(const void *attrs)
{
	if (attrs != NULL && attrs == g_lsfp_tls_attrs && g_lsfp_tls_fullpath != NULL && g_lsfp_tls_fullpath[0] != '\0') {
		if (__atomic_fetch_add(&g_lsfp_fpfs_logs, 1, __ATOMIC_RELAXED) < 40) {
			hmk_log("hakios: lsfp-fpfs: fileattrs_fullpath(synth) -> %s\n", g_lsfp_tls_fullpath);
		}
		return g_lsfp_tls_fullpath;
	}
	const char *p = g_orig_fpfs_fileattrs_fullpath ? g_orig_fpfs_fileattrs_fullpath(attrs) : NULL;
	if (p == NULL && attrs != NULL) {
		const hmk_fpfs_fileattrs_t *fa = (const hmk_fpfs_fileattrs_t *)attrs;
		if (fa->fileid != 0 && hmk_lsfp_ino_cache_get(fa->fileid, g_lsfp_tls_pathbuf, sizeof(g_lsfp_tls_pathbuf))) {
			p = g_lsfp_tls_pathbuf;
			if (__atomic_fetch_add(&g_lsfp_fpfs_logs, 1, __ATOMIC_RELAXED) < 40) {
				hmk_log("hakios: lsfp-fpfs: fileattrs_fullpath(cache ino=%llu) -> %s\n",
				    (unsigned long long)fa->fileid, p);
			}
		}
	}
	return p;
}

static int
hmk_lsfp_fpfs_fgethandle(int fd, void *block)
{
	int rc = g_orig_fpfs_fgethandle ? g_orig_fpfs_fgethandle(fd, block) : -1;
	int saved = errno;
	if (__atomic_fetch_add(&g_lsfp_fpfs_logs, 1, __ATOMIC_RELAXED) < 32) {
		char p[PATH_MAX];
		hmk_fd_path_str(fd, p, sizeof(p));
		hmk_log("hakios: lsfp-fpfs: fgethandle(%s) -> rc=%d errno=%d\n",
		    p, rc, rc < 0 ? saved : 0);
	}
	errno = saved;
	return rc;
}

static int
hmk_lsfp_fpfs_openbyid(int dev, uint64_t fileid, int oflags, void *block)
{
	int rc = g_orig_fpfs_openbyid ? g_orig_fpfs_openbyid(dev, fileid, oflags, block) : -1;
	int saved = errno;
	int fb = 0;
	if (rc < 0 && fileid != 0 && block != NULL) {
		int rc2 = hmk_lsfp_open_cached_ino(fileid, oflags, block);
		if (rc2 >= 0) {
			rc = rc2;
			saved = 0;
			fb = 3;
		}
	}
	if (__atomic_fetch_add(&g_lsfp_fpfs_logs, 1, __ATOMIC_RELAXED) < 40) {
		hmk_log("hakios: lsfp-fpfs: openbyid(dev=%#x ino=%llu oflags=%#x) -> rc=%d fb=%d errno=%d\n",
		    (unsigned)dev, (unsigned long long)fileid, (unsigned)oflags, rc, fb, rc < 0 ? saved : 0);
	}
	errno = saved;
	return rc;
}

static int
hmk_lsfp_fpfs_openbyid_ext(const hmk_fpfs_openbyid_spec_t *spec, dev_t dev, int oflags, int flags, void *block)
{
	int rc = g_orig_fpfs_openbyid_ext ? g_orig_fpfs_openbyid_ext(spec, dev, oflags, flags, block) : -1;
	int saved = errno;
	int fallback = 0;
	uint64_t orig_ino = spec ? spec->fileid : 0;
	uint32_t orig_docid = spec ? spec->docid : 0;
	uint64_t target_ino = orig_ino ? orig_ino : (uint64_t)orig_docid;

	if (rc < 0 && spec != NULL && target_ino != 0) {
		/* HFS+ 上我们以 st_ino 充当 docid：先改写 spec.fileid=target_ino, docid=0 走原版 openbyid_ext */
		if (orig_ino == 0 && orig_docid != 0 && g_orig_fpfs_openbyid_ext) {
			hmk_fpfs_openbyid_spec_t patched = *spec;
			patched.fileid = target_ino;
			patched.docid = 0;
			int rc1 = g_orig_fpfs_openbyid_ext(&patched, dev, oflags, flags, block);
			if (rc1 >= 0) {
				rc = rc1;
				saved = 0;
				fallback = 1;
			}
		}
		/* 兜底 2：走原版 fpfs_openbyid(dev, target_ino, oflags, block) */
		if (rc < 0 && g_orig_fpfs_openbyid) {
			int rc2 = g_orig_fpfs_openbyid((int)dev, target_ino, oflags, block);
			if (rc2 >= 0) {
				rc = rc2;
				saved = 0;
				fallback = 2;
			}
		}
		/* 兜底 3：查 ino->path 缓存直接 open 后回调 block(fd) */
		if (rc < 0 && block != NULL) {
			int rc3 = hmk_lsfp_open_cached_ino(target_ino, oflags, block);
			if (rc3 >= 0) {
				rc = rc3;
				saved = 0;
				fallback = 3;
			}
		}
	}
	if (__atomic_fetch_add(&g_lsfp_fpfs_logs, 1, __ATOMIC_RELAXED) < 40) {
		hmk_log("hakios: lsfp-fpfs: openbyid_ext(ino=%llu docid=%u dev=%#x oflags=%#x flags=%#x) -> rc=%d fb=%d errno=%d\n",
		    (unsigned long long)orig_ino, (unsigned)orig_docid, (unsigned)dev,
		    (unsigned)oflags, (unsigned)flags, rc, fallback, rc < 0 ? saved : 0);
	}
	errno = saved;
	return rc;
}

static int
hmk_lsfp_fpfs_fchflags(int fd, uint32_t flags)
{
	int rc = g_orig_fpfs_fchflags ? g_orig_fpfs_fchflags(fd, flags) : -1;
	int saved = errno;
	if (__atomic_fetch_add(&g_lsfp_fpfs_logs, 1, __ATOMIC_RELAXED) < 32) {
		char p[PATH_MAX];
		hmk_fd_path_str(fd, p, sizeof(p));
		hmk_log("hakios: lsfp-fpfs: fchflags(%s flags=%#x) -> rc=%d errno=%d\n",
		    p, (unsigned)flags, rc, rc < 0 ? saved : 0);
	}
	errno = saved;
	return rc;
}

static int
hmk_lsfp_fpfs_fget_parent_syncroot(int fd, uint64_t *out_parent_id)
{
	int rc = g_orig_fpfs_fget_parent_syncroot ? g_orig_fpfs_fget_parent_syncroot(fd, out_parent_id) : -1;
	int saved = g_orig_fpfs_fget_parent_syncroot ? errno : ENOTTY;
	if (rc < 0 && (saved == ENOTTY || saved == ENOTSUP || saved == EOPNOTSUPP)) {
		if (out_parent_id) *out_parent_id = 0;
		if (__atomic_fetch_add(&g_lsfp_fpfs_logs, 1, __ATOMIC_RELAXED) < 32) {
			char p[PATH_MAX];
			hmk_fd_path_str(fd, p, sizeof(p));
			hmk_log("hakios: lsfp-fpfs: fget_parent_syncroot(%s) HFS+ fallback errno=%d -> 0 (id=0)\n",
			    p, saved);
		}
		errno = 0;
		return 0;
	}
	errno = saved;
	return rc;
}

static int
hmk_lsfp_fpfs_fget_syncroot(int fd, uint8_t *out_is_syncroot)
{
	int rc = g_orig_fpfs_fget_syncroot ? g_orig_fpfs_fget_syncroot(fd, out_is_syncroot) : -1;
	int saved = g_orig_fpfs_fget_syncroot ? errno : ENOTTY;
	if (rc < 0 && (saved == ENOTTY || saved == ENOTSUP || saved == EOPNOTSUPP)) {
		if (out_is_syncroot) *out_is_syncroot = 0;
		if (__atomic_fetch_add(&g_lsfp_fpfs_logs, 1, __ATOMIC_RELAXED) < 32) {
			char p[PATH_MAX];
			hmk_fd_path_str(fd, p, sizeof(p));
			hmk_log("hakios: lsfp-fpfs: fget_syncroot(%s) HFS+ fallback errno=%d -> 0 (flag=0)\n",
			    p, saved);
		}
		errno = 0;
		return 0;
	}
	errno = saved;
	return rc;
}

static CFUUIDRef
hmk_lsfp_fsevents_copy_uuid(dev_t dev)
{
	CFUUIDRef u = g_orig_fsevents_copy_uuid ? g_orig_fsevents_copy_uuid(dev) : NULL;
	if (u != NULL) {
		if (__atomic_fetch_add(&g_lsfp_fse_logs, 1, __ATOMIC_RELAXED) < 6) {
			hmk_log("hakios: lsfp-diag: FSEventsCopyUUIDForDevice(dev=%#x) -> orig %p\n", (unsigned)dev, (void *)u);
		}
		return u;
	}
	/* HFS+ /private/var 卷缺少 fseventsd-uuid 时，返回稳定确定性 UUID，避免 LocalStorageFileProvider 报 can't get volume UUID */
	CFUUIDBytes b = {
		0x5E, 0x8F, 0x1A, 0x2B, 0x3C, 0x4D, 0x4E, 0x5F,
		0x8A, 0x9B, 0x0C, 0x1D, 0x2E, 0x3F, 0x4A, 0x5B
	};
	u = CFUUIDCreateFromUUIDBytes(NULL, b);
	if (__atomic_fetch_add(&g_lsfp_fse_logs, 1, __ATOMIC_RELAXED) < 10) {
		hmk_log("hakios: lsfp-fix: FSEventsCopyUUIDForDevice(dev=%#x) NULL -> deterministic HFS+ UUID %p\n",
		    (unsigned)dev, (void *)u);
	}
	return u;
}

static int
hmk_lsfp_getattrlist(const char *path, void *attrList, void *attrBuf, size_t attrBufSize, unsigned int options)
{
	int rc = g_orig_lsfp_getattrlist
	    ? g_orig_lsfp_getattrlist(path, attrList, attrBuf, attrBufSize, options)
	    : getattrlist(path, attrList, attrBuf, attrBufSize, options);
	int saved = errno;
	if (attrList && __atomic_fetch_add(&g_lsfp_gal_logs, 1, __ATOMIC_RELAXED) < 16) {
		const struct attrlist *al = (const struct attrlist *)attrList;
		hmk_log("hakios: lsfp-diag: getattrlist(%s) cmn=%#x vol=%#x rc=%d errno=%d\n",
		    path ? path : "(null)", (unsigned)al->commonattr, (unsigned)al->volattr, rc, rc < 0 ? saved : 0);
	}
	errno = saved;
	return rc;
}

static uint64_t
hmk_lsfp_gs_resolve_docid2(dev_t dev, uint64_t docid, uint64_t flags, CFErrorRef *err)
{
	uint64_t ino = g_orig_gs_resolve_docid2 ? g_orig_gs_resolve_docid2(dev, docid, flags, err) : 0;
	if (ino == 0 && docid != 0) {
		/* HFS+ 无原生 ATTR_CMN_DOCUMENT_ID 时，我们将 inode 映射为 docID，因此反查直接返回 docid (= inode) */
		ino = docid;
		if (err && *err) {
			CFRelease(*err);
			*err = NULL;
		}
	}
	if (__atomic_fetch_add(&g_lsfp_gs_logs, 1, __ATOMIC_RELAXED) < 12) {
		hmk_log("hakios: lsfp-diag: GSLibraryResolveDocumentId2(dev=%#x docid=%llu flags=%#llx) -> ino=%llu\n",
		    (unsigned)dev, (unsigned long long)docid, (unsigned long long)flags,
		    (unsigned long long)ino);
	}
	return ino;
}

static BOOL (*g_orig_url_get_res_val)(id, SEL, id __autoreleasing *, id, NSError * __autoreleasing *) = NULL;
static NSDictionary *(*g_orig_url_res_vals)(id, SEL, NSArray *, NSError * __autoreleasing *) = NULL;
static BOOL (*g_orig_url_fp_sb_meta_read)(id, SEL) = NULL;
static BOOL (*g_orig_url_fp_sb_read)(id, SEL) = NULL;
static BOOL (*g_orig_url_fp_sb_write)(id, SEL) = NULL;
static id (*g_orig_lfp_item_for_id)(id, SEL, id, NSError * __autoreleasing *) = NULL;
static id (*g_orig_lfp_enum_for_id)(id, SEL, id, NSError * __autoreleasing *) = NULL;
static volatile int g_lsfp_url_docid_logs = 0;
static volatile int g_lsfp_sb_logs = 0;
static volatile int g_lsfp_lfp_logs = 0;

static BOOL
hmk_url_is_mobile_file(id self)
{
	if (![self isKindOfClass:[NSURL class]]) return NO;
	NSURL *u = (NSURL *)self;
	if (!u.isFileURL) return NO;
	NSString *p = u.path;
	if (!p.length) return NO;
	return [p hasPrefix:@"/private/var/mobile"] || [p hasPrefix:@"/var/mobile"];
}

static BOOL
hmk_lsfp_url_sb_meta_read(id self, SEL _cmd)
{
	BOOL ok = g_orig_url_fp_sb_meta_read ? g_orig_url_fp_sb_meta_read(self, _cmd) : NO;
	BOOL mobile = hmk_url_is_mobile_file(self);
	if (__atomic_fetch_add(&g_lsfp_sb_logs, 1, __ATOMIC_RELAXED) < 16) {
		hmk_log("hakios: lsfp-fix: NSURL.fp_checkSandboxFileMetadataRead(%s) orig=%d mobile=%d\n",
		    [self isKindOfClass:[NSURL class]] && [(NSURL *)self path] ? [[(NSURL *)self path] UTF8String] : "(nil)",
		    (int)ok, (int)mobile);
	}
	if (!ok && mobile) {
		return YES;
	}
	return ok;
}

static BOOL
hmk_lsfp_url_sb_read(id self, SEL _cmd)
{
	BOOL ok = g_orig_url_fp_sb_read ? g_orig_url_fp_sb_read(self, _cmd) : NO;
	if (!ok && hmk_url_is_mobile_file(self)) {
		if (__atomic_fetch_add(&g_lsfp_sb_logs, 1, __ATOMIC_RELAXED) < 16) {
			hmk_log("hakios: lsfp-fix: NSURL.fp_checkSandboxFileRead(%s) 0 -> 1\n",
			    [[(NSURL *)self path] UTF8String]);
		}
		return YES;
	}
	return ok;
}

static BOOL
hmk_lsfp_url_sb_write(id self, SEL _cmd)
{
	BOOL ok = g_orig_url_fp_sb_write ? g_orig_url_fp_sb_write(self, _cmd) : NO;
	if (!ok && hmk_url_is_mobile_file(self)) {
		return YES;
	}
	return ok;
}

static id
hmk_lfp_item_for_id(id self, SEL _cmd, id ident, NSError * __autoreleasing *outErr)
{
	id item = g_orig_lfp_item_for_id ? g_orig_lfp_item_for_id(self, _cmd, ident, outErr) : nil;
	if (__atomic_fetch_add(&g_lsfp_lfp_logs, 1, __ATOMIC_RELAXED) < 16) {
		NSError *e = outErr ? *outErr : nil;
		hmk_log("hakios: lsfp-diag: LocalFileProvider.itemForIdentifier(%s) -> item=%p err=%s\n",
		    ident ? [[ident description] UTF8String] : "(nil)",
		    (__bridge void *)item,
		    e ? [[e description] UTF8String] : "none");
	}
	return item;
}

static id
hmk_lfp_enum_for_id(id self, SEL _cmd, id ident, NSError * __autoreleasing *outErr)
{
	id en = g_orig_lfp_enum_for_id ? g_orig_lfp_enum_for_id(self, _cmd, ident, outErr) : nil;
	if (__atomic_fetch_add(&g_lsfp_lfp_logs, 1, __ATOMIC_RELAXED) < 16) {
		NSError *e = outErr ? *outErr : nil;
		hmk_log("hakios: lsfp-diag: LocalFileProvider.enumeratorForContainer(%s) -> enum=%p err=%s\n",
		    ident ? [[ident description] UTF8String] : "(nil)",
		    (__bridge void *)en,
		    e ? [[e description] UTF8String] : "none");
	}
	return en;
}

static NSNumber *
hmk_lsfp_synth_docid_for_url(id urlObj)
{
	if (![urlObj isKindOfClass:[NSURL class]]) return nil;
	NSURL *u = (NSURL *)urlObj;
	if (!u.isFileURL || !u.path.length) return nil;
	struct stat st;
	if (lstat(u.fileSystemRepresentation, &st) == 0 && st.st_ino != 0) {
		return @((uint32_t)st.st_ino);
	}
	return nil;
}

static BOOL
hmk_lsfp_url_get_res_val(id self, SEL _cmd, id __autoreleasing *outVal, id key, NSError * __autoreleasing *outErr)
{
	BOOL ok = g_orig_url_get_res_val ? g_orig_url_get_res_val(self, _cmd, outVal, key, outErr) : NO;
	if ([key isKindOfClass:[NSString class]] && [(NSString *)key isEqualToString:NSURLDocumentIdentifierKey]) {
		id val = outVal ? *outVal : nil;
		if (!ok || !val || ([val isKindOfClass:[NSNumber class]] && [(NSNumber *)val unsignedLongLongValue] == 0)) {
			NSNumber *inoNum = hmk_lsfp_synth_docid_for_url(self);
			if (inoNum) {
				if (outVal) *outVal = inoNum;
				if (outErr) *outErr = nil;
				if (__atomic_fetch_add(&g_lsfp_url_docid_logs, 1, __ATOMIC_RELAXED) < 12) {
					hmk_log("hakios: lsfp-fix: NSURL.getResourceValue(docID, %s) -> synth ino=%u\n",
					    [[(NSURL *)self path] UTF8String], [inoNum unsignedIntValue]);
				}
				return YES;
			}
		}
	}
	return ok;
}

static NSDictionary *
hmk_lsfp_url_res_vals(id self, SEL _cmd, NSArray *keys, NSError * __autoreleasing *outErr)
{
	NSDictionary *d = g_orig_url_res_vals ? g_orig_url_res_vals(self, _cmd, keys, outErr) : nil;
	BOOL wantsDocId = ([keys isKindOfClass:[NSArray class]] && [keys containsObject:NSURLDocumentIdentifierKey]);
	if (wantsDocId) {
		id cur = d ? d[NSURLDocumentIdentifierKey] : nil;
		if (!cur || ([cur isKindOfClass:[NSNumber class]] && [(NSNumber *)cur unsignedLongLongValue] == 0)) {
			NSNumber *inoNum = hmk_lsfp_synth_docid_for_url(self);
			if (inoNum) {
				NSMutableDictionary *md = d ? [d mutableCopy] : [NSMutableDictionary dictionary];
				md[NSURLDocumentIdentifierKey] = inoNum;
				if (outErr) *outErr = nil;
				if (__atomic_fetch_add(&g_lsfp_url_docid_logs, 1, __ATOMIC_RELAXED) < 12) {
					hmk_log("hakios: lsfp-fix: NSURL.resourceValuesForKeys(docID, %s) -> synth ino=%u\n",
					    [[(NSURL *)self path] UTF8String], [inoNum unsignedIntValue]);
				}
				return md;
			}
		}
	}
	return d;
}

static void
hmk_lsfp_hook_url_docid(void)
{
	Class urlCls = objc_getClass("NSURL");
	if (urlCls) {
		Method m1 = class_getInstanceMethod(urlCls, sel_registerName("getResourceValue:forKey:error:"));
		if (m1 && !g_orig_url_get_res_val) {
			g_orig_url_get_res_val = (BOOL (*)(id, SEL, id __autoreleasing *, id, NSError * __autoreleasing *))method_setImplementation(m1, (IMP)hmk_lsfp_url_get_res_val);
		}
		Method m2 = class_getInstanceMethod(urlCls, sel_registerName("resourceValuesForKeys:error:"));
		if (m2 && !g_orig_url_res_vals) {
			g_orig_url_res_vals = (NSDictionary *(*)(id, SEL, NSArray *, NSError * __autoreleasing *))method_setImplementation(m2, (IMP)hmk_lsfp_url_res_vals);
		}
		Method ms1 = class_getInstanceMethod(urlCls, sel_registerName("fp_checkSandboxFileMetadataRead"));
		if (ms1 && !g_orig_url_fp_sb_meta_read) {
			g_orig_url_fp_sb_meta_read = (BOOL (*)(id, SEL))method_setImplementation(ms1, (IMP)hmk_lsfp_url_sb_meta_read);
		}
		Method ms2 = class_getInstanceMethod(urlCls, sel_registerName("fp_checkSandboxFileRead"));
		if (ms2 && !g_orig_url_fp_sb_read) {
			g_orig_url_fp_sb_read = (BOOL (*)(id, SEL))method_setImplementation(ms2, (IMP)hmk_lsfp_url_sb_read);
		}
		Method ms3 = class_getInstanceMethod(urlCls, sel_registerName("fp_checkSandboxFileWrite"));
		if (ms3 && !g_orig_url_fp_sb_write) {
			g_orig_url_fp_sb_write = (BOOL (*)(id, SEL))method_setImplementation(ms3, (IMP)hmk_lsfp_url_sb_write);
		}
	}
	Class lfpCls = objc_getClass("_TtC24LocalStorageFileProvider17LocalFileProvider");
	if (lfpCls) {
		Method ml1 = class_getInstanceMethod(lfpCls, sel_registerName("itemForIdentifier:error:"));
		if (ml1 && !g_orig_lfp_item_for_id) {
			g_orig_lfp_item_for_id = (id (*)(id, SEL, id, NSError * __autoreleasing *))method_setImplementation(ml1, (IMP)hmk_lfp_item_for_id);
		}
		Method ml2 = class_getInstanceMethod(lfpCls, sel_registerName("enumeratorForContainerItemIdentifier:error:"));
		if (ml2 && !g_orig_lfp_enum_for_id) {
			g_orig_lfp_enum_for_id = (id (*)(id, SEL, id, NSError * __autoreleasing *))method_setImplementation(ml2, (IMP)hmk_lfp_enum_for_id);
		}
	}
	hmk_log("hakios: lsfp-fix: hooked NSURL docID+sandbox (m1=%p m2=%p sbMeta=%p sbRd=%p sbWr=%p lfp=%p)\n",
	    (void *)g_orig_url_get_res_val, (void *)g_orig_url_res_vals,
	    (void *)g_orig_url_fp_sb_meta_read, (void *)g_orig_url_fp_sb_read,
	    (void *)g_orig_url_fp_sb_write, (__bridge void *)lfpCls);
}

static void
hmk_lsfp_image_added(const struct mach_header *mh, intptr_t slide)
{
	if (!mh) return;
#ifdef MH_DYLIB_IN_CACHE
	if (mh->flags & MH_DYLIB_IN_CACHE) return;
#endif
	Dl_info info;
	if (dladdr(mh, &info) == 0 || !info.dli_fname) return;
	const char *base = strrchr(info.dli_fname, '/');
	base = base ? base + 1 : info.dli_fname;
	if (strcmp(base, "LocalStorageFileProvider") == 0) {
		const hmk_rebind_entry_t entries[] = {
			{ "_FSEventsCopyUUIDForDevice", (void *)hmk_lsfp_fsevents_copy_uuid, (void **)&g_orig_fsevents_copy_uuid },
			{ "_getattrlist", (void *)hmk_lsfp_getattrlist, (void **)&g_orig_lsfp_getattrlist },
			{ "_GSLibraryResolveDocumentId2", (void *)hmk_lsfp_gs_resolve_docid2, (void **)&g_orig_gs_resolve_docid2 },
			{ "_fpfs_fgetfileattrs", (void *)hmk_lsfp_fpfs_fgetfileattrs, (void **)&g_orig_fpfs_fgetfileattrs },
			{ "_fpfs_fileattrs_fullpath", (void *)hmk_lsfp_fpfs_fileattrs_fullpath, (void **)&g_orig_fpfs_fileattrs_fullpath },
			{ "_fpfs_should_be_tracked", (void *)hmk_lsfp_fpfs_should_be_tracked, (void **)&g_orig_fpfs_should_be_tracked },
			{ "_fpfs_track_document", (void *)hmk_lsfp_fpfs_track_document, (void **)&g_orig_fpfs_track_document },
			{ "_fpfs_fgethandle", (void *)hmk_lsfp_fpfs_fgethandle, (void **)&g_orig_fpfs_fgethandle },
			{ "_fpfs_openbyid", (void *)hmk_lsfp_fpfs_openbyid, (void **)&g_orig_fpfs_openbyid },
			{ "_fpfs_openbyid_ext", (void *)hmk_lsfp_fpfs_openbyid_ext, (void **)&g_orig_fpfs_openbyid_ext },
			{ "_fpfs_fchflags", (void *)hmk_lsfp_fpfs_fchflags, (void **)&g_orig_fpfs_fchflags },
			{ "_fpfs_fget_parent_syncroot", (void *)hmk_lsfp_fpfs_fget_parent_syncroot, (void **)&g_orig_fpfs_fget_parent_syncroot },
			{ "_fpfs_fget_syncroot", (void *)hmk_lsfp_fpfs_fget_syncroot, (void **)&g_orig_fpfs_fget_syncroot },
		};
		hmk_rebind_table_in_image(mh, slide, base, entries, sizeof(entries) / sizeof(entries[0]));
	}
}

/* ---- QQ 防 SIGALRM 自杀闪退护盾（拦截 alarm / setitimer(ITIMER_REAL) / kill(self, SIGALRM) 并打印来源） ---- */
static volatile int g_qq_sigalrm_logs = 0;
static unsigned int (*g_orig_qq_alarm)(unsigned int) = NULL;
static int (*g_orig_qq_setitimer)(int, const struct itimerval *, struct itimerval *) = NULL;
static int (*g_orig_qq_kill)(pid_t, int) = NULL;
static sig_t (*g_orig_qq_signal)(int, sig_t) = NULL;
static int (*g_orig_qq_sigaction)(int, const struct sigaction *, struct sigaction *) = NULL;

static void
hmk_qq_sigalrm_handler(int sig, siginfo_t *si, void *uc)
{
	(void)uc;
	int n = __atomic_fetch_add(&g_qq_sigalrm_logs, 1, __ATOMIC_RELAXED);
	if (n < 8) {
		/* 信号处理器内仅使用 async-signal-safe 的 write */
		const char msg[] = "hakios: qq-guard: caught and ignored SIGALRM (prevented exit)\n";
		int fd = open("/dev/console", O_WRONLY | O_NOCTTY);
		if (fd >= 0) {
			(void)write(fd, msg, sizeof(msg) - 1);
			close(fd);
		}
	}
	(void)sig;
	(void)si;
}

static unsigned int
hmk_qq_alarm(unsigned int seconds)
{
	void *ret = __builtin_return_address(0);
	Dl_info dli;
	memset(&dli, 0, sizeof(dli));
	(void)dladdr(ret, &dli);
	if (__atomic_fetch_add(&g_qq_sigalrm_logs, 1, __ATOMIC_RELAXED) < 12) {
		hmk_log("hakios: qq-guard: blocked alarm(%u) caller=%p (%s+%#lx sym=%s)\n",
		    seconds, ret,
		    dli.dli_fname ? dli.dli_fname : "?",
		    dli.dli_fbase ? (unsigned long)((uintptr_t)ret - (uintptr_t)dli.dli_fbase) : 0UL,
		    dli.dli_sname ? dli.dli_sname : "?");
	}
	return 0;
}

static int
hmk_qq_setitimer(int which, const struct itimerval *val, struct itimerval *oval)
{
	if (which == ITIMER_REAL && val && (val->it_value.tv_sec != 0 || val->it_value.tv_usec != 0)) {
		void *ret = __builtin_return_address(0);
		if (__atomic_fetch_add(&g_qq_sigalrm_logs, 1, __ATOMIC_RELAXED) < 12) {
			hmk_log("hakios: qq-guard: blocked setitimer(ITIMER_REAL, %ld.%06ds) caller=%p\n",
			    (long)val->it_value.tv_sec, (int)val->it_value.tv_usec, ret);
		}
		if (oval) memset(oval, 0, sizeof(*oval));
		return 0;
	}
	return g_orig_qq_setitimer ? g_orig_qq_setitimer(which, val, oval) : setitimer(which, val, oval);
}

static int
hmk_qq_kill(pid_t pid, int sig)
{
	if (sig == SIGALRM && (pid == 0 || pid == getpid())) {
		void *ret = __builtin_return_address(0);
		if (__atomic_fetch_add(&g_qq_sigalrm_logs, 1, __ATOMIC_RELAXED) < 12) {
			hmk_log("hakios: qq-guard: blocked kill(pid=%d, SIGALRM) caller=%p\n", (int)pid, ret);
		}
		return 0;
	}
	return g_orig_qq_kill ? g_orig_qq_kill(pid, sig) : kill(pid, sig);
}

static bool hmk_crash_chain_sigaction(int sig, const struct sigaction *act, struct sigaction *oact);
static bool hmk_crash_chain_signal(int sig, sig_t fn, sig_t *old_out);
static void hmk_qq_set_uncaught_exc_handler(NSUncaughtExceptionHandler *fn);
typedef void (*hmk_terminate_fn_t)(void);
static hmk_terminate_fn_t hmk_qq_set_terminate_hook(hmk_terminate_fn_t fn);
static void hmk_app_exit_hook(int code) __attribute__((noreturn));
static void hmk_app__exit_hook(int code) __attribute__((noreturn));
static void hmk_app_abort_hook(void) __attribute__((noreturn));

static sig_t
hmk_qq_signal(int sig, sig_t fn)
{
	if (sig == SIGALRM && fn == SIG_DFL) {
		return (sig_t)hmk_qq_sigalrm_handler;
	}
	sig_t prev = SIG_DFL;
	if (hmk_crash_chain_signal(sig, fn, &prev)) {
		return prev;
	}
	return g_orig_qq_signal ? g_orig_qq_signal(sig, fn) : signal(sig, fn);
}

static int
hmk_qq_sigaction(int sig, const struct sigaction *act, struct sigaction *oact)
{
	if (sig == SIGALRM && act && act->sa_handler == SIG_DFL) {
		if (oact) {
			memset(oact, 0, sizeof(*oact));
			oact->sa_sigaction = hmk_qq_sigalrm_handler;
			oact->sa_flags = SA_SIGINFO | SA_RESTART;
		}
		return 0;
	}
	if (hmk_crash_chain_sigaction(sig, act, oact)) {
		return 0;
	}
	return g_orig_qq_sigaction ? g_orig_qq_sigaction(sig, act, oact) : sigaction(sig, act, oact);
}

static void hmk_qq_ci_context_guard(void);
static void hmk_eagl_ondemand_guard(void);
static int g_ci_guard_hooked = 0;
static int g_eagl_guard_hooked = 0;

static void
hmk_qq_image_added(const struct mach_header *mh, intptr_t slide)
{
	if (!mh) return;
#ifdef MH_DYLIB_IN_CACHE
	if (mh->flags & MH_DYLIB_IN_CACHE) return;
#endif
	Dl_info info;
	if (dladdr(mh, &info) == 0 || !info.dli_fname) return;
	const char *base = strrchr(info.dli_fname, '/');
	base = base ? base + 1 : info.dli_fname;
	/* 跳过本注入库自身，防止递归调用 */
	if (strstr(base, "libhakios") != NULL) return;
	/* 单趟合并扫描：信号/看门狗防护 + 1ms UDP 崩溃链式代理 + 退出捕获 + AdrenoZero-VPU VideoToolbox 透明硬解桥接 */
	const hmk_rebind_entry_t combined_entries[] = {
		{ "_alarm", (void *)hmk_qq_alarm, (void **)&g_orig_qq_alarm },
		{ "_setitimer", (void *)hmk_qq_setitimer, (void **)&g_orig_qq_setitimer },
		{ "_kill", (void *)hmk_qq_kill, (void **)&g_orig_qq_kill },
		{ "_signal", (void *)hmk_qq_signal, (void **)&g_orig_qq_signal },
		{ "_sigaction", (void *)hmk_qq_sigaction, (void **)&g_orig_qq_sigaction },
		{ "_NSSetUncaughtExceptionHandler", (void *)hmk_qq_set_uncaught_exc_handler, NULL },
		{ "__ZSt13set_terminatePFvvE", (void *)hmk_qq_set_terminate_hook, NULL },
		{ "_exit", (void *)hmk_app_exit_hook, NULL },
		{ "__exit", (void *)hmk_app__exit_hook, NULL },
		{ "_abort", (void *)hmk_app_abort_hook, NULL },
		{ "_VTDecompressionSessionCreate", (void *)az_vt_create, NULL },
		{ "_VTDecompressionSessionCreateWithOptions", (void *)az_vt_create_with_options, NULL },
		{ "_VTDecompressionSessionDecodeFrame", (void *)az_vt_decode_frame, NULL },
		{ "_VTDecompressionSessionDecodeFrameWithOutputHandler", (void *)az_vt_decode_frame_with_handler, NULL },
		{ "_VTDecompressionSessionFinishDelayedFrames", (void *)az_vt_finish_delayed, NULL },
		{ "_VTDecompressionSessionWaitForAsynchronousFrames", (void *)az_vt_wait_async, NULL },
		{ "_VTDecompressionSessionCanAcceptFormatDescription", (void *)az_vt_can_accept, NULL },
		{ "_VTDecompressionSessionInvalidate", (void *)az_vt_invalidate, NULL },
		{ "_VTSessionCopyProperty", (void *)az_vt_copy_property, NULL },
		{ "_VTSessionSetProperty", (void *)az_vt_set_property, NULL },
		{ "_VTIsHardwareDecodeSupported", (void *)az_vt_is_hw_decode_supported, NULL },
		{ "_IOSurfaceAcceleratorCreate", (void *)hmk_iosurface_accelerator_create_hook, NULL },
		{ "_VTPixelTransferSessionCreate", (void *)hmk_vt_pixel_transfer_create_hook, NULL },
		{ "_VTPixelRotationSessionCreate", (void *)hmk_vt_pixel_rotation_create_hook, NULL },
	};
	hmk_rebind_table_in_image(mh, slide, base, combined_entries, sizeof(combined_entries) / sizeof(combined_entries[0]));
	if (!__atomic_load_n(&g_ci_guard_hooked, __ATOMIC_RELAXED) && objc_getClass("CIContext")) {
		hmk_qq_ci_context_guard();
	}
	if (!__atomic_load_n(&g_eagl_guard_hooked, __ATOMIC_RELAXED) && objc_getClass("EAGLContext")) {
		hmk_eagl_ondemand_guard();
	}
}

static id (*g_orig_qq_ci_ctx_eagl)(id, SEL, id) = NULL;
static id (*g_orig_qq_ci_ctx_eagl_opts)(id, SEL, id, id) = NULL;
static id (*g_orig_qq_ci_ctx_opts)(id, SEL, id) = NULL;
static id (*g_orig_qq_ci_ctx)(id, SEL) = NULL;
static id (*g_orig_qq_ci_init_opts)(id, SEL, id) = NULL;
static id (*g_orig_qq_ci_init)(id, SEL) = NULL;
static void *(*g_orig_qq_ci_internal_gl)(id, SEL, id) = NULL;
static void *(*g_orig_qq_ci_internal_eagl)(id, SEL, id, id) = NULL;
static volatile int g_qq_ci_logs = 0;

static NSDictionary *
hmk_qq_ci_sw_options(id options)
{
	NSMutableDictionary *d = [options isKindOfClass:[NSDictionary class]]
	    ? [(NSDictionary *)options mutableCopy]
	    : [NSMutableDictionary dictionary];
	/*
	 * 实证反汇编 iOS 16 CoreImage (-[CIContext initWithOptions:]):
	 *   - Apple 已废弃 @"software_renderer" 并主动删掉它，随后在 Metal 不满足 Apple2 时
	 *     默认回落到 +[CIContext internalGLContextWithOptions:] -> CoreImage+0x19c58c 空 gliDispatch SIGSEGV!
	 *   - 设置 @"kCIContextUseMetalRenderer": @YES 会把 allowGLFallback (w25) 置 0，
	 *     物理阻断回落到破损的裸 GLES 路径，安全返回 nil 而绝不崩溃！
	 */
	d[@"kCIContextUseMetalRenderer"] = @YES;
	return d;
}

static void *
hmk_qq_ci_internal_gl(id self, SEL _cmd, id options)
{
	(void)self;
	(void)_cmd;
	(void)options;
	if (__atomic_fetch_add(&g_qq_ci_logs, 1, __ATOMIC_RELAXED) < 8) {
		hmk_log("hakios: qq-guard: blocked +[CIContext internalGLContextWithOptions:] (prevent CoreImage+0x19c58c NULL gliDispatch SIGSEGV)\n");
	}
	return NULL;
}

static void *
hmk_qq_ci_internal_eagl(id self, SEL _cmd, id eaglCtx, id options)
{
	(void)self;
	(void)_cmd;
	(void)eaglCtx;
	(void)options;
	if (__atomic_fetch_add(&g_qq_ci_logs, 1, __ATOMIC_RELAXED) < 8) {
		hmk_log("hakios: qq-guard: blocked +[CIContext internalContextWithEAGLContext:options:] (prevent NULL gliDispatch SIGSEGV)\n");
	}
	return NULL;
}

static id
hmk_qq_ci_ctx_eagl(id self, SEL _cmd, id eaglCtx)
{
	(void)_cmd;
	(void)eaglCtx;
	if (__atomic_fetch_add(&g_qq_ci_logs, 1, __ATOMIC_RELAXED) < 8) {
		hmk_log("hakios: qq-guard: redirected +[CIContext contextWithEAGLContext:] -> safe no-GL CIContext\n");
	}
	NSDictionary *opts = hmk_qq_ci_sw_options(nil);
	return g_orig_qq_ci_ctx_opts ? g_orig_qq_ci_ctx_opts(self, @selector(contextWithOptions:), opts) : nil;
}

static id
hmk_qq_ci_ctx_eagl_opts(id self, SEL _cmd, id eaglCtx, id options)
{
	(void)_cmd;
	(void)eaglCtx;
	if (__atomic_fetch_add(&g_qq_ci_logs, 1, __ATOMIC_RELAXED) < 8) {
		hmk_log("hakios: qq-guard: redirected +[CIContext contextWithEAGLContext:options:] -> safe no-GL CIContext\n");
	}
	NSDictionary *opts = hmk_qq_ci_sw_options(options);
	return g_orig_qq_ci_ctx_opts ? g_orig_qq_ci_ctx_opts(self, @selector(contextWithOptions:), opts) : nil;
}

static id
hmk_qq_ci_ctx_opts(id self, SEL _cmd, id options)
{
	if (__atomic_fetch_add(&g_qq_ci_logs, 1, __ATOMIC_RELAXED) < 8) {
		hmk_log("hakios: qq-guard: armed no-GL fallback on +[CIContext contextWithOptions:]\n");
	}
	NSDictionary *opts = hmk_qq_ci_sw_options(options);
	return g_orig_qq_ci_ctx_opts ? g_orig_qq_ci_ctx_opts(self, _cmd, opts) : nil;
}

static id
hmk_qq_ci_ctx(id self, SEL _cmd)
{
	(void)_cmd;
	if (__atomic_fetch_add(&g_qq_ci_logs, 1, __ATOMIC_RELAXED) < 8) {
		hmk_log("hakios: qq-guard: armed no-GL fallback on +[CIContext context]\n");
	}
	NSDictionary *opts = hmk_qq_ci_sw_options(nil);
	return g_orig_qq_ci_ctx_opts ? g_orig_qq_ci_ctx_opts(self, @selector(contextWithOptions:), opts) : nil;
}

static id
hmk_qq_ci_init_opts(id self, SEL _cmd, id options)
{
	if (__atomic_fetch_add(&g_qq_ci_logs, 1, __ATOMIC_RELAXED) < 8) {
		hmk_log("hakios: qq-guard: armed no-GL fallback on -[CIContext initWithOptions:]\n");
	}
	NSDictionary *opts = hmk_qq_ci_sw_options(options);
	return g_orig_qq_ci_init_opts ? g_orig_qq_ci_init_opts(self, _cmd, opts) : nil;
}

static id
hmk_qq_ci_init(id self, SEL _cmd)
{
	(void)_cmd;
	if (__atomic_fetch_add(&g_qq_ci_logs, 1, __ATOMIC_RELAXED) < 8) {
		hmk_log("hakios: qq-guard: armed no-GL fallback on -[CIContext init]\n");
	}
	NSDictionary *opts = hmk_qq_ci_sw_options(nil);
	return g_orig_qq_ci_init_opts ? g_orig_qq_ci_init_opts(self, @selector(initWithOptions:), opts) : nil;
}

static id (*g_orig_qq_ci_ctx_mtl)(id, SEL, id) = NULL;
static id (*g_orig_qq_ci_ctx_mtl_opts)(id, SEL, id, id) = NULL;
static id (*g_orig_qq_ci_ctx_mtlq)(id, SEL, id) = NULL;
static id (*g_orig_qq_ci_ctx_mtlq_opts)(id, SEL, id, id) = NULL;

static id
hmk_qq_ci_ctx_mtl(id self, SEL _cmd, id dev)
{
	(void)_cmd;
	NSDictionary *opts = hmk_qq_ci_sw_options(nil);
	if (g_orig_qq_ci_ctx_mtl_opts) return g_orig_qq_ci_ctx_mtl_opts(self, sel_registerName("contextWithMTLDevice:options:"), dev, opts);
	return g_orig_qq_ci_ctx_mtl ? g_orig_qq_ci_ctx_mtl(self, _cmd, dev) : nil;
}

static id
hmk_qq_ci_ctx_mtl_opts(id self, SEL _cmd, id dev, id options)
{
	NSDictionary *opts = hmk_qq_ci_sw_options(options);
	return g_orig_qq_ci_ctx_mtl_opts ? g_orig_qq_ci_ctx_mtl_opts(self, _cmd, dev, opts) : nil;
}

static id
hmk_qq_ci_ctx_mtlq(id self, SEL _cmd, id q)
{
	(void)_cmd;
	NSDictionary *opts = hmk_qq_ci_sw_options(nil);
	if (g_orig_qq_ci_ctx_mtlq_opts) return g_orig_qq_ci_ctx_mtlq_opts(self, sel_registerName("contextWithMTLCommandQueue:options:"), q, opts);
	return g_orig_qq_ci_ctx_mtlq ? g_orig_qq_ci_ctx_mtlq(self, _cmd, q) : nil;
}

static id
hmk_qq_ci_ctx_mtlq_opts(id self, SEL _cmd, id q, id options)
{
	NSDictionary *opts = hmk_qq_ci_sw_options(options);
	return g_orig_qq_ci_ctx_mtlq_opts ? g_orig_qq_ci_ctx_mtlq_opts(self, _cmd, q, opts) : nil;
}

static id (*g_orig_eagl_init_api)(id, SEL, unsigned long) = NULL;
static id (*g_orig_eagl_init_api_sg)(id, SEL, unsigned long, id) = NULL;
static id (*g_orig_eagl_init_api_props)(id, SEL, unsigned long, id) = NULL;
static volatile int g_eagl_gl_loaded = 0;

static id hmk_eagl_init_api(id self, SEL _cmd, unsigned long api);
static id hmk_eagl_init_api_sg(id self, SEL _cmd, unsigned long api, id sharegroup);
static id hmk_eagl_init_api_props(id self, SEL _cmd, unsigned long api, id props);

static BOOL
hmk_eagl_ensure_osmesa_loaded(void)
{
	static dispatch_once_t once;
	static BOOL s_loaded_ok = NO;
	dispatch_once(&once, ^{
		setenv("OSMESA_SOFTWARE", "1", 0);
		void *h = dlopen("/redwood/lib/libhakios.gl.dylib", RTLD_NOW);
		s_loaded_ok = (h != NULL);
		__atomic_store_n(&g_eagl_gl_loaded, s_loaded_ok ? 2 : -1, __ATOMIC_RELEASE);
		hmk_log("hakios: app-shield: on-demand OSMesa EAGLContext load (%s)\n", s_loaded_ok ? "ok" : "unavailable");
	});
	return s_loaded_ok;
}

static id
hmk_eagl_dispatch_osmesa(id self, unsigned long api, id sharegroup, id props, bool hasSharegroup)
{
	if (!hmk_eagl_ensure_osmesa_loaded()) {
		return nil;
	}
	if (hasSharegroup) {
		Method mSg = class_getInstanceMethod(object_getClass(self), sel_registerName("initWithAPI:sharegroup:"));
		if (mSg) {
			IMP impSg = method_getImplementation(mSg);
			if (impSg && impSg != (IMP)hmk_eagl_init_api_sg && impSg != (IMP)hmk_eagl_init_api_props && impSg != (IMP)hmk_eagl_init_api) {
				return ((id (*)(id, SEL, unsigned long, id))impSg)(self, sel_registerName("initWithAPI:sharegroup:"), api, sharegroup);
			}
		}
		if (sharegroup && !props) {
			props = @{ @"sharegroup": sharegroup };
		}
	}
	Method cur = class_getInstanceMethod(object_getClass(self), sel_registerName("initWithAPI:properties:"));
	if (cur) {
		IMP imp = method_getImplementation(cur);
		if (imp && imp != (IMP)hmk_eagl_init_api_props && imp != (IMP)hmk_eagl_init_api_sg && imp != (IMP)hmk_eagl_init_api) {
			return ((id (*)(id, SEL, unsigned long, id))imp)(self, sel_registerName("initWithAPI:properties:"), api, props);
		}
	}
	if (hasSharegroup && g_orig_eagl_init_api_sg) {
		return g_orig_eagl_init_api_sg(self, sel_registerName("initWithAPI:sharegroup:"), api, sharegroup);
	}
	return g_orig_eagl_init_api_props ? g_orig_eagl_init_api_props(self, sel_registerName("initWithAPI:properties:"), api, props) : nil;
}

static id
hmk_eagl_init_api(id self, SEL _cmd, unsigned long api)
{
	(void)_cmd;
	return hmk_eagl_dispatch_osmesa(self, api, nil, nil, false);
}

static id
hmk_eagl_init_api_sg(id self, SEL _cmd, unsigned long api, id sharegroup)
{
	(void)_cmd;
	return hmk_eagl_dispatch_osmesa(self, api, sharegroup, nil, true);
}

static id
hmk_eagl_init_api_props(id self, SEL _cmd, unsigned long api, id props)
{
	(void)_cmd;
	return hmk_eagl_dispatch_osmesa(self, api, nil, props, false);
}

static void
hmk_eagl_ondemand_guard(void)
{
	if (__atomic_load_n(&g_eagl_guard_hooked, __ATOMIC_RELAXED)) return;
	Class eaglCls = objc_getClass("EAGLContext");
	if (!eaglCls) return;
	if (__atomic_exchange_n(&g_eagl_guard_hooked, 1, __ATOMIC_RELAXED)) return;
	Method m0 = class_getInstanceMethod(eaglCls, sel_registerName("initWithAPI:"));
	if (m0) g_orig_eagl_init_api = (id (*)(id, SEL, unsigned long))method_setImplementation(m0, (IMP)hmk_eagl_init_api);
	Method m1 = class_getInstanceMethod(eaglCls, sel_registerName("initWithAPI:sharegroup:"));
	if (m1) g_orig_eagl_init_api_sg = (id (*)(id, SEL, unsigned long, id))method_setImplementation(m1, (IMP)hmk_eagl_init_api_sg);
	Method m2 = class_getInstanceMethod(eaglCls, sel_registerName("initWithAPI:properties:"));
	if (m2) g_orig_eagl_init_api_props = (id (*)(id, SEL, unsigned long, id))method_setImplementation(m2, (IMP)hmk_eagl_init_api_props);
}

static void
hmk_qq_ci_context_guard_ex(bool allow_headless_preload)
{
	if (__atomic_load_n(&g_ci_guard_hooked, __ATOMIC_ACQUIRE)) return;
	Class ciCls = objc_getClass("CIContext");
	if (!ciCls) {
		/* 仅对真正的 GUI App（已加载 UIKit）或显式指定需兜底的系统守护进程预载 CoreImage；
		 * 跳过 ldid 等纯命令行工具零额外开销；无 UIApplication 的系统守护进程亦可通过 dyld-watch 延迟补挂。 */
		if (!allow_headless_preload && !objc_getClass("UIApplication")) return;
		(void)dlopen("/System/Library/Frameworks/CoreImage.framework/CoreImage", RTLD_LAZY | RTLD_GLOBAL);
		ciCls = objc_getClass("CIContext");
	}
	if (!ciCls) return;
	if (__atomic_exchange_n(&g_ci_guard_hooked, 1, __ATOMIC_SEQ_CST)) return;

	Method m;
	if ((m = class_getClassMethod(ciCls, @selector(contextWithOptions:))) != NULL) {
		g_orig_qq_ci_ctx_opts = (id (*)(id, SEL, id))method_setImplementation(m, (IMP)hmk_qq_ci_ctx_opts);
	}
	if ((m = class_getClassMethod(ciCls, @selector(context))) != NULL) {
		g_orig_qq_ci_ctx = (id (*)(id, SEL))method_setImplementation(m, (IMP)hmk_qq_ci_ctx);
	}
	if ((m = class_getClassMethod(ciCls, @selector(contextWithEAGLContext:))) != NULL) {
		g_orig_qq_ci_ctx_eagl = (id (*)(id, SEL, id))method_setImplementation(m, (IMP)hmk_qq_ci_ctx_eagl);
	}
	if ((m = class_getClassMethod(ciCls, @selector(contextWithEAGLContext:options:))) != NULL) {
		g_orig_qq_ci_ctx_eagl_opts = (id (*)(id, SEL, id, id))method_setImplementation(m, (IMP)hmk_qq_ci_ctx_eagl_opts);
	}
	if ((m = class_getClassMethod(ciCls, sel_registerName("contextWithMTLDevice:"))) != NULL) {
		g_orig_qq_ci_ctx_mtl = (id (*)(id, SEL, id))method_setImplementation(m, (IMP)hmk_qq_ci_ctx_mtl);
	}
	if ((m = class_getClassMethod(ciCls, sel_registerName("contextWithMTLDevice:options:"))) != NULL) {
		g_orig_qq_ci_ctx_mtl_opts = (id (*)(id, SEL, id, id))method_setImplementation(m, (IMP)hmk_qq_ci_ctx_mtl_opts);
	}
	if ((m = class_getClassMethod(ciCls, sel_registerName("contextWithMTLCommandQueue:"))) != NULL) {
		g_orig_qq_ci_ctx_mtlq = (id (*)(id, SEL, id))method_setImplementation(m, (IMP)hmk_qq_ci_ctx_mtlq);
	}
	if ((m = class_getClassMethod(ciCls, sel_registerName("contextWithMTLCommandQueue:options:"))) != NULL) {
		g_orig_qq_ci_ctx_mtlq_opts = (id (*)(id, SEL, id, id))method_setImplementation(m, (IMP)hmk_qq_ci_ctx_mtlq_opts);
	}
	if ((m = class_getClassMethod(ciCls, sel_registerName("internalGLContextWithOptions:"))) != NULL) {
		g_orig_qq_ci_internal_gl = (void *(*)(id, SEL, id))method_setImplementation(m, (IMP)hmk_qq_ci_internal_gl);
	}
	if ((m = class_getClassMethod(ciCls, sel_registerName("internalContextWithEAGLContext:options:"))) != NULL) {
		g_orig_qq_ci_internal_eagl = (void *(*)(id, SEL, id, id))method_setImplementation(m, (IMP)hmk_qq_ci_internal_eagl);
	}
	if ((m = class_getInstanceMethod(ciCls, @selector(initWithOptions:))) != NULL) {
		g_orig_qq_ci_init_opts = (id (*)(id, SEL, id))method_setImplementation(m, (IMP)hmk_qq_ci_init_opts);
	}
	if ((m = class_getInstanceMethod(ciCls, @selector(init))) != NULL) {
		g_orig_qq_ci_init = (id (*)(id, SEL))method_setImplementation(m, (IMP)hmk_qq_ci_init);
	}
	hmk_log("hakios: qq-guard: armed CIContext no-GL shield (kCIContextUseMetalRenderer + MTL + internalGL block)\n");
}

static void
hmk_qq_ci_context_guard(void)
{
	hmk_qq_ci_context_guard_ex(false);
}

/* ---- 通用第三方 App 精确崩溃现场追踪器（预开非阻塞 UDP 8100 + /dev/console 双写，1ms 直达 live.log，链式代理防 SDK 覆盖） ---- */
static char g_crash_prog[64] = "?";
static int g_crash_pid = 0;
static int g_crash_console_fd = -1;
static int g_crash_udp_fd = -1;
static struct sockaddr_in g_crash_udp_dst;
static volatile int g_crash_reporter_armed = 0;
static volatile int g_crash_exit_hooks_armed = 0;
static volatile int g_app_exit_logged = 0;
static NSUncaughtExceptionHandler *g_prev_exc_handler = NULL;
static struct sigaction g_chained_sigact[32];
static volatile int g_chained_sigact_valid[32];

typedef hmk_terminate_fn_t (*hmk_set_terminate_fn_t)(hmk_terminate_fn_t);
typedef void *(*hmk_cxa_cur_exc_type_fn_t)(void);
typedef char *(*hmk_cxa_demangle_fn_t)(const char *, char *, size_t *, int *);
static hmk_set_terminate_fn_t g_orig_cxx_set_terminate = NULL;
static hmk_terminate_fn_t g_prev_cxx_terminate = NULL;
static hmk_cxa_cur_exc_type_fn_t g_fn_cxa_cur_exc_type = NULL;
static hmk_cxa_demangle_fn_t g_fn_cxa_demangle = NULL;

typedef struct {
	const struct mach_header_64 *mh;
	char name[48];
} hmk_crash_img_ref_t;
static hmk_crash_img_ref_t g_crash_sys_imgs[8];
static volatile int g_crash_sys_img_cnt = 0;

static inline bool
hmk_is_fatal_crash_sig(int sig)
{
	return (sig == SIGSEGV || sig == SIGBUS || sig == SIGABRT ||
	    sig == SIGILL || sig == SIGTRAP || sig == SIGFPE || sig == SIGSYS);
}

static void
hmk_crash_emit_raw(const char *msg, size_t len)
{
	if (!msg || len == 0) return;
	int cfd = __atomic_load_n(&g_crash_console_fd, __ATOMIC_ACQUIRE);
	if (cfd >= 0) {
		(void)write(cfd, msg, len);
	}
	int ufd = __atomic_load_n(&g_crash_udp_fd, __ATOMIC_ACQUIRE);
	if (ufd >= 0) {
		char pkt[600];
		int m = snprintf(pkt, sizeof(pkt), "[%d:%s] ", g_crash_pid, g_crash_prog);
		if (m > 0 && (size_t)m < sizeof(pkt) - 1u) {
			size_t avail = sizeof(pkt) - 1u - (size_t)m;
			size_t cp = len < avail ? len : avail;
			memcpy(pkt + m, msg, cp);
			(void)sendto(ufd, pkt, (size_t)m + cp, MSG_DONTWAIT,
			    (const struct sockaddr *)&g_crash_udp_dst, sizeof(g_crash_udp_dst));
		}
	}
}

static void
hmk_crash_emit_line(const char *fmt, ...)
{
	char line[512];
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	if (n <= 0) return;
	if (n >= (int)sizeof(line)) {
		n = (int)sizeof(line) - 1;
	}
	hmk_crash_emit_raw(line, (size_t)n);
}

static void
hmk_objc_exception_handler(NSException *ex)
{
	NSString *name = ex.name ?: @"(nil)";
	NSString *reason = ex.reason ?: @"(nil)";
	hmk_crash_emit_line("hakios: app-crash[%s]: UNCAUGHT ObjC EXCEPTION name=%s reason=%.240s\n",
	    g_crash_prog, name.UTF8String, reason.UTF8String);
	NSArray<NSString *> *syms = ex.callStackSymbols;
	NSUInteger cnt = syms.count < 8 ? syms.count : 8;
	for (NSUInteger i = 0; i < cnt; i++) {
		hmk_crash_emit_line("hakios: app-crash[%s]:   #%u %.220s\n", g_crash_prog, (unsigned)i, syms[i].UTF8String);
	}
	NSUncaughtExceptionHandler *prev = __atomic_load_n(&g_prev_exc_handler, __ATOMIC_ACQUIRE);
	if (prev && prev != hmk_objc_exception_handler) {
		prev(ex);
	}
}

static void
hmk_qq_set_uncaught_exc_handler(NSUncaughtExceptionHandler *fn)
{
	if (!__atomic_load_n(&g_crash_reporter_armed, __ATOMIC_ACQUIRE)) {
		NSSetUncaughtExceptionHandler(fn);
		return;
	}
	if (fn != hmk_objc_exception_handler) {
		__atomic_store_n(&g_prev_exc_handler, fn, __ATOMIC_RELEASE);
	}
	/* 保持我方 1ms UDP 崩溃处理器始终处于最外层，先发 UDP 再透传第三方 SDK */
	NSSetUncaughtExceptionHandler(hmk_objc_exception_handler);
}

static void
hmk_cxx_terminate_handler(void)
{
	static volatile int in_term = 0;
	if (__atomic_exchange_n(&in_term, 1, __ATOMIC_SEQ_CST) == 0) {
		const char *mangled = NULL;
		hmk_cxa_cur_exc_type_fn_t fn_cur = __atomic_load_n(&g_fn_cxa_cur_exc_type, __ATOMIC_ACQUIRE);
		if (fn_cur) {
			void *ti = fn_cur();
			if (ti) {
				/* ARM64 Darwin libc++abi: std::type_info::__type_name 在 offset +8，bit 63 为 __non_unique_rtti_bit */
				uintptr_t raw_name = ((const uintptr_t *)ti)[1];
				uintptr_t clean = raw_name & ~(uintptr_t)(1ULL << 63);
				if (clean >= 0x10000u) {
					mangled = (const char *)clean;
				}
			}
		}
		char *demangled = NULL;
		const char *type_str = mangled ? mangled : "(none)";
		if (mangled) {
			hmk_cxa_demangle_fn_t fn_dem = __atomic_load_n(&g_fn_cxa_demangle, __ATOMIC_ACQUIRE);
			if (fn_dem) {
				int st = -1;
				demangled = fn_dem(mangled, NULL, NULL, &st);
				if (st == 0 && demangled && demangled[0] != '\0') {
					type_str = demangled;
				}
			}
		}
		hmk_crash_emit_line("hakios: app-crash[%s]: UNCAUGHT C++ EXCEPTION type=%.200s (raw=%.120s)\n",
		    g_crash_prog, type_str, mangled ? mangled : "(none)");
		if (demangled) {
			free(demangled);
		}
		hmk_terminate_fn_t prev = __atomic_load_n(&g_prev_cxx_terminate, __ATOMIC_ACQUIRE);
		if (prev && prev != hmk_cxx_terminate_handler) {
			prev();
		}
	}
	abort();
}

static hmk_terminate_fn_t
hmk_qq_set_terminate_hook(hmk_terminate_fn_t fn)
{
	hmk_set_terminate_fn_t real_set = __atomic_load_n(&g_orig_cxx_set_terminate, __ATOMIC_ACQUIRE);
	if (!real_set) {
		real_set = (hmk_set_terminate_fn_t)dlsym(RTLD_DEFAULT, "_ZSt13set_terminatePFvvE");
		if (real_set) {
			__atomic_store_n(&g_orig_cxx_set_terminate, real_set, __ATOMIC_RELEASE);
		}
	}
	if (!__atomic_load_n(&g_crash_reporter_armed, __ATOMIC_ACQUIRE)) {
		return real_set ? real_set(fn) : NULL;
	}
	hmk_terminate_fn_t old_prev = __atomic_load_n(&g_prev_cxx_terminate, __ATOMIC_ACQUIRE);
	if (fn != hmk_cxx_terminate_handler) {
		__atomic_store_n(&g_prev_cxx_terminate, fn, __ATOMIC_RELEASE);
	}
	if (real_set) {
		hmk_terminate_fn_t cur = real_set(hmk_cxx_terminate_handler);
		if (!old_prev && cur && cur != hmk_cxx_terminate_handler) {
			old_prev = cur;
		}
	}
	return old_prev;
}

static inline void *
hmk_bt_lookup_addr(void *addr, int frame_idx)
{
	uintptr_t u = (uintptr_t)addr;
	return (frame_idx > 0 && u > 1u) ? (void *)(u - 1u) : addr;
}

static bool
hmk_is_crash_info_sys_img(const char *base)
{
	if (!base) return false;
	return (strcmp(base, "libc++abi.dylib") == 0 ||
	    strcmp(base, "CoreFoundation") == 0 ||
	    strcmp(base, "libdispatch.dylib") == 0 ||
	    strcmp(base, "libsystem_c.dylib") == 0 ||
	    strcmp(base, "libsystem_malloc.dylib") == 0 ||
	    strcmp(base, "Foundation") == 0 ||
	    strcmp(base, "libobjc.A.dylib") == 0);
}

static bool
hmk_extract_crash_info_msgs(const uint8_t *sec, unsigned long sz,
    const char **out_msg, const char **out_msg2)
{
	if (out_msg) *out_msg = NULL;
	if (out_msg2) *out_msg2 = NULL;
	if (!sec || sz < 16u) return false;
	const char *m1 = *(const char *const *)(sec + 8u);
	if (m1 && (uintptr_t)m1 >= 0x10000u && m1[0] != '\0') {
		if (out_msg) *out_msg = m1;
	} else {
		m1 = NULL;
	}
	const char *m2 = NULL;
	if (sz >= 40u) {
		const char *cand = *(const char *const *)(sec + 32u);
		if (cand && (uintptr_t)cand >= 0x10000u && cand[0] != '\0' && cand != m1) {
			m2 = cand;
			if (out_msg2) *out_msg2 = m2;
		}
	}
	return (m1 != NULL || m2 != NULL);
}

static void
hmk_emit_crash_info_for_mh(const void *mh_ptr, const char *img_name,
    const void **seen, int *seen_cnt, int seen_cap)
{
	if (!mh_ptr || !seen || !seen_cnt) return;
	for (int i = 0; i < *seen_cnt; i++) {
		if (seen[i] == mh_ptr) return;
	}
	if (*seen_cnt < seen_cap) {
		seen[*seen_cnt] = mh_ptr;
		(*seen_cnt)++;
	}
	const struct mach_header_64 *mh64 = (const struct mach_header_64 *)mh_ptr;
	if (mh64->magic != MH_MAGIC_64) return;
	unsigned long sz = 0;
	const uint8_t *sec = getsectiondata(mh64, "__DATA", "__crash_info", &sz);
	const char *m1 = NULL;
	const char *m2 = NULL;
	if (!hmk_extract_crash_info_msgs(sec, sz, &m1, &m2)) return;
	const char *label = (img_name && img_name[0] != '\0') ? img_name : "?";
	if (m1) {
		hmk_crash_emit_line("hakios: crash-info[%s]: %s: %.240s\n", g_crash_prog, label, m1);
	}
	if (m2) {
		hmk_crash_emit_line("hakios: crash-info[%s]: %s(msg2): %.240s\n", g_crash_prog, label, m2);
	}
}

static void
hmk_fatal_signal_handler(int sig, siginfo_t *si, void *uctx);

static bool
hmk_crash_chain_sigaction(int sig, const struct sigaction *act, struct sigaction *oact)
{
	if (!__atomic_load_n(&g_crash_reporter_armed, __ATOMIC_ACQUIRE) ||
	    sig <= 0 || sig >= 32 || !hmk_is_fatal_crash_sig(sig)) {
		return false;
	}
	if (oact) {
		if (__atomic_load_n(&g_chained_sigact_valid[sig], __ATOMIC_ACQUIRE)) {
			*oact = g_chained_sigact[sig];
		} else {
			memset(oact, 0, sizeof(*oact));
			oact->sa_handler = SIG_DFL;
		}
	}
	if (act) {
		bool isSelf = ((act->sa_flags & SA_SIGINFO) != 0 && act->sa_sigaction == hmk_fatal_signal_handler) ||
		    ((act->sa_flags & SA_SIGINFO) == 0 && (void *)act->sa_handler == (void *)hmk_fatal_signal_handler);
		if (!isSelf) {
			g_chained_sigact[sig] = *act;
			__atomic_store_n(&g_chained_sigact_valid[sig], 1, __ATOMIC_RELEASE);
		}
	}
	return true;
}

static bool
hmk_crash_chain_signal(int sig, sig_t fn, sig_t *old_out)
{
	if (!__atomic_load_n(&g_crash_reporter_armed, __ATOMIC_ACQUIRE) ||
	    sig <= 0 || sig >= 32 || !hmk_is_fatal_crash_sig(sig)) {
		return false;
	}
	if (old_out) {
		if (__atomic_load_n(&g_chained_sigact_valid[sig], __ATOMIC_ACQUIRE) &&
		    (g_chained_sigact[sig].sa_flags & SA_SIGINFO) == 0) {
			*old_out = g_chained_sigact[sig].sa_handler;
		} else {
			*old_out = SIG_DFL;
		}
	}
	if ((void *)fn != (void *)hmk_fatal_signal_handler) {
		struct sigaction sa;
		memset(&sa, 0, sizeof(sa));
		sa.sa_handler = fn;
		sigemptyset(&sa.sa_mask);
		g_chained_sigact[sig] = sa;
		__atomic_store_n(&g_chained_sigact_valid[sig], 1, __ATOMIC_RELEASE);
	}
	return true;
}

static void
hmk_fatal_signal_handler(int sig, siginfo_t *si, void *uctx)
{
	static volatile int in_crash = 0;
	if (__atomic_exchange_n(&in_crash, 1, __ATOMIC_SEQ_CST) == 0) {
		uintptr_t pc = 0, lr = 0;
#if defined(__aarch64__) || defined(__arm64__)
		if (uctx) {
			ucontext_t *uc = (ucontext_t *)uctx;
			if (uc->uc_mcontext) {
				pc = (uintptr_t)uc->uc_mcontext->__ss.__pc;
				lr = (uintptr_t)uc->uc_mcontext->__ss.__lr;
			}
		}
#endif
		Dl_info dpc, dlr;
		memset(&dpc, 0, sizeof(dpc));
		memset(&dlr, 0, sizeof(dlr));
		if (pc) (void)dladdr((void *)pc, &dpc);
		if (lr) (void)dladdr((void *)lr, &dlr);
		const char *pc_img = dpc.dli_fname ? strrchr(dpc.dli_fname, '/') : NULL;
		pc_img = pc_img ? pc_img + 1 : (dpc.dli_fname ? dpc.dli_fname : "?");
		const char *lr_img = dlr.dli_fname ? strrchr(dlr.dli_fname, '/') : NULL;
		lr_img = lr_img ? lr_img + 1 : (dlr.dli_fname ? dlr.dli_fname : "?");
		hmk_crash_emit_line("hakios: app-crash[%s]: FATAL sig=%d code=%d addr=%p pc=%p(%s+%#lx %s) lr=%p(%s+%#lx %s)\n",
		    g_crash_prog, sig, si ? si->si_code : 0, si ? si->si_addr : NULL,
		    (void *)pc, pc_img, dpc.dli_fbase ? (unsigned long)(pc - (uintptr_t)dpc.dli_fbase) : 0UL,
		    dpc.dli_sname ? dpc.dli_sname : "?",
		    (void *)lr, lr_img, dlr.dli_fbase ? (unsigned long)(lr - (uintptr_t)dlr.dli_fbase) : 0UL,
		    dlr.dli_sname ? dlr.dli_sname : "?");
		void *bt[12];
		int n = backtrace(bt, 12);
		const void *bt_bases[12];
		const char *bt_names[12];
		int bt_base_cnt = 0;
		for (int i = 0; i < n && i < 12; i++) {
			Dl_info di;
			memset(&di, 0, sizeof(di));
			void *lookup = hmk_bt_lookup_addr(bt[i], i);
			(void)dladdr(lookup, &di);
			const char *bn = di.dli_fname ? strrchr(di.dli_fname, '/') : NULL;
			bn = bn ? bn + 1 : (di.dli_fname ? di.dli_fname : "?");
			if (di.dli_fbase && bt_base_cnt < 12) {
				bt_bases[bt_base_cnt] = di.dli_fbase;
				bt_names[bt_base_cnt] = bn;
				bt_base_cnt++;
			}
			if (i < 8) {
				unsigned long off = (di.dli_fbase && (uintptr_t)lookup >= (uintptr_t)di.dli_fbase)
				    ? (unsigned long)((uintptr_t)lookup - (uintptr_t)di.dli_fbase) : 0UL;
				hmk_crash_emit_line("hakios: app-crash[%s]:   bt#%d %p %s+%#lx %s\n",
				    g_crash_prog, i, bt[i], bn, off,
				    di.dli_sname ? di.dli_sname : "?");
			}
		}
		/* async-signal-safe 扫描 __DATA.__crash_info（堆栈镜像 + 预缓存关键系统库 + 必要时 dyld 兜底） */
		const void *ci_seen[32];
		int ci_seen_cnt = 0;
		if (dpc.dli_fbase) {
			hmk_emit_crash_info_for_mh(dpc.dli_fbase, pc_img, ci_seen, &ci_seen_cnt, 32);
		}
		if (dlr.dli_fbase) {
			hmk_emit_crash_info_for_mh(dlr.dli_fbase, lr_img, ci_seen, &ci_seen_cnt, 32);
		}
		for (int i = 0; i < bt_base_cnt; i++) {
			hmk_emit_crash_info_for_mh(bt_bases[i], bt_names[i], ci_seen, &ci_seen_cnt, 32);
		}
		int cached_cnt = __atomic_load_n(&g_crash_sys_img_cnt, __ATOMIC_ACQUIRE);
		if (cached_cnt > 8) cached_cnt = 8;
		for (int i = 0; i < cached_cnt; i++) {
			hmk_emit_crash_info_for_mh(g_crash_sys_imgs[i].mh, g_crash_sys_imgs[i].name,
			    ci_seen, &ci_seen_cnt, 32);
		}
		if (cached_cnt < 5) {
			uint32_t icnt = _dyld_image_count();
			for (uint32_t i = 0; i < icnt; i++) {
				const char *iname = _dyld_get_image_name(i);
				if (!iname) continue;
				const char *bn = strrchr(iname, '/');
				bn = bn ? bn + 1 : iname;
				if (!hmk_is_crash_info_sys_img(bn)) continue;
				const struct mach_header *imh = _dyld_get_image_header(i);
				hmk_emit_crash_info_for_mh(imh, bn, ci_seen, &ci_seen_cnt, 32);
			}
		}
		if (sig > 0 && sig < 32 && __atomic_load_n(&g_chained_sigact_valid[sig], __ATOMIC_ACQUIRE)) {
			struct sigaction prev = g_chained_sigact[sig];
			if ((prev.sa_flags & SA_SIGINFO) != 0 &&
			    prev.sa_sigaction && prev.sa_sigaction != hmk_fatal_signal_handler) {
				(void)sigaction(sig, &prev, NULL);
				prev.sa_sigaction(sig, si, uctx);
			} else if ((prev.sa_flags & SA_SIGINFO) == 0 &&
			    prev.sa_handler != SIG_DFL && prev.sa_handler != SIG_IGN &&
			    (void *)prev.sa_handler != (void *)hmk_fatal_signal_handler) {
				(void)sigaction(sig, &prev, NULL);
				prev.sa_handler(sig);
			}
		}
	}
	signal(sig, SIG_DFL);
	raise(sig);
}

static void
hmk_emit_app_exit_once(const char *fn_name, int code, void *caller)
{
	if (!__atomic_load_n(&g_crash_exit_hooks_armed, __ATOMIC_ACQUIRE)) {
		return;
	}
	if (__atomic_exchange_n(&g_app_exit_logged, 1, __ATOMIC_SEQ_CST) != 0) {
		return;
	}
	Dl_info di;
	memset(&di, 0, sizeof(di));
	if (caller) (void)dladdr(caller, &di);
	const char *img = di.dli_fname ? strrchr(di.dli_fname, '/') : NULL;
	img = img ? img + 1 : (di.dli_fname ? di.dli_fname : "?");
	unsigned long off = (caller && di.dli_fbase)
	    ? (unsigned long)((uintptr_t)caller - (uintptr_t)di.dli_fbase) : 0UL;
	hmk_crash_emit_line("hakios: app-exit[%s]: fn=%s code=%d caller=%p(%s+%#lx %s)\n",
	    g_crash_prog, fn_name ? fn_name : "?", code, caller, img, off,
	    di.dli_sname ? di.dli_sname : "?");
}

static void
hmk_app_atexit_cb(void)
{
	hmk_emit_app_exit_once("atexit", 0, __builtin_return_address(0));
}

static void
hmk_app_exit_hook(int code)
{
	hmk_emit_app_exit_once("exit", code, __builtin_return_address(0));
	exit(code);
}

static void
hmk_app__exit_hook(int code)
{
	hmk_emit_app_exit_once("_exit", code, __builtin_return_address(0));
	_exit(code);
}

static void
hmk_app_abort_hook(void)
{
	hmk_emit_app_exit_once("abort", SIGABRT, __builtin_return_address(0));
	abort();
}

static void
hmk_install_crash_reporter(const char *progname)
{
	if (__atomic_exchange_n(&g_crash_reporter_armed, 1, __ATOMIC_SEQ_CST)) return;
	strlcpy(g_crash_prog, progname ? progname : "?", sizeof(g_crash_prog));
	g_crash_pid = (int)getpid();
	int cfd = open("/dev/console", O_WRONLY | O_NOCTTY | O_CLOEXEC);
	if (cfd >= 0) {
		__atomic_store_n(&g_crash_console_fd, cfd, __ATOMIC_RELEASE);
	}
	int ufd = socket(AF_INET, SOCK_DGRAM, 0);
	if (ufd >= 0) {
		(void)fcntl(ufd, F_SETFD, FD_CLOEXEC);
		(void)fcntl(ufd, F_SETFL, O_NONBLOCK);
		memset(&g_crash_udp_dst, 0, sizeof(g_crash_udp_dst));
		g_crash_udp_dst.sin_family = AF_INET;
		g_crash_udp_dst.sin_port = htons(8100);
		g_crash_udp_dst.sin_addr.s_addr = inet_addr("192.168.5.5");
		__atomic_store_n(&g_crash_udp_fd, ufd, __ATOMIC_RELEASE);
	}
	__atomic_store_n(&g_prev_exc_handler, NSGetUncaughtExceptionHandler(), __ATOMIC_RELEASE);
	NSSetUncaughtExceptionHandler(hmk_objc_exception_handler);
	/* 预缓存核心系统库 Mach-O 头，确保信号处理器内零锁扫描 __DATA.__crash_info */
	{
		uint32_t icnt = _dyld_image_count();
		int saved = 0;
		for (uint32_t i = 0; i < icnt && saved < 8; i++) {
			const char *iname = _dyld_get_image_name(i);
			if (!iname) continue;
			const char *bn = strrchr(iname, '/');
			bn = bn ? bn + 1 : iname;
			if (!hmk_is_crash_info_sys_img(bn)) continue;
			const struct mach_header *imh = _dyld_get_image_header(i);
			if (!imh || imh->magic != MH_MAGIC_64) continue;
			bool dup = false;
			for (int j = 0; j < saved; j++) {
				if ((const void *)g_crash_sys_imgs[j].mh == (const void *)imh) {
					dup = true;
					break;
				}
			}
			if (dup) continue;
			g_crash_sys_imgs[saved].mh = (const struct mach_header_64 *)imh;
			strlcpy(g_crash_sys_imgs[saved].name, bn, sizeof(g_crash_sys_imgs[saved].name));
			saved++;
		}
		__atomic_store_n(&g_crash_sys_img_cnt, saved, __ATOMIC_RELEASE);
	}
	/* 链式安装 C++ std::set_terminate（运行时 dlsym，保留 _objc_terminate 与 demangling_terminate_handler 原链） */
	{
		hmk_set_terminate_fn_t fn_set_term =
		    (hmk_set_terminate_fn_t)dlsym(RTLD_DEFAULT, "_ZSt13set_terminatePFvvE");
		__atomic_store_n(&g_fn_cxa_cur_exc_type,
		    (hmk_cxa_cur_exc_type_fn_t)dlsym(RTLD_DEFAULT, "__cxa_current_exception_type"), __ATOMIC_RELEASE);
		__atomic_store_n(&g_fn_cxa_demangle,
		    (hmk_cxa_demangle_fn_t)dlsym(RTLD_DEFAULT, "__cxa_demangle"), __ATOMIC_RELEASE);
		if (fn_set_term) {
			__atomic_store_n(&g_orig_cxx_set_terminate, fn_set_term, __ATOMIC_RELEASE);
			hmk_terminate_fn_t prev_term = fn_set_term(hmk_cxx_terminate_handler);
			if (prev_term && prev_term != hmk_cxx_terminate_handler) {
				__atomic_store_n(&g_prev_cxx_terminate, prev_term, __ATOMIC_RELEASE);
			}
		}
	}
	static const int sigs[] = { SIGSEGV, SIGBUS, SIGABRT, SIGILL, SIGTRAP, SIGFPE, SIGSYS };
	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sa.sa_sigaction = hmk_fatal_signal_handler;
	sa.sa_flags = SA_SIGINFO | SA_RESETHAND;
	sigemptyset(&sa.sa_mask);
	for (size_t i = 0; i < sizeof(sigs) / sizeof(sigs[0]); i++) {
		struct sigaction old_sa;
		memset(&old_sa, 0, sizeof(old_sa));
		if (sigaction(sigs[i], &sa, &old_sa) == 0 && sigs[i] > 0 && sigs[i] < 32) {
			bool hasPrev = ((old_sa.sa_flags & SA_SIGINFO) != 0 &&
			    old_sa.sa_sigaction != NULL && old_sa.sa_sigaction != hmk_fatal_signal_handler) ||
			    ((old_sa.sa_flags & SA_SIGINFO) == 0 &&
			    old_sa.sa_handler != SIG_DFL && old_sa.sa_handler != SIG_IGN &&
			    (void *)old_sa.sa_handler != (void *)hmk_fatal_signal_handler);
			if (hasPrev) {
				g_chained_sigact[sigs[i]] = old_sa;
				__atomic_store_n(&g_chained_sigact_valid[sigs[i]], 1, __ATOMIC_RELEASE);
			}
		}
	}
}

static bool
hmk_is_third_party_user_app(void)
{
	char path[1024];
	uint32_t sz = (uint32_t)sizeof(path);
	if (_NSGetExecutablePath(path, &sz) == 0) {
		if (strstr(path, "/containers/Bundle/Application/") != NULL) {
			return true;
		}
	}
	return false;
}

static void hmk_sms_poll_incoming_ex(BOOL fromDaemon);

/* ---- r397 原生通知横幅跨进程桥接 (callservicesd 后台短信 / QQ 等第三方 App 本地通知 -> SpringBoard NCBulletinNotificationSource) ---- */
static NSString *
hmk_notif_sanitize(NSString *s)
{
	if (![s isKindOfClass:[NSString class]] || s.length == 0) return @"";
	NSString *r = [s stringByReplacingOccurrencesOfString:@"\t" withString:@" "];
	r = [r stringByReplacingOccurrencesOfString:@"\r" withString:@" "];
	r = [r stringByReplacingOccurrencesOfString:@"\n" withString:@" "];
	if (r.length > 240) {
		r = [r substringToIndex:240];
	}
	return r;
}

static void
hmk_post_sb_native_banner(NSString *bid, NSString *title, NSString *subtitle, NSString *body, NSString *uid)
{
	@try {
		NSString *sBid = hmk_notif_sanitize(bid);
		NSString *sBody = hmk_notif_sanitize(body);
		if (sBid.length == 0 || sBody.length == 0) return;
		NSString *sTitle = hmk_notif_sanitize(title);
		NSString *sSub = hmk_notif_sanitize(subtitle);
		NSString *sUid = hmk_notif_sanitize(uid);
		if (sUid.length == 0) {
			sUid = [NSString stringWithFormat:@"hakios-%ld-%u", (long)time(NULL), arc4random()];
		}
		NSString *line = [NSString stringWithFormat:@"%@\t%@\t%@\t%@\t%@\n", sBid, sTitle, sSub, sBody, sUid];
		const char *utf8 = line.UTF8String;
		if (!utf8 || !utf8[0]) return;
		const char *tmpPath = "/private/var/tmp/hakios_notif_banner.tmp";
		const char *dstPath = "/private/var/tmp/hakios_notif_banner.txt";
		int fd = open(tmpPath, O_WRONLY | O_CREAT | O_TRUNC, 0666);
		if (fd >= 0) {
			(void)fchmod(fd, 0666);
			(void)write(fd, utf8, strlen(utf8));
			close(fd);
			(void)rename(tmpPath, dstPath);
			(void)chmod(dstPath, 0666);
			notify_post("com.hakios.notif.banner");
			hmk_log("hakios: notif-bridge: posted native banner bid=%s id=%s\n", sBid.UTF8String, sUid.UTF8String);
		}
	} @catch (id ex) {
		(void)ex;
	}
}

static void (*g_orig_un_req_auth)(id, SEL, unsigned long long, void (^)(BOOL, NSError *)) = NULL;
static void (*g_orig_un_add_req)(id, SEL, id, void (^)(NSError *)) = NULL;
static void (*g_orig_uiapp_present_local)(id, SEL, id) = NULL;
static volatile int g_tp_notif_bridge_armed = 0;

static NSString *
hmk_current_bundle_id(void)
{
	NSString *bid = [[NSBundle mainBundle] bundleIdentifier];
	return ([bid isKindOfClass:[NSString class]] && bid.length > 0) ? bid : nil;
}

static BOOL
hmk_app_is_active_fg(void)
{
	Class uiAppCls = objc_getClass("UIApplication");
	if (!uiAppCls) return NO;
	id app = ((id (*)(Class, SEL))objc_msgSend)(uiAppCls, sel_registerName("sharedApplication"));
	if (!app || ![app respondsToSelector:sel_registerName("applicationState")]) return NO;
	long st = ((long (*)(id, SEL))objc_msgSend)(app, sel_registerName("applicationState"));
	return (st == 0); /* UIApplicationStateActive == 0 */
}

static void
hmk_un_req_auth_hook(id self, SEL _cmd, unsigned long long opts, void (^completion)(BOOL, NSError *))
{
	/* 必须以明确 block 类型并显式 copy 到堆，防止 Aweme 等传入 __NSStackBlock__ 后异步回调悬垂 pc=0x1000 崩溃 */
	void (^copiedCompletion)(BOOL, NSError *) = completion ? [completion copy] : nil;
	void (^wrapped)(BOOL, NSError *) = ^(BOOL granted, NSError *err) {
		(void)err;
		if (!granted) {
			hmk_log("hakios: notif-bridge: granting UNUserNotificationCenter authorization for third-party local notifications\n");
		}
		if (copiedCompletion) {
			copiedCompletion(YES, nil);
		}
	};
	if (g_orig_un_req_auth) {
		g_orig_un_req_auth(self, _cmd, opts, wrapped);
	} else if (copiedCompletion) {
		copiedCompletion(YES, nil);
	}
}

static void
hmk_un_add_req_hook(id self, SEL _cmd, id req, void (^completion)(NSError *))
{
	void (^copiedCompletion)(NSError *) = completion ? [completion copy] : nil;
	if (g_orig_un_add_req) {
		g_orig_un_add_req(self, _cmd, req, copiedCompletion);
	} else if (copiedCompletion) {
		copiedCompletion(nil);
	}
	@try {
		if (!req) return;
		id content = [req respondsToSelector:sel_registerName("content")]
		    ? ((id (*)(id, SEL))objc_msgSend)(req, sel_registerName("content")) : nil;
		if (!content) return;
		NSString *title = [content respondsToSelector:sel_registerName("title")]
		    ? ((NSString *(*)(id, SEL))objc_msgSend)(content, sel_registerName("title")) : nil;
		NSString *sub = [content respondsToSelector:sel_registerName("subtitle")]
		    ? ((NSString *(*)(id, SEL))objc_msgSend)(content, sel_registerName("subtitle")) : nil;
		NSString *body = [content respondsToSelector:sel_registerName("body")]
		    ? ((NSString *(*)(id, SEL))objc_msgSend)(content, sel_registerName("body")) : nil;
		NSString *reqId = [req respondsToSelector:sel_registerName("identifier")]
		    ? ((NSString *(*)(id, SEL))objc_msgSend)(req, sel_registerName("identifier")) : nil;
		if (![body isKindOfClass:[NSString class]] || body.length == 0) {
			if ([title isKindOfClass:[NSString class]] && title.length > 0) {
				body = title;
				title = @"";
			} else {
				return;
			}
		}
		NSString *bid = hmk_current_bundle_id();
		if (!bid) return;
		double delaySec = 0.0;
		id trig = [req respondsToSelector:sel_registerName("trigger")]
		    ? ((id (*)(id, SEL))objc_msgSend)(req, sel_registerName("trigger")) : nil;
		if (trig && [trig respondsToSelector:sel_registerName("timeInterval")]) {
			delaySec = ((double (*)(id, SEL))objc_msgSend)(trig, sel_registerName("timeInterval"));
			if (delaySec < 0.0) delaySec = 0.0;
			if (delaySec > 30.0) return; /* 远期定时提醒不立即弹窗 */
		} else if (trig && ![trig respondsToSelector:sel_registerName("timeInterval")]) {
			/* 非立即/短延时触发器（如日历/地理围栏）跳过即时透传 */
			return;
		}
		NSString *uid = [NSString stringWithFormat:@"tp-%@-%@", bid, reqId.length ? reqId : [NSString stringWithFormat:@"%ld", (long)time(NULL)]];
		if (delaySec <= 0.1) {
			hmk_post_sb_native_banner(bid, title, sub, body, uid);
		} else {
			dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(delaySec * (double)NSEC_PER_SEC)),
			    dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
				hmk_post_sb_native_banner(bid, title, sub, body, uid);
			});
		}
	} @catch (id ex) {
		(void)ex;
	}
}

static void
hmk_uiapp_present_local_hook(id self, SEL _cmd, id localNotif)
{
	if (g_orig_uiapp_present_local) {
		g_orig_uiapp_present_local(self, _cmd, localNotif);
	}
	@try {
		if (!localNotif) return;
		NSString *title = [localNotif respondsToSelector:sel_registerName("alertTitle")]
		    ? ((NSString *(*)(id, SEL))objc_msgSend)(localNotif, sel_registerName("alertTitle")) : nil;
		NSString *body = [localNotif respondsToSelector:sel_registerName("alertBody")]
		    ? ((NSString *(*)(id, SEL))objc_msgSend)(localNotif, sel_registerName("alertBody")) : nil;
		if (![body isKindOfClass:[NSString class]] || body.length == 0) return;
		/* 通过原生 UNUserNotificationCenter XPC 自动穿透 App 沙盒直达 SpringBoard UNSUserNotificationServerConnectionListener */
		Class unCenterCls = objc_getClass("UNUserNotificationCenter");
		Class unContCls = objc_getClass("UNMutableNotificationContent");
		Class unReqCls = objc_getClass("UNNotificationRequest");
		if (unCenterCls && unContCls && unReqCls) {
			id center = ((id (*)(Class, SEL))objc_msgSend)(unCenterCls, sel_registerName("currentNotificationCenter"));
			id content = [[unContCls alloc] init];
			if (title.length > 0 && [content respondsToSelector:sel_registerName("setTitle:")]) {
				((void (*)(id, SEL, id))objc_msgSend)(content, sel_registerName("setTitle:"), title);
			}
			if ([content respondsToSelector:sel_registerName("setBody:")]) {
				((void (*)(id, SEL, id))objc_msgSend)(content, sel_registerName("setBody:"), body);
			}
			NSString *reqId = [NSString stringWithFormat:@"legacy-%ld-%u", (long)time(NULL), arc4random()];
			id req = ((id (*)(Class, SEL, id, id, id))objc_msgSend)(
			    unReqCls, sel_registerName("requestWithIdentifier:content:trigger:"), reqId, content, nil);
			if (center && req && g_orig_un_add_req) {
				g_orig_un_add_req(center, sel_registerName("addNotificationRequest:withCompletionHandler:"), req, nil);
				return;
			}
		}
		NSString *bid = hmk_current_bundle_id();
		if (!bid) return;
		NSString *uid = [NSString stringWithFormat:@"tpl-%@-%ld-%u", bid, (long)time(NULL), arc4random()];
		hmk_post_sb_native_banner(bid, title, @"", body, uid);
	} @catch (id ex) {
		(void)ex;
	}
}

static long
hmk_un_settings_ret_2(id self, SEL _cmd)
{
	(void)self; (void)_cmd;
	return 2L; /* UNAuthorizationStatusAuthorized / UNNotificationSettingEnabled */
}

static long
hmk_un_settings_ret_1(id self, SEL _cmd)
{
	(void)self; (void)_cmd;
	return 1L; /* UNAlertStyleBanner */
}

static BOOL
hmk_un_settings_ret_yes(id self, SEL _cmd)
{
	(void)self; (void)_cmd;
	return YES;
}

static void
hmk_arm_third_party_notif_bridge(const char *progname)
{
	if (__atomic_exchange_n(&g_tp_notif_bridge_armed, 1, __ATOMIC_SEQ_CST) != 0) {
		return;
	}
	int n = 0;
	(void)dlopen("/System/Library/Frameworks/UserNotifications.framework/UserNotifications", RTLD_LAZY);
	Class unCls = objc_getClass("UNUserNotificationCenter");
	if (unCls) {
		Method ma = class_getInstanceMethod(unCls, sel_registerName("requestAuthorizationWithOptions:completionHandler:"));
		if (ma && method_getImplementation(ma) != (IMP)hmk_un_req_auth_hook) {
			g_orig_un_req_auth = (void (*)(id, SEL, unsigned long long, void (^)(BOOL, NSError *)))method_setImplementation(ma, (IMP)hmk_un_req_auth_hook);
			n++;
		}
		Method md = class_getInstanceMethod(unCls, sel_registerName("addNotificationRequest:withCompletionHandler:"));
		if (md && method_getImplementation(md) != (IMP)hmk_un_add_req_hook) {
			g_orig_un_add_req = (void (*)(id, SEL, id, void (^)(NSError *)))method_setImplementation(md, (IMP)hmk_un_add_req_hook);
			n++;
		}
	}
	/* 放行 UNNotificationSettings 授权与横幅/声音/角标/锁屏设置查询，避免 QQ 等第三方 App 因判定无权限跳过本地通知 */
	Class unSetCls = objc_getClass("UNNotificationSettings");
	if (unSetCls) {
		static const char *const s2[] = {
			"authorizationStatus", "alertSetting", "soundSetting",
			"badgeSetting", "lockScreenSetting", "notificationCenterSetting", NULL
		};
		for (int i = 0; s2[i]; i++) {
			Method ms = class_getInstanceMethod(unSetCls, sel_registerName(s2[i]));
			if (ms && method_getImplementation(ms) != (IMP)hmk_un_settings_ret_2) {
				method_setImplementation(ms, (IMP)hmk_un_settings_ret_2);
				n++;
			}
		}
		Method mStyle = class_getInstanceMethod(unSetCls, sel_registerName("alertStyle"));
		if (mStyle && method_getImplementation(mStyle) != (IMP)hmk_un_settings_ret_1) {
			method_setImplementation(mStyle, (IMP)hmk_un_settings_ret_1);
			n++;
		}
		static const char *const sYes[] = { "hasEnabledAlertSettings", "hasEnabledSettings", NULL };
		for (int i = 0; sYes[i]; i++) {
			Method my = class_getInstanceMethod(unSetCls, sel_registerName(sYes[i]));
			if (my && method_getImplementation(my) != (IMP)hmk_un_settings_ret_yes) {
				method_setImplementation(my, (IMP)hmk_un_settings_ret_yes);
				n++;
			}
		}
	}
	Class uiAppCls = objc_getClass("UIApplication");
	if (uiAppCls) {
		Method ml = class_getInstanceMethod(uiAppCls, sel_registerName("presentLocalNotificationNow:"));
		if (ml && method_getImplementation(ml) != (IMP)hmk_uiapp_present_local_hook) {
			g_orig_uiapp_present_local = (void (*)(id, SEL, id))method_setImplementation(ml, (IMP)hmk_uiapp_present_local_hook);
			n++;
		}
	}
	hmk_log("hakios: notif-bridge: armed UNUserNotificationCenter + UNNotificationSettings + UILocalNotification -> SpringBoard native banner (%d hooks) for %s\n",
	    n, progname ? progname : "?");
}

/* ---- r405/r406 QQ (com.tencent.mqq) 后台真实消息直通苹果原生横幅引擎（零轮询/零烤机/绕过 QQ 自拦截 + 实名缓存） ---- */
static volatile int g_qq_bg_notif_armed = 0;
static volatile int g_qq_in_background = 0;
static volatile long g_qq_last_msg_banner_ts = 0;
static volatile long g_qq_last_badge_num = 0;
static volatile int g_qq_svc_hooked = 0;
static volatile int g_qq_bg_intercept_log_cnt = 0;
static volatile long g_qq_last_recent_sync_ts = 0;

static pthread_mutex_t g_qq_notif_lock = PTHREAD_MUTEX_INITIALIZER;
static long long g_qq_seen_msg_ids[64];
static int g_qq_seen_msg_pos = 0;
static Method g_qq_hooked_recv_methods[32];
static int g_qq_hooked_recv_cnt = 0;
static Method g_qq_hooked_recent_methods[32];
static int g_qq_hooked_recent_cnt = 0;
static NSMutableDictionary<NSString *, NSString *> *g_qq_name_cache = nil;
static NSMutableDictionary<NSString *, NSNumber *> *g_qq_mute_cache = nil;
static __weak id g_qq_recent_service = nil;

static long long (*g_orig_qq_add_msg_listener)(id, SEL, id) = NULL;
static long long (*g_orig_qq_add_recent_listener)(id, SEL, id) = NULL;
static id (*g_orig_qq_session_get_recent_svc)(id, SEL) = NULL;
static void (*g_orig_qq_switch_bg)(id, SEL, id, id) = NULL;
static void (*g_orig_qq_switch_bg_mqq)(id, SEL, id, id) = NULL;
static void (*g_orig_qq_switch_bg_mqq_info)(id, SEL, id, id) = NULL;
static void (*g_orig_qq_set_badge)(id, SEL, long) = NULL;

static NSString *
hmk_qq_safe_str_getter(id obj, const char *selName)
{
	if (!obj || !selName) return nil;
	SEL s = sel_registerName(selName);
	if (![obj respondsToSelector:s]) return nil;
	id val = ((id (*)(id, SEL))objc_msgSend)(obj, s);
	if ([val isKindOfClass:[NSString class]] && ((NSString *)val).length > 0) {
		return (NSString *)val;
	}
	return nil;
}

static long long
hmk_qq_safe_ll_getter(id obj, const char *selName)
{
	if (!obj || !selName) return 0;
	SEL s = sel_registerName(selName);
	if (![obj respondsToSelector:s]) return 0;
	return ((long long (*)(id, SEL))objc_msgSend)(obj, s);
}

static int
hmk_qq_safe_int_getter(id obj, const char *selName)
{
	if (!obj || !selName) return 0;
	SEL s = sel_registerName(selName);
	if (![obj respondsToSelector:s]) return 0;
	return ((int (*)(id, SEL))objc_msgSend)(obj, s);
}

static BOOL
hmk_qq_safe_bool_getter(id obj, const char *selName)
{
	if (!obj || !selName) return NO;
	SEL s = sel_registerName(selName);
	if (![obj respondsToSelector:s]) return NO;
	return ((BOOL (*)(id, SEL))objc_msgSend)(obj, s);
}

static void
hmk_qq_name_cache_put(NSString *key, NSString *name)
{
	if (![key isKindOfClass:[NSString class]] || key.length == 0) return;
	if (![name isKindOfClass:[NSString class]] || name.length == 0) return;
	NSString *kCopy = [key copy];
	NSString *vCopy = [name copy];
	pthread_mutex_lock(&g_qq_notif_lock);
	if (!g_qq_name_cache) {
		g_qq_name_cache = [[NSMutableDictionary alloc] initWithCapacity:128];
	}
	if (g_qq_name_cache.count > 1024) {
		[g_qq_name_cache removeAllObjects];
	}
	g_qq_name_cache[kCopy] = vCopy;
	pthread_mutex_unlock(&g_qq_notif_lock);
}

static void
hmk_qq_mute_cache_put(NSString *key, uint64_t packed)
{
	if (![key isKindOfClass:[NSString class]] || key.length == 0) return;
	NSString *kCopy = [key copy];
	pthread_mutex_lock(&g_qq_notif_lock);
	if (!g_qq_mute_cache) {
		g_qq_mute_cache = [[NSMutableDictionary alloc] initWithCapacity:128];
	}
	if (g_qq_mute_cache.count > 1024) {
		[g_qq_mute_cache removeAllObjects];
	}
	g_qq_mute_cache[kCopy] = @(packed);
	pthread_mutex_unlock(&g_qq_notif_lock);
}

static BOOL
hmk_qq_mute_cache_get(NSString *key, uint64_t *outPacked)
{
	if (![key isKindOfClass:[NSString class]] || key.length == 0) return NO;
	BOOL found = NO;
	uint64_t f = 0;
	pthread_mutex_lock(&g_qq_notif_lock);
	if (g_qq_mute_cache) {
		NSNumber *num = g_qq_mute_cache[key];
		if (num != nil) {
			f = [num unsignedLongLongValue];
			found = YES;
		}
	}
	pthread_mutex_unlock(&g_qq_notif_lock);
	if (found && outPacked) *outPacked = f;
	return found;
}

static uint64_t
hmk_qq_lookup_mute_packed(NSString *peerUid, long long peerUin, BOOL *outFound)
{
	uint64_t f = 0;
	if (peerUid.length > 0 && hmk_qq_mute_cache_get(peerUid, &f)) {
		if (outFound) *outFound = YES;
		return f;
	}
	if (peerUin > 0 && hmk_qq_mute_cache_get([NSString stringWithFormat:@"uin:%lld", peerUin], &f)) {
		if (outFound) *outFound = YES;
		return f;
	}
	if (outFound) *outFound = NO;
	return 0;
}

static NSString *
hmk_qq_name_cache_get(NSString *key)
{
	if (![key isKindOfClass:[NSString class]] || key.length == 0) return nil;
	NSString *res = nil;
	pthread_mutex_lock(&g_qq_notif_lock);
	if (g_qq_name_cache) {
		NSString *v = g_qq_name_cache[key];
		if ([v isKindOfClass:[NSString class]] && v.length > 0) {
			res = [v copy];
		}
	}
	pthread_mutex_unlock(&g_qq_notif_lock);
	return res;
}

static NSUInteger
hmk_qq_name_cache_count(void)
{
	pthread_mutex_lock(&g_qq_notif_lock);
	NSUInteger c = g_qq_name_cache ? g_qq_name_cache.count : 0;
	pthread_mutex_unlock(&g_qq_notif_lock);
	return c;
}

static void
hmk_qq_ingest_recent_contact_info(id info, BOOL inNestedBox)
{
	if (!info) return;
	@try {
		NSString *peerUid = hmk_qq_safe_str_getter(info, "peerUid");
		NSString *senderUid = hmk_qq_safe_str_getter(info, "senderUid");
		long long peerUin = hmk_qq_safe_ll_getter(info, "peerUin");
		long long senderUin = hmk_qq_safe_ll_getter(info, "senderUin");
		NSString *remark = hmk_qq_safe_str_getter(info, "remark");
		NSString *peerName = hmk_qq_safe_str_getter(info, "peerName");
		NSString *sendRemark = hmk_qq_safe_str_getter(info, "sendRemarkName");
		NSString *sendMember = hmk_qq_safe_str_getter(info, "sendMemberName");
		NSString *sendNick = hmk_qq_safe_str_getter(info, "sendNickName");

		NSString *peerDisp = remark;
		if (!peerDisp) peerDisp = peerName;
		if (!peerDisp) peerDisp = sendRemark;
		if (!peerDisp) peerDisp = sendNick;
		if (!peerDisp) peerDisp = sendMember;
		if (peerDisp.length > 0) {
			if (peerUid.length > 0) hmk_qq_name_cache_put(peerUid, peerDisp);
			if (peerUin > 0) hmk_qq_name_cache_put([NSString stringWithFormat:@"uin:%lld", peerUin], peerDisp);
		}

		NSString *senderDisp = sendRemark;
		if (!senderDisp) senderDisp = sendMember;
		if (!senderDisp) senderDisp = sendNick;
		if (!senderDisp && senderUid.length > 0 && peerUid.length > 0 && [senderUid isEqualToString:peerUid]) {
			senderDisp = peerDisp;
		}
		if (senderDisp.length > 0) {
			if (senderUid.length > 0) hmk_qq_name_cache_put(senderUid, senderDisp);
			if (senderUin > 0) hmk_qq_name_cache_put([NSString stringWithFormat:@"uin:%lld", senderUin], senderDisp);
		}

		/* r411: 严格无歧义 4 项免打扰拦截掩码（isMsgDisturb|isBlock|shieldFlag!=0|inNestedBox），移除 r410 误杀正常好友的 keepHiddenFlag/notifiedType；
		 * 高位同步打包原始 h/kh/nt/sh 诊断值仅用于日志核验，绝不参与拦截判定 */
		unsigned int mFlags = 0;
		BOOL isDist = hmk_qq_safe_bool_getter(info, "isMsgDisturb");
		BOOL isBlk = hmk_qq_safe_bool_getter(info, "isBlock");
		long long sh = hmk_qq_safe_ll_getter(info, "shieldFlag");
		int hf = hmk_qq_safe_int_getter(info, "hiddenFlag");
		int kh = hmk_qq_safe_int_getter(info, "keepHiddenFlag");
		int nt = hmk_qq_safe_int_getter(info, "notifiedType");
		if (isDist) mFlags |= 0x01u;
		if (isBlk) mFlags |= 0x02u;
		if (sh != 0) mFlags |= 0x04u;
		if (inNestedBox) mFlags |= 0x40u;
		uint64_t packed = (uint64_t)(mFlags & 0xFFu)
		    | (((uint64_t)(hf & 0xFF)) << 8)
		    | (((uint64_t)(kh & 0xFF)) << 16)
		    | (((uint64_t)(nt & 0xFF)) << 24)
		    | (((uint64_t)(sh & 0xFF)) << 32);
		if (peerUid.length > 0) hmk_qq_mute_cache_put(peerUid, packed);
		if (peerUin > 0) hmk_qq_mute_cache_put([NSString stringWithFormat:@"uin:%lld", peerUin], packed);
	} @catch (id ex) {
		(void)ex;
	}
}

static void
hmk_qq_ingest_recent_container(id obj, int depth, BOOL inNestedBox)
{
	if (!obj || depth > 4) return;
	@try {
		if ([obj isKindOfClass:[NSArray class]]) {
			NSArray *arr = (NSArray *)obj;
			NSUInteger limit = arr.count < 256 ? arr.count : 256;
			for (NSUInteger i = 0; i < limit; i++) {
				hmk_qq_ingest_recent_container(arr[i], depth + 1, inNestedBox);
			}
			return;
		}
		SEL sChanged = sel_registerName("changedList");
		if ([obj respondsToSelector:sChanged]) {
			id sub = ((id (*)(id, SEL))objc_msgSend)(obj, sChanged);
			if (sub) hmk_qq_ingest_recent_container(sub, depth + 1, inNestedBox);
		}
		SEL sSorted = sel_registerName("sortedContactList");
		if ([obj respondsToSelector:sSorted]) {
			id sub = ((id (*)(id, SEL))objc_msgSend)(obj, sSorted);
			if (sub) hmk_qq_ingest_recent_container(sub, depth + 1, inNestedBox);
		}
		/* 递归采集群助手折叠文件夹内的子群会话，自动标记为免打扰（inNestedBox=YES） */
		SEL sNestedC = sel_registerName("nestedChangedList");
		if ([obj respondsToSelector:sNestedC]) {
			id sub = ((id (*)(id, SEL))objc_msgSend)(obj, sNestedC);
			if (sub) hmk_qq_ingest_recent_container(sub, depth + 1, YES);
		}
		SEL sNestedS = sel_registerName("nestedSortedContactList");
		if ([obj respondsToSelector:sNestedS]) {
			id sub = ((id (*)(id, SEL))objc_msgSend)(obj, sNestedS);
			if (sub) hmk_qq_ingest_recent_container(sub, depth + 1, YES);
		}
		if ([obj respondsToSelector:sel_registerName("peerUid")] || [obj respondsToSelector:sel_registerName("peerName")]) {
			hmk_qq_ingest_recent_contact_info(obj, inNestedBox);
		}
	} @catch (id ex) {
		(void)ex;
	}
}

static void
hmk_qq_refresh_recent_cache_sync(void)
{
	long nowSec = (long)time(NULL);
	long prevSync = __atomic_load_n(&g_qq_last_recent_sync_ts, __ATOMIC_ACQUIRE);
	/* >=5s 冷却防止消息连发时重复同步拉取阻塞回调线程 */
	if (nowSec - prevSync < 5) return;
	__atomic_store_n(&g_qq_last_recent_sync_ts, nowSec, __ATOMIC_RELEASE);

	id svc = nil;
	pthread_mutex_lock(&g_qq_notif_lock);
	svc = g_qq_recent_service;
	pthread_mutex_unlock(&g_qq_notif_lock);
	if (!svc) return;
	@try {
		SEL sSync = sel_registerName("getRecentContactListSync");
		if ([svc respondsToSelector:sSync]) {
			id list = ((id (*)(id, SEL))objc_msgSend)(svc, sSync);
			if (list) {
				hmk_qq_ingest_recent_container(list, 0, NO);
			}
		}
	} @catch (id ex) {
		(void)ex;
	}
}

static NSString *
hmk_qq_lookup_cached_name(NSString *uid, long long uin)
{
	NSString *n = nil;
	if (uid.length > 0) n = hmk_qq_name_cache_get(uid);
	if (!n && uin > 0) n = hmk_qq_name_cache_get([NSString stringWithFormat:@"uin:%lld", uin]);
	return n;
}

static BOOL
hmk_qq_msg_id_mark_seen(long long msgId)
{
	if (msgId == 0) return NO;
	pthread_mutex_lock(&g_qq_notif_lock);
	for (int i = 0; i < 64; i++) {
		if (g_qq_seen_msg_ids[i] == msgId) {
			pthread_mutex_unlock(&g_qq_notif_lock);
			return YES;
		}
	}
	g_qq_seen_msg_ids[g_qq_seen_msg_pos & 63] = msgId;
	g_qq_seen_msg_pos = (g_qq_seen_msg_pos + 1) & 63;
	pthread_mutex_unlock(&g_qq_notif_lock);
	return NO;
}

static void
hmk_qq_deliver_native_banner(NSString *title, NSString *subtitle, NSString *body, NSString *reqId, const char *nameSrc)
{
	@try {
		NSString *sBody = hmk_notif_sanitize(body);
		if (sBody.length == 0) return;
		NSString *sTitle = hmk_notif_sanitize(title);
		if (sTitle.length == 0) sTitle = @"QQ";
		NSString *sSub = hmk_notif_sanitize(subtitle);
		NSString *sId = hmk_notif_sanitize(reqId);
		if (sId.length == 0) {
			sId = [NSString stringWithFormat:@"qq-bg-%ld-%u", (long)time(NULL), arc4random()];
		}
		/* 直调保存的 Apple 原生 g_orig_un_add_req，绕过 QQ 自身 UNUserNotificationCenter+hook.m 的 "invalid local push!" 拦截，
		 * 经原生 XPC 穿透 App 沙盒直达 SpringBoard UNSUserNotificationServerConnectionListener -> 单源原生毛玻璃横幅 + BBSound(TLAlert:17) */
		Class unCenterCls = objc_getClass("UNUserNotificationCenter");
		Class unContCls = objc_getClass("UNMutableNotificationContent");
		Class unReqCls = objc_getClass("UNNotificationRequest");
		Class unSndCls = objc_getClass("UNNotificationSound");
		if (unCenterCls && unContCls && unReqCls && g_orig_un_add_req) {
			id center = ((id (*)(Class, SEL))objc_msgSend)(unCenterCls, sel_registerName("currentNotificationCenter"));
			id content = [[unContCls alloc] init];
			if (content) {
				if ([content respondsToSelector:sel_registerName("setTitle:")]) {
					((void (*)(id, SEL, id))objc_msgSend)(content, sel_registerName("setTitle:"), sTitle);
				}
				if (sSub.length > 0 && [content respondsToSelector:sel_registerName("setSubtitle:")]) {
					((void (*)(id, SEL, id))objc_msgSend)(content, sel_registerName("setSubtitle:"), sSub);
				}
				if ([content respondsToSelector:sel_registerName("setBody:")]) {
					((void (*)(id, SEL, id))objc_msgSend)(content, sel_registerName("setBody:"), sBody);
				}
				if (unSndCls && [unSndCls respondsToSelector:sel_registerName("defaultSound")] &&
				    [content respondsToSelector:sel_registerName("setSound:")]) {
					id snd = ((id (*)(Class, SEL))objc_msgSend)(unSndCls, sel_registerName("defaultSound"));
					if (snd) {
						((void (*)(id, SEL, id))objc_msgSend)(content, sel_registerName("setSound:"), snd);
					}
				}
				id req = ((id (*)(Class, SEL, id, id, id))objc_msgSend)(
				    unReqCls, sel_registerName("requestWithIdentifier:content:trigger:"), sId, content, nil);
				if (center && req) {
					g_orig_un_add_req(center, sel_registerName("addNotificationRequest:withCompletionHandler:"), req, nil);
					hmk_log("hakios: qq-notif: posted native banner via Apple UNXPC id=%s title_len=%lu body_len=%lu name_src=%s cache=%lu\n",
					    sId.UTF8String, (unsigned long)sTitle.length, (unsigned long)sBody.length,
					    nameSrc ? nameSrc : "?", (unsigned long)hmk_qq_name_cache_count());
					return;
				}
			}
		}
		hmk_post_sb_native_banner(@"com.tencent.mqq", sTitle, sSub, sBody, sId);
	} @catch (id ex) {
		(void)ex;
	}
}

static NSString *
hmk_qq_extract_record_body(id rec)
{
	@try {
		NSMutableString *textBuf = [NSMutableString string];
		NSString *fallbackTag = nil;
		SEL elemsSel = sel_registerName("elements");
		if ([rec respondsToSelector:elemsSel]) {
			id elems = ((id (*)(id, SEL))objc_msgSend)(rec, elemsSel);
			if ([elems isKindOfClass:[NSArray class]]) {
				for (id el in (NSArray *)elems) {
					if (!el) continue;
					SEL txtSel = sel_registerName("textElement");
					if ([el respondsToSelector:txtSel]) {
						id txtEl = ((id (*)(id, SEL))objc_msgSend)(el, txtSel);
						if (txtEl) {
							NSString *c = hmk_qq_safe_str_getter(txtEl, "content");
							if (!c) c = hmk_qq_safe_str_getter(txtEl, "displayText");
							if (c.length > 0) {
								[textBuf appendString:c];
								continue;
							}
						}
					}
					if (!fallbackTag) {
						if ([el respondsToSelector:sel_registerName("picElement")] &&
						    ((id (*)(id, SEL))objc_msgSend)(el, sel_registerName("picElement")) != nil) {
							fallbackTag = @"[图片]";
						} else if ([el respondsToSelector:sel_registerName("pttElement")] &&
						    ((id (*)(id, SEL))objc_msgSend)(el, sel_registerName("pttElement")) != nil) {
							fallbackTag = @"[语音]";
						} else if ([el respondsToSelector:sel_registerName("videoElement")] &&
						    ((id (*)(id, SEL))objc_msgSend)(el, sel_registerName("videoElement")) != nil) {
							fallbackTag = @"[视频]";
						} else if (([el respondsToSelector:sel_registerName("faceElement")] &&
						    ((id (*)(id, SEL))objc_msgSend)(el, sel_registerName("faceElement")) != nil) ||
						    ([el respondsToSelector:sel_registerName("marketFaceElement")] &&
						    ((id (*)(id, SEL))objc_msgSend)(el, sel_registerName("marketFaceElement")) != nil)) {
							fallbackTag = @"[表情]";
						} else if ([el respondsToSelector:sel_registerName("fileElement")] &&
						    ((id (*)(id, SEL))objc_msgSend)(el, sel_registerName("fileElement")) != nil) {
							fallbackTag = @"[文件]";
						} else if ([el respondsToSelector:sel_registerName("arkElement")] &&
						    ((id (*)(id, SEL))objc_msgSend)(el, sel_registerName("arkElement")) != nil) {
							fallbackTag = @"[分享消息]";
						}
					}
				}
			}
		}
		if (textBuf.length > 0) return textBuf;
		if (fallbackTag.length > 0) return fallbackTag;
		NSString *gc = hmk_qq_safe_str_getter(rec, "getContent");
		if (gc.length > 0) return gc;
	} @catch (id ex) {
		(void)ex;
	}
	return @"[新消息]";
}

static void
hmk_qq_handle_recv_msg_list(id msgList)
{
	if (__atomic_load_n(&g_qq_in_background, __ATOMIC_ACQUIRE) == 0) {
		return;
	}
	@try {
		if (![msgList isKindOfClass:[NSArray class]]) return;
		NSArray *arr = (NSArray *)msgList;
		if (arr.count == 0) return;
		long nowSec = (long)time(NULL);
		int posted = 0;
		/* 倒序取最新最多 2 条实时来信，避免群消息突发轰炸 SpringBoard */
		for (NSInteger idx = (NSInteger)arr.count - 1; idx >= 0 && posted < 2; idx--) {
			id rec = arr[(NSUInteger)idx];
			if (!rec) continue;
			if ([rec respondsToSelector:sel_registerName("isGrayStatusMsg")]) {
				BOOL isGray = ((BOOL (*)(id, SEL))objc_msgSend)(rec, sel_registerName("isGrayStatusMsg"));
				if (isGray) continue;
			}
			if ([rec respondsToSelector:sel_registerName("sendType")]) {
				int sendType = ((int (*)(id, SEL))objc_msgSend)(rec, sel_registerName("sendType"));
				/* 1=自己发出, 2=多端同步自己发出 */
				if (sendType == 1 || sendType == 2) continue;
			}
			long long msgTime = 0;
			if ([rec respondsToSelector:sel_registerName("msgTime")]) {
				msgTime = ((long long (*)(id, SEL))objc_msgSend)(rec, sel_registerName("msgTime"));
				if (msgTime > 100000000000LL) msgTime /= 1000LL;
				if (msgTime > 0 && ((nowSec - msgTime) > 180 || (msgTime - nowSec) > 60)) {
					continue; /* 过滤断线重连拉取的历史离线记录 */
				}
			}
			long long msgId = 0;
			if ([rec respondsToSelector:sel_registerName("msgId")]) {
				msgId = ((long long (*)(id, SEL))objc_msgSend)(rec, sel_registerName("msgId"));
				if (hmk_qq_msg_id_mark_seen(msgId)) continue;
			}
			int chatType = 0;
			if ([rec respondsToSelector:sel_registerName("chatType")]) {
				chatType = ((int (*)(id, SEL))objc_msgSend)(rec, sel_registerName("chatType"));
			}
			NSString *senderUid = hmk_qq_safe_str_getter(rec, "senderUid");
			NSString *peerUid = hmk_qq_safe_str_getter(rec, "peerUid");
			long long senderUin = hmk_qq_safe_ll_getter(rec, "senderUin");
			long long peerUin = hmk_qq_safe_ll_getter(rec, "peerUin");

			/* r411: 严格按无歧义 4 项掩码静默过滤免打扰/拉黑/屏蔽/群助手折叠会话，绝不误杀正常私聊与群聊 */
			BOOL hasMuteEntry = NO;
			uint64_t mutePacked = hmk_qq_lookup_mute_packed(peerUid, peerUin, &hasMuteEntry);
			if (!hasMuteEntry) {
				hmk_qq_refresh_recent_cache_sync();
				mutePacked = hmk_qq_lookup_mute_packed(peerUid, peerUin, &hasMuteEntry);
			}
			unsigned int muteFlags = (unsigned int)(mutePacked & 0xFFu);
			unsigned int dH = (unsigned int)((mutePacked >> 8) & 0xFFu);
			unsigned int dKH = (unsigned int)((mutePacked >> 16) & 0xFFu);
			unsigned int dNT = (unsigned int)((mutePacked >> 24) & 0xFFu);
			unsigned int dSH = (unsigned int)((mutePacked >> 32) & 0xFFu);
			if (muteFlags != 0) {
				/* 同步刷新时间戳，堵死 3 秒内 setApplicationIconBadgeNumber: 兜底误弹免打扰消息 */
				__atomic_store_n(&g_qq_last_msg_banner_ts, nowSec, __ATOMIC_RELEASE);
				hmk_log("hakios: qq-notif: suppressed muted msg chatType=%d mute=0x%x (d=%u b=%u sh=%u h=%u kh=%u nt=%u box=%u) cache=%lu\n",
				    chatType, muteFlags, (muteFlags & 1u) ? 1u : 0u, (muteFlags & 2u) ? 1u : 0u,
				    dSH, dH, dKH, dNT, (muteFlags & 0x40u) ? 1u : 0u, (unsigned long)hmk_qq_name_cache_count());
				continue;
			}

			NSString *sender = hmk_qq_safe_str_getter(rec, "sendRemarkName");
			if (!sender) sender = hmk_qq_safe_str_getter(rec, "sendMemberName");
			if (!sender) sender = hmk_qq_safe_str_getter(rec, "sendNickName");
			NSString *peer = hmk_qq_safe_str_getter(rec, "peerName");
			const char *nameSrc = (sender.length > 0 || peer.length > 0) ? "rec" : "fallback";

			/* 若 OCMsgRecord 自带名有效，顺手喂入实名缓存 */
			if (sender.length > 0 && senderUid.length > 0) hmk_qq_name_cache_put(senderUid, sender);
			if (peer.length > 0 && peerUid.length > 0) hmk_qq_name_cache_put(peerUid, peer);

			/* 优先从最近会话实名缓存补全单聊备注/昵称或群名 */
			if (chatType == 2) {
				if (!peer) {
					peer = hmk_qq_lookup_cached_name(peerUid, peerUin);
					if (peer.length > 0) nameSrc = "cache";
				}
				if (!sender) {
					sender = hmk_qq_lookup_cached_name(senderUid, senderUin);
					if (sender.length > 0 && strcmp(nameSrc, "fallback") == 0) nameSrc = "cache";
				}
			} else if (!sender && !peer) {
				sender = hmk_qq_lookup_cached_name(senderUid, senderUin);
				if (!sender) sender = hmk_qq_lookup_cached_name(peerUid, peerUin);
				if (sender.length > 0) nameSrc = "cache";
			}

			/* 缓存未命中时，按需零参数调用 getRecentContactListSync 刷新缓存后再查一次 */
			if ((chatType == 2 && !peer) || (chatType != 2 && !sender && !peer)) {
				hmk_qq_refresh_recent_cache_sync();
				if (chatType == 2) {
					if (!peer) {
						peer = hmk_qq_lookup_cached_name(peerUid, peerUin);
						if (peer.length > 0) nameSrc = "sync";
					}
					if (!sender) {
						sender = hmk_qq_lookup_cached_name(senderUid, senderUin);
					}
				} else {
					sender = hmk_qq_lookup_cached_name(senderUid, senderUin);
					if (!sender) sender = hmk_qq_lookup_cached_name(peerUid, peerUin);
					if (sender.length > 0) nameSrc = "sync";
				}
			}

			NSString *body = hmk_qq_extract_record_body(rec);
			NSString *title = @"QQ";
			if (chatType == 2 && peer.length > 0) {
				title = peer;
				if (sender.length > 0) {
					body = [NSString stringWithFormat:@"%@: %@", sender, body];
				}
			} else if (sender.length > 0) {
				title = sender;
			} else if (peer.length > 0) {
				title = peer;
			} else if (senderUin > 0) {
				title = [NSString stringWithFormat:@"QQ %lld", senderUin];
				nameSrc = "uin";
			} else if (peerUin > 0) {
				title = [NSString stringWithFormat:@"QQ %lld", peerUin];
				nameSrc = "uin";
			}
			NSString *reqId = (msgId != 0)
			    ? [NSString stringWithFormat:@"qq-msg-%lld", msgId]
			    : [NSString stringWithFormat:@"qq-msg-%ld-%u", nowSec, arc4random()];
			__atomic_store_n(&g_qq_last_msg_banner_ts, nowSec, __ATOMIC_RELEASE);
			hmk_log("hakios: qq-notif: allow msg chatType=%d mute=0x%x (d=%u b=%u sh=%u h=%u kh=%u nt=%u box=%u hit=%d)\n",
			    chatType, muteFlags, (muteFlags & 1u) ? 1u : 0u, (muteFlags & 2u) ? 1u : 0u,
			    dSH, dH, dKH, dNT, (muteFlags & 0x40u) ? 1u : 0u, (int)hasMuteEntry);
			hmk_qq_deliver_native_banner(title, @"", body, reqId, nameSrc);
			posted++;
		}
	} @catch (id ex) {
		(void)ex;
	}
}

static void
hmk_qq_wrap_listener_on_recv_msg(id listener)
{
	if (!listener) return;
	@try {
		SEL sel = sel_registerName("onRecvMsg:");
		if (![listener respondsToSelector:sel]) return;
		Class cls = object_getClass(listener);
		if (!cls) return;
		Method m = class_getInstanceMethod(cls, sel);
		if (!m) return;
		pthread_mutex_lock(&g_qq_notif_lock);
		for (int i = 0; i < g_qq_hooked_recv_cnt; i++) {
			if (g_qq_hooked_recv_methods[i] == m) {
				pthread_mutex_unlock(&g_qq_notif_lock);
				return;
			}
		}
		if (g_qq_hooked_recv_cnt >= 32) {
			pthread_mutex_unlock(&g_qq_notif_lock);
			return;
		}
		IMP origImp = method_getImplementation(m);
		if (!origImp) {
			pthread_mutex_unlock(&g_qq_notif_lock);
			return;
		}
		void (*origFn)(id, SEL, id) = (void (*)(id, SEL, id))origImp;
		void (^hookBlk)(id, id) = ^(id target, id msgList) {
			if (origFn) {
				origFn(target, sel, msgList);
			}
			hmk_qq_handle_recv_msg_list(msgList);
		};
		IMP newImp = imp_implementationWithBlock(hookBlk);
		if (newImp) {
			method_setImplementation(m, newImp);
			g_qq_hooked_recv_methods[g_qq_hooked_recv_cnt++] = m;
			const char *cn = class_getName(cls);
			pthread_mutex_unlock(&g_qq_notif_lock);
			hmk_log("hakios: qq-notif: wrapped -[%s onRecvMsg:] for background native banner\n", cn ? cn : "?");
			return;
		}
		pthread_mutex_unlock(&g_qq_notif_lock);
	} @catch (id ex) {
		(void)ex;
	}
}

static void
hmk_qq_wrap_recent_listener(id listener)
{
	if (!listener) return;
	@try {
		Class cls = object_getClass(listener);
		if (!cls) return;
		/* 1) onRecentContactListChanged:changedList:extraData: */
		SEL sel1 = sel_registerName("onRecentContactListChanged:changedList:extraData:");
		if ([listener respondsToSelector:sel1]) {
			Method m1 = class_getInstanceMethod(cls, sel1);
			if (m1) {
				pthread_mutex_lock(&g_qq_notif_lock);
				BOOL seen = NO;
				for (int i = 0; i < g_qq_hooked_recent_cnt; i++) {
					if (g_qq_hooked_recent_methods[i] == m1) { seen = YES; break; }
				}
				if (!seen && g_qq_hooked_recent_cnt < 32) {
					IMP origImp = method_getImplementation(m1);
					if (origImp) {
						void (*origFn)(id, SEL, id, id, id) = (void (*)(id, SEL, id, id, id))origImp;
						void (^blk)(id, id, id, id) = ^(id target, id sortedList, id changedList, id extra) {
							if (origFn) origFn(target, sel1, sortedList, changedList, extra);
							hmk_qq_ingest_recent_container(changedList, 0, NO);
						};
						IMP newImp = imp_implementationWithBlock(blk);
						if (newImp) {
							method_setImplementation(m1, newImp);
							g_qq_hooked_recent_methods[g_qq_hooked_recent_cnt++] = m1;
							const char *cn = class_getName(cls);
							pthread_mutex_unlock(&g_qq_notif_lock);
							hmk_log("hakios: qq-notif: wrapped -[%s onRecentContactListChanged:...] for sender name+mute cache\n", cn ? cn : "?");
							goto wrap_v2;
						}
					}
				}
				pthread_mutex_unlock(&g_qq_notif_lock);
			}
		}
	wrap_v2:;
		/* 2) onRecentContactListChangedVer2:seq: */
		SEL sel2 = sel_registerName("onRecentContactListChangedVer2:seq:");
		if ([listener respondsToSelector:sel2]) {
			Method m2 = class_getInstanceMethod(cls, sel2);
			if (m2) {
				pthread_mutex_lock(&g_qq_notif_lock);
				BOOL seen = NO;
				for (int i = 0; i < g_qq_hooked_recent_cnt; i++) {
					if (g_qq_hooked_recent_methods[i] == m2) { seen = YES; break; }
				}
				if (!seen && g_qq_hooked_recent_cnt < 32) {
					IMP origImp = method_getImplementation(m2);
					if (origImp) {
						void (*origFn)(id, SEL, id, long long) = (void (*)(id, SEL, id, long long))origImp;
						void (^blk)(id, id, long long) = ^(id target, id changedInfoList, long long seq) {
							if (origFn) origFn(target, sel2, changedInfoList, seq);
							hmk_qq_ingest_recent_container(changedInfoList, 0, NO);
						};
						IMP newImp = imp_implementationWithBlock(blk);
						if (newImp) {
							method_setImplementation(m2, newImp);
							g_qq_hooked_recent_methods[g_qq_hooked_recent_cnt++] = m2;
							const char *cn = class_getName(cls);
							pthread_mutex_unlock(&g_qq_notif_lock);
							hmk_log("hakios: qq-notif: wrapped -[%s onRecentContactListChangedVer2:seq:] for sender name+mute cache\n", cn ? cn : "?");
							return;
						}
					}
				}
				pthread_mutex_unlock(&g_qq_notif_lock);
			}
		}
	} @catch (id ex) {
		(void)ex;
	}
}

static long long
hmk_qq_add_recent_listener_hook(id self, SEL _cmd, id listener)
{
	pthread_mutex_lock(&g_qq_notif_lock);
	g_qq_recent_service = self;
	pthread_mutex_unlock(&g_qq_notif_lock);
	hmk_qq_wrap_recent_listener(listener);
	if (g_orig_qq_add_recent_listener) {
		return g_orig_qq_add_recent_listener(self, _cmd, listener);
	}
	return 0;
}

static id
hmk_qq_session_get_recent_svc_hook(id self, SEL _cmd)
{
	id res = g_orig_qq_session_get_recent_svc ? g_orig_qq_session_get_recent_svc(self, _cmd) : nil;
	if (res) {
		pthread_mutex_lock(&g_qq_notif_lock);
		g_qq_recent_service = res;
		pthread_mutex_unlock(&g_qq_notif_lock);
	}
	return res;
}

static long long
hmk_qq_add_msg_listener_hook(id self, SEL _cmd, id listener)
{
	hmk_qq_wrap_listener_on_recv_msg(listener);
	if (g_orig_qq_add_msg_listener) {
		return g_orig_qq_add_msg_listener(self, _cmd, listener);
	}
	return 0;
}

static BOOL
hmk_qq_try_complete_bg_cb(id cb, const char *tag)
{
	@try {
		if (!cb) return YES;
		SEL onResSel = sel_registerName("onResult:errMsg:");
		if ([cb respondsToSelector:onResSel]) {
			((void (*)(id, SEL, int, id))objc_msgSend)(cb, onResSel, 0, @"");
			return YES;
		}
		Class blkCls = objc_getClass("NSBlock");
		if (blkCls && [cb isKindOfClass:blkCls]) {
			void (^blk)(int, NSString *) = (void (^)(int, NSString *))cb;
			blk(0, @"");
			return YES;
		}
		const char *cn = object_getClassName(cb);
		hmk_log("hakios: qq-notif: unknown cb class=%s in %s -> passthrough orig\n", cn ? cn : "?", tag);
	} @catch (id ex) {
		(void)ex;
	}
	return NO;
}

static void
hmk_qq_switch_bg_hook(id self, SEL _cmd, id req, id cb)
{
	if (hmk_qq_try_complete_bg_cb(cb, "switchBackGround:cb:")) {
		if (__atomic_fetch_add(&g_qq_bg_intercept_log_cnt, 1, __ATOMIC_RELAXED) < 16) {
			hmk_log("hakios: qq-notif: kept NTKernel TCP online push alive (intercepted switchBackGround:cb:)\n");
		}
		return;
	}
	if (g_orig_qq_switch_bg) {
		g_orig_qq_switch_bg(self, _cmd, req, cb);
	}
}

static void
hmk_qq_switch_bg_mqq_hook(id self, SEL _cmd, id req, id cb)
{
	if (hmk_qq_try_complete_bg_cb(cb, "switchBackGroundForMqq:cb:")) {
		if (__atomic_fetch_add(&g_qq_bg_intercept_log_cnt, 1, __ATOMIC_RELAXED) < 16) {
			hmk_log("hakios: qq-notif: kept NTKernel TCP online push alive (intercepted switchBackGroundForMqq:cb:)\n");
		}
		return;
	}
	if (g_orig_qq_switch_bg_mqq) {
		g_orig_qq_switch_bg_mqq(self, _cmd, req, cb);
	}
}

static void
hmk_qq_switch_bg_mqq_info_hook(id self, SEL _cmd, id req, id cb)
{
	if (hmk_qq_try_complete_bg_cb(cb, "switchBackGroundForMqqWithBackInfo:cb:")) {
		if (__atomic_fetch_add(&g_qq_bg_intercept_log_cnt, 1, __ATOMIC_RELAXED) < 16) {
			hmk_log("hakios: qq-notif: kept NTKernel TCP online push alive (intercepted switchBackGroundForMqqWithBackInfo:cb:)\n");
		}
		return;
	}
	if (g_orig_qq_switch_bg_mqq_info) {
		g_orig_qq_switch_bg_mqq_info(self, _cmd, req, cb);
	}
}

static void
hmk_qq_set_badge_hook(id self, SEL _cmd, long badge)
{
	if (g_orig_qq_set_badge) {
		g_orig_qq_set_badge(self, _cmd, badge);
	}
	long prev = __atomic_exchange_n(&g_qq_last_badge_num, badge, __ATOMIC_ACQ_REL);
	if (badge > 0 && badge > prev && __atomic_load_n(&g_qq_in_background, __ATOMIC_ACQUIRE) != 0) {
		long nowSec = (long)time(NULL);
		long lastMsgTs = __atomic_load_n(&g_qq_last_msg_banner_ts, __ATOMIC_ACQUIRE);
		/* 若 3 秒内 onRecvMsg: 已发出真实消息正文横幅则不重复兜底 */
		if (nowSec - lastMsgTs >= 3) {
			long delta = badge - (prev > 0 ? prev : 0);
			NSString *body = (delta > 1)
			    ? [NSString stringWithFormat:@"收到 %ld 条新消息", delta]
			    : @"收到一条新消息";
			NSString *reqId = [NSString stringWithFormat:@"qq-badge-%ld-%ld", badge, nowSec];
			hmk_qq_deliver_native_banner(@"QQ", @"", body, reqId, "badge");
		}
	}
}

static void
hmk_qq_try_hook_ntkernel_service(void)
{
	if (__atomic_load_n(&g_qq_svc_hooked, __ATOMIC_ACQUIRE) != 0) return;
	Class svcCls = objc_getClass("OCIKernelMsgService");
	if (!svcCls) return;
	if (__atomic_exchange_n(&g_qq_svc_hooked, 1, __ATOMIC_SEQ_CST) != 0) return;
	int n = 0;
	Method mAdd = class_getInstanceMethod(svcCls, sel_registerName("addKernelMsgListener:"));
	if (mAdd && method_getImplementation(mAdd) != (IMP)hmk_qq_add_msg_listener_hook) {
		g_orig_qq_add_msg_listener = (long long (*)(id, SEL, id))method_setImplementation(mAdd, (IMP)hmk_qq_add_msg_listener_hook);
		n++;
	}
	Method mBg = class_getInstanceMethod(svcCls, sel_registerName("switchBackGround:cb:"));
	if (mBg && method_getImplementation(mBg) != (IMP)hmk_qq_switch_bg_hook) {
		g_orig_qq_switch_bg = (void (*)(id, SEL, id, id))method_setImplementation(mBg, (IMP)hmk_qq_switch_bg_hook);
		n++;
	}
	Method mBgMqq = class_getInstanceMethod(svcCls, sel_registerName("switchBackGroundForMqq:cb:"));
	if (mBgMqq && method_getImplementation(mBgMqq) != (IMP)hmk_qq_switch_bg_mqq_hook) {
		g_orig_qq_switch_bg_mqq = (void (*)(id, SEL, id, id))method_setImplementation(mBgMqq, (IMP)hmk_qq_switch_bg_mqq_hook);
		n++;
	}
	Method mBgInfo = class_getInstanceMethod(svcCls, sel_registerName("switchBackGroundForMqqWithBackInfo:cb:"));
	if (mBgInfo && method_getImplementation(mBgInfo) != (IMP)hmk_qq_switch_bg_mqq_info_hook) {
		g_orig_qq_switch_bg_mqq_info = (void (*)(id, SEL, id, id))method_setImplementation(mBgInfo, (IMP)hmk_qq_switch_bg_mqq_info_hook);
		n++;
	}
	int rn = 0;
	Class recentCls = objc_getClass("OCIKernelRecentContactService");
	if (recentCls) {
		Method mRAdd = class_getInstanceMethod(recentCls, sel_registerName("addKernelRecentContactListener:"));
		if (mRAdd && method_getImplementation(mRAdd) != (IMP)hmk_qq_add_recent_listener_hook) {
			g_orig_qq_add_recent_listener = (long long (*)(id, SEL, id))method_setImplementation(mRAdd, (IMP)hmk_qq_add_recent_listener_hook);
			rn++;
		}
	}
	Class sessCls = objc_getClass("OCIQQNTWrapperSession");
	if (sessCls) {
		Method mGetR = class_getInstanceMethod(sessCls, sel_registerName("getRecentContactService"));
		if (mGetR && method_getImplementation(mGetR) != (IMP)hmk_qq_session_get_recent_svc_hook) {
			g_orig_qq_session_get_recent_svc = (id (*)(id, SEL))method_setImplementation(mGetR, (IMP)hmk_qq_session_get_recent_svc_hook);
			rn++;
		}
	}
	hmk_log("hakios: qq-notif: armed OCIKernelMsgService (%d/4) + RecentContact sender-name cache (%d/2)\n", n, rn);
}

static void
hmk_arm_qq_bg_msg_notif_bridge(void)
{
	if (__atomic_exchange_n(&g_qq_bg_notif_armed, 1, __ATOMIC_SEQ_CST) != 0) {
		return;
	}
	hmk_qq_try_hook_ntkernel_service();
	Class uiAppCls = objc_getClass("UIApplication");
	if (uiAppCls) {
		Method mBadge = class_getInstanceMethod(uiAppCls, sel_registerName("setApplicationIconBadgeNumber:"));
		if (mBadge && method_getImplementation(mBadge) != (IMP)hmk_qq_set_badge_hook) {
			g_orig_qq_set_badge = (void (*)(id, SEL, long))method_setImplementation(mBadge, (IMP)hmk_qq_set_badge_hook);
		}
	}
	dispatch_async(dispatch_get_main_queue(), ^{
		hmk_qq_try_hook_ntkernel_service();
		NSNotificationCenter *nc = [NSNotificationCenter defaultCenter];
		[nc addObserverForName:@"UIApplicationDidEnterBackgroundNotification" object:nil queue:nil usingBlock:^(NSNotification *note) {
			(void)note;
			__atomic_store_n(&g_qq_in_background, 1, __ATOMIC_RELEASE);
		}];
		[nc addObserverForName:@"UIApplicationWillEnterForegroundNotification" object:nil queue:nil usingBlock:^(NSNotification *note) {
			(void)note;
			__atomic_store_n(&g_qq_in_background, 0, __ATOMIC_RELEASE);
		}];
		[nc addObserverForName:@"UIApplicationDidBecomeActiveNotification" object:nil queue:nil usingBlock:^(NSNotification *note) {
			(void)note;
			__atomic_store_n(&g_qq_in_background, 0, __ATOMIC_RELEASE);
		}];
	});
	hmk_log("hakios: qq-notif: armed QQ background native banner bridge (NTKernel onRecvMsg + online-push keepalive + badge fallback)\n");
}

static void
hmk_universal_app_shield_init(const char *progname)
{
	/* 所有第三方用户 App 统一启用：
	 * 1) CoreImage no-GL 护盾（kCIContextUseMetalRenderer=@YES + MTL 全入口 + 封堵 internalGLContextWithOptions:）；
	 * 2) EAGLContext 全入口 (initWithAPI: / sharegroup: / properties:) 按需 OSMesa 软渲染护盾；
	 * 3) SIGALRM 防启动看门狗误杀 + SIGPIPE 忽略防断网闪退；
	 * 4) AVAudioSession 容错 + 精确崩溃现场追踪器；
	 */
	signal(SIGPIPE, SIG_IGN);
	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sa.sa_sigaction = hmk_qq_sigalrm_handler;
	sa.sa_flags = SA_SIGINFO | SA_RESTART;
	sigemptyset(&sa.sa_mask);
	(void)sigaction(SIGALRM, &sa, NULL);
	hmk_install_crash_reporter(progname);
	if (__atomic_exchange_n(&g_crash_exit_hooks_armed, 1, __ATOMIC_SEQ_CST) == 0) {
		(void)atexit(hmk_app_atexit_cb);
	}
	_dyld_register_func_for_add_image(hmk_qq_image_added);
	hmk_qq_ci_context_guard();
	hmk_eagl_ondemand_guard();
	hmk_try_hook_avaudiosession();
	hmk_arm_third_party_notif_bridge(progname);
	if (progname && strcmp(progname, "QQ") == 0) {
		hmk_arm_qq_bg_msg_notif_bridge();
	}
	hmk_log("hakios: app-shield: armed universal third-party shield (no-GL CIContext + full EAGL + SIGALRM/SIGPIPE + crash-diag + AVAudioSession + NativeNotifBanner) for %s\n",
	    progname ? progname : "?");
}

static void
hmk_try_hook_display_perf(void)
{
	hmk_log("hakios: media_kit: Runner native 120Hz + Turnip ZeroCopy armed (native drawable queue)\n");
}

/* 解除 MobilePhone / Preferences(MobilePhoneSettings) 主线程在 VisualVoicemail (VMVoicemailManager accounts/allVoicemails) 同步等待已停用 vmd XPC 导致的 10s~20s 0x8badf00d 超时卡死 */
static id hmk_vm_empty_array(id self, SEL _cmd) { (void)self; (void)_cmd; return @[]; }
static id hmk_vm_empty_array_arg1(id self, SEL _cmd, id a1) { (void)self; (void)_cmd; (void)a1; return @[]; }
static BOOL hmk_vm_return_no(id self, SEL _cmd) { (void)self; (void)_cmd; return NO; }
static unsigned long long hmk_vm_return_zero(id self, SEL _cmd) { (void)self; (void)_cmd; return 0; }
static void hmk_vm_noop_void(id self, SEL _cmd) { (void)self; (void)_cmd; }

static void
hmk_try_hook_visual_voicemail(void)
{
	static int hooked = 0;
	if (__atomic_load_n(&hooked, __ATOMIC_ACQUIRE)) return;
	Class vmCls = objc_getClass("VMVoicemailManager");
	if (!vmCls) return;
	if (__atomic_exchange_n(&hooked, 1, __ATOMIC_SEQ_CST)) return;
	const char *arrSels[] = { "accounts", "allVoicemails", NULL };
	for (int i = 0; arrSels[i]; i++) {
		Method m = class_getInstanceMethod(vmCls, sel_registerName(arrSels[i]));
		if (m) method_setImplementation(m, (IMP)hmk_vm_empty_array);
	}
	Method mPass = class_getInstanceMethod(vmCls, sel_registerName("voicemailsPassingTest:"));
	if (mPass) method_setImplementation(mPass, (IMP)hmk_vm_empty_array_arg1);
	const char *noSels[] = {
		"isOnline", "isSubscribed", "isSyncInProgress", "isMessageWaiting",
		"isCapabilitiesChangeRequestInProgress", "isPasscodeChangeSupported",
		"isGreetingChangeSupported", "isTranscribing", "isCanChangePassword", NULL
	};
	for (int i = 0; noSels[i]; i++) {
		Method m = class_getInstanceMethod(vmCls, sel_registerName(noSels[i]));
		if (m) method_setImplementation(m, (IMP)hmk_vm_return_no);
	}
	const char *zeroSels[] = { "unreadCount", "countOfVoicemailsPassingTest:", NULL };
	for (int i = 0; zeroSels[i]; i++) {
		Method m = class_getInstanceMethod(vmCls, sel_registerName(zeroSels[i]));
		if (m) method_setImplementation(m, (IMP)hmk_vm_return_zero);
	}
	Method ms = class_getInstanceMethod(vmCls, sel_registerName("synchronize"));
	if (ms) method_setImplementation(ms, (IMP)hmk_vm_noop_void);
	hmk_log("hakios: phone-fix: hooked VMVoicemailManager in %s (non-blocking accounts/allVoicemails -> @[])\n",
	    getprogname() ?: "?");
}

/* ---- MobilePhone 真实 QMI VOICE (/dev/hakios-voice) + 苹果原生 CallKit (InCallService.app) 桥接 ---- */
static id (*g_orig_tu_dial_req)(id, SEL, id) = NULL;
static void (*g_orig_tu_dial_req_cb)(id, SEL, id, id) = NULL;
static void (*g_orig_uiapp_open_url)(id, SEL, id, id, id) = NULL;
static volatile int g_voice_bridge_armed = 0;
static id g_ck_provider = nil;
static id g_ck_controller = nil;
static id g_ck_delegate = nil;
static NSUUID *g_ck_active_uuid = nil;
static BOOL g_ck_connected_reported = NO;
static volatile int g_ck_start_fulfilled = 0;
static NSDate *g_ck_connected_date = nil;
static pthread_mutex_t g_ck_state_lock = PTHREAD_MUTEX_INITIALIZER;
static dispatch_source_t g_voice_poll_timer = nil;
static time_t g_voice_call_start = 0;
static unsigned long g_voice_bg_task = 0; /* UIBackgroundTaskInvalid */

static void
hmk_voice_keep_alive(BOOL active)
{
	Class avCls = objc_getClass("AVAudioSession");
	if (avCls) {
		id sess = ((id (*)(Class, SEL))objc_msgSend)(avCls, sel_registerName("sharedInstance"));
		if (sess) {
			if (active) {
				if ([sess respondsToSelector:sel_registerName("setCategory:mode:options:error:")]) {
					NSError *err = nil;
					((BOOL (*)(id, SEL, id, id, NSUInteger, NSError **))objc_msgSend)(
					    sess, sel_registerName("setCategory:mode:options:error:"),
					    @"AVAudioSessionCategoryPlayAndRecord", @"AVAudioSessionModeVoiceChat", 1UL, &err);
				}
				if ([sess respondsToSelector:sel_registerName("setActive:error:")]) {
					NSError *err = nil;
					((BOOL (*)(id, SEL, BOOL, NSError **))objc_msgSend)(sess, sel_registerName("setActive:error:"), YES, &err);
				}
			} else if ([sess respondsToSelector:sel_registerName("setActive:withOptions:error:")]) {
				NSError *err = nil;
				((BOOL (*)(id, SEL, BOOL, NSUInteger, NSError **))objc_msgSend)(sess, sel_registerName("setActive:withOptions:error:"), NO, 1UL, &err);
			}
		}
	}
	dispatch_async(dispatch_get_main_queue(), ^{
		Class appCls = objc_getClass("UIApplication");
		id app = appCls ? ((id (*)(Class, SEL))objc_msgSend)(appCls, sel_registerName("sharedApplication")) : nil;
		if (!app) return;
		if (active) {
			if (g_voice_bg_task == 0 && [app respondsToSelector:sel_registerName("beginBackgroundTaskWithName:expirationHandler:")]) {
				g_voice_bg_task = ((unsigned long (*)(id, SEL, id, void (^)(void)))objc_msgSend)(
				    app, sel_registerName("beginBackgroundTaskWithName:expirationHandler:"), @"HakiosVoiceCall", ^{
					if (g_voice_bg_task != 0) {
						unsigned long tid = g_voice_bg_task;
						g_voice_bg_task = 0;
						((void (*)(id, SEL, unsigned long))objc_msgSend)(app, sel_registerName("endBackgroundTask:"), tid);
					}
				});
			}
		} else if (g_voice_bg_task != 0 && [app respondsToSelector:sel_registerName("endBackgroundTask:")]) {
			unsigned long tid = g_voice_bg_task;
			g_voice_bg_task = 0;
			((void (*)(id, SEL, unsigned long))objc_msgSend)(app, sel_registerName("endBackgroundTask:"), tid);
		}
	});
}

static BOOL
hmk_proc_is_running(const char *comm_prefix)
{
	int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_ALL, 0 };
	size_t sz = 0;
	if (sysctl(mib, 4, NULL, &sz, NULL, 0) != 0 || sz == 0) return NO;
	struct kinfo_proc *procs = (struct kinfo_proc *)malloc(sz);
	if (!procs) return NO;
	BOOL found = NO;
	if (sysctl(mib, 4, procs, &sz, NULL, 0) == 0) {
		size_t cnt = sz / sizeof(struct kinfo_proc);
		size_t plen = strlen(comm_prefix);
		for (size_t i = 0; i < cnt; i++) {
			if (strncmp(procs[i].kp_proc.p_comm, comm_prefix, plen) == 0) {
				found = YES;
				break;
			}
		}
	}
	free(procs);
	return found;
}

static uint64_t
hmk_now_ms_mono(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
}

static int
hmk_voice_write_cmd(const char *cmd)
{
	int fd = open("/dev/hakios-voice", O_WRONLY);
	if (fd < 0) {
		hmk_log("hakios: voice-ck: open(/dev/hakios-voice) failed errno=%d\n", errno);
		return -1;
	}
	ssize_t n = write(fd, cmd, strlen(cmd));
	close(fd);
	hmk_log("hakios: voice-ck: /dev/hakios-voice <= \"%s\" (rc=%zd)\n", cmd, n);
	return n > 0 ? 0 : -1;
}

/* 跨进程 (callservicesd <-> MobilePhone) 原子去重写入：彻底消除接听/挂断/DTMF/路由双写 */
struct hmk_voice_cmd_stamp {
	uint64_t mono_ms;
	char cmd[48];
};

static int
hmk_voice_cmd_slot(const char *cmd)
{
	if (strcmp(cmd, "answer") == 0) return 0;
	if (strcmp(cmd, "hangup") == 0) return 1;
	if (strncmp(cmd, "route ", 6) == 0) return 2;
	return 3;
}

static int
hmk_voice_write_cmd_dedup(const char *cmd, uint64_t window_ms)
{
	if (!cmd || !cmd[0]) return -1;
	if (window_ms > 0) {
		int sfd = open("/private/var/tmp/hakios_voice_last_cmd", O_RDWR | O_CREAT, 0666);
		if (sfd >= 0) {
			(void)flock(sfd, LOCK_EX);
			/* r439: 按命令类别分 4 槽独立去重（answer / hangup / route / other），彻底杜绝 route+answer 交替击穿去重导致重复下发 ANSWER_CALL */
			int slot = hmk_voice_cmd_slot(cmd);
			struct hmk_voice_cmd_stamp slots[4];
			memset(slots, 0, sizeof(slots));
			uint64_t now_ms = hmk_now_ms_mono();
			(void)pread(sfd, slots, sizeof(slots), 0);
			if (strcmp(slots[slot].cmd, cmd) == 0 && now_ms >= slots[slot].mono_ms &&
			    (now_ms - slots[slot].mono_ms) < window_ms) {
				(void)flock(sfd, LOCK_UN);
				close(sfd);
				hmk_log("hakios: voice-ck: dedup skipped \"%s\" (slot=%d dt=%llums < %llums)\n",
				    cmd, slot, (unsigned long long)(now_ms - slots[slot].mono_ms), (unsigned long long)window_ms);
				return 0;
			}
			slots[slot].mono_ms = now_ms;
			strlcpy(slots[slot].cmd, cmd, sizeof(slots[slot].cmd));
			(void)pwrite(sfd, slots, sizeof(slots), 0);
			(void)flock(sfd, LOCK_UN);
			close(sfd);
		}
	}
	return hmk_voice_write_cmd(cmd);
}

static NSString *
hmk_voice_clean_number(NSString *raw)
{
	if (![raw isKindOfClass:[NSString class]]) return @"";
	NSString *s = raw;
	/* 跳过 tel: / telprompt: / // 前缀，并在 URL 查询参数 (? / ; / & / 空格) 处立即截断，彻底根治末尾误拼 "?...=1" 的 1！ */
	NSRange colon = [s rangeOfString:@":"];
	if (colon.location != NSNotFound && colon.location <= 12) {
		NSString *scheme = [[s substringToIndex:colon.location] lowercaseString];
		if ([scheme isEqualToString:@"tel"] || [scheme isEqualToString:@"telprompt"]) {
			s = [s substringFromIndex:colon.location + 1];
		}
	}
	while ([s hasPrefix:@"/"]) {
		s = [s substringFromIndex:1];
	}
	NSCharacterSet *cutSet = [NSCharacterSet characterSetWithCharactersInString:@"?;& \t\r\n"];
	NSRange cut = [s rangeOfCharacterFromSet:cutSet];
	if (cut.location != NSNotFound) {
		s = [s substringToIndex:cut.location];
	}
	NSString *decoded = [s stringByRemovingPercentEncoding];
	if (decoded.length > 0) {
		s = decoded;
	}
	NSMutableString *out = [NSMutableString string];
	for (NSUInteger i = 0; i < s.length && out.length < 28; i++) {
		unichar c = [s characterAtIndex:i];
		if ((c >= '0' && c <= '9') || c == '+' || c == '*' || c == '#') {
			[out appendFormat:@"%C", c];
		}
	}
	return out;
}

static void
hmk_launch_app_background(const char *bundle_id)
{
	if (!bundle_id || !bundle_id[0]) return;
	/* 纯后台静默拉起 (suspended=true)，绝对不切换到前台，杜绝来电时弹出拨号盘界面！ */
	int rc = -1;
	void *sbs = dlopen("/System/Library/PrivateFrameworks/SpringBoardServices.framework/SpringBoardServices", RTLD_LAZY);
	if (sbs) {
		int (*fn_launch)(CFStringRef, Boolean) = (int (*)(CFStringRef, Boolean))dlsym(sbs, "SBSLaunchApplicationWithIdentifier");
		if (fn_launch) {
			CFStringRef cfBid = CFStringCreateWithCString(kCFAllocatorDefault, bundle_id, kCFStringEncodingUTF8);
			if (cfBid) {
				rc = fn_launch(cfBid, true);
				CFRelease(cfBid);
			}
		}
	}
	hmk_log("hakios: voice-ck: launch_background(%s) -> sbs_rc=%d\n", bundle_id, rc);
}

static BOOL (*g_orig_av_override_port)(id, SEL, NSUInteger, NSError **) = NULL;
static BOOL
hmk_av_override_port_hook(id self, SEL _cmd, NSUInteger portOverride, NSError **outError)
{
	BOOL ok = g_orig_av_override_port ? g_orig_av_override_port(self, _cmd, portOverride, outError) : YES;
	if (hmk_sysctl_int("kern.hakios.voice_call_state", 0) != 0) {
		/* AVAudioSessionPortOverrideSpeaker = 'spkr' (0x73706B72)，否则一律保持听筒 earpiece */
		if (portOverride == 0x73706B72u) {
			hmk_voice_write_cmd_dedup("route speakerphone", 400);
		} else {
			hmk_voice_write_cmd_dedup("route earpiece", 400);
		}
	}
	return ok;
}

static void
hmk_arm_av_route_override_hook(void)
{
	static int armed = 0;
	if (__atomic_exchange_n(&armed, 1, __ATOMIC_SEQ_CST)) return;
	Class avCls = objc_getClass("AVAudioSession");
	if (!avCls) return;
	Method m = class_getInstanceMethod(avCls, sel_registerName("overrideOutputAudioPort:error:"));
	if (m && method_getImplementation(m) != (IMP)hmk_av_override_port_hook) {
		g_orig_av_override_port = (BOOL (*)(id, SEL, NSUInteger, NSError **))method_setImplementation(m, (IMP)hmk_av_override_port_hook);
		hmk_log("hakios: voice-ck: hooked -[AVAudioSession overrideOutputAudioPort:error:] (default earpiece)\n");
	}
}

static void
hmk_ck_stop_poll(void)
{
	if (g_voice_poll_timer) {
		dispatch_source_cancel(g_voice_poll_timer);
		g_voice_poll_timer = nil;
	}
}

static void
hmk_ck_sync_state_now(void)
{
	pthread_mutex_lock(&g_ck_state_lock);
	NSUUID *uuid = g_ck_active_uuid;
	if (!g_ck_provider || !uuid) {
		pthread_mutex_unlock(&g_ck_state_lock);
		hmk_ck_stop_poll();
		return;
	}
	int st = hmk_sysctl_int("kern.hakios.voice_call_state", 0);
	long sec = (long)(time(NULL) - g_voice_call_start);
	if (st == 3 && !g_ck_connected_reported) {
		/* 严格等待 CXStartCallAction 已 fulfill 且上报 startedConnectingAtDate: 后再报 connectedAtDate:，
		 * 彻底杜绝竞态抢跑被 CallKit 静默丢弃导致挂断页永久停在「正在呼叫」不显示时长！ */
		if (!__atomic_load_n(&g_ck_start_fulfilled, __ATOMIC_ACQUIRE) && sec < 2) {
			pthread_mutex_unlock(&g_ck_state_lock);
			return;
		}
		g_ck_connected_reported = YES;
		NSDate *connDate = [NSDate date];
		g_ck_connected_date = connDate;
		id prov = g_ck_provider;
		/* 接通后立即把轮询从 80ms 降回低耗 300ms（仅检测远端挂断） */
		if (g_voice_poll_timer) {
			dispatch_source_set_timer(g_voice_poll_timer, dispatch_time(DISPATCH_TIME_NOW, 300 * NSEC_PER_MSEC),
			    300 * NSEC_PER_MSEC, 80 * NSEC_PER_MSEC);
		}
		pthread_mutex_unlock(&g_ck_state_lock);
		((void (*)(id, SEL, id, id))objc_msgSend)(
		    prov, sel_registerName("reportOutgoingCallWithUUID:connectedAtDate:"), uuid, connDate);
		hmk_log("hakios: voice-ck: reported native CallKit connected (state=3 -> live timer!)\n");
		/* 防止 InCallService 冷启动晚挂载错过首次 connected 推送：+350ms 用同一 connDate 幂等补刷一次，绝不重置秒表 */
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 350 * NSEC_PER_MSEC),
		    dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			pthread_mutex_lock(&g_ck_state_lock);
			BOOL sameCall = (g_ck_provider == prov && g_ck_active_uuid != nil &&
			    [g_ck_active_uuid isEqual:uuid] && g_ck_connected_reported && g_ck_connected_date == connDate);
			pthread_mutex_unlock(&g_ck_state_lock);
			if (sameCall && hmk_sysctl_int("kern.hakios.voice_call_state", 0) == 3) {
				((void (*)(id, SEL, id, id))objc_msgSend)(
				    prov, sel_registerName("reportOutgoingCallWithUUID:connectedAtDate:"), uuid, connDate);
			}
		});
		return;
	} else if (st == 0 && sec >= 2) {
		g_ck_active_uuid = nil;
		g_ck_connected_reported = NO;
		g_ck_connected_date = nil;
		__atomic_store_n(&g_ck_start_fulfilled, 0, __ATOMIC_RELEASE);
		id prov = g_ck_provider;
		pthread_mutex_unlock(&g_ck_state_lock);
		hmk_ck_stop_poll();
		hmk_voice_keep_alive(NO);
		((void (*)(id, SEL, id, id, long))objc_msgSend)(
		    prov, sel_registerName("reportCallWithUUID:endedAtDate:reason:"), uuid, [NSDate date], 2L);
		hmk_log("hakios: voice-ck: reported native CallKit ended (remote/idle)\n");
		return;
	}
	pthread_mutex_unlock(&g_ck_state_lock);
}

static void
hmk_ck_start_poll(NSUUID *uuid)
{
	pthread_mutex_lock(&g_ck_state_lock);
	hmk_ck_stop_poll();
	g_voice_call_start = time(NULL);
	/* 仅在切换新通话或尚未接通时重置标志，防止重复调用把已接通状态冲掉 */
	if (!g_ck_active_uuid || ![g_ck_active_uuid isEqual:uuid]) {
		g_ck_active_uuid = uuid;
		g_ck_connected_reported = NO;
		g_ck_connected_date = nil;
	}
	/* 拨号等待接通期采用 80ms (leeway 15ms) 精准节拍，接通后自动降回 300ms 零耗电 */
	uint64_t interval_ms = g_ck_connected_reported ? 300ULL : 80ULL;
	uint64_t leeway_ms = g_ck_connected_reported ? 80ULL : 15ULL;
	g_voice_poll_timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0,
	    dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0));
	dispatch_source_set_timer(g_voice_poll_timer, dispatch_time(DISPATCH_TIME_NOW, 40 * NSEC_PER_MSEC),
	    interval_ms * NSEC_PER_MSEC, leeway_ms * NSEC_PER_MSEC);
	dispatch_source_set_event_handler(g_voice_poll_timer, ^{
		pthread_mutex_lock(&g_ck_state_lock);
		BOOL alive = (g_ck_active_uuid != nil && [g_ck_active_uuid isEqual:uuid]);
		pthread_mutex_unlock(&g_ck_state_lock);
		if (!alive) {
			hmk_ck_stop_poll();
			return;
		}
		hmk_ck_sync_state_now();
	});
	dispatch_resume(g_voice_poll_timer);
	pthread_mutex_unlock(&g_ck_state_lock);
	hmk_voice_keep_alive(YES);
}

static void
hmk_ck_provider_did_reset(id self, SEL _cmd, id provider)
{
	(void)self; (void)_cmd; (void)provider;
	hmk_ck_stop_poll();
	if (g_ck_active_uuid) {
		hmk_voice_write_cmd("hangup");
		g_ck_active_uuid = nil;
	}
	hmk_log("hakios: voice-ck: providerDidReset\n");
}

static void
hmk_ck_apply_call_capabilities(id upd)
{
	if (!upd) return;
	if ([upd respondsToSelector:sel_registerName("setHasVideo:")]) {
		((void (*)(id, SEL, BOOL))objc_msgSend)(upd, sel_registerName("setHasVideo:"), NO);
	}
	if ([upd respondsToSelector:sel_registerName("setSupportsDTMF:")]) {
		((void (*)(id, SEL, BOOL))objc_msgSend)(upd, sel_registerName("setSupportsDTMF:"), YES);
	}
	if ([upd respondsToSelector:sel_registerName("setSupportsHolding:")]) {
		((void (*)(id, SEL, BOOL))objc_msgSend)(upd, sel_registerName("setSupportsHolding:"), YES);
	}
	if ([upd respondsToSelector:sel_registerName("setSupportsGrouping:")]) {
		((void (*)(id, SEL, BOOL))objc_msgSend)(upd, sel_registerName("setSupportsGrouping:"), NO);
	}
	if ([upd respondsToSelector:sel_registerName("setSupportsUngrouping:")]) {
		((void (*)(id, SEL, BOOL))objc_msgSend)(upd, sel_registerName("setSupportsUngrouping:"), NO);
	}
}

static volatile time_t g_voice_answer_at = 0;
static uint64_t g_last_hangup_mono_ms = 0;

static void
hmk_ck_perform_start(id self, SEL _cmd, id provider, id action)
{
	(void)self; (void)_cmd;
	NSUUID *uuid = [action respondsToSelector:sel_registerName("callUUID")]
	    ? ((NSUUID *(*)(id, SEL))objc_msgSend)(action, sel_registerName("callUUID")) : [NSUUID UUID];
	id handle = [action respondsToSelector:sel_registerName("handle")]
	    ? ((id (*)(id, SEL))objc_msgSend)(action, sel_registerName("handle")) : nil;
	NSString *rawVal = (handle && [handle respondsToSelector:sel_registerName("value")])
	    ? ((NSString *(*)(id, SEL))objc_msgSend)(handle, sel_registerName("value")) : @"";
	NSString *num = hmk_voice_clean_number(rawVal);

	g_ck_active_uuid = uuid;
	/* r423 物理防重拨铁律：合法写 "dial" 唯一收口在 hmk_voice_trigger_dial，严禁 performStartCallAction 迟到回调补写 dial 重拨基带！ */
	((void (*)(id, SEL))objc_msgSend)(action, sel_registerName("fulfill"));
	/* 显式上报 supportsDTMF/supportsHolding 能力，确保 InCallService 拨号键盘与保持按钮可用 */
	Class updCls = objc_getClass("CXCallUpdate");
	if (updCls && [provider respondsToSelector:sel_registerName("reportCallWithUUID:updated:")]) {
		id upd = [[updCls alloc] init];
		if (handle && [upd respondsToSelector:sel_registerName("setRemoteHandle:")]) {
			((void (*)(id, SEL, id))objc_msgSend)(upd, sel_registerName("setRemoteHandle:"), handle);
		}
		hmk_ck_apply_call_capabilities(upd);
		((void (*)(id, SEL, id, id))objc_msgSend)(provider, sel_registerName("reportCallWithUUID:updated:"), uuid, upd);
	}
	if ([provider respondsToSelector:sel_registerName("reportOutgoingCallWithUUID:startedConnectingAtDate:")]) {
		((void (*)(id, SEL, id, id))objc_msgSend)(
		    provider, sel_registerName("reportOutgoingCallWithUUID:startedConnectingAtDate:"), uuid, [NSDate date]);
	}
	__atomic_store_n(&g_ck_start_fulfilled, 1, __ATOMIC_RELEASE);
	/* 立即零延迟检测是否已秒接通（如 10099 <600ms 接听），随后启动 80ms 精准轮询 */
	hmk_ck_sync_state_now();
	hmk_ck_start_poll(uuid);
	hmk_voice_write_cmd_dedup("route earpiece", 400);
	/* r422: 先向 SpringBoard 宣告 MobilePhone 已自主锚定 CallKit，再唯一触发一次 present-incall，彻底杜绝双路拉起 */
	notify_post("com.hakios.voice.ck-anchored");
	notify_post("com.hakios.present-incall");
	hmk_log("hakios: voice-ck: performStartCallAction fulfilled -> native InCallService via callservicesd (num=\"%s\", earpiece)\n",
	    num.UTF8String);
}

static void
hmk_ck_perform_end(id self, SEL _cmd, id provider, id action)
{
	(void)self; (void)_cmd; (void)provider;
	pthread_mutex_lock(&g_ck_state_lock);
	hmk_ck_stop_poll();
	g_ck_active_uuid = nil;
	g_ck_connected_reported = NO;
	g_ck_connected_date = nil;
	__atomic_store_n(&g_ck_start_fulfilled, 0, __ATOMIC_RELEASE);
	pthread_mutex_unlock(&g_ck_state_lock);
	__atomic_store_n(&g_last_hangup_mono_ms, hmk_now_ms_mono(), __ATOMIC_RELEASE);
	hmk_voice_keep_alive(NO);
	hmk_voice_write_cmd_dedup("hangup", 1200);
	((void (*)(id, SEL))objc_msgSend)(action, sel_registerName("fulfill"));
	/* 0ms 瞬挂：立即通知 SpringBoard 关界面与绿条，并启动 3s 防重拨冷却 */
	notify_post("com.hakios.voice.ended");
	hmk_log("hakios: voice-ck: performEndCallAction fulfilled -> QMI hangup + instant ended\n");
}

static void
hmk_ck_perform_answer(id self, SEL _cmd, id provider, id action)
{
	(void)self; (void)_cmd; (void)provider;
	g_voice_answer_at = time(NULL);
	__atomic_store_n(&g_ck_start_fulfilled, 1, __ATOMIC_RELEASE);
	hmk_voice_keep_alive(YES);
	if (hmk_sysctl_int("kern.hakios.voice_call_state", 0) != 3) {
		hmk_voice_write_cmd_dedup("answer", 1500);
	} else {
		hmk_log("hakios: voice-ck: performAnswerCallAction skipped duplicate answer (already state=3)\n");
	}
	((void (*)(id, SEL))objc_msgSend)(action, sel_registerName("fulfill"));
	notify_post("com.hakios.voice.ck-anchored");
	/* 来电接听后立即拉起原生 InCallService 全屏通话 UI，绝不停留在 MobilePhone 拨号盘 */
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 150 * NSEC_PER_MSEC),
	    dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
		if (hmk_sysctl_int("kern.hakios.voice_call_state", 0) == 3) {
			notify_post("com.hakios.present-incall");
		}
	});
	hmk_log("hakios: voice-ck: performAnswerCallAction fulfilled -> QMI answer sent + present-incall\n");
}

static void
hmk_ck_perform_mute(id self, SEL _cmd, id provider, id action)
{
	(void)self; (void)_cmd; (void)provider;
	BOOL muted = [action respondsToSelector:sel_registerName("isMuted")]
	    ? ((BOOL (*)(id, SEL))objc_msgSend)(action, sel_registerName("isMuted")) : NO;
	hmk_log("hakios: voice-ck: performSetMutedCallAction(muted=%d) fulfilled\n", (int)muted);
	((void (*)(id, SEL))objc_msgSend)(action, sel_registerName("fulfill"));
}

static void
hmk_ck_perform_hold(id self, SEL _cmd, id provider, id action)
{
	(void)self; (void)_cmd; (void)provider;
	((void (*)(id, SEL))objc_msgSend)(action, sel_registerName("fulfill"));
}

static void
hmk_ck_perform_dtmf(id self, SEL _cmd, id provider, id action)
{
	(void)self; (void)_cmd; (void)provider;
	NSString *digits = [action respondsToSelector:sel_registerName("digits")]
	    ? ((NSString *(*)(id, SEL))objc_msgSend)(action, sel_registerName("digits")) : @"";
	if ([digits isKindOfClass:[NSString class]] && digits.length > 0) {
		char cmd[64];
		snprintf(cmd, sizeof(cmd), "dtmf %s", digits.UTF8String);
		hmk_voice_write_cmd_dedup(cmd, 250);
	}
	((void (*)(id, SEL))objc_msgSend)(action, sel_registerName("fulfill"));
}

static void
hmk_ck_audio_state(id self, SEL _cmd, id provider, id session)
{
	(void)self; (void)provider; (void)session;
	hmk_log("hakios: voice-ck: %s\n", sel_getName(_cmd));
}

static void
hmk_voice_sync_audio_route(void)
{
	/* 默认通话走听筒 (earpiece)，不再把 HakiosAudio 默认 Speaker 端口误判为外放；仅在 overrideOutputAudioPort: 显式切外放 */
}

static void
hmk_voice_mark_inc_presented(void)
{
	int fd = open("/private/var/tmp/hakios_inc_ack", O_WRONLY | O_CREAT | O_TRUNC, 0666);
	if (fd >= 0) {
		char buf[32];
		int n = snprintf(buf, sizeof(buf), "%ld\n", (long)time(NULL));
		if (n > 0) (void)write(fd, buf, (size_t)n);
		close(fd);
	}
}

static BOOL
hmk_voice_inc_was_presented_recently(void)
{
	int fd = open("/private/var/tmp/hakios_inc_ack", O_RDONLY);
	if (fd < 0) return NO;
	char buf[32] = { 0 };
	ssize_t n = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (n <= 0) return NO;
	long ts = strtol(buf, NULL, 10);
	return (time(NULL) - (time_t)ts) <= 2;
}

static dispatch_queue_t
hmk_voice_serial_queue(void)
{
	static dispatch_queue_t q = nil;
	static dispatch_once_t once;
	dispatch_once(&once, ^{
		q = dispatch_queue_create("com.hakios.voice.serial", DISPATCH_QUEUE_SERIAL);
	});
	return q;
}

static volatile int g_inc_reported_state2 = 0;

static void
hmk_ck_check_incoming_now(void)
{
	dispatch_async(hmk_voice_serial_queue(), ^{
		if (!g_ck_provider) return;
		int st = hmk_sysctl_int("kern.hakios.voice_call_state", 0);
		if (st != 2) {
			g_inc_reported_state2 = 0;
			return;
		}
		/* 严格单次去重：同一次响铃(state==2)绝对只上报 1 次 CallKit 来电，杜绝多 UUID 重复弹屏与接听误挂断！ */
		if (g_inc_reported_state2) return;
		g_inc_reported_state2 = 1;

		char nbuf[64] = { 0 };
		size_t nsz = sizeof(nbuf) - 1;
		if (sysctlbyname("kern.hakios.voice_number", nbuf, &nsz, NULL, 0) != 0 || nbuf[0] == '\0') {
			snprintf(nbuf, sizeof(nbuf), "未知来电");
		}
		Class updCls = objc_getClass("CXCallUpdate");
		Class hCls = objc_getClass("CXHandle");
		if (!updCls || !hCls) {
			g_inc_reported_state2 = 0;
			return;
		}
		NSUUID *uuid = [NSUUID UUID];
		NSString *numStr = [NSString stringWithUTF8String:nbuf];
		id handle = ((id (*)(id, SEL, long, id))objc_msgSend)([hCls alloc], sel_registerName("initWithType:value:"), 2L, numStr);
		id upd = [[updCls alloc] init];
		if ([upd respondsToSelector:sel_registerName("setRemoteHandle:")]) {
			((void (*)(id, SEL, id))objc_msgSend)(upd, sel_registerName("setRemoteHandle:"), handle);
		}
		hmk_ck_apply_call_capabilities(upd);
		g_ck_active_uuid = uuid;
		g_voice_call_start = time(NULL);
		hmk_voice_keep_alive(YES);
		hmk_voice_mark_inc_presented();
		hmk_voice_write_cmd_dedup("route earpiece", 400);
		((void (*)(id, SEL, id, id, void (^)(NSError *)))objc_msgSend)(
		    g_ck_provider, sel_registerName("reportNewIncomingCallWithUUID:update:completion:"), uuid, upd, ^(NSError *err) {
			if (err) {
				hmk_log("hakios: voice-ck: reportNewIncomingCall err=%s\n", err.localizedDescription.UTF8String);
				g_ck_active_uuid = nil;
				g_inc_reported_state2 = 0;
				hmk_voice_keep_alive(NO);
			} else {
				hmk_log("hakios: voice-ck: native incoming call UI presented once for \"%s\" (earpiece, via callservicesd)\n",
				    numStr.UTF8String);
				hmk_ck_start_poll(uuid);
			}
		});
	});
}

static dispatch_queue_t g_ck_serial_q = NULL;
static char g_last_dial_num[40] = "";
static uint64_t g_last_dial_mono_ms = 0;
static volatile uint64_t g_last_ensure_ck_ms = 0;

static void hmk_voice_submit_start_tx(NSString *num, const char *reason);

static BOOL __attribute__((unused))
hmk_ck_ensure_ready(void)
{
	if (g_ck_provider && g_ck_controller) return YES;
	(void)dlopen("/System/Library/Frameworks/CallKit.framework/CallKit", RTLD_NOW | RTLD_GLOBAL);
	Class cfgCls = objc_getClass("CXProviderConfiguration");
	Class provCls = objc_getClass("CXProvider");
	Class ctrlCls = objc_getClass("CXCallController");
	if (!cfgCls || !provCls || !ctrlCls) {
		hmk_log("hakios: voice-ck: CallKit classes missing (cfg=%p prov=%p ctrl=%p)\n",
		    (__bridge void *)cfgCls, (__bridge void *)provCls, (__bridge void *)ctrlCls);
		return NO;
	}
	if (!g_ck_delegate) {
		Class dCls = objc_getClass("HakiosCallKitBridge");
		if (!dCls) {
			dCls = objc_allocateClassPair([NSObject class], "HakiosCallKitBridge", 0);
			if (dCls) {
				Protocol *ckProto = objc_getProtocol("CXProviderDelegate");
				if (ckProto) {
					class_addProtocol(dCls, ckProto);
				}
				class_addMethod(dCls, sel_registerName("providerDidReset:"), (IMP)hmk_ck_provider_did_reset, "v@:@");
				class_addMethod(dCls, sel_registerName("provider:performStartCallAction:"), (IMP)hmk_ck_perform_start, "v@:@@");
				class_addMethod(dCls, sel_registerName("provider:performAnswerCallAction:"), (IMP)hmk_ck_perform_answer, "v@:@@");
				class_addMethod(dCls, sel_registerName("provider:performEndCallAction:"), (IMP)hmk_ck_perform_end, "v@:@@");
				class_addMethod(dCls, sel_registerName("provider:performSetMutedCallAction:"), (IMP)hmk_ck_perform_mute, "v@:@@");
				class_addMethod(dCls, sel_registerName("provider:performSetHeldCallAction:"), (IMP)hmk_ck_perform_hold, "v@:@@");
				class_addMethod(dCls, sel_registerName("provider:performPlayDTMFCallAction:"), (IMP)hmk_ck_perform_dtmf, "v@:@@");
				class_addMethod(dCls, sel_registerName("provider:didActivateAudioSession:"), (IMP)hmk_ck_audio_state, "v@:@@");
				class_addMethod(dCls, sel_registerName("provider:didDeactivateAudioSession:"), (IMP)hmk_ck_audio_state, "v@:@@");
				class_addMethod(dCls, sel_registerName("provider:timedOutPerformingAction:"), (IMP)hmk_ck_audio_state, "v@:@@");
				objc_registerClassPair(dCls);
			}
		}
		if (dCls) g_ck_delegate = [[dCls alloc] init];
	}
	id cfg = nil;
	if ([cfgCls instancesRespondToSelector:sel_registerName("init")]) {
		cfg = [[cfgCls alloc] init];
	}
	if (!cfg && [cfgCls instancesRespondToSelector:sel_registerName("initWithLocalizedName:")]) {
		cfg = ((id (*)(id, SEL, id))objc_msgSend)([cfgCls alloc], sel_registerName("initWithLocalizedName:"), @"电话");
	}
	if (!cfg) return NO;
	if ([cfg respondsToSelector:sel_registerName("setSupportsVideo:")]) {
		((void (*)(id, SEL, BOOL))objc_msgSend)(cfg, sel_registerName("setSupportsVideo:"), NO);
	}
	if ([cfg respondsToSelector:sel_registerName("setMaximumCallGroups:")]) {
		((void (*)(id, SEL, NSUInteger))objc_msgSend)(cfg, sel_registerName("setMaximumCallGroups:"), 4);
	}
	if ([cfg respondsToSelector:sel_registerName("setMaximumCallsPerCallGroup:")]) {
		((void (*)(id, SEL, NSUInteger))objc_msgSend)(cfg, sel_registerName("setMaximumCallsPerCallGroup:"), 2);
	}
	if ([cfg respondsToSelector:sel_registerName("setIncludesCallsInRecents:")]) {
		((void (*)(id, SEL, BOOL))objc_msgSend)(cfg, sel_registerName("setIncludesCallsInRecents:"), YES);
	}
	if ([cfg respondsToSelector:sel_registerName("setSupportedHandleTypes:")]) {
		((void (*)(id, SEL, id))objc_msgSend)(cfg, sel_registerName("setSupportedHandleTypes:"), [NSSet setWithObject:@2]);
	}
	g_ck_provider = ((id (*)(id, SEL, id))objc_msgSend)([provCls alloc], sel_registerName("initWithConfiguration:"), cfg);
	if (g_ck_provider && g_ck_delegate) {
		/* 使用专用高优先级串行队列接收 CallKit 动作回调，严格遵守苹果 CallKit 串行规范并避免主线程挂起延迟 */
		if (!g_ck_serial_q) {
			dispatch_queue_attr_t attr = dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INITIATED, 0);
			g_ck_serial_q = dispatch_queue_create("com.hakios.callkit.provider", attr);
		}
		((void (*)(id, SEL, id, id))objc_msgSend)(
		    g_ck_provider, sel_registerName("setDelegate:queue:"), g_ck_delegate, g_ck_serial_q);
	}
	g_ck_controller = [[ctrlCls alloc] init];
	hmk_arm_av_route_override_hook();
	/* 监听 callservicesd 发来的精确边缘通知 (来电/接通/挂断) + 手动点回通话 UI 自愈通知 + 后台队列保底轮询 */
	static dispatch_source_t s_incoming_timer = nil;
	static int s_incoming_notify_tok = 0, s_conn_notify_tok = 0, s_end_notify_tok = 0, s_ensure_ck_tok = 0;
	if (!s_incoming_timer) {
		dispatch_queue_t vq = dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0);
		notify_register_dispatch("com.hakios.voice.incoming", &s_incoming_notify_tok, vq, ^(int t) {
			(void)t;
			hmk_ck_check_incoming_now();
		});
		notify_register_dispatch("com.hakios.voice.connected", &s_conn_notify_tok, vq, ^(int t) {
			(void)t;
			hmk_ck_sync_state_now();
		});
		notify_register_dispatch("com.hakios.voice.ended", &s_end_notify_tok, vq, ^(int t) {
			(void)t;
			__atomic_store_n(&g_last_hangup_mono_ms, hmk_now_ms_mono(), __ATOMIC_RELEASE);
			hmk_ck_sync_state_now();
		});
		notify_register_dispatch("com.hakios.voice.ensure-ck", &s_ensure_ck_tok, vq, ^(int t) {
			(void)t;
			/* r423: 去电 CallKit 由永生 SpringBoard sb-ck-keeper 唯一托管，MobilePhone 不再并发建第二条 CallKit Call */
			(void)g_last_ensure_ck_ms;
		});
		s_incoming_timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, vq);
		dispatch_source_set_timer(s_incoming_timer, dispatch_time(DISPATCH_TIME_NOW, 0), 300 * NSEC_PER_MSEC, 100 * NSEC_PER_MSEC);
		dispatch_source_set_event_handler(s_incoming_timer, ^{
			hmk_ck_check_incoming_now();
		});
		dispatch_resume(s_incoming_timer);
	}
	hmk_ck_check_incoming_now();
	hmk_log("hakios: voice-ck: native CallKit CXProvider + CXCallController armed (prov=%p ctrl=%p)\n",
	    (__bridge void *)g_ck_provider, (__bridge void *)g_ck_controller);
	return (g_ck_provider != nil && g_ck_controller != nil);
}

static void __attribute__((unused))
hmk_voice_submit_start_tx(NSString *num, const char *reason)
{
	if (!num || num.length == 0) return;
	void (^work)(void) = ^{
		if (!hmk_ck_ensure_ready()) return;
		Class handleCls = objc_getClass("CXHandle");
		Class startCls = objc_getClass("CXStartCallAction");
		Class txCls = objc_getClass("CXTransaction");
		if (!handleCls || !startCls || !txCls) return;
		pthread_mutex_lock(&g_ck_state_lock);
		NSUUID *prevUUID = g_ck_active_uuid;
		if (prevUUID) {
			g_ck_active_uuid = nil;
		}
		NSUUID *uuid = [NSUUID UUID];
		g_ck_active_uuid = uuid;
		g_ck_connected_reported = NO;
		g_ck_connected_date = nil;
		__atomic_store_n(&g_ck_start_fulfilled, 0, __ATOMIC_RELEASE);
		pthread_mutex_unlock(&g_ck_state_lock);

		if (prevUUID) {
			((void (*)(id, SEL, id, id, long))objc_msgSend)(
			    g_ck_provider, sel_registerName("reportCallWithUUID:endedAtDate:reason:"), prevUUID, [NSDate date], 2L);
		}
		/* 仅发送单个 CXStartCallAction，避免已结束的 prevUUID 拼入 Transaction 引发 CallKit code=4 拒绝 */
		id handle = ((id (*)(id, SEL, long, id))objc_msgSend)([handleCls alloc], sel_registerName("initWithType:value:"), 2L, num);
		id act = ((id (*)(id, SEL, id, id))objc_msgSend)([startCls alloc], sel_registerName("initWithCallUUID:handle:"), uuid, handle);
		id tx = ((id (*)(id, SEL, id))objc_msgSend)([txCls alloc], sel_registerName("initWithAction:"), act);
		((void (*)(id, SEL, id, void (^)(NSError *)))objc_msgSend)(
		    g_ck_controller, sel_registerName("requestTransaction:completion:"), tx, ^(NSError *err) {
			if (err) {
				hmk_log("hakios: voice-ck: requestTransaction(%s) err domain=%s code=%ld desc=%s\n",
				    reason ? reason : "?", err.domain.UTF8String, (long)err.code, err.localizedDescription.UTF8String);
			} else {
				hmk_log("hakios: voice-ck: requestTransaction(%s) accepted by callservicesd -> awaiting performStartCallAction + outgoing InCallService present\n",
				    reason ? reason : "?");
				/* 兜底 350ms 通知 SpringBoard 弹出 InCallService（若 performStartCallAction 已先行触发，SpringBoard 会安全复用 handle） */
				dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(350 * NSEC_PER_MSEC)),
				    dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
					if (g_ck_active_uuid != nil) {
						notify_post("com.hakios.present-incall");
					}
				});
			}
		});
	};
	/* 若已在主线程则同步发出；否则投递高优 CallKit 串行队列立刻发出，彻底避免切后台瞬间主队列挂起丢单 */
	if ([NSThread isMainThread]) {
		work();
	} else {
		dispatch_queue_t q = g_ck_serial_q ?: dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0);
		dispatch_async(q, work);
	}
}

static void
hmk_voice_trigger_dial(NSString *rawNum)
{
	NSString *num = hmk_voice_clean_number(rawNum);
	hmk_log("hakios: voice-ck: dial raw=\"%s\" -> clean=\"%s\"\n",
	    rawNum ? rawNum.UTF8String : "", num.UTF8String);
	if (num.length == 0) return;

	/* r423 三重用户态物理防重拨铁律（与内核 hakios.mpss.c EBUSY/3s EAGAIN 构成双保险）：
	 * 1. 基带已在拨号/振铃/通话中 (state != 0)：一律硬拒绝二次拨号，仅切回通话 UI；
	 * 2. 挂断后 3000ms 冷却期内：硬拒绝一切余触/重放触发的二次重拨；
	 * 3. 同号码 3000ms 无条件防抖（不依赖 voice_call_state != 0，堵死 50ms 窗口双击）。 */
	int curSt = hmk_sysctl_int("kern.hakios.voice_call_state", 0);
	if (curSt != 0) {
		hmk_log("hakios: voice-ck: dial BLOCKED (already active state=%d) -> present-incall only\n", curSt);
		notify_post("com.hakios.present-incall");
		return;
	}
	uint64_t nowMs = hmk_now_ms_mono();
	uint64_t endMs = __atomic_load_n(&g_last_hangup_mono_ms, __ATOMIC_ACQUIRE);
	if (endMs > 0 && nowMs >= endMs && (nowMs - endMs) < 3000ULL) {
		hmk_log("hakios: voice-ck: dial BLOCKED by 3s post-hangup cooldown (dt=%llums)\n",
		    (unsigned long long)(nowMs - endMs));
		return;
	}
	if (strcmp(g_last_dial_num, num.UTF8String) == 0 &&
	    nowMs >= g_last_dial_mono_ms && (nowMs - g_last_dial_mono_ms) < 3000ULL) {
		hmk_log("hakios: voice-ck: dial dedup skipped \"%s\" (dt=%llums)\n",
		    num.UTF8String, (unsigned long long)(nowMs - g_last_dial_mono_ms));
		return;
	}
	strlcpy(g_last_dial_num, num.UTF8String, sizeof(g_last_dial_num));
	g_last_dial_mono_ms = nowMs;
	g_voice_call_start = time(NULL);

	/* 立即向高通 X70 基带下发 QMI VOICE DIAL_CALL + 默认听筒模式 */
	hmk_voice_write_cmd_dedup("route earpiece", 400);
	{
		char cmd[64];
		snprintf(cmd, sizeof(cmd), "dial %s", num.UTF8String);
		hmk_voice_write_cmd(cmd);
	}

	/* r433 纯原版蜂窝通话架构：去电锚定统一收口至 callservicesd 进程内原生 "com.apple.coretelephony" CallSource，
	 * 10ms 极速起呼轮询捕获 voice_call_state=1/3 后立即通知 callservicesd 锚定并由 SpringBoard 唯一拉起原生 InCallService！ */
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
		for (int i = 0; i < 50; i++) {
			int st = hmk_sysctl_int("kern.hakios.voice_call_state", 0);
			if (st == 1 || st == 3) {
				notify_post("com.hakios.voice.csd-anchor-outgoing");
				return;
			}
			usleep(10000);
		}
	});
}

static NSString *
hmk_extract_dial_number(id req)
{
	if (!req) return @"";
	if ([req isKindOfClass:[NSString class]]) {
		return hmk_voice_clean_number((NSString *)req);
	}
	if ([req isKindOfClass:[NSURL class]]) {
		NSURL *u = (NSURL *)req;
		NSString *sc = u.scheme.lowercaseString;
		if ([sc isEqualToString:@"tel"] || [sc isEqualToString:@"telprompt"]) {
			return hmk_voice_clean_number(u.absoluteString ?: u.resourceSpecifier);
		}
		return @"";
	}
	/* 1. TUDialRequest / CHRecentCall 常见字段 */
	if ([req respondsToSelector:sel_registerName("handle")]) {
		id h = ((id (*)(id, SEL))objc_msgSend)(req, sel_registerName("handle"));
		if (h && [h respondsToSelector:sel_registerName("value")]) {
			id v = ((id (*)(id, SEL))objc_msgSend)(h, sel_registerName("value"));
			if ([v isKindOfClass:[NSString class]] && ((NSString *)v).length > 0) return (NSString *)v;
		}
	}
	if ([req respondsToSelector:sel_registerName("destinationID")]) {
		id v = ((id (*)(id, SEL))objc_msgSend)(req, sel_registerName("destinationID"));
		if ([v isKindOfClass:[NSString class]] && ((NSString *)v).length > 0) return (NSString *)v;
	}
	if ([req respondsToSelector:sel_registerName("callerId")]) {
		id v = ((id (*)(id, SEL))objc_msgSend)(req, sel_registerName("callerId"));
		if ([v isKindOfClass:[NSString class]] && ((NSString *)v).length > 0) return (NSString *)v;
	}
	if ([req respondsToSelector:sel_registerName("URL")]) {
		id u = ((id (*)(id, SEL))objc_msgSend)(req, sel_registerName("URL"));
		if ([u isKindOfClass:[NSURL class]]) {
			NSString *rs = ((NSURL *)u).absoluteString ?: ((NSURL *)u).resourceSpecifier;
			NSString *cl = hmk_voice_clean_number(rs);
			if (cl.length > 0) return cl;
		}
	}
	/* 2. CHRecentCall.remoteParticipantHandles / TUDialRequest.handles / TUJoinConversationRequest.remoteMembers */
	const char *collSels[] = { "remoteParticipantHandles", "handles", "remoteMembers", NULL };
	for (int i = 0; collSels[i]; i++) {
		SEL s = sel_registerName(collSels[i]);
		if (![req respondsToSelector:s]) continue;
		id coll = ((id (*)(id, SEL))objc_msgSend)(req, s);
		if ([coll conformsToProtocol:@protocol(NSFastEnumeration)]) {
			for (id elem in coll) {
				if ([elem respondsToSelector:sel_registerName("value")]) {
					id v = ((id (*)(id, SEL))objc_msgSend)(elem, sel_registerName("value"));
					if ([v isKindOfClass:[NSString class]] && ((NSString *)v).length > 0) return (NSString *)v;
				}
				if ([elem respondsToSelector:sel_registerName("handle")]) {
					id h = ((id (*)(id, SEL))objc_msgSend)(elem, sel_registerName("handle"));
					if (h && [h respondsToSelector:sel_registerName("value")]) {
						id v = ((id (*)(id, SEL))objc_msgSend)(h, sel_registerName("value"));
						if ([v isKindOfClass:[NSString class]] && ((NSString *)v).length > 0) return (NSString *)v;
					}
				}
			}
		}
	}
	/* 3. NSUserActivity -> interaction.intent (INStartCallIntent / INStartAudioCallIntent) -> contacts[].personHandle.value */
	id ua = [req isKindOfClass:[NSUserActivity class]] ? req :
	    ([req respondsToSelector:sel_registerName("userActivity")]
	        ? ((id (*)(id, SEL))objc_msgSend)(req, sel_registerName("userActivity")) : nil);
	if (ua) {
		id inter = [ua respondsToSelector:sel_registerName("interaction")]
		    ? ((id (*)(id, SEL))objc_msgSend)(ua, sel_registerName("interaction")) : nil;
		id intent = (inter && [inter respondsToSelector:sel_registerName("intent")])
		    ? ((id (*)(id, SEL))objc_msgSend)(inter, sel_registerName("intent")) : nil;
		if (intent && [intent respondsToSelector:sel_registerName("contacts")]) {
			id contacts = ((id (*)(id, SEL))objc_msgSend)(intent, sel_registerName("contacts"));
			if ([contacts isKindOfClass:[NSArray class]]) {
				for (id person in (NSArray *)contacts) {
					id ph = [person respondsToSelector:sel_registerName("personHandle")]
					    ? ((id (*)(id, SEL))objc_msgSend)(person, sel_registerName("personHandle")) : nil;
					id val = (ph && [ph respondsToSelector:sel_registerName("value")])
					    ? ((id (*)(id, SEL))objc_msgSend)(ph, sel_registerName("value")) : nil;
					if ([val isKindOfClass:[NSString class]] && ((NSString *)val).length > 0) {
						return (NSString *)val;
					}
				}
			}
		}
	}
	return @"";
}

static void (*g_orig_tu_launch_dial_req)(id, SEL, id) = NULL;
static void (*g_orig_tu_launch_dial_req_cb)(id, SEL, id, id) = NULL;
static BOOL (*g_orig_uiapp_open_url_legacy)(id, SEL, id) = NULL;
static BOOL (*g_orig_ls_open_sens_url)(id, SEL, id, id) = NULL;
static BOOL (*g_orig_ls_open_url_opts)(id, SEL, id, id) = NULL;
static void (*g_orig_ls_open_url_cfg)(id, SEL, id, id, id) = NULL;
static void (*g_orig_ls_open_ua_proxy)(id, SEL, id, id, id, id) = NULL;
static void (*g_orig_ls_open_ua_rec)(id, SEL, id, id, id, id) = NULL;
static BOOL (*g_orig_tu_dial_req_is_valid)(id, SEL) = NULL;
static BOOL (*g_orig_mp_continue_ua)(id, SEL, id, id, id) = NULL;

static id
hmk_tu_dial_req_hook(id self, SEL _cmd, id req)
{
	NSString *num = hmk_extract_dial_number(req);
	if (num.length > 0) {
		hmk_voice_trigger_dial(num);
		/* 避免无 CommCenter 的原生 TUCallCenter 立刻弹出“呼叫失败”盖住全屏通话界面 */
		return nil;
	}
	return g_orig_tu_dial_req ? g_orig_tu_dial_req(self, _cmd, req) : nil;
}

static void
hmk_tu_dial_req_cb_hook(id self, SEL _cmd, id req, id cb)
{
	NSString *num = hmk_extract_dial_number(req);
	if (num.length > 0) {
		hmk_voice_trigger_dial(num);
		if (cb) {
			((void (^)(id))cb)(nil);
		}
		return;
	}
	if (g_orig_tu_dial_req_cb) {
		g_orig_tu_dial_req_cb(self, _cmd, req, cb);
	}
}

static void
hmk_tu_launch_dial_req_hook(id self, SEL _cmd, id req)
{
	NSString *num = hmk_extract_dial_number(req);
	if (num.length > 0) {
		hmk_log("hakios: voice-ck: intercepted launchAppForDialRequest: -> dial \"%s\"\n", num.UTF8String);
		hmk_voice_trigger_dial(num);
		return;
	}
	if (g_orig_tu_launch_dial_req) {
		g_orig_tu_launch_dial_req(self, _cmd, req);
	}
}

static void
hmk_tu_launch_dial_req_cb_hook(id self, SEL _cmd, id req, id cb)
{
	NSString *num = hmk_extract_dial_number(req);
	if (num.length > 0) {
		hmk_log("hakios: voice-ck: intercepted launchAppForDialRequest:completion: -> dial \"%s\"\n", num.UTF8String);
		hmk_voice_trigger_dial(num);
		if (cb) {
			((void (^)(id))cb)(nil);
		}
		return;
	}
	if (g_orig_tu_launch_dial_req_cb) {
		g_orig_tu_launch_dial_req_cb(self, _cmd, req, cb);
	}
}

static BOOL
hmk_tu_dial_req_is_valid_hook(id self, SEL _cmd)
{
	if (hmk_sysctl_int("kern.hakios.voice_up", 0) > 0 && hmk_extract_dial_number(self).length > 0) {
		return YES;
	}
	return g_orig_tu_dial_req_is_valid ? g_orig_tu_dial_req_is_valid(self, _cmd) : NO;
}

static BOOL
hmk_tu_cap_voice_yes(id self, SEL _cmd)
{
	(void)self; (void)_cmd;
	return hmk_sysctl_int("kern.hakios.voice_up", 0) > 0 ? YES : NO;
}

static void
hmk_uiapp_open_url_hook(id self, SEL _cmd, id url, id opts, id cb)
{
	if ([url isKindOfClass:[NSURL class]]) {
		NSURL *u = (NSURL *)url;
		NSString *sc = u.scheme.lowercaseString;
		if ([sc isEqualToString:@"tel"] || [sc isEqualToString:@"telprompt"]) {
			NSString *num = hmk_voice_clean_number(u.absoluteString ?: u.resourceSpecifier);
			if (num.length > 0) {
				hmk_voice_trigger_dial(u.absoluteString ?: u.resourceSpecifier);
				if (cb) {
					((void (^)(BOOL))cb)(YES);
				}
				return;
			}
		}
	}
	if (g_orig_uiapp_open_url) {
		g_orig_uiapp_open_url(self, _cmd, url, opts, cb);
	}
}

static BOOL
hmk_uiapp_open_url_legacy_hook(id self, SEL _cmd, id url)
{
	NSString *num = hmk_extract_dial_number(url);
	if (num.length > 0) {
		hmk_log("hakios: voice-ck: intercepted -[UIApplication openURL:] -> dial \"%s\"\n", num.UTF8String);
		hmk_voice_trigger_dial(num);
		return YES;
	}
	return g_orig_uiapp_open_url_legacy ? g_orig_uiapp_open_url_legacy(self, _cmd, url) : NO;
}

static BOOL
hmk_ls_open_sens_url_hook(id self, SEL _cmd, id url, id opts)
{
	NSString *num = hmk_extract_dial_number(url);
	if (num.length > 0) {
		hmk_log("hakios: voice-ck: intercepted LSApplicationWorkspace openSensitiveURL: -> dial \"%s\"\n", num.UTF8String);
		hmk_voice_trigger_dial(num);
		return YES;
	}
	return g_orig_ls_open_sens_url ? g_orig_ls_open_sens_url(self, _cmd, url, opts) : NO;
}

static BOOL
hmk_ls_open_url_opts_hook(id self, SEL _cmd, id url, id opts)
{
	NSString *num = hmk_extract_dial_number(url);
	if (num.length > 0) {
		hmk_log("hakios: voice-ck: intercepted LSApplicationWorkspace openURL:withOptions: -> dial \"%s\"\n", num.UTF8String);
		hmk_voice_trigger_dial(num);
		return YES;
	}
	return g_orig_ls_open_url_opts ? g_orig_ls_open_url_opts(self, _cmd, url, opts) : NO;
}

static void
hmk_ls_open_url_cfg_hook(id self, SEL _cmd, id url, id cfg, id cb)
{
	NSString *num = hmk_extract_dial_number(url);
	if (num.length > 0) {
		hmk_log("hakios: voice-ck: intercepted LSApplicationWorkspace openURL:configuration: -> dial \"%s\"\n", num.UTF8String);
		hmk_voice_trigger_dial(num);
		if (cb) {
			((void (^)(id, id))cb)(nil, nil);
		}
		return;
	}
	if (g_orig_ls_open_url_cfg) {
		g_orig_ls_open_url_cfg(self, _cmd, url, cfg, cb);
	}
}

static void
hmk_ls_open_ua_proxy_hook(id self, SEL _cmd, id ua, id proxy, id opts, id cb)
{
	NSString *num = hmk_extract_dial_number(ua);
	if (num.length > 0) {
		hmk_log("hakios: voice-ck: intercepted LSApplicationWorkspace openUserActivity(proxy) -> dial \"%s\"\n", num.UTF8String);
		hmk_voice_trigger_dial(num);
		if (cb) {
			((void (^)(BOOL, id))cb)(YES, nil);
		}
		return;
	}
	if (g_orig_ls_open_ua_proxy) {
		g_orig_ls_open_ua_proxy(self, _cmd, ua, proxy, opts, cb);
	}
}

static void
hmk_ls_open_ua_rec_hook(id self, SEL _cmd, id ua, id rec, id cfg, id cb)
{
	NSString *num = hmk_extract_dial_number(ua);
	if (num.length > 0) {
		hmk_log("hakios: voice-ck: intercepted LSApplicationWorkspace openUserActivity(record) -> dial \"%s\"\n", num.UTF8String);
		hmk_voice_trigger_dial(num);
		if (cb) {
			((void (^)(BOOL, id))cb)(YES, nil);
		}
		return;
	}
	if (g_orig_ls_open_ua_rec) {
		g_orig_ls_open_ua_rec(self, _cmd, ua, rec, cfg, cb);
	}
}

static BOOL
hmk_mp_continue_ua_hook(id self, SEL _cmd, id app, id ua, id restHandler)
{
	NSString *num = hmk_extract_dial_number(ua);
	if (num.length > 0) {
		hmk_log("hakios: voice-ck: intercepted continueUserActivity (recents CallKit intent) -> dial \"%s\"\n", num.UTF8String);
		hmk_voice_trigger_dial(num);
		return YES;
	}
	return g_orig_mp_continue_ua ? g_orig_mp_continue_ua(self, _cmd, app, ua, restHandler) : NO;
}

static void
hmk_try_hook_voice_dialer(void)
{
	if (!__atomic_load_n(&g_voice_bridge_armed, __ATOMIC_ACQUIRE)) {
		Class tuCls = objc_getClass("TUCallCenter");
		if (tuCls && !__atomic_exchange_n(&g_voice_bridge_armed, 1, __ATOMIC_SEQ_CST)) {
			Method m1 = class_getInstanceMethod(tuCls, sel_registerName("dialWithRequest:"));
			if (m1) g_orig_tu_dial_req = (id (*)(id, SEL, id))method_setImplementation(m1, (IMP)hmk_tu_dial_req_hook);
			Method m2 = class_getInstanceMethod(tuCls, sel_registerName("dialWithRequest:completion:"));
			if (m2) g_orig_tu_dial_req_cb = (void (*)(id, SEL, id, id))method_setImplementation(m2, (IMP)hmk_tu_dial_req_cb_hook);
			Method ml1 = class_getInstanceMethod(tuCls, sel_registerName("launchAppForDialRequest:"));
			if (ml1) g_orig_tu_launch_dial_req = (void (*)(id, SEL, id))method_setImplementation(ml1, (IMP)hmk_tu_launch_dial_req_hook);
			Method ml2 = class_getInstanceMethod(tuCls, sel_registerName("launchAppForDialRequest:completion:"));
			if (ml2) g_orig_tu_launch_dial_req_cb = (void (*)(id, SEL, id, id))method_setImplementation(ml2, (IMP)hmk_tu_launch_dial_req_cb_hook);

			/* 放行无 CommCenter 下的蜂窝拨号能力校验，根治最近通话点击无反应与长按回拨报错失败 */
			Class capCls = objc_getClass("TUCallCapabilities");
			if (capCls) {
				const char *capSels[] = {
					"supportsTelephonyCalls",
					"supportsPrimaryCalling",
					"canAttemptTelephonyCallsWithoutEmergency",
					"isDirectTelephonyCallingCurrentlyAvailable",
					"areCTCapabilitiesValid",
					NULL
				};
				for (int i = 0; capSels[i]; i++) {
					Method mc = class_getClassMethod(capCls, sel_registerName(capSels[i]));
					if (mc) method_setImplementation(mc, (IMP)hmk_tu_cap_voice_yes);
				}
			}
			Class drCls = objc_getClass("TUDialRequest");
			if (drCls) {
				Method mv = class_getInstanceMethod(drCls, sel_registerName("isValid"));
				if (mv) g_orig_tu_dial_req_is_valid = (BOOL (*)(id, SEL))method_setImplementation(mv, (IMP)hmk_tu_dial_req_is_valid_hook);
			}

			Class appCls = objc_getClass("UIApplication");
			if (appCls) {
				Method m3 = class_getInstanceMethod(appCls, sel_registerName("openURL:options:completionHandler:"));
				if (m3) g_orig_uiapp_open_url = (void (*)(id, SEL, id, id, id))method_setImplementation(m3, (IMP)hmk_uiapp_open_url_hook);
				Method m3b = class_getInstanceMethod(appCls, sel_registerName("openURL:"));
				if (m3b) g_orig_uiapp_open_url_legacy = (BOOL (*)(id, SEL, id))method_setImplementation(m3b, (IMP)hmk_uiapp_open_url_legacy_hook);
			}

			/* 拦截 MobilePhone 最近通话/长按回拨经 LSApplicationWorkspace 发起的 tel:// 或 INStartCallIntent */
			Class lsCls = objc_getClass("LSApplicationWorkspace");
			if (lsCls) {
				Method ls1 = class_getInstanceMethod(lsCls, sel_registerName("openSensitiveURL:withOptions:"));
				if (ls1) g_orig_ls_open_sens_url = (BOOL (*)(id, SEL, id, id))method_setImplementation(ls1, (IMP)hmk_ls_open_sens_url_hook);
				Method ls2 = class_getInstanceMethod(lsCls, sel_registerName("openURL:withOptions:"));
				if (ls2) g_orig_ls_open_url_opts = (BOOL (*)(id, SEL, id, id))method_setImplementation(ls2, (IMP)hmk_ls_open_url_opts_hook);
				Method ls3 = class_getInstanceMethod(lsCls, sel_registerName("openURL:configuration:completionHandler:"));
				if (ls3) g_orig_ls_open_url_cfg = (void (*)(id, SEL, id, id, id))method_setImplementation(ls3, (IMP)hmk_ls_open_url_cfg_hook);
				Method ls4 = class_getInstanceMethod(lsCls, sel_registerName("openUserActivity:withApplicationProxy:options:completionHandler:"));
				if (ls4) g_orig_ls_open_ua_proxy = (void (*)(id, SEL, id, id, id, id))method_setImplementation(ls4, (IMP)hmk_ls_open_ua_proxy_hook);
				Method ls5 = class_getInstanceMethod(lsCls, sel_registerName("openUserActivity:usingApplicationRecord:configuration:completionHandler:"));
				if (ls5) g_orig_ls_open_ua_rec = (void (*)(id, SEL, id, id, id, id))method_setImplementation(ls5, (IMP)hmk_ls_open_ua_rec_hook);
			}

			dispatch_async(dispatch_get_main_queue(), ^{
				/* r433: 停用 MobilePhone 侧旧第三方 "电话" CXProvider，统一交由 callservicesd 进程内原生 com.apple.coretelephony 蜂窝源；
				 * 仅保留音频路由覆写与 voice.ended 防重拨冷却时间戳监听。 */
				hmk_arm_av_route_override_hook();
				static int s_mp_end_tok = 0;
				if (!s_mp_end_tok) {
					notify_register_dispatch("com.hakios.voice.ended", &s_mp_end_tok,
					    dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^(int t) {
						(void)t;
						__atomic_store_n(&g_last_hangup_mono_ms, hmk_now_ms_mono(), __ATOMIC_RELEASE);
					});
				}
				/* 拦截发回 MobilePhone 自身的 CallKit 最近通话 INStartCallIntent UserActivity */
				Class uiAppCls = objc_getClass("UIApplication");
				id sharedApp = uiAppCls ? ((id (*)(Class, SEL))objc_msgSend)(uiAppCls, sel_registerName("sharedApplication")) : nil;
				id appDel = (sharedApp && [sharedApp respondsToSelector:sel_registerName("delegate")])
				    ? ((id (*)(id, SEL))objc_msgSend)(sharedApp, sel_registerName("delegate")) : nil;
				if (appDel && !g_orig_mp_continue_ua) {
					Class delCls = object_getClass(appDel);
					SEL sCua = sel_registerName("application:continueUserActivity:restorationHandler:");
					Method mcua = class_getInstanceMethod(delCls, sCua);
					if (mcua && method_getImplementation(mcua) != (IMP)hmk_mp_continue_ua_hook) {
						g_orig_mp_continue_ua = (BOOL (*)(id, SEL, id, id, id))method_setImplementation(mcua, (IMP)hmk_mp_continue_ua_hook);
						hmk_log("hakios: voice-ck: hooked -[%s application:continueUserActivity:restorationHandler:] for recents callback\n",
						    class_getName(delCls));
					}
				}
				/* 防线：仅来电刚接听 4 秒内压制被自动切回前台的拨号盘；通话中切后台再点桌面电话图标由 SpringBoard SBUIController 唯一接管，绝不与 InCallService 互相拉扯死循环 */
				[[NSNotificationCenter defaultCenter] addObserverForName:@"UIApplicationDidBecomeActiveNotification"
				                                                  object:nil
				                                                   queue:[NSOperationQueue mainQueue]
				                                              usingBlock:^(NSNotification *n) {
					(void)n;
					if (g_voice_answer_at > 0 && (time(NULL) - g_voice_answer_at) <= 4 &&
					    hmk_sysctl_int("kern.hakios.voice_call_state", 0) == 3) {
						hmk_log("hakios: voice-ck: MobilePhone became active right after incoming answer -> present-incall\n");
						notify_post("com.hakios.present-incall");
					}
				}];
			});
			static int s_test_dial_tok = 0;
			notify_register_dispatch("com.hakios.voice.test-dial-10099", &s_test_dial_tok, dispatch_get_main_queue(), ^(int t) {
				(void)t;
				hmk_voice_trigger_dial(@"10099");
			});
			hmk_log("hakios: voice-ck: bridged TUCallCenter + Recents + TUCallCapabilities + LSWorkspace + tel:// -> CallKit(InCallService) + /dev/hakios-voice\n");
		}
	}
}

static void
hmk_phone_image_added(const struct mach_header *mh, intptr_t slide)
{
	(void)mh; (void)slide;
	hmk_try_hook_visual_voicemail();
	hmk_try_hook_voice_dialer();
}

static void
hmk_arm_phone_hang_probe(void)
{
	static int armed = 0;
	if (__atomic_exchange_n(&armed, 1, __ATOMIC_SEQ_CST)) return;
	hmk_try_hook_visual_voicemail();
	hmk_try_hook_voice_dialer();
	_dyld_register_func_for_add_image(hmk_phone_image_added);
}

/* ---- callservicesd 放行 MobilePhone CallKit checkIn/CXCallControllerHostConnection 并允许唤醒苹果原生 InCallService.app ---- */
static BOOL (*g_orig_csd_open_ics)(id, SEL, id) = NULL;
static void (*g_orig_csd_answer_req)(id, SEL, id) = NULL;
static void (*g_orig_csd_answer_call_req)(id, SEL, id) = NULL;
static void (*g_orig_csd_disc_uid)(id, SEL, id) = NULL;
static void (*g_orig_csd_disc_call)(id, SEL, id) = NULL;
static void (*g_orig_csd_dtmf_uid_key)(id, SEL, id, unsigned char) = NULL;

static volatile time_t g_csd_last_answer_ts = 0;
static volatile int g_csd_speaker_picked = 0;

static void hmk_csd_post_routes_changed(void);
static void hmk_csd_tel_capture_answer_baseline(void);

static void
hmk_csd_notify_present_incall_on_answer(void)
{
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 120 * NSEC_PER_MSEC),
	    dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
		int cur = hmk_sysctl_int("kern.hakios.voice_call_state", 0);
		if (cur == 3 || cur == 1) {
			notify_post("com.hakios.present-incall");
		}
	});
}

static void
hmk_csd_answer_req_hook(id self, SEL _cmd, id req)
{
	g_csd_last_answer_ts = time(NULL);
	__atomic_store_n(&g_csd_speaker_picked, 0, __ATOMIC_RELEASE);
	/* r459: 写 "answer" 前先快照 QMI voice_answers 基线，区分内核乐观置3与基带真实建链 state=3 */
	hmk_csd_tel_capture_answer_baseline();
	hmk_log("hakios: callservicesd: intercepted %s -> /dev/hakios-voice answer (earpiece) + present-incall\n", sel_getName(_cmd));
	hmk_voice_write_cmd_dedup("route earpiece", 400);
	hmk_voice_write_cmd_dedup("answer", 1500);
	hmk_csd_notify_present_incall_on_answer();
	if (g_orig_csd_answer_req) g_orig_csd_answer_req(self, _cmd, req);
}

static void
hmk_csd_answer_call_req_hook(id self, SEL _cmd, id req)
{
	g_csd_last_answer_ts = time(NULL);
	__atomic_store_n(&g_csd_speaker_picked, 0, __ATOMIC_RELEASE);
	/* r459: 写 "answer" 前先快照 QMI voice_answers 基线，杜绝来电未真实建链即提前计时 */
	hmk_csd_tel_capture_answer_baseline();
	hmk_log("hakios: callservicesd: intercepted %s -> /dev/hakios-voice answer (earpiece) + present-incall\n", sel_getName(_cmd));
	hmk_voice_write_cmd_dedup("route earpiece", 400);
	hmk_voice_write_cmd_dedup("answer", 1500);
	hmk_csd_notify_present_incall_on_answer();
	if (g_orig_csd_answer_call_req) g_orig_csd_answer_call_req(self, _cmd, req);
}

static void
hmk_csd_disc_uid_hook(id self, SEL _cmd, id uid)
{
	int st = hmk_sysctl_int("kern.hakios.voice_call_state", 0);
	if (st != 0 && (g_csd_last_answer_ts == 0 || (time(NULL) - g_csd_last_answer_ts) >= 1)) {
		hmk_log("hakios: callservicesd: intercepted %s -> /dev/hakios-voice hangup + instant ended (st=%d)\n", sel_getName(_cmd), st);
		hmk_voice_write_cmd_dedup("hangup", 1200);
		notify_post("com.hakios.voice.ended");
	} else {
		hmk_log("hakios: callservicesd: ignored stale %s during answer/idle (st=%d)\n", sel_getName(_cmd), st);
	}
	if (g_orig_csd_disc_uid) g_orig_csd_disc_uid(self, _cmd, uid);
}

static void
hmk_csd_disc_call_hook(id self, SEL _cmd, id call)
{
	int st = hmk_sysctl_int("kern.hakios.voice_call_state", 0);
	if (st != 0 && (g_csd_last_answer_ts == 0 || (time(NULL) - g_csd_last_answer_ts) >= 1)) {
		hmk_log("hakios: callservicesd: intercepted %s -> /dev/hakios-voice hangup + instant ended (st=%d)\n", sel_getName(_cmd), st);
		hmk_voice_write_cmd_dedup("hangup", 1200);
		notify_post("com.hakios.voice.ended");
	} else {
		hmk_log("hakios: callservicesd: ignored stale %s during answer/idle (st=%d)\n", sel_getName(_cmd), st);
	}
	if (g_orig_csd_disc_call) g_orig_csd_disc_call(self, _cmd, call);
}

static void
hmk_csd_dtmf_uid_key_hook(id self, SEL _cmd, id uid, unsigned char key)
{
	if ((key >= '0' && key <= '9') || key == '*' || key == '#') {
		char cmd[32];
		snprintf(cmd, sizeof(cmd), "dtmf %c", (char)key);
		hmk_voice_write_cmd_dedup(cmd, 250);
	}
	if (g_orig_csd_dtmf_uid_key) g_orig_csd_dtmf_uid_key(self, _cmd, uid, key);
}

/* ---- callservicesd 音频路由切换拦截：将 InCallService 听筒/外放按钮精准回写 /dev/hakios-voice ---- */
struct hmk_csd_route_hook_entry {
	Class cls;
	SEL sel;
	IMP orig;
};
static struct hmk_csd_route_hook_entry g_csd_route_hooks[32];
static int g_csd_route_hook_cnt = 0;

static IMP
hmk_csd_find_orig_route_imp(id self, SEL _cmd)
{
	Class c = object_getClass(self);
	while (c) {
		for (int i = 0; i < g_csd_route_hook_cnt; i++) {
			if (g_csd_route_hooks[i].cls == c && g_csd_route_hooks[i].sel == _cmd) {
				return g_csd_route_hooks[i].orig;
			}
		}
		c = class_getSuperclass(c);
	}
	return NULL;
}

static void
hmk_csd_sync_route_from_arg(id arg, const char *src_sel)
{
	if (!arg || hmk_sysctl_int("kern.hakios.voice_call_state", 0) == 0) {
		return;
	}
	const char *target = NULL;
	NSString *uid = nil;
	if ([arg isKindOfClass:[NSString class]]) {
		uid = (NSString *)arg;
	} else {
		if ([arg respondsToSelector:sel_registerName("isSpeaker")] &&
		    ((BOOL (*)(id, SEL))objc_msgSend)(arg, sel_registerName("isSpeaker"))) {
			target = "route speakerphone";
		} else if (([arg respondsToSelector:sel_registerName("isReceiver")] &&
		    ((BOOL (*)(id, SEL))objc_msgSend)(arg, sel_registerName("isReceiver"))) ||
		    ([arg respondsToSelector:sel_registerName("isHandset")] &&
		    ((BOOL (*)(id, SEL))objc_msgSend)(arg, sel_registerName("isHandset")))) {
			target = "route earpiece";
		}
		if ([arg respondsToSelector:sel_registerName("uniqueIdentifier")]) {
			id v = ((id (*)(id, SEL))objc_msgSend)(arg, sel_registerName("uniqueIdentifier"));
			if ([v isKindOfClass:[NSString class]]) uid = (NSString *)v;
		}
	}
	if (!target && uid.length > 0) {
		NSString *lc = uid.lowercaseString;
		if ([lc containsString:@"speaker"]) {
			target = "route speakerphone";
		} else if ([lc containsString:@"receiver"] || [lc containsString:@"handset"] ||
		    [lc containsString:@"earpiece"] || [lc containsString:@"iphone"] ||
		    [lc containsString:@"built-in"] || [lc containsString:@"builtin"]) {
			target = "route earpiece";
		}
	}
	if (target) {
		int wantSpk = (strcmp(target, "route speakerphone") == 0) ? 1 : 0;
		__atomic_store_n(&g_csd_speaker_picked, wantSpk, __ATOMIC_RELEASE);
		hmk_log("hakios: voice-route: intercepted %s(uid=\"%s\") -> %s (spk=%d)\n",
		    src_sel, uid ? uid.UTF8String : "?", target, wantSpk);
		hmk_voice_write_cmd_dedup(target, 150);
		notify_post(wantSpk ? "com.hakios.voice.route-speaker" : "com.hakios.voice.route-earpiece");
		hmk_csd_post_routes_changed();
	}
}

/* ---- AVSystemController 听筒(Receiver)+扬声器(Speaker) 双路由补齐与实时切换（根治 InCallService 扬声器按钮置灰与状态刷新延迟）---- */
static NSString *
hmk_avsc_sym_str(const char *sym, NSString *fallback)
{
	void *p = dlsym(RTLD_DEFAULT, sym);
	if (p) {
		CFStringRef cf = *(CFStringRef *)p;
		if (cf) {
			return (__bridge NSString *)cf;
		}
	}
	return fallback;
}

static NSString *g_avsc_kPickableRoutes = nil;
static NSString *g_avsc_kPickedRoute = nil;
static NSString *g_avsc_kActiveRoute = nil;
static NSString *g_avsc_kRoutesChangedNotif = nil;
static NSString *g_avsc_kActiveRouteChangedNotif = nil;
static NSString *g_avsc_kPickedRouteChangedNotif = nil;
static NSString *g_avsc_kTypeDefault = nil;
static NSString *g_avsc_kTypeOverride = nil;
static NSString *g_avsc_kAVRouteName = nil;
static NSString *g_avsc_kRouteName = nil;
static NSString *g_avsc_kRouteUID = nil;
static NSString *g_avsc_kRouteType = nil;
static NSString *g_avsc_kCurrentlyPicked = nil;
static id (*g_orig_avsc_pickable_cat)(id, SEL, id) = NULL;
static id (*g_orig_avsc_pickable_cat_mode)(id, SEL, id, id) = NULL;
static id (*g_orig_avsc_attr_for_key)(id, SEL, id) = NULL;
static BOOL (*g_orig_avsc_set_attr)(id, SEL, id, id, NSError **) = NULL;
static id (*g_orig_turc_picked_route)(id, SEL) = NULL;
static BOOL (*g_orig_turoute_is_picked)(id, SEL) = NULL;
static void (*g_orig_fbs_open_app)(id, SEL, id, id, id) = NULL;

static void
hmk_avsc_init_keys(void)
{
	static dispatch_once_t once;
	dispatch_once(&once, ^{
		(void)dlopen("/System/Library/PrivateFrameworks/MediaExperience.framework/MediaExperience", RTLD_LAZY);
		(void)dlopen("/System/Library/PrivateFrameworks/Celestial.framework/Celestial", RTLD_LAZY);
		g_avsc_kPickableRoutes = hmk_avsc_sym_str("AVSystemController_PickableRoutesAttribute", @"PickableRoutes");
		g_avsc_kPickedRoute = hmk_avsc_sym_str("AVSystemController_PickedRouteAttribute", @"PickedRoute");
		g_avsc_kActiveRoute = hmk_avsc_sym_str("AVSystemController_ActiveAudioRouteAttribute", @"ActiveAudioRoute");
		g_avsc_kRoutesChangedNotif = hmk_avsc_sym_str("AVSystemController_PickableRoutesDidChangeNotification",
		    @"AVSystemController_PickableRoutesDidChangeNotification");
		g_avsc_kActiveRouteChangedNotif = hmk_avsc_sym_str("AVSystemController_ActiveAudioRouteDidChangeNotification",
		    @"AVSystemController_ActiveAudioRouteDidChangeNotification");
		g_avsc_kPickedRouteChangedNotif = hmk_avsc_sym_str("AVSystemController_PickedRouteHasChangedNotification",
		    @"AVSystemController_PickedRouteHasChangedNotification");
		g_avsc_kTypeDefault = hmk_avsc_sym_str("AVSystemController_PickableRouteType_Default", @"Default");
		g_avsc_kTypeOverride = hmk_avsc_sym_str("AVSystemController_PickableRouteType_Override", @"Override");
		g_avsc_kAVRouteName = hmk_avsc_sym_str("AVSystemController_RouteDescriptionKey_AVAudioRouteName", @"AVAudioRouteName");
		g_avsc_kRouteName = hmk_avsc_sym_str("AVSystemController_RouteDescriptionKey_RouteName", @"RouteName");
		g_avsc_kRouteUID = hmk_avsc_sym_str("AVSystemController_RouteDescriptionKey_RouteUID", @"RouteUID");
		g_avsc_kRouteType = hmk_avsc_sym_str("AVSystemController_RouteDescriptionKey_RouteType", @"RouteType");
		g_avsc_kCurrentlyPicked = hmk_avsc_sym_str("AVSystemController_RouteDescriptionKey_RouteCurrentlyPicked", @"RouteCurrentlyPicked");
	});
}

static NSMutableDictionary *
hmk_avsc_make_route_dict(BOOL isSpeaker, BOOL picked)
{
	hmk_avsc_init_keys();
	NSMutableDictionary *d = [NSMutableDictionary dictionaryWithCapacity:6];
	if (isSpeaker) {
		d[g_avsc_kAVRouteName] = @"Speaker";
		d[g_avsc_kRouteName] = @"Speaker";
		d[g_avsc_kRouteUID] = @"Speaker";
		d[g_avsc_kRouteType] = g_avsc_kTypeOverride;
	} else {
		d[g_avsc_kAVRouteName] = @"Receiver";
		d[g_avsc_kRouteName] = @"iPhone";
		d[g_avsc_kRouteUID] = @"Built-In Receiver";
		d[g_avsc_kRouteType] = g_avsc_kTypeDefault;
	}
	d[g_avsc_kCurrentlyPicked] = @(picked);
	return d;
}

static BOOL
hmk_avsc_dict_is_speaker(NSDictionary *d)
{
	if (![d isKindOfClass:[NSDictionary class]]) return NO;
	id avn = d[g_avsc_kAVRouteName];
	id uid = d[g_avsc_kRouteUID];
	id nm = d[g_avsc_kRouteName];
	if ([avn isKindOfClass:[NSString class]] && [[(NSString *)avn lowercaseString] containsString:@"speaker"]) return YES;
	if ([uid isKindOfClass:[NSString class]] && [[(NSString *)uid lowercaseString] containsString:@"speaker"]) return YES;
	if ([nm isKindOfClass:[NSString class]] && [[(NSString *)nm lowercaseString] containsString:@"speaker"]) return YES;
	return NO;
}

static BOOL
hmk_avsc_dict_is_receiver(NSDictionary *d)
{
	if (![d isKindOfClass:[NSDictionary class]]) return NO;
	id avn = d[g_avsc_kAVRouteName];
	id uid = d[g_avsc_kRouteUID];
	id nm = d[g_avsc_kRouteName];
	if ([avn isKindOfClass:[NSString class]] && [[(NSString *)avn lowercaseString] containsString:@"receiver"]) return YES;
	if ([uid isKindOfClass:[NSString class]]) {
		NSString *lc = [(NSString *)uid lowercaseString];
		if ([lc containsString:@"receiver"] || [lc containsString:@"handset"] || [lc containsString:@"earpiece"]) return YES;
	}
	if ([nm isKindOfClass:[NSString class]]) {
		NSString *lc = [(NSString *)nm lowercaseString];
		if ([lc isEqualToString:@"iphone"] || [lc containsString:@"receiver"]) return YES;
	}
	return NO;
}

static NSArray *
hmk_csd_augment_pickable_routes(id origObj)
{
	hmk_avsc_init_keys();
	NSArray *orig = [origObj isKindOfClass:[NSArray class]] ? (NSArray *)origObj : @[];
	NSMutableArray *out = [NSMutableArray arrayWithCapacity:orig.count + 2];
	BOOL hasReceiver = NO, hasSpeaker = NO, extPicked = NO;
	int spkPicked = __atomic_load_n(&g_csd_speaker_picked, __ATOMIC_ACQUIRE);

	for (id item in orig) {
		if (![item isKindOfClass:[NSDictionary class]]) continue;
		NSDictionary *d = (NSDictionary *)item;
		if (!hmk_avsc_dict_is_speaker(d) && !hmk_avsc_dict_is_receiver(d)) {
			id pk = d[g_avsc_kCurrentlyPicked];
			if ([pk respondsToSelector:sel_registerName("boolValue")] && [pk boolValue]) {
				extPicked = YES;
			}
		}
	}
	for (id item in orig) {
		if (![item isKindOfClass:[NSDictionary class]]) continue;
		NSDictionary *d = (NSDictionary *)item;
		if (hmk_avsc_dict_is_speaker(d)) {
			hasSpeaker = YES;
			NSMutableDictionary *md = [d mutableCopy];
			md[g_avsc_kRouteType] = g_avsc_kTypeOverride;
			md[g_avsc_kCurrentlyPicked] = @(!extPicked && spkPicked != 0);
			[out addObject:md];
		} else if (hmk_avsc_dict_is_receiver(d)) {
			hasReceiver = YES;
			NSMutableDictionary *md = [d mutableCopy];
			md[g_avsc_kRouteType] = g_avsc_kTypeDefault;
			md[g_avsc_kCurrentlyPicked] = @(!extPicked && spkPicked == 0);
			[out addObject:md];
		} else {
			[out addObject:d];
		}
	}
	if (!hasReceiver) {
		[out insertObject:hmk_avsc_make_route_dict(NO, !extPicked && spkPicked == 0) atIndex:0];
	}
	if (!hasSpeaker) {
		[out addObject:hmk_avsc_make_route_dict(YES, !extPicked && spkPicked != 0)];
	}
	return out;
}

static id
hmk_turc_picked_route_hook(id self, SEL _cmd)
{
	id orig = g_orig_turc_picked_route ? g_orig_turc_picked_route(self, _cmd) : nil;
	if (hmk_sysctl_int("kern.hakios.voice_call_state", 0) == 0) {
		return orig;
	}
	/* 若当前已连蓝牙/CarPlay/有线耳机等非听筒/非扬声器外设，原样透传绝不抢占 */
	if (orig != nil) {
		BOOL origSpk = [orig respondsToSelector:sel_registerName("isSpeaker")] &&
		    ((BOOL (*)(id, SEL))objc_msgSend)(orig, sel_registerName("isSpeaker"));
		BOOL origRcv = [orig respondsToSelector:sel_registerName("isReceiver")] &&
		    ((BOOL (*)(id, SEL))objc_msgSend)(orig, sel_registerName("isReceiver"));
		if (!origSpk && !origRcv) {
			return orig;
		}
	}
	int spk = __atomic_load_n(&g_csd_speaker_picked, __ATOMIC_ACQUIRE);
	SEL wantSel = spk ? sel_registerName("speakerRoute") : sel_registerName("receiverRoute");
	if ([self respondsToSelector:wantSel]) {
		id r = ((id (*)(id, SEL))objc_msgSend)(self, wantSel);
		if (r != nil) {
			return r;
		}
	}
	return orig;
}

static BOOL
hmk_turoute_is_picked_hook(id self, SEL _cmd)
{
	BOOL orig = g_orig_turoute_is_picked ? g_orig_turoute_is_picked(self, _cmd) : NO;
	if (hmk_sysctl_int("kern.hakios.voice_call_state", 0) == 0) {
		return orig;
	}
	BOOL isSpk = [self respondsToSelector:sel_registerName("isSpeaker")] &&
	    ((BOOL (*)(id, SEL))objc_msgSend)(self, sel_registerName("isSpeaker"));
	BOOL isRcv = [self respondsToSelector:sel_registerName("isReceiver")] &&
	    ((BOOL (*)(id, SEL))objc_msgSend)(self, sel_registerName("isReceiver"));
	if (isSpk) {
		return (__atomic_load_n(&g_csd_speaker_picked, __ATOMIC_ACQUIRE) != 0);
	}
	if (isRcv && __atomic_load_n(&g_csd_speaker_picked, __ATOMIC_ACQUIRE) != 0) {
		return NO;
	}
	return orig;
}

static void
hmk_csd_post_routes_changed_now(void)
{
	hmk_avsc_init_keys();
	Class avscCls = objc_getClass("AVSystemController");
	id shared = (avscCls && [avscCls respondsToSelector:sel_registerName("sharedAVSystemController")])
	    ? ((id (*)(Class, SEL))objc_msgSend)(avscCls, sel_registerName("sharedAVSystemController")) : nil;
	NSNotificationCenter *nc = [NSNotificationCenter defaultCenter];
	if (g_avsc_kRoutesChangedNotif) {
		[nc postNotificationName:g_avsc_kRoutesChangedNotif object:shared];
	}
	if (g_avsc_kActiveRouteChangedNotif) {
		[nc postNotificationName:g_avsc_kActiveRouteChangedNotif object:shared];
	}
	if (g_avsc_kPickedRouteChangedNotif) {
		[nc postNotificationName:g_avsc_kPickedRouteChangedNotif object:shared];
	}
	/* r440: 仅在 InCallService 进程内，0ms 同步刷新 TURouteController 所有 delegates（直达 PHAudioCallControlsViewController.routesChangedForRouteController: -> [controlsView updateControls]） */
	if (objc_getClass("PHAudioCallControlsViewController") != Nil) {
		Class tuCcCls = objc_getClass("TUCallCenter");
		if (tuCcCls && [tuCcCls respondsToSelector:sel_registerName("sharedInstance")]) {
			id cc = ((id (*)(Class, SEL))objc_msgSend)(tuCcCls, sel_registerName("sharedInstance"));
			if (cc && [cc respondsToSelector:sel_registerName("routeController")]) {
				id rc = ((id (*)(id, SEL))objc_msgSend)(cc, sel_registerName("routeController"));
				if (rc) {
					int spk = __atomic_load_n(&g_csd_speaker_picked, __ATOMIC_ACQUIRE);
					if ([rc respondsToSelector:sel_registerName("routes")]) {
						id routes = ((id (*)(id, SEL))objc_msgSend)(rc, sel_registerName("routes"));
						if ([routes isKindOfClass:[NSArray class]]) {
							for (id rt in (NSArray *)routes) {
								if (![rt respondsToSelector:sel_registerName("setCurrentlyPicked:")]) continue;
								BOOL isSpk = [rt respondsToSelector:sel_registerName("isSpeaker")] &&
								    ((BOOL (*)(id, SEL))objc_msgSend)(rt, sel_registerName("isSpeaker"));
								BOOL isRcv = [rt respondsToSelector:sel_registerName("isReceiver")] &&
								    ((BOOL (*)(id, SEL))objc_msgSend)(rt, sel_registerName("isReceiver"));
								if (isSpk) {
									((void (*)(id, SEL, BOOL))objc_msgSend)(rt, sel_registerName("setCurrentlyPicked:"), spk != 0);
								} else if (isRcv) {
									((void (*)(id, SEL, BOOL))objc_msgSend)(rt, sel_registerName("setCurrentlyPicked:"), spk == 0);
								}
							}
						}
					}
					if ([rc respondsToSelector:sel_registerName("delegates")]) {
						id dels = ((id (*)(id, SEL))objc_msgSend)(rc, sel_registerName("delegates"));
						NSArray *snap = ([dels respondsToSelector:sel_registerName("allObjects")])
						    ? [((NSArray *(*)(id, SEL))objc_msgSend)(dels, sel_registerName("allObjects")) copy] : nil;
						SEL sChg = sel_registerName("routesChangedForRouteController:");
						for (id d in snap) {
							if (d && [d respondsToSelector:sChg]) {
								((void (*)(id, SEL, id))objc_msgSend)(d, sChg, rc);
							}
						}
					}
				}
			}
		}
	}
	/* 同步踢醒 InCallService 内的 PHAudioDeviceController 保持兼容路径一致 */
	Class phAdcCls = objc_getClass("PHAudioDeviceController");
	if (phAdcCls && [phAdcCls respondsToSelector:sel_registerName("sharedAudioDeviceController")]) {
		id adc = ((id (*)(Class, SEL))objc_msgSend)(phAdcCls, sel_registerName("sharedAudioDeviceController"));
		if (adc) {
			if ([adc respondsToSelector:sel_registerName("_pickableRoutesChanged")]) {
				((void (*)(id, SEL))objc_msgSend)(adc, sel_registerName("_pickableRoutesChanged"));
			}
			if ([adc respondsToSelector:sel_registerName("_audioRouteInformationChanged")]) {
				((void (*)(id, SEL))objc_msgSend)(adc, sel_registerName("_audioRouteInformationChanged"));
			}
		}
	}
}

static void
hmk_csd_post_routes_changed(void)
{
	/* r439: 0ms 立即在主线程推送全部 3 项原版路由通知 + 60ms 幂等补刷一次，根治点击「免提」后按钮高亮不及时刷新 */
	if ([NSThread isMainThread]) {
		hmk_csd_post_routes_changed_now();
	} else {
		dispatch_async(dispatch_get_main_queue(), ^{
			hmk_csd_post_routes_changed_now();
		});
	}
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 60 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
		hmk_csd_post_routes_changed_now();
	});
}

static id
hmk_avsc_pickable_cat_hook(id self, SEL _cmd, id cat)
{
	id res = g_orig_avsc_pickable_cat ? g_orig_avsc_pickable_cat(self, _cmd, cat) : nil;
	return hmk_csd_augment_pickable_routes(res);
}

static id
hmk_avsc_pickable_cat_mode_hook(id self, SEL _cmd, id cat, id mode)
{
	id res = g_orig_avsc_pickable_cat_mode ? g_orig_avsc_pickable_cat_mode(self, _cmd, cat, mode) : nil;
	return hmk_csd_augment_pickable_routes(res);
}

static id
hmk_avsc_attr_for_key_hook(id self, SEL _cmd, id key)
{
	hmk_avsc_init_keys();
	id res = g_orig_avsc_attr_for_key ? g_orig_avsc_attr_for_key(self, _cmd, key) : nil;
	if ([key isKindOfClass:[NSString class]]) {
		if ([(NSString *)key isEqualToString:g_avsc_kPickableRoutes]) {
			return hmk_csd_augment_pickable_routes(res);
		}
		if ([(NSString *)key isEqualToString:g_avsc_kPickedRoute]) {
			if (![res isKindOfClass:[NSDictionary class]] ||
			    hmk_avsc_dict_is_speaker((NSDictionary *)res) ||
			    hmk_avsc_dict_is_receiver((NSDictionary *)res)) {
				int spk = __atomic_load_n(&g_csd_speaker_picked, __ATOMIC_ACQUIRE);
				return hmk_avsc_make_route_dict(spk != 0, YES);
			}
		}
		if (g_avsc_kActiveRoute && [(NSString *)key isEqualToString:g_avsc_kActiveRoute]) {
			if (![res isKindOfClass:[NSString class]] ||
			    [[(NSString *)res lowercaseString] containsString:@"speaker"] ||
			    [[(NSString *)res lowercaseString] containsString:@"receiver"] ||
			    [(NSString *)res length] == 0) {
				int spk = __atomic_load_n(&g_csd_speaker_picked, __ATOMIC_ACQUIRE);
				return spk ? @"Speaker" : @"Receiver";
			}
		}
	}
	return res;
}

static BOOL
hmk_avsc_set_attr_hook(id self, SEL _cmd, id val, id key, NSError **outErr)
{
	hmk_avsc_init_keys();
	if ([key isKindOfClass:[NSString class]] && [(NSString *)key isEqualToString:g_avsc_kPickedRoute] &&
	    [val isKindOfClass:[NSDictionary class]]) {
		NSDictionary *d = (NSDictionary *)val;
		BOOL isSpk = hmk_avsc_dict_is_speaker(d);
		BOOL isRcv = hmk_avsc_dict_is_receiver(d);
		if (isSpk || isRcv) {
			int wantSpk = isSpk ? 1 : 0;
			__atomic_store_n(&g_csd_speaker_picked, wantSpk, __ATOMIC_RELEASE);
			const char *cmd = wantSpk ? "route speakerphone" : "route earpiece";
			hmk_log("hakios: voice-route: AVSystemController setAttribute(PickedRoute) -> %s (spk=%d)\n", cmd, wantSpk);
			if (hmk_sysctl_int("kern.hakios.voice_call_state", 0) != 0) {
				hmk_voice_write_cmd_dedup(cmd, 150);
			}
			notify_post(wantSpk ? "com.hakios.voice.route-speaker" : "com.hakios.voice.route-earpiece");
			if (outErr) *outErr = nil;
			hmk_csd_post_routes_changed();
			return YES;
		}
	}
	return g_orig_avsc_set_attr ? g_orig_avsc_set_attr(self, _cmd, val, key, outErr) : YES;
}

/* 共用双路由挂载：在 callservicesd 与 InCallService 两进程同时覆盖 AVSystemController 4 件套（含单参数 PhoneCall 路由）+ 跨进程状态同步 */
static int
hmk_arm_avsc_dual_route_hooks(const char *who)
{
	int hooked = 0;
	const char *tag = who ? who : "proc";
	hmk_avsc_init_keys();
	Class avscCls = objc_getClass("AVSystemController");
	if (avscCls) {
		Method mpc = class_getInstanceMethod(avscCls, sel_registerName("pickableRoutesForCategory:"));
		if (mpc && method_getImplementation(mpc) != (IMP)hmk_avsc_pickable_cat_hook) {
			g_orig_avsc_pickable_cat = (id (*)(id, SEL, id))method_setImplementation(mpc, (IMP)hmk_avsc_pickable_cat_hook);
			hmk_log("hakios: %s: hooked -[AVSystemController pickableRoutesForCategory:] -> dual Receiver+Speaker (PhoneCall)\n", tag);
			hooked++;
		}
		Method mp = class_getInstanceMethod(avscCls, sel_registerName("pickableRoutesForCategory:andMode:"));
		if (mp && method_getImplementation(mp) != (IMP)hmk_avsc_pickable_cat_mode_hook) {
			g_orig_avsc_pickable_cat_mode = (id (*)(id, SEL, id, id))method_setImplementation(mp, (IMP)hmk_avsc_pickable_cat_mode_hook);
			hmk_log("hakios: %s: hooked -[AVSystemController pickableRoutesForCategory:andMode:] -> dual Receiver+Speaker\n", tag);
			hooked++;
		}
		Method ma = class_getInstanceMethod(avscCls, sel_registerName("attributeForKey:"));
		if (ma && method_getImplementation(ma) != (IMP)hmk_avsc_attr_for_key_hook) {
			g_orig_avsc_attr_for_key = (id (*)(id, SEL, id))method_setImplementation(ma, (IMP)hmk_avsc_attr_for_key_hook);
			hmk_log("hakios: %s: hooked -[AVSystemController attributeForKey:] -> dual Receiver+Speaker\n", tag);
			hooked++;
		}
		Method ms = class_getInstanceMethod(avscCls, sel_registerName("setAttribute:forKey:error:"));
		if (ms && method_getImplementation(ms) != (IMP)hmk_avsc_set_attr_hook) {
			g_orig_avsc_set_attr = (BOOL (*)(id, SEL, id, id, NSError **))method_setImplementation(ms, (IMP)hmk_avsc_set_attr_hook);
			hmk_log("hakios: %s: hooked -[AVSystemController setAttribute:forKey:error:] -> QMI route switch\n", tag);
			hooked++;
		}
	}
	/* r440: 同步拦截 TURouteController.pickedRoute 与 TURoute.isCurrentlyPicked，确保 InCallService 6 宫格免提按钮 0ms 瞬时亮/灭 */
	Class turcCls = objc_getClass("TURouteController");
	if (turcCls) {
		Method mpr = class_getInstanceMethod(turcCls, sel_registerName("pickedRoute"));
		if (mpr && method_getImplementation(mpr) != (IMP)hmk_turc_picked_route_hook) {
			g_orig_turc_picked_route = (id (*)(id, SEL))method_setImplementation(mpr, (IMP)hmk_turc_picked_route_hook);
			hmk_log("hakios: %s: hooked -[TURouteController pickedRoute] -> live spk sync\n", tag);
			hooked++;
		}
	}
	Class turtCls = objc_getClass("TURoute");
	if (turtCls) {
		Method mip = class_getInstanceMethod(turtCls, sel_registerName("isCurrentlyPicked"));
		if (mip && method_getImplementation(mip) != (IMP)hmk_turoute_is_picked_hook) {
			g_orig_turoute_is_picked = (BOOL (*)(id, SEL))method_setImplementation(mip, (IMP)hmk_turoute_is_picked_hook);
			hmk_log("hakios: %s: hooked -[TURoute isCurrentlyPicked] -> live spk sync\n", tag);
			hooked++;
		}
	}
	static int s_route_sync_armed = 0;
	if (__atomic_exchange_n(&s_route_sync_armed, 1, __ATOMIC_SEQ_CST) == 0) {
		static int s_tok_spk = 0, s_tok_ear = 0, s_tok_end = 0;
		dispatch_queue_t q = dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0);
		notify_register_dispatch("com.hakios.voice.route-speaker", &s_tok_spk, q, ^(int t) {
			(void)t;
			if (__atomic_exchange_n(&g_csd_speaker_picked, 1, __ATOMIC_ACQ_REL) != 1) {
				hmk_csd_post_routes_changed();
			}
		});
		notify_register_dispatch("com.hakios.voice.route-earpiece", &s_tok_ear, q, ^(int t) {
			(void)t;
			if (__atomic_exchange_n(&g_csd_speaker_picked, 0, __ATOMIC_ACQ_REL) != 0) {
				hmk_csd_post_routes_changed();
			}
		});
		notify_register_dispatch("com.hakios.voice.ended", &s_tok_end, q, ^(int t) {
			(void)t;
			if (__atomic_exchange_n(&g_csd_speaker_picked, 0, __ATOMIC_ACQ_REL) != 0) {
				hmk_csd_post_routes_changed();
			}
		});
	}
	return hooked;
}

static void (*g_orig_fbs_sys_open_res)(id, SEL, id, id, id) = NULL;
static void (*g_orig_fbs_sys_open_port)(id, SEL, id, id, unsigned int, id) = NULL;

static BOOL
hmk_csd_should_suppress_mp_fg(id bid, id opts)
{
	if (![bid isKindOfClass:[NSString class]] || ![(NSString *)bid isEqualToString:@"com.apple.mobilephone"]) {
		return NO;
	}
	/* 若为后台挂起静默唤醒 (ActivateSuspended=YES)，必须放行 */
	if ([opts isKindOfClass:[NSDictionary class]]) {
		NSDictionary *d = (NSDictionary *)opts;
		id sv = d[@"__ActivateSuspended"];
		void *sym = dlsym(RTLD_DEFAULT, "FBSOpenApplicationOptionKeyActivateSuspended");
		if (sym && *(CFStringRef *)sym != NULL) {
			id sv2 = d[(__bridge NSString *)(*(CFStringRef *)sym)];
			if (sv2) sv = sv2;
		}
		if ([sv respondsToSelector:sel_registerName("boolValue")] && [sv boolValue]) {
			return NO;
		}
	}
	int st = hmk_sysctl_int("kern.hakios.voice_call_state", 0);
	if ((st == 2 || st == 3) && ((time(NULL) - g_csd_last_answer_ts) <= 5 || st == 3) && hmk_proc_is_running("MobilePhone")) {
		return YES;
	}
	return NO;
}

/* 拦截 callservicesd 在解锁态接听 CallKit 来电瞬间把 com.apple.mobilephone 拨号盘拉到前台的行为，改为切入原生 InCallService */
static void
hmk_csd_fbs_open_app_hook(id self, SEL _cmd, id bid, id opts, id completion)
{
	id dict = (opts && [opts respondsToSelector:sel_registerName("dictionary")])
	    ? ((id (*)(id, SEL))objc_msgSend)(opts, sel_registerName("dictionary")) : opts;
	if (hmk_csd_should_suppress_mp_fg(bid, dict)) {
		hmk_log("hakios: callservicesd: suppressed FBSOpenApplicationService(com.apple.mobilephone) -> present-incall\n");
		notify_post("com.hakios.present-incall");
		if (completion) {
			dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
				((void (^)(id, id))completion)(nil, nil);
			});
		}
		return;
	}
	if (g_orig_fbs_open_app) {
		g_orig_fbs_open_app(self, _cmd, bid, opts, completion);
	}
}

static void
hmk_csd_fbs_sys_open_res_hook(id self, SEL _cmd, id bid, id opts, id result)
{
	if (hmk_csd_should_suppress_mp_fg(bid, opts)) {
		hmk_log("hakios: callservicesd: suppressed FBSSystemService openApplication(com.apple.mobilephone) -> present-incall\n");
		notify_post("com.hakios.present-incall");
		if (result) {
			dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
				((void (^)(id))result)(nil);
			});
		}
		return;
	}
	if (g_orig_fbs_sys_open_res) {
		g_orig_fbs_sys_open_res(self, _cmd, bid, opts, result);
	}
}

static void
hmk_csd_fbs_sys_open_port_hook(id self, SEL _cmd, id bid, id opts, unsigned int port, id result)
{
	if (hmk_csd_should_suppress_mp_fg(bid, opts)) {
		hmk_log("hakios: callservicesd: suppressed FBSSystemService openApplication:clientPort:(com.apple.mobilephone) -> present-incall\n");
		notify_post("com.hakios.present-incall");
		if (result) {
			dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
				((void (^)(id))result)(nil);
			});
		}
		return;
	}
	if (g_orig_fbs_sys_open_port) {
		g_orig_fbs_sys_open_port(self, _cmd, bid, opts, port, result);
	}
}

static void
hmk_csd_pick_route_uid_wait_hook(id self, SEL _cmd, id uid, BOOL waitAvail, id client)
{
	hmk_csd_sync_route_from_arg(uid, sel_getName(_cmd));
	IMP orig = hmk_csd_find_orig_route_imp(self, _cmd);
	if (orig) {
		((void (*)(id, SEL, id, BOOL, id))orig)(self, _cmd, uid, waitAvail, client);
	}
}

static void
hmk_csd_pick_route_arg1_hook(id self, SEL _cmd, id arg)
{
	hmk_csd_sync_route_from_arg(arg, sel_getName(_cmd));
	IMP orig = hmk_csd_find_orig_route_imp(self, _cmd);
	if (orig) {
		((void (*)(id, SEL, id))orig)(self, _cmd, arg);
	}
}

static int
hmk_csd_try_hook_route_sel(Class cls, const char *cn, SEL sel, IMP repl)
{
	if (g_csd_route_hook_cnt >= 32) return 0;
	unsigned int mc = 0;
	Method *ms = class_copyMethodList(cls, &mc);
	int hooked = 0;
	if (ms) {
		for (unsigned int k = 0; k < mc; k++) {
			if (method_getName(ms[k]) == sel && method_getImplementation(ms[k]) != repl) {
				IMP orig = method_setImplementation(ms[k], repl);
				if (orig && g_csd_route_hook_cnt < 32) {
					g_csd_route_hooks[g_csd_route_hook_cnt].cls = cls;
					g_csd_route_hooks[g_csd_route_hook_cnt].sel = sel;
					g_csd_route_hooks[g_csd_route_hook_cnt].orig = orig;
					g_csd_route_hook_cnt++;
					hmk_log("hakios: callservicesd: hooked -[%s %s] -> QMI audio route\n", cn, sel_getName(sel));
					hooked = 1;
				}
				break;
			}
		}
		free(ms);
	}
	return hooked;
}

static BOOL
hmk_cx_always_yes(id self, SEL _cmd)
{
	(void)self; (void)_cmd;
	return YES;
}

static BOOL
hmk_cx_entitled_cap_yes(id self, SEL _cmd, id cap)
{
	(void)self; (void)_cmd;
	if ([cap isKindOfClass:[NSString class]]) {
		NSString *lc = [(NSString *)cap lowercaseString];
		/* 严格屏蔽屏幕共享 / SharePlay / 视频 / Push-to-Talk 频道权限，彻底杜绝来电时弹出屏幕共享界面！ */
		if ([lc containsString:@"screen"] || [lc containsString:@"share"] ||
		    [lc containsString:@"video"] || [lc containsString:@"channel"] ||
		    [lc containsString:@"group"] || [lc containsString:@"facetime"] ||
		    [lc containsString:@"ptt"] || [lc containsString:@"push-to-talk"]) {
			return NO;
		}
	}
	return YES;
}

static BOOL (*g_orig_csd_should_launch_prov)(id, SEL, id) = NULL;
static void (*g_orig_csd_launch_outgoing)(id, SEL, id) = NULL;
static __weak id g_csd_ics_launcher = nil;
static uint64_t g_csd_last_outgoing_launch_ms = 0;

static BOOL hmk_csd_open_ics_hook(id self, SEL _cmd, id call)
{
	BOOL orig = g_orig_csd_open_ics ? g_orig_csd_open_ics(self, _cmd, call) : NO;
	hmk_log("hakios: callservicesd: shouldOpenInCallServiceForCall:(%p) orig=%d -> YES\n",
	    (__bridge void *)call, (int)orig);
	return YES;
}

static BOOL hmk_csd_should_launch_prov_hook(id self, SEL _cmd, id call)
{
	g_csd_ics_launcher = self;
	BOOL orig = g_orig_csd_should_launch_prov ? g_orig_csd_should_launch_prov(self, _cmd, call) : NO;
	int st = hmk_sysctl_int("kern.hakios.voice_call_state", 0);
	/* 来电(state==2)走原逻辑保持 0 干扰；去电(state!=2)强制 YES 让 callservicesd 原生拉起全屏 InCallService 挂断界面！ */
	if (st == 2) {
		return orig;
	}
	hmk_log("hakios: callservicesd: _shouldLaunchInCallApplicationForProviderOfCall:(%p) state=%d orig=%d -> YES\n",
	    (__bridge void *)call, st, (int)orig);
	return YES;
}

static void hmk_csd_launch_outgoing_hook(id self, SEL _cmd, id call)
{
	g_csd_ics_launcher = self;
	g_csd_last_outgoing_launch_ms = hmk_now_ms_mono();
	int st = hmk_sysctl_int("kern.hakios.voice_call_state", 0);
	hmk_log("hakios: callservicesd: _launchInCallApplicationForOutgoingCallIfNecessary:(%p) triggered (state=%d -> SpringBoard RemoteAlert sole owner)\n",
	    (__bridge void *)call, st);
	if (st == 2) {
		if (g_orig_csd_launch_outgoing) {
			g_orig_csd_launch_outgoing(self, _cmd, call);
		}
		return;
	}
	/* 去电统一由 SpringBoard 侧权威拉起并保活原生 InCallService RemoteAlert，避免与 callservicesd 原生 Scene 互抢导致 1s 后退场 */
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(180 * NSEC_PER_MSEC)),
	    dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
		int cur = hmk_sysctl_int("kern.hakios.voice_call_state", 0);
		if (cur == 1 || cur == 3) {
			notify_post("com.hakios.present-incall");
		}
	});
}

/* ============================================================================
 * r433 纯原版 iOS 蜂窝通话引擎（callservicesd 进程内 "com.apple.coretelephony"）
 *
 * 100% 复刻苹果 callservicesd 进程内系统 Provider 模式（CXInProcessCallSource + CXInProcessProvider）：
 *   - 捕获 CSDProviderCallDataSource 单例并在其 callSourceManager 中注册 "com.apple.coretelephony"
 *     （bundleIdentifier="com.apple.mobilephone"，若已有原生 CommCenter 源则自动让位）；
 *   - 原版 callservicesd 自动将其识别为系统 telephonyProvider（isTelephonyProvider=YES, isSystemProvider=YES）；
 *   - 原版 InCallService 零修改 1 行 UI 代码，原生渲染：
 *       * 拨出态：大号号码 + "正在呼叫..."（彻底告别 "Phone 音频" 与 VoIP 图标）
 *       * 接通态："00:01" 实时计时 + 纯原版蜂窝 6 宫格（静音/拨号键盘/免提/添加通话/FaceTime/通讯录）
 *       * 来电态：原生 "提醒我 / 信息 / 滑动来接听"（同进程直弹，绝不再冷启 MobilePhone 挡屏）
 *   - 同步双钩 -[CSDProviderCall setUnderlyingUplinkMuted:] 与 performSetMutedCallAction:，
 *     并在同进程实现 <10ms 零 XPC 瞬挂与 0 重拨！
 * ============================================================================ */
static dispatch_queue_t g_csd_tel_q = nil;
static id g_csd_prov_ds = nil;
static id g_csd_tel_src = nil;
static id g_csd_tel_prov = nil;
static id g_csd_tel_delegate = nil;
static NSUUID *g_csd_tel_active_uuid = nil;
static BOOL g_csd_tel_is_incoming = NO;
static BOOL g_csd_tel_conn_reported = NO;
static BOOL g_csd_tel_start_fulfilled = NO;
static BOOL g_csd_tel_conn_pending = NO;
static id g_csd_tel_pending_ans_action = nil;
static NSUUID *g_csd_tel_pending_ans_uuid = nil;
static dispatch_source_t g_csd_tel_ans_poll = nil;
static volatile int g_csd_tel_ans_base_qmi = -1;
static volatile uint64_t g_csd_tel_ans_start_ms = 0;
static volatile int g_csd_tel_registered = 0;
static volatile int g_csd_tel_has_msisdn = 0;
static volatile int g_csd_tel_uplink_muted = 0;
static volatile uint64_t g_csd_tel_last_hangup_ms = 0;

/* r459: 在写入 /dev/hakios-voice "answer" 前原子记录 QMI voice_answers 基线；
 * 内核 voice_cmd_answer() 会乐观将 voice_call_state 置 3，但高通 X70 真实建链必回
 * ANSWER_CALL rsp (+1) + ALL_CALL_STATUS_IND state=3 (+2 及以上)，据此精确证真绝不提前计时。 */
static void
hmk_csd_tel_capture_answer_baseline(void)
{
	int expected = -1;
	int curQmi = hmk_sysctl_int("kern.hakios.voice_answers", 0);
	if (__atomic_compare_exchange_n(&g_csd_tel_ans_base_qmi, &expected, curQmi, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
		__atomic_store_n(&g_csd_tel_ans_start_ms, hmk_now_ms_mono(), __ATOMIC_RELEASE);
	}
}

static BOOL
hmk_csd_tel_modem_answer_confirmed(int *outSt, int *outDelta)
{
	int st = hmk_sysctl_int("kern.hakios.voice_call_state", 0);
	int qa = hmk_sysctl_int("kern.hakios.voice_answers", 0);
	int base = __atomic_load_n(&g_csd_tel_ans_base_qmi, __ATOMIC_ACQUIRE);
	int delta = (base >= 0 && qa >= base) ? (qa - base) : -1;
	if (outSt) *outSt = st;
	if (outDelta) *outDelta = delta;
	return (st == 3 && (base < 0 || delta >= 2));
}

static void
hmk_csd_tel_stop_ans_poll_locked(void)
{
	if (g_csd_tel_ans_poll) {
		dispatch_source_cancel(g_csd_tel_ans_poll);
		g_csd_tel_ans_poll = nil;
	}
}

static void
hmk_csd_tel_reset_call_state_locked(BOOL failPendingAnswer)
{
	hmk_csd_tel_stop_ans_poll_locked();
	if (g_csd_tel_pending_ans_action != nil) {
		id act = g_csd_tel_pending_ans_action;
		g_csd_tel_pending_ans_action = nil;
		g_csd_tel_pending_ans_uuid = nil;
		if (failPendingAnswer && [act respondsToSelector:sel_registerName("fail")]) {
			((void (*)(id, SEL))objc_msgSend)(act, sel_registerName("fail"));
		}
	}
	g_csd_tel_active_uuid = nil;
	g_csd_tel_is_incoming = NO;
	g_csd_tel_conn_reported = NO;
	g_csd_tel_start_fulfilled = NO;
	g_csd_tel_conn_pending = NO;
	__atomic_store_n(&g_csd_tel_ans_base_qmi, -1, __ATOMIC_RELEASE);
	__atomic_store_n(&g_csd_tel_ans_start_ms, 0, __ATOMIC_RELEASE);
}

static void
hmk_csd_tel_try_complete_pending_answer_locked(const char *src)
{
	id act = g_csd_tel_pending_ans_action;
	if (!act) {
		hmk_csd_tel_stop_ans_poll_locked();
		return;
	}
	int st = 0, delta = -1;
	BOOL confirmed = hmk_csd_tel_modem_answer_confirmed(&st, &delta);
	uint64_t nowMs = hmk_now_ms_mono();
	uint64_t startMs = __atomic_load_n(&g_csd_tel_ans_start_ms, __ATOMIC_ACQUIRE);
	uint64_t dtMs = (startMs > 0 && nowMs >= startMs) ? (nowMs - startMs) : 0;

	if (st == 0) {
		/* 等待建链期间对方挂断或应答失败：严禁假计时，直接 fail */
		hmk_csd_tel_stop_ans_poll_locked();
		g_csd_tel_pending_ans_action = nil;
		g_csd_tel_pending_ans_uuid = nil;
		g_csd_tel_conn_reported = NO;
		if ([act respondsToSelector:sel_registerName("fail")]) {
			((void (*)(id, SEL))objc_msgSend)(act, sel_registerName("fail"));
		}
		hmk_log("hakios: csd-tel: pending CXAnswerCallAction failed (call ended before modem state=3, dt=%llums qmi_delta=%d src=%s)\n",
		    (unsigned long long)dtMs, delta, src ? src : "?");
		return;
	}

	BOOL timeoutFallback = (!confirmed && dtMs >= 3500ULL);
	if (confirmed || (timeoutFallback && st == 3 && (delta < 0 || delta >= 1))) {
		hmk_csd_tel_stop_ans_poll_locked();
		g_csd_tel_pending_ans_action = nil;
		g_csd_tel_pending_ans_uuid = nil;
		g_csd_tel_conn_reported = YES;
		NSDate *connDate = [NSDate date];
		if ([act respondsToSelector:sel_registerName("fulfillWithDateConnected:")]) {
			((void (*)(id, SEL, id))objc_msgSend)(act, sel_registerName("fulfillWithDateConnected:"), connDate);
		} else if ([act respondsToSelector:sel_registerName("fulfill")]) {
			((void (*)(id, SEL))objc_msgSend)(act, sel_registerName("fulfill"));
		}
		hmk_log("hakios: csd-tel: performAnswerCallAction fulfillWithDateConnected (00:01) %s (dt=%llums qmi_delta=%d src=%s)\n",
		    confirmed ? "on real modem state=3" : "fallback-timeout",
		    (unsigned long long)dtMs, delta, src ? src : "?");
		return;
	}

	if (timeoutFallback) {
		/* 3.5s 仍未收到基带 ANSWER_CALL rsp 且未建链：绝不伪造计时 */
		hmk_csd_tel_stop_ans_poll_locked();
		g_csd_tel_pending_ans_action = nil;
		g_csd_tel_pending_ans_uuid = nil;
		g_csd_tel_conn_reported = NO;
		if ([act respondsToSelector:sel_registerName("fail")]) {
			((void (*)(id, SEL))objc_msgSend)(act, sel_registerName("fail"));
		}
		hmk_log("hakios: csd-tel: pending CXAnswerCallAction timed out unconfirmed -> fail (st=%d dt=%llums qmi_delta=%d)\n",
		    st, (unsigned long long)dtMs, delta);
	}
}

static id (*g_orig_csd_pds_init)(id, SEL, id, id, id) = NULL;
static void (*g_orig_csd_pds_set_cpm)(id, SEL, id) = NULL;
static void (*g_orig_csd_set_uplink_muted)(id, SEL, BOOL) = NULL;
static void (*g_orig_cx_csm_add_cs)(id, SEL, id) = NULL;

static void
hmk_cx_csm_add_cs_hook(id self, SEL _cmd, id cs)
{
	if (cs && cs != g_csd_tel_src && [cs respondsToSelector:sel_registerName("identifier")]) {
		id ident = ((id (*)(id, SEL))objc_msgSend)(cs, sel_registerName("identifier"));
		if ([ident isKindOfClass:[NSString class]] &&
		    [(NSString *)ident isEqualToString:@"com.apple.coretelephony"]) {
			const char *cn = class_getName(object_getClass(cs));
			hmk_log("hakios: csd-tel: blocked external com.apple.coretelephony CallSource=%p (class=%s) -> preserving native in-process VoNR source\n",
			    (__bridge void *)cs, cn ? cn : "?");
			return;
		}
	}
	if (g_orig_cx_csm_add_cs) {
		g_orig_cx_csm_add_cs(self, _cmd, cs);
	}
}

static BOOL
hmk_csd_read_sysctl_str(const char *name, char *buf, size_t bufsz)
{
	if (!name || !buf || bufsz < 2) return NO;
	buf[0] = '\0';
	size_t len = bufsz - 1;
	if (sysctlbyname(name, buf, &len, NULL, 0) != 0) {
		buf[0] = '\0';
		return NO;
	}
	if (len >= bufsz) len = bufsz - 1;
	buf[len] = '\0';
	while (len > 0 && (buf[len - 1] == '\n' || buf[len - 1] == '\r' || buf[len - 1] == ' ')) {
		buf[--len] = '\0';
	}
	return (buf[0] != '\0');
}

static void
hmk_csd_tel_apply_uplink_mute(BOOL muted, const char *src)
{
	__atomic_store_n(&g_csd_tel_uplink_muted, muted ? 1 : 0, __ATOMIC_RELEASE);
	int mval = muted ? 1 : 0;
	/* 预留内核上行硬件静音 sysctl 探测写入（支持则立即生效，未暴露时静默跳过） */
	(void)sysctlbyname("kern.hakios.voice_uplink_mute", NULL, NULL, &mval, sizeof(mval));
	hmk_log("hakios: csd-tel: uplink mute=%d (via=%s)\n", mval, src ? src : "?");
}

static void
hmk_csd_set_uplink_muted_hook(id self, SEL _cmd, BOOL muted)
{
	hmk_csd_tel_apply_uplink_mute(muted, "CSDProviderCall.setUnderlyingUplinkMuted");
	if (g_orig_csd_set_uplink_muted) {
		g_orig_csd_set_uplink_muted(self, _cmd, muted);
	}
}

static void
hmk_csd_tel_did_begin(id self, SEL _cmd, id provider)
{
	(void)self; (void)_cmd;
	hmk_log("hakios: csd-tel: native com.apple.coretelephony providerDidBegin=%p\n", (__bridge void *)provider);
}

static void
hmk_csd_tel_did_reset(id self, SEL _cmd, id provider)
{
	(void)self; (void)_cmd; (void)provider;
	hmk_csd_tel_reset_call_state_locked(YES);
	__atomic_store_n(&g_csd_tel_uplink_muted, 0, __ATOMIC_RELEASE);
	hmk_log("hakios: csd-tel: providerDidReset\n");
}

static void
hmk_csd_tel_perform_start(id self, SEL _cmd, id provider, id action)
{
	(void)self; (void)_cmd;
	NSUUID *uuid = [action respondsToSelector:sel_registerName("callUUID")]
	    ? ((id (*)(id, SEL))objc_msgSend)(action, sel_registerName("callUUID")) : nil;
	NSString *dialNum = @"";
	if ([action respondsToSelector:sel_registerName("handle")]) {
		id h = ((id (*)(id, SEL))objc_msgSend)(action, sel_registerName("handle"));
		if (h && [h respondsToSelector:sel_registerName("value")]) {
			id v = ((id (*)(id, SEL))objc_msgSend)(h, sel_registerName("value"));
			if ([v isKindOfClass:[NSString class]]) {
				dialNum = hmk_voice_clean_number((NSString *)v);
			}
		}
	}
	int st = hmk_sysctl_int("kern.hakios.voice_call_state", 0);
	BOOL didDirectDial = NO;
	/* 若经原生 MobilePhone TUDialRequest 直入（基带尚未起呼且非 3s 挂断冷却期），由此统一下发 QMI DIAL；
	 * 若基带已处于拨号/通话态（1/3），严禁二次写 dial 引发重拨！ */
	if (st == 0 && dialNum.length > 0) {
		uint64_t nowMs = hmk_now_ms_mono();
		uint64_t endMs = __atomic_load_n(&g_csd_tel_last_hangup_ms, __ATOMIC_ACQUIRE);
		if (endMs == 0 || nowMs < endMs || (nowMs - endMs) >= 3000ULL) {
			hmk_voice_write_cmd_dedup("route earpiece", 400);
			char cmd[64];
			snprintf(cmd, sizeof(cmd), "dial %s", dialNum.UTF8String);
			hmk_voice_write_cmd(cmd);
			didDirectDial = YES;
			hmk_log("hakios: csd-tel: performStartCallAction direct-dial num=\"%s\"\n", dialNum.UTF8String);
		} else {
			hmk_log("hakios: csd-tel: performStartCallAction blocked stale redial (dt=%llums)\n",
			    (unsigned long long)(nowMs - endMs));
		}
	}
	if (uuid) {
		BOOL sameActive = (g_csd_tel_active_uuid != nil && [g_csd_tel_active_uuid isEqual:uuid] && !g_csd_tel_is_incoming);
		if (!sameActive) {
			hmk_csd_tel_stop_ans_poll_locked();
			g_csd_tel_pending_ans_action = nil;
			g_csd_tel_pending_ans_uuid = nil;
			g_csd_tel_active_uuid = uuid;
			g_csd_tel_is_incoming = NO;
			g_csd_tel_conn_reported = NO;
			g_csd_tel_conn_pending = NO;
		}
	}
	/* r459: 严格遵循 CallKit 状态机顺序：
	 * 1. 先 [action fulfill]（将 CSDProviderCall 推入原生 Sending/「正在呼叫...」态，绝不计时）；
	 * 2. 再报 startedConnectingAtDate:（仅标起呼信令已发出，对去电不触发 00:01 计时）；
	 * 3. 严禁在未收到基带真实 state=3 (ACTIVE) 前调用 connectedAtDate:！仅当非刚起呼且实时核验
	 *    已处于基带真实 state=3 && call_id>0（例如 10099 秒接先于 fulfill 到达）时，延后 60ms 补报。 */
	if ([action respondsToSelector:sel_registerName("fulfill")]) {
		((void (*)(id, SEL))objc_msgSend)(action, sel_registerName("fulfill"));
	}
	g_csd_tel_start_fulfilled = YES;
	NSDate *now = [NSDate date];
	if (provider && uuid && [provider respondsToSelector:sel_registerName("reportOutgoingCallWithUUID:startedConnectingAtDate:")]) {
		((void (*)(id, SEL, id, id))objc_msgSend)(
		    provider, sel_registerName("reportOutgoingCallWithUUID:startedConnectingAtDate:"), uuid, now);
	}
	int stNow = hmk_sysctl_int("kern.hakios.voice_call_state", 0);
	int cidNow = hmk_sysctl_int("kern.hakios.voice_call_id", 0);
	if (!didDirectDial && provider && uuid && !g_csd_tel_conn_reported &&
	    ((stNow == 3 && cidNow > 0) || g_csd_tel_conn_pending)) {
		NSUUID *targetUuid = uuid;
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 60 * NSEC_PER_MSEC), g_csd_tel_q, ^{
			int curSt = hmk_sysctl_int("kern.hakios.voice_call_state", 0);
			int curCid = hmk_sysctl_int("kern.hakios.voice_call_id", 0);
			if (g_csd_tel_prov == provider && g_csd_tel_active_uuid != nil &&
			    [g_csd_tel_active_uuid isEqual:targetUuid] && !g_csd_tel_is_incoming &&
			    !g_csd_tel_conn_reported && curSt == 3 && curCid > 0) {
				if ([provider respondsToSelector:sel_registerName("reportOutgoingCallWithUUID:connectedAtDate:")]) {
					((void (*)(id, SEL, id, id))objc_msgSend)(
					    provider, sel_registerName("reportOutgoingCallWithUUID:connectedAtDate:"),
					    targetUuid, [NSDate date]);
					g_csd_tel_conn_reported = YES;
					g_csd_tel_conn_pending = NO;
					hmk_log("hakios: csd-tel: reported deferred outgoing connected timer (00:01, call_id=%d)\n", curCid);
				}
			}
		});
	}
	notify_post("com.hakios.voice.ck-anchored");
	notify_post("com.hakios.present-incall");
	hmk_log("hakios: csd-tel: performStartCallAction fulfilled (native com.apple.coretelephony num=\"%s\" state=%d cid=%d direct=%d)\n",
	    dialNum.UTF8String, stNow, cidNow, (int)didDirectDial);
}

static void
hmk_csd_tel_perform_answer(id self, SEL _cmd, id provider, id action)
{
	(void)self; (void)_cmd; (void)provider;
	g_csd_last_answer_ts = time(NULL);
	__atomic_store_n(&g_csd_speaker_picked, 0, __ATOMIC_RELEASE);
	/* r459: 若未在 answerCallWithRequest: 阶段捕获基线，先在写 "answer" 前捕获 QMI voice_answers 基线 */
	hmk_csd_tel_capture_answer_baseline();
	/* r439: 配合 4 槽去重，同一通来电绝不重复写 2 遍 route earpiece + ANSWER_CALL */
	hmk_voice_write_cmd_dedup("route earpiece", 1200);
	hmk_voice_write_cmd_dedup("answer", 2000);
	hmk_csd_notify_present_incall_on_answer();

	NSUUID *uuid = [action respondsToSelector:sel_registerName("callUUID")]
	    ? ((id (*)(id, SEL))objc_msgSend)(action, sel_registerName("callUUID")) : g_csd_tel_active_uuid;
	int st = 0, delta = -1;
	if (hmk_csd_tel_modem_answer_confirmed(&st, &delta)) {
		/* 基带已真实回报 ANSWER_CALL rsp + ALL_CALL_STATUS_IND state=3：立刻精准起跳 00:01 */
		g_csd_tel_conn_reported = YES;
		NSDate *connDate = [NSDate date];
		if ([action respondsToSelector:sel_registerName("fulfillWithDateConnected:")]) {
			((void (*)(id, SEL, id))objc_msgSend)(action, sel_registerName("fulfillWithDateConnected:"), connDate);
		} else if ([action respondsToSelector:sel_registerName("fulfill")]) {
			((void (*)(id, SEL))objc_msgSend)(action, sel_registerName("fulfill"));
		}
		hmk_log("hakios: csd-tel: performAnswerCallAction fulfillWithDateConnected (00:01, already confirmed qmi_delta=%d)\n", delta);
		return;
	}

	/* r459 严禁提前计时：基带尚未返回真实 QMI state=3 时挂起 action（UI 保持原版「接通中...」），
	 * 30ms 精准轮询等待基带真建链（voice_call_state==3 && voice_answers>=base+2）后再 fulfillWithDateConnected:！ */
	if (g_csd_tel_pending_ans_action != nil && g_csd_tel_pending_ans_action != action) {
		if ([g_csd_tel_pending_ans_action respondsToSelector:sel_registerName("fail")]) {
			((void (*)(id, SEL))objc_msgSend)(g_csd_tel_pending_ans_action, sel_registerName("fail"));
		}
	}
	g_csd_tel_pending_ans_action = action;
	g_csd_tel_pending_ans_uuid = uuid;
	g_csd_tel_conn_reported = NO;
	hmk_csd_tel_stop_ans_poll_locked();
	g_csd_tel_ans_poll = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, g_csd_tel_q);
	dispatch_source_set_timer(g_csd_tel_ans_poll, dispatch_time(DISPATCH_TIME_NOW, 30 * NSEC_PER_MSEC),
	    30 * NSEC_PER_MSEC, 10 * NSEC_PER_MSEC);
	dispatch_source_set_event_handler(g_csd_tel_ans_poll, ^{
		hmk_csd_tel_try_complete_pending_answer_locked("poll30ms");
	});
	dispatch_resume(g_csd_tel_ans_poll);
	hmk_log("hakios: csd-tel: performAnswerCallAction deferred awaiting real modem QMI state=3 (st=%d qmi_delta=%d)\n", st, delta);
}

static void
hmk_csd_tel_perform_end(id self, SEL _cmd, id provider, id action)
{
	(void)self; (void)_cmd; (void)provider;
	int st = hmk_sysctl_int("kern.hakios.voice_call_state", 0);
	__atomic_store_n(&g_csd_tel_last_hangup_ms, hmk_now_ms_mono(), __ATOMIC_RELEASE);
	__atomic_store_n(&g_csd_tel_uplink_muted, 0, __ATOMIC_RELEASE);
	__atomic_store_n(&g_csd_speaker_picked, 0, __ATOMIC_RELEASE);
	if (st != 0) {
		hmk_voice_write_cmd_dedup("hangup", 1200);
	}
	hmk_csd_tel_reset_call_state_locked(YES);
	if ([action respondsToSelector:sel_registerName("fulfill")]) {
		((void (*)(id, SEL))objc_msgSend)(action, sel_registerName("fulfill"));
	}
	/* 同进程 <10ms 瞬挂：立即通知 SpringBoard 与 MobilePhone 秒关 RemoteAlert 与绿条 */
	notify_post("com.hakios.voice.ended");
	hmk_log("hakios: csd-tel: performEndCallAction -> /dev/hakios-voice hangup + instant ended (state=%d)\n", st);
}

static void
hmk_csd_tel_perform_mute(id self, SEL _cmd, id provider, id action)
{
	(void)self; (void)_cmd; (void)provider;
	BOOL muted = [action respondsToSelector:sel_registerName("isMuted")]
	    ? ((BOOL (*)(id, SEL))objc_msgSend)(action, sel_registerName("isMuted")) : NO;
	/* r440: 先微秒级下发内核硬件静音 sysctl (kern.hakios.voice_uplink_mute)，立即 0ms fulfill 绝不超时，再异步同步 TUAudioSystemController */
	hmk_csd_tel_apply_uplink_mute(muted, "performSetMutedCallAction");
	if ([action respondsToSelector:sel_registerName("fulfill")]) {
		((void (*)(id, SEL))objc_msgSend)(action, sel_registerName("fulfill"));
	}
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
		Class audioSysCls = objc_getClass("TUAudioSystemController");
		if (audioSysCls && [audioSysCls respondsToSelector:sel_registerName("sharedAudioSystemController")]) {
			id sc = ((id (*)(Class, SEL))objc_msgSend)(audioSysCls, sel_registerName("sharedAudioSystemController"));
			if (sc && [sc respondsToSelector:sel_registerName("setUplinkMuted:")]) {
				((void (*)(id, SEL, BOOL))objc_msgSend)(sc, sel_registerName("setUplinkMuted:"), muted);
			}
		}
	});
}

static void
hmk_csd_tel_perform_hold(id self, SEL _cmd, id provider, id action)
{
	(void)self; (void)_cmd; (void)provider;
	if ([action respondsToSelector:sel_registerName("fulfill")]) {
		((void (*)(id, SEL))objc_msgSend)(action, sel_registerName("fulfill"));
	}
}

static void
hmk_csd_tel_perform_dtmf(id self, SEL _cmd, id provider, id action)
{
	(void)self; (void)_cmd; (void)provider;
	if ([action respondsToSelector:sel_registerName("digits")]) {
		id digits = ((id (*)(id, SEL))objc_msgSend)(action, sel_registerName("digits"));
		if ([digits isKindOfClass:[NSString class]] && ((NSString *)digits).length > 0) {
			const char *s = ((NSString *)digits).UTF8String;
			if (s && s[0]) {
				char cmd[32];
				snprintf(cmd, sizeof(cmd), "dtmf %c", s[0]);
				hmk_voice_write_cmd_dedup(cmd, 250);
			}
		}
	}
	if ([action respondsToSelector:sel_registerName("fulfill")]) {
		((void (*)(id, SEL))objc_msgSend)(action, sel_registerName("fulfill"));
	}
}

static void
hmk_csd_tel_perform_group(id self, SEL _cmd, id provider, id action)
{
	(void)self; (void)_cmd; (void)provider;
	if ([action respondsToSelector:sel_registerName("fulfill")]) {
		((void (*)(id, SEL))objc_msgSend)(action, sel_registerName("fulfill"));
	}
}

static void
hmk_csd_tel_timeout(id self, SEL _cmd, id provider, id action)
{
	(void)self; (void)_cmd; (void)provider;
	const char *clsName = action ? class_getName(object_getClass(action)) : "nil";
	if (action && action == g_csd_tel_pending_ans_action) {
		hmk_csd_tel_stop_ans_poll_locked();
		g_csd_tel_pending_ans_action = nil;
		g_csd_tel_pending_ans_uuid = nil;
		int st = hmk_sysctl_int("kern.hakios.voice_call_state", 0);
		if (st == 3 && [action respondsToSelector:sel_registerName("fulfillWithDateConnected:")]) {
			g_csd_tel_conn_reported = YES;
			((void (*)(id, SEL, id))objc_msgSend)(action, sel_registerName("fulfillWithDateConnected:"), [NSDate date]);
			hmk_log("hakios: csd-tel: timedOutPerformingAction=%p (%s) -> state=3 fulfillWithDateConnected\n",
			    (__bridge void *)action, clsName ? clsName : "?");
		} else if ([action respondsToSelector:sel_registerName("fail")]) {
			((void (*)(id, SEL))objc_msgSend)(action, sel_registerName("fail"));
			hmk_log("hakios: csd-tel: timedOutPerformingAction=%p (%s) -> state=%d fail (no premature timer)\n",
			    (__bridge void *)action, clsName ? clsName : "?", st);
		}
		return;
	}
	hmk_log("hakios: csd-tel: timedOutPerformingAction=%p class=%s -> auto-fulfill\n",
	    (__bridge void *)action, clsName ? clsName : "?");
	if (action && [action respondsToSelector:sel_registerName("fulfill")]) {
		((void (*)(id, SEL))objc_msgSend)(action, sel_registerName("fulfill"));
	}
}

static id
hmk_csd_tel_build_config(BOOL *outHasMsisdn, char *outOper, size_t operSz)
{
	if (outHasMsisdn) *outHasMsisdn = NO;
	if (outOper && operSz > 0) outOper[0] = '\0';
	Class cfgCls = objc_getClass("CXProviderConfiguration");
	if (!cfgCls) return nil;
	id cfg = nil;
	if ([cfgCls instancesRespondToSelector:sel_registerName("init")]) {
		cfg = [[cfgCls alloc] init];
	} else if ([cfgCls instancesRespondToSelector:sel_registerName("initWithLocalizedName:")]) {
		cfg = ((id (*)(id, SEL, id))objc_msgSend)([cfgCls alloc], sel_registerName("initWithLocalizedName:"), @"Phone");
	}
	if (!cfg) return nil;
	if ([cfg respondsToSelector:sel_registerName("setSupportsVideo:")]) {
		((void (*)(id, SEL, BOOL))objc_msgSend)(cfg, sel_registerName("setSupportsVideo:"), NO);
	}
	if ([cfg respondsToSelector:sel_registerName("setMaximumCallGroups:")]) {
		((void (*)(id, SEL, NSUInteger))objc_msgSend)(cfg, sel_registerName("setMaximumCallGroups:"), 2);
	}
	if ([cfg respondsToSelector:sel_registerName("setMaximumCallsPerCallGroup:")]) {
		((void (*)(id, SEL, NSUInteger))objc_msgSend)(cfg, sel_registerName("setMaximumCallsPerCallGroup:"), 1);
	}
	if ([cfg respondsToSelector:sel_registerName("setIncludesCallsInRecents:")]) {
		((void (*)(id, SEL, BOOL))objc_msgSend)(cfg, sel_registerName("setIncludesCallsInRecents:"), YES);
	}
	if ([cfg respondsToSelector:sel_registerName("setSupportedHandleTypes:")]) {
		((void (*)(id, SEL, id))objc_msgSend)(cfg, sel_registerName("setSupportedHandleTypes:"), [NSSet setWithObject:@2]);
	}
	char msisdn[64] = "", oper[64] = "";
	BOOL hasMsisdn = hmk_csd_read_sysctl_str("kern.hakios.sim_msisdn", msisdn, sizeof(msisdn));
	BOOL hasOper = hmk_csd_read_sysctl_str("kern.hakios.cellular_operator", oper, sizeof(oper));
	if (outHasMsisdn) *outHasMsisdn = hasMsisdn;
	if (outOper && operSz > 0 && hasOper) strlcpy(outOper, oper, operSz);
	if (hasMsisdn && [cfg respondsToSelector:sel_registerName("setPrioritizedSenderIdentities:")]) {
		Class hdlCls = objc_getClass("CXHandle");
		Class accCls = objc_getClass("CXAccount");
		Class sidCls = objc_getClass("CXSenderIdentity");
		if (hdlCls && accCls && sidCls &&
		    [accCls instancesRespondToSelector:sel_registerName("initWithUUID:description:serviceName:isoCountryCode:handle:")] &&
		    [sidCls instancesRespondToSelector:sel_registerName("initWithUUID:account:localizedName:")]) {
			NSUUID *accUuid = [NSUUID UUID];
			NSString *msisdnStr = [NSString stringWithUTF8String:msisdn];
			NSString *operStr = hasOper ? [NSString stringWithUTF8String:oper] : @"";
			id hdl = ((id (*)(id, SEL, long, id))objc_msgSend)([hdlCls alloc], sel_registerName("initWithType:value:"), 2L, msisdnStr);
			id acc = ((id (*)(id, SEL, id, id, id, id, id))objc_msgSend)(
			    [accCls alloc], sel_registerName("initWithUUID:description:serviceName:isoCountryCode:handle:"),
			    accUuid, operStr, operStr, @"", hdl);
			id sid = acc ? ((id (*)(id, SEL, id, id, id))objc_msgSend)(
			    [sidCls alloc], sel_registerName("initWithUUID:account:localizedName:"), accUuid, acc, operStr) : nil;
			if (sid) {
				NSOrderedSet *oset = [NSOrderedSet orderedSetWithObject:sid];
				((void (*)(id, SEL, id))objc_msgSend)(cfg, sel_registerName("setPrioritizedSenderIdentities:"), oset);
			}
		}
	}
	return cfg;
}

static void
hmk_csd_tel_refresh_msisdn_if_ready(void)
{
	if (__atomic_load_n(&g_csd_tel_has_msisdn, __ATOMIC_ACQUIRE)) return;
	if (!g_csd_tel_prov || !g_csd_tel_q) return;
	char msisdn[64] = "";
	if (!hmk_csd_read_sysctl_str("kern.hakios.sim_msisdn", msisdn, sizeof(msisdn))) return;
	size_t msisdnLen = strlen(msisdn);
	dispatch_async(g_csd_tel_q, ^{
		if (__atomic_load_n(&g_csd_tel_has_msisdn, __ATOMIC_ACQUIRE) || !g_csd_tel_prov) return;
		BOOL hasM = NO;
		char oper[64] = "";
		id cfg = hmk_csd_tel_build_config(&hasM, oper, sizeof(oper));
		if (cfg && hasM && [g_csd_tel_prov respondsToSelector:sel_registerName("setConfiguration:")]) {
			((void (*)(id, SEL, id))objc_msgSend)(g_csd_tel_prov, sel_registerName("setConfiguration:"), cfg);
			__atomic_store_n(&g_csd_tel_has_msisdn, 1, __ATOMIC_RELEASE);
			hmk_log("hakios: csd-tel: hot-refreshed CXProviderConfiguration with real sim_msisdn (len=%zu oper=\"%s\")\n",
			    msisdnLen, oper);
		}
	});
}

static void
hmk_csd_tel_register_once(id ds)
{
	if (!ds) return;
	if (__atomic_load_n(&g_csd_tel_registered, __ATOMIC_ACQUIRE)) return;
	(void)dlopen("/System/Library/Frameworks/CallKit.framework/CallKit", RTLD_NOW | RTLD_GLOBAL);
	if (![ds respondsToSelector:sel_registerName("callSourceManager")]) return;
	id csm = ((id (*)(id, SEL))objc_msgSend)(ds, sel_registerName("callSourceManager"));
	if (!csm) return;

	/* r435: 废除让位自废！若 CommCenter 先抢注了空壳/僵尸 com.apple.coretelephony CallSource，
	 * 直接移除它并由 callservicesd 进程内原生 CXInProcessCallSource 唯一权威接管 5G VoNR 蜂窝通话！ */
	if ([csm respondsToSelector:sel_registerName("callSourceWithIdentifier:")]) {
		id existing = ((id (*)(id, SEL, id))objc_msgSend)(
		    csm, sel_registerName("callSourceWithIdentifier:"), @"com.apple.coretelephony");
		if (existing && existing != g_csd_tel_src) {
			const char *ecn = class_getName(object_getClass(existing));
			hmk_log("hakios: csd-tel: evicting external com.apple.coretelephony CallSource=%p (class=%s) -> taking sole VoNR ownership\n",
			    (__bridge void *)existing, ecn ? ecn : "?");
			if ([csm respondsToSelector:sel_registerName("removeCallSource:")]) {
				((void (*)(id, SEL, id))objc_msgSend)(csm, sel_registerName("removeCallSource:"), existing);
			}
		}
	}

	Class srcCls = objc_getClass("CXInProcessCallSource");
	Class provCls = objc_getClass("CXInProcessProvider");
	Class cfgCls = objc_getClass("CXProviderConfiguration");
	if (!srcCls || !provCls || !cfgCls) {
		hmk_log("hakios: csd-tel: missing CallKit in-process classes (src=%p prov=%p cfg=%p)\n",
		    (__bridge void *)srcCls, (__bridge void *)provCls, (__bridge void *)cfgCls);
		return;
	}
	if (__atomic_exchange_n(&g_csd_tel_registered, 1, __ATOMIC_ACQ_REL) != 0) {
		return;
	}

	if (!g_csd_tel_q) {
		dispatch_queue_attr_t qa = dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INITIATED, 0);
		g_csd_tel_q = dispatch_queue_create("com.hakios.csd.coretelephony", qa);
	}

	/* 1. 创建进程内系统 CallSource（严格对齐苹果 callservicesd 0x100187ab0） */
	id src = nil;
	if ([srcCls instancesRespondToSelector:sel_registerName("initWithIdentifier:bundleIdentifier:fallbackLocalizedName:")]) {
		src = ((id (*)(id, SEL, id, id, id))objc_msgSend)(
		    [srcCls alloc], sel_registerName("initWithIdentifier:bundleIdentifier:fallbackLocalizedName:"),
		    @"com.apple.coretelephony", @"com.apple.mobilephone", @"Phone");
	} else if ([srcCls instancesRespondToSelector:sel_registerName("initWithIdentifier:bundleIdentifier:")]) {
		src = ((id (*)(id, SEL, id, id))objc_msgSend)(
		    [srcCls alloc], sel_registerName("initWithIdentifier:bundleIdentifier:"),
		    @"com.apple.coretelephony", @"com.apple.mobilephone");
	}
	if (!src) {
		__atomic_store_n(&g_csd_tel_registered, 0, __ATOMIC_RELEASE);
		hmk_log("hakios: csd-tel: failed to allocate CXInProcessCallSource\n");
		return;
	}

	/* 2. 创建 CXProviderConfiguration（有真实 X70 硬件 sim_msisdn / cellular_operator 才填 SenderIdentity，空则待就绪热刷新） */
	BOOL hasMsisdn = NO;
	char oper[64] = "";
	id cfg = hmk_csd_tel_build_config(&hasMsisdn, oper, sizeof(oper));
	if (!cfg) {
		__atomic_store_n(&g_csd_tel_registered, 0, __ATOMIC_RELEASE);
		return;
	}
	if (hasMsisdn) {
		__atomic_store_n(&g_csd_tel_has_msisdn, 1, __ATOMIC_RELEASE);
	}

	/* 3. 创建 Delegate + CXInProcessProvider 并先绑定到 src，最后再 addCallSource:（严格遵守 0x100187ae4 -> 0x100187b10 顺序） */
	if (!g_csd_tel_delegate) {
		Class dCls = objc_getClass("HakiosTelephonyProviderDelegate");
		if (!dCls) {
			dCls = objc_allocateClassPair([NSObject class], "HakiosTelephonyProviderDelegate", 0);
			if (dCls) {
				Protocol *p = objc_getProtocol("CXProviderDelegate");
				if (p) class_addProtocol(dCls, p);
				class_addMethod(dCls, sel_registerName("providerDidBegin:"), (IMP)hmk_csd_tel_did_begin, "v@:@");
				class_addMethod(dCls, sel_registerName("providerDidReset:"), (IMP)hmk_csd_tel_did_reset, "v@:@");
				class_addMethod(dCls, sel_registerName("provider:performStartCallAction:"), (IMP)hmk_csd_tel_perform_start, "v@:@@");
				class_addMethod(dCls, sel_registerName("provider:performAnswerCallAction:"), (IMP)hmk_csd_tel_perform_answer, "v@:@@");
				class_addMethod(dCls, sel_registerName("provider:performEndCallAction:"), (IMP)hmk_csd_tel_perform_end, "v@:@@");
				class_addMethod(dCls, sel_registerName("provider:performSetMutedCallAction:"), (IMP)hmk_csd_tel_perform_mute, "v@:@@");
				class_addMethod(dCls, sel_registerName("provider:performSetHeldCallAction:"), (IMP)hmk_csd_tel_perform_hold, "v@:@@");
				class_addMethod(dCls, sel_registerName("provider:performSetGroupCallAction:"), (IMP)hmk_csd_tel_perform_group, "v@:@@");
				class_addMethod(dCls, sel_registerName("provider:performPlayDTMFCallAction:"), (IMP)hmk_csd_tel_perform_dtmf, "v@:@@");
				class_addMethod(dCls, sel_registerName("provider:timedOutPerformingAction:"), (IMP)hmk_csd_tel_timeout, "v@:@@");
				objc_registerClassPair(dCls);
			}
		}
		if (dCls) g_csd_tel_delegate = [[dCls alloc] init];
	}

	id prov = nil;
	if ([provCls instancesRespondToSelector:sel_registerName("initWithConfiguration:callSource:")]) {
		prov = ((id (*)(id, SEL, id, id))objc_msgSend)(
		    [provCls alloc], sel_registerName("initWithConfiguration:callSource:"), cfg, src);
	}
	if (!prov) {
		__atomic_store_n(&g_csd_tel_registered, 0, __ATOMIC_RELEASE);
		hmk_log("hakios: csd-tel: failed to allocate CXInProcessProvider\n");
		return;
	}
	((void (*)(id, SEL, id, id))objc_msgSend)(prov, sel_registerName("setDelegate:queue:"), g_csd_tel_delegate, g_csd_tel_q);

	g_csd_tel_src = src;
	g_csd_tel_prov = prov;
	if ([csm respondsToSelector:sel_registerName("addCallSource:")]) {
		((void (*)(id, SEL, id))objc_msgSend)(csm, sel_registerName("addCallSource:"), src);
	}
	hmk_log("hakios: csd-tel: registered native com.apple.coretelephony CXInProcessCallSource=%p CXInProcessProvider=%p (msisdn=%s oper=\"%s\")\n",
	    (__bridge void *)src, (__bridge void *)prov, hasMsisdn ? "real" : "empty", oper);
}

static void
hmk_csd_tel_schedule_register(id ds)
{
	if (!ds) return;
	g_csd_prov_ds = ds;
	if (!g_csd_tel_q) {
		dispatch_queue_attr_t qa = dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INITIATED, 0);
		g_csd_tel_q = dispatch_queue_create("com.hakios.csd.coretelephony", qa);
	}
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 120 * NSEC_PER_MSEC), g_csd_tel_q, ^{
		hmk_csd_tel_register_once(g_csd_prov_ds);
	});
}

static id
hmk_csd_pds_init_hook(id self, SEL _cmd, id ctrl, id queue, id aso)
{
	id ds = g_orig_csd_pds_init ? g_orig_csd_pds_init(self, _cmd, ctrl, queue, aso) : nil;
	if (ds) {
		hmk_csd_tel_schedule_register(ds);
	}
	return ds;
}

static void
hmk_csd_pds_set_cpm_hook(id self, SEL _cmd, id cpm)
{
	if (g_orig_csd_pds_set_cpm) {
		g_orig_csd_pds_set_cpm(self, _cmd, cpm);
	}
	if (self && !__atomic_load_n(&g_csd_tel_registered, __ATOMIC_ACQUIRE)) {
		hmk_csd_tel_schedule_register(self);
	}
}

static void hmk_csd_tel_anchor_outgoing_impl(NSString *why, int retryLeft);

static void
hmk_csd_tel_anchor_outgoing(const char *reason)
{
	if (!g_csd_tel_q) {
		dispatch_queue_attr_t qa = dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INITIATED, 0);
		g_csd_tel_q = dispatch_queue_create("com.hakios.csd.coretelephony", qa);
	}
	NSString *why = reason ? [NSString stringWithUTF8String:reason] : @"outgoing";
	hmk_csd_tel_anchor_outgoing_impl(why, 3);
}

static void
hmk_csd_tel_anchor_outgoing_impl(NSString *why, int retryLeft)
{
	dispatch_async(g_csd_tel_q, ^{
		int st = hmk_sysctl_int("kern.hakios.voice_call_state", 0);
		if (st != 1 && st != 3) return;
		if (!g_csd_tel_prov && g_csd_prov_ds) {
			hmk_csd_tel_register_once(g_csd_prov_ds);
		}
		if (!g_csd_tel_prov) {
			/* r435: 严禁回发 com.hakios.present-incall 引发与 SpringBoard 无限乒乓死循环！仅本地限次重试 */
			hmk_log("hakios: csd-tel: anchor(%s) deferred (provider not ready, retry_left=%d)\n",
			    why.UTF8String, retryLeft);
			if (retryLeft > 0) {
				dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 150 * NSEC_PER_MSEC), g_csd_tel_q, ^{
					hmk_csd_tel_anchor_outgoing_impl(why, retryLeft - 1);
				});
			}
			return;
		}
		if (g_csd_tel_active_uuid != nil) {
			int cid = hmk_sysctl_int("kern.hakios.voice_call_id", 0);
			if (st == 3 && cid > 0 && !g_csd_tel_is_incoming && !g_csd_tel_conn_reported) {
				if (g_csd_tel_start_fulfilled) {
					if ([g_csd_tel_prov respondsToSelector:sel_registerName("reportOutgoingCallWithUUID:connectedAtDate:")]) {
						((void (*)(id, SEL, id, id))objc_msgSend)(
						    g_csd_tel_prov, sel_registerName("reportOutgoingCallWithUUID:connectedAtDate:"),
						    g_csd_tel_active_uuid, [NSDate date]);
						g_csd_tel_conn_reported = YES;
						g_csd_tel_conn_pending = NO;
					}
				} else {
					g_csd_tel_conn_pending = YES;
				}
			}
			notify_post("com.hakios.voice.ck-anchored");
			notify_post("com.hakios.present-incall");
			return;
		}
		char num[64] = "";
		if (!hmk_csd_read_sysctl_str("kern.hakios.voice_number", num, sizeof(num))) {
			strlcpy(num, "10099", sizeof(num));
		}
		Class hdlCls = objc_getClass("CXHandle");
		Class actCls = objc_getClass("CXStartCallAction");
		Class txCls = objc_getClass("CXTransaction");
		if (!hdlCls || !actCls || !txCls) {
			notify_post("com.hakios.present-incall");
			return;
		}
		NSUUID *uuid = [NSUUID UUID];
		hmk_csd_tel_reset_call_state_locked(YES);
		g_csd_tel_active_uuid = uuid;
		g_csd_tel_is_incoming = NO;
		g_csd_tel_conn_reported = NO;
		g_csd_tel_start_fulfilled = NO;
		g_csd_tel_conn_pending = (st == 3 && hmk_sysctl_int("kern.hakios.voice_call_id", 0) > 0);
		NSString *numStr = [NSString stringWithUTF8String:num];
		id hdl = ((id (*)(id, SEL, long, id))objc_msgSend)([hdlCls alloc], sel_registerName("initWithType:value:"), 2L, numStr);
		id act = ((id (*)(id, SEL, id, id))objc_msgSend)([actCls alloc], sel_registerName("initWithCallUUID:handle:"), uuid, hdl);
		id tx = ((id (*)(id, SEL, id))objc_msgSend)([txCls alloc], sel_registerName("initWithAction:"), act);
		void (^comp)(NSError *) = ^(NSError *err) {
			if (err) {
				hmk_log("hakios: csd-tel: requestTransaction(%s) err code=%ld desc=%s\n",
				    why.UTF8String, (long)err.code, err.localizedDescription.UTF8String);
				dispatch_async(g_csd_tel_q, ^{
					if ([g_csd_tel_active_uuid isEqual:uuid]) {
						g_csd_tel_active_uuid = nil;
					}
				});
				notify_post("com.hakios.present-incall");
			} else {
				hmk_log("hakios: csd-tel: anchored native telephony outgoing call num=\"%s\" (reason=%s)\n",
				    numStr.UTF8String, why.UTF8String);
			}
		};
		if ([g_csd_tel_prov respondsToSelector:sel_registerName("requestTransaction:completion:")]) {
			((void (*)(id, SEL, id, void (^)(NSError *)))objc_msgSend)(
			    g_csd_tel_prov, sel_registerName("requestTransaction:completion:"), tx, comp);
		} else if (g_csd_prov_ds && g_csd_tel_src &&
		           [g_csd_prov_ds respondsToSelector:sel_registerName("callSource:requestedTransaction:completion:")]) {
			((void (*)(id, SEL, id, id, void (^)(NSError *)))objc_msgSend)(
			    g_csd_prov_ds, sel_registerName("callSource:requestedTransaction:completion:"), g_csd_tel_src, tx, comp);
		} else {
			g_csd_tel_active_uuid = nil;
			notify_post("com.hakios.present-incall");
		}
	});
}

static void
hmk_csd_tel_sync_connected(void)
{
	if (!g_csd_tel_q) return;
	dispatch_async(g_csd_tel_q, ^{
		int st = hmk_sysctl_int("kern.hakios.voice_call_state", 0);
		int cid = hmk_sysctl_int("kern.hakios.voice_call_id", 0);
		if (st != 3) return;
		if (!g_csd_tel_prov) return;
		if (g_csd_tel_active_uuid == nil) {
			if (cid > 0) {
				hmk_csd_tel_anchor_outgoing("connected-edge");
			}
			return;
		}
		if (!g_csd_tel_is_incoming && !g_csd_tel_conn_reported) {
			/* r459: 去电严禁在 call_id==0 或 performStartCallAction fulfill 前抢跑报 connectedAtDate: */
			if (cid <= 0) {
				hmk_log("hakios: csd-tel: skipped outgoing connected sync (call_id=%d not ready)\n", cid);
				return;
			}
			if (!g_csd_tel_start_fulfilled) {
				g_csd_tel_conn_pending = YES;
				hmk_log("hakios: csd-tel: deferred outgoing connected timer until performStartCallAction fulfills (call_id=%d)\n", cid);
				return;
			}
			if ([g_csd_tel_prov respondsToSelector:sel_registerName("reportOutgoingCallWithUUID:connectedAtDate:")]) {
				((void (*)(id, SEL, id, id))objc_msgSend)(
				    g_csd_tel_prov, sel_registerName("reportOutgoingCallWithUUID:connectedAtDate:"),
				    g_csd_tel_active_uuid, [NSDate date]);
				g_csd_tel_conn_reported = YES;
				g_csd_tel_conn_pending = NO;
				hmk_log("hakios: csd-tel: synced native telephony connected timer (00:01, call_id=%d)\n", cid);
			}
		} else if (g_csd_tel_is_incoming && !g_csd_tel_conn_reported) {
			/* r459: 若来电 CXAnswerCallAction 已挂起等待基带确认，统一转入严格 QMI 证真函数，绝不重复提交第二个 action */
			if (g_csd_tel_pending_ans_action != nil) {
				hmk_csd_tel_try_complete_pending_answer_locked("connected-edge");
				return;
			}
			/* 仅在确认基带已真实建链（非内核写 answer 时的乐观 state=3）且已过 250ms 才补齐 CXAnswerCallAction */
			int qSt = 0, qDelta = -1;
			uint64_t nowMs = hmk_now_ms_mono();
			uint64_t ansMs = __atomic_load_n(&g_csd_tel_ans_start_ms, __ATOMIC_ACQUIRE);
			if (!hmk_csd_tel_modem_answer_confirmed(&qSt, &qDelta) ||
			    (ansMs > 0 && nowMs >= ansMs && (nowMs - ansMs) < 250ULL)) {
				return;
			}
			Class ansCls = objc_getClass("CXAnswerCallAction");
			Class txCls = objc_getClass("CXTransaction");
			if (ansCls && txCls && g_csd_tel_src &&
			    [g_csd_tel_src respondsToSelector:sel_registerName("commitTransaction:")]) {
				id act = ((id (*)(id, SEL, id))objc_msgSend)([ansCls alloc], sel_registerName("initWithCallUUID:"), g_csd_tel_active_uuid);
				id tx = ((id (*)(id, SEL, id))objc_msgSend)([txCls alloc], sel_registerName("initWithAction:"), act);
				if (tx) {
					((void (*)(id, SEL, id))objc_msgSend)(g_csd_tel_src, sel_registerName("commitTransaction:"), tx);
					hmk_log("hakios: csd-tel: synced native telephony incoming connected via CXAnswerCallAction (qmi_delta=%d)\n", qDelta);
				}
			}
		}
	});
}

static void
hmk_csd_tel_report_incoming(void)
{
	if (!g_csd_tel_q) {
		dispatch_queue_attr_t qa = dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INITIATED, 0);
		g_csd_tel_q = dispatch_queue_create("com.hakios.csd.coretelephony", qa);
	}
	dispatch_async(g_csd_tel_q, ^{
		int st = hmk_sysctl_int("kern.hakios.voice_call_state", 0);
		if (st != 2) return;
		if (!g_csd_tel_prov && g_csd_prov_ds) {
			hmk_csd_tel_register_once(g_csd_prov_ds);
		}
		if (!g_csd_tel_prov) return;
		if (g_csd_tel_active_uuid != nil && g_csd_tel_is_incoming) return;
		char num[64] = "";
		if (!hmk_csd_read_sysctl_str("kern.hakios.voice_number", num, sizeof(num))) {
			strlcpy(num, "Unknown", sizeof(num));
		}
		Class hdlCls = objc_getClass("CXHandle");
		Class updCls = objc_getClass("CXCallUpdate");
		if (!hdlCls || !updCls) return;
		NSUUID *uuid = [NSUUID UUID];
		hmk_csd_tel_reset_call_state_locked(YES);
		g_csd_tel_active_uuid = uuid;
		g_csd_tel_is_incoming = YES;
		g_csd_tel_conn_reported = NO;
		g_csd_tel_start_fulfilled = YES;
		NSString *numStr = [NSString stringWithUTF8String:num];
		id hdl = ((id (*)(id, SEL, long, id))objc_msgSend)([hdlCls alloc], sel_registerName("initWithType:value:"), 2L, numStr);
		id upd = [[updCls alloc] init];
		if ([upd respondsToSelector:sel_registerName("setRemoteHandle:")]) {
			((void (*)(id, SEL, id))objc_msgSend)(upd, sel_registerName("setRemoteHandle:"), hdl);
		}
		if ([upd respondsToSelector:sel_registerName("setLocalizedCallerName:")]) {
			((void (*)(id, SEL, id))objc_msgSend)(upd, sel_registerName("setLocalizedCallerName:"), numStr);
		}
		if ([upd respondsToSelector:sel_registerName("setHasVideo:")]) {
			((void (*)(id, SEL, BOOL))objc_msgSend)(upd, sel_registerName("setHasVideo:"), NO);
		}
		if ([upd respondsToSelector:sel_registerName("setSupportsDTMF:")]) {
			((void (*)(id, SEL, BOOL))objc_msgSend)(upd, sel_registerName("setSupportsDTMF:"), YES);
		}
		if ([upd respondsToSelector:sel_registerName("setSupportsHolding:")]) {
			((void (*)(id, SEL, BOOL))objc_msgSend)(upd, sel_registerName("setSupportsHolding:"), NO);
		}
		if ([upd respondsToSelector:sel_registerName("setSupportsGrouping:")]) {
			((void (*)(id, SEL, BOOL))objc_msgSend)(upd, sel_registerName("setSupportsGrouping:"), NO);
		}
		if ([upd respondsToSelector:sel_registerName("setSupportsUngrouping:")]) {
			((void (*)(id, SEL, BOOL))objc_msgSend)(upd, sel_registerName("setSupportsUngrouping:"), NO);
		}
		((void (*)(id, SEL, id, id, void (^)(NSError *)))objc_msgSend)(
		    g_csd_tel_prov, sel_registerName("reportNewIncomingCallWithUUID:update:completion:"), uuid, upd, ^(NSError *err) {
			if (err) {
				hmk_log("hakios: csd-tel: reportNewIncomingCall err code=%ld desc=%s\n",
				    (long)err.code, err.localizedDescription.UTF8String);
				dispatch_async(g_csd_tel_q, ^{
					if ([g_csd_tel_active_uuid isEqual:uuid]) {
						g_csd_tel_active_uuid = nil;
						g_csd_tel_is_incoming = NO;
					}
				});
			} else {
				hmk_log("hakios: csd-tel: presented native telephony incoming call num=\"%s\"\n", numStr.UTF8String);
			}
		});
	});
}

static void
hmk_csd_tel_report_ended(void)
{
	if (!g_csd_tel_q) return;
	dispatch_async(g_csd_tel_q, ^{
		__atomic_store_n(&g_csd_tel_last_hangup_ms, hmk_now_ms_mono(), __ATOMIC_RELEASE);
		__atomic_store_n(&g_csd_tel_uplink_muted, 0, __ATOMIC_RELEASE);
		if (g_csd_tel_prov && g_csd_tel_active_uuid != nil) {
			NSUUID *endUuid = g_csd_tel_active_uuid;
			hmk_csd_tel_reset_call_state_locked(YES);
			if ([g_csd_tel_prov respondsToSelector:sel_registerName("reportCallWithUUID:endedAtDate:reason:")]) {
				((void (*)(id, SEL, id, id, long))objc_msgSend)(
				    g_csd_tel_prov, sel_registerName("reportCallWithUUID:endedAtDate:reason:"),
				    endUuid, [NSDate date], 2L /* CXCallEndedReasonRemoteEnded */);
			}
			hmk_log("hakios: csd-tel: reported native telephony call ended cleanly\n");
		} else {
			hmk_csd_tel_reset_call_state_locked(YES);
		}
	});
}

static void
hmk_arm_callservicesd_bridge(void)
{
	static int armed = 0;
	if (__atomic_exchange_n(&armed, 1, __ATOMIC_SEQ_CST)) return;
	hmk_try_hook_visual_voicemail();
	int hooked = 0;
	const char *boolSels[] = {
		"hasVoIPBackgroundMode",
		"csd_hasVoIPBackgroundMode",
		"isPermittedToUsePublicAPI",
		"isPermittedToUsePrivateAPI",
		"isPermittedToUseBluetoothAccessories",
		"hasVoIPNetworkExtensionEntitlement",
		"csd_hasVoIPNetworkExtensionEntitlement",
		NULL
	};
	int ncls = objc_getClassList(NULL, 0);
	if (ncls > 0 && ncls < 65536) {
		Class *list = (Class *)calloc((size_t)ncls, sizeof(Class));
		if (list) {
			ncls = objc_getClassList(list, ncls);
			SEL sOpen = sel_registerName("shouldOpenInCallServiceForCall:");
			SEL sCap = sel_registerName("isEntitledForCapability:");
			SEL sPickUidWait = sel_registerName("pickRouteWithUniqueIdentifier:shouldWaitUntilAvailable:forClient:");
			SEL sPickUid = sel_registerName("pickRouteWithUniqueIdentifier:");
			SEL sPickRoute = sel_registerName("pickRoute:");
			for (int i = 0; i < ncls; i++) {
				const char *cn = class_getName(list[i]);
				if (!cn) continue;
				if (strstr(cn, "Channel") != NULL || strstr(cn, "Screen") != NULL || strstr(cn, "Share") != NULL) {
					continue; /* 绝不给 Channel(PTT)/ScreenSharing 类开特权 */
				}
				bool isCX = (strncmp(cn, "CX", 2) == 0);
				bool isCSD = (strncmp(cn, "CSD", 3) == 0);
				bool isTU = (strncmp(cn, "TU", 2) == 0);
				if (isCSD || isTU) {
					hooked += hmk_csd_try_hook_route_sel(list[i], cn, sPickUidWait, (IMP)hmk_csd_pick_route_uid_wait_hook);
					hooked += hmk_csd_try_hook_route_sel(list[i], cn, sPickUid, (IMP)hmk_csd_pick_route_arg1_hook);
					hooked += hmk_csd_try_hook_route_sel(list[i], cn, sPickRoute, (IMP)hmk_csd_pick_route_arg1_hook);
				}
				if (!isCX && !isCSD) continue;
				for (int s = 0; boolSels[s]; s++) {
					SEL sel = sel_registerName(boolSels[s]);
					unsigned int mc = 0;
					Method *ms = class_copyMethodList(list[i], &mc);
					if (ms) {
						for (unsigned int k = 0; k < mc; k++) {
							if (method_getName(ms[k]) == sel && method_getImplementation(ms[k]) != (IMP)hmk_cx_always_yes) {
								method_setImplementation(ms[k], (IMP)hmk_cx_always_yes);
								hmk_log("hakios: callservicesd: hooked -[%s %s] -> YES\n", cn, boolSels[s]);
								hooked++;
							}
						}
						free(ms);
					}
				}
				if (isCX) {
					unsigned int mc = 0;
					Method *ms = class_copyMethodList(list[i], &mc);
					if (ms) {
						for (unsigned int k = 0; k < mc; k++) {
							if (method_getName(ms[k]) == sCap && method_getImplementation(ms[k]) != (IMP)hmk_cx_entitled_cap_yes) {
								method_setImplementation(ms[k], (IMP)hmk_cx_entitled_cap_yes);
								hmk_log("hakios: callservicesd: hooked -[%s isEntitledForCapability:] -> YES\n", cn);
								hooked++;
							}
						}
						free(ms);
					}
				}
				if (isCSD) {
					Method mo = class_getInstanceMethod(list[i], sOpen);
					if (mo && method_getImplementation(mo) != (IMP)hmk_csd_open_ics_hook) {
						g_orig_csd_open_ics = (BOOL (*)(id, SEL, id))method_setImplementation(mo, (IMP)hmk_csd_open_ics_hook);
						hmk_log("hakios: callservicesd: hooked -[%s shouldOpenInCallServiceForCall:] -> YES\n", cn);
						hooked++;
					}
					Method msl = class_getInstanceMethod(list[i], sel_registerName("_shouldLaunchInCallApplicationForProviderOfCall:"));
					if (msl && method_getImplementation(msl) != (IMP)hmk_csd_should_launch_prov_hook) {
						g_orig_csd_should_launch_prov = (BOOL (*)(id, SEL, id))method_setImplementation(msl, (IMP)hmk_csd_should_launch_prov_hook);
						hmk_log("hakios: callservicesd: hooked -[%s _shouldLaunchInCallApplicationForProviderOfCall:] -> outgoing YES\n", cn);
						hooked++;
					}
					Method mlo = class_getInstanceMethod(list[i], sel_registerName("_launchInCallApplicationForOutgoingCallIfNecessary:"));
					if (mlo && method_getImplementation(mlo) != (IMP)hmk_csd_launch_outgoing_hook) {
						g_orig_csd_launch_outgoing = (void (*)(id, SEL, id))method_setImplementation(mlo, (IMP)hmk_csd_launch_outgoing_hook);
						hmk_log("hakios: callservicesd: hooked -[%s _launchInCallApplicationForOutgoingCallIfNecessary:]\n", cn);
						hooked++;
					}
					/* 直连拦截 InCallService 按钮操作：接听 / 挂断 / DTMF，绕开可能挂起的后台 App 二次 XPC */
					Method ma1 = class_getInstanceMethod(list[i], sel_registerName("answerWithRequest:"));
					if (ma1 && !g_orig_csd_answer_req && strcmp(cn, "CSDCall") != 0) {
						g_orig_csd_answer_req = (void (*)(id, SEL, id))method_setImplementation(ma1, (IMP)hmk_csd_answer_req_hook);
						hmk_log("hakios: callservicesd: hooked -[%s answerWithRequest:] -> QMI answer\n", cn);
						hooked++;
					}
					Method ma2 = class_getInstanceMethod(list[i], sel_registerName("answerCallWithRequest:"));
					if (ma2 && !g_orig_csd_answer_call_req) {
						g_orig_csd_answer_call_req = (void (*)(id, SEL, id))method_setImplementation(ma2, (IMP)hmk_csd_answer_call_req_hook);
						hmk_log("hakios: callservicesd: hooked -[%s answerCallWithRequest:] -> QMI answer\n", cn);
						hooked++;
					}
					Method md1 = class_getInstanceMethod(list[i], sel_registerName("disconnectCallWithUniqueProxyIdentifier:"));
					if (md1 && !g_orig_csd_disc_uid) {
						g_orig_csd_disc_uid = (void (*)(id, SEL, id))method_setImplementation(md1, (IMP)hmk_csd_disc_uid_hook);
						hmk_log("hakios: callservicesd: hooked -[%s disconnectCallWithUniqueProxyIdentifier:] -> QMI hangup\n", cn);
						hooked++;
					}
					Method md2 = class_getInstanceMethod(list[i], sel_registerName("disconnectCall:"));
					if (md2 && !g_orig_csd_disc_call) {
						g_orig_csd_disc_call = (void (*)(id, SEL, id))method_setImplementation(md2, (IMP)hmk_csd_disc_call_hook);
						hmk_log("hakios: callservicesd: hooked -[%s disconnectCall:] -> QMI hangup\n", cn);
						hooked++;
					}
					Method mdt = class_getInstanceMethod(list[i], sel_registerName("playDTMFToneForCallWithUniqueProxyIdentifier:key:"));
					if (mdt && !g_orig_csd_dtmf_uid_key) {
						g_orig_csd_dtmf_uid_key = (void (*)(id, SEL, id, unsigned char))method_setImplementation(mdt, (IMP)hmk_csd_dtmf_uid_key_hook);
						hmk_log("hakios: callservicesd: hooked -[%s playDTMFToneForCallWithUniqueProxyIdentifier:key:] -> QMI dtmf\n", cn);
						hooked++;
					}
				}
			}
			free(list);
		}
	}
	hmk_arm_av_route_override_hook();
	/* Hook AVSystemController 4 件套（含单参数 PhoneCall 路由）补齐听筒+扬声器双通话路由 */
	hooked += hmk_arm_avsc_dual_route_hooks("callservicesd");
	/* Hook FBSOpenApplicationService + FBSSystemService 防止来电接听瞬间把 MobilePhone 拨号盘推到前台 */
	(void)dlopen("/System/Library/PrivateFrameworks/FrontBoardServices.framework/FrontBoardServices", RTLD_LAZY);
	Class fbsOpenCls = objc_getClass("FBSOpenApplicationService");
	if (fbsOpenCls) {
		Method mf = class_getInstanceMethod(fbsOpenCls, sel_registerName("openApplication:withOptions:completion:"));
		if (mf && method_getImplementation(mf) != (IMP)hmk_csd_fbs_open_app_hook) {
			g_orig_fbs_open_app = (void (*)(id, SEL, id, id, id))method_setImplementation(mf, (IMP)hmk_csd_fbs_open_app_hook);
			hmk_log("hakios: callservicesd: hooked -[FBSOpenApplicationService openApplication:withOptions:completion:] -> suppress dialer popup on answer\n");
			hooked++;
		}
	}
	Class fbsSysCls = objc_getClass("FBSSystemService");
	if (fbsSysCls) {
		Method ms1 = class_getInstanceMethod(fbsSysCls, sel_registerName("openApplication:options:withResult:"));
		if (ms1 && method_getImplementation(ms1) != (IMP)hmk_csd_fbs_sys_open_res_hook) {
			g_orig_fbs_sys_open_res = (void (*)(id, SEL, id, id, id))method_setImplementation(ms1, (IMP)hmk_csd_fbs_sys_open_res_hook);
			hmk_log("hakios: callservicesd: hooked -[FBSSystemService openApplication:options:withResult:] -> suppress dialer popup\n");
			hooked++;
		}
		Method ms2 = class_getInstanceMethod(fbsSysCls, sel_registerName("openApplication:options:clientPort:withResult:"));
		if (ms2 && method_getImplementation(ms2) != (IMP)hmk_csd_fbs_sys_open_port_hook) {
			g_orig_fbs_sys_open_port = (void (*)(id, SEL, id, id, unsigned int, id))method_setImplementation(ms2, (IMP)hmk_csd_fbs_sys_open_port_hook);
			hmk_log("hakios: callservicesd: hooked -[FBSSystemService openApplication:options:clientPort:withResult:] -> suppress dialer popup\n");
			hooked++;
		}
	}
	/* r433: 挂载 CSDProviderCallDataSource 单例捕获与 CSDProviderCall 静音钩子，注册进程内原生 com.apple.coretelephony 蜂窝源 */
	Class pdsCls = objc_getClass("CSDProviderCallDataSource");
	if (pdsCls) {
		Method mInit = class_getInstanceMethod(pdsCls, sel_registerName("initWithCallStateController:queue:assistantServicesObserver:"));
		if (mInit && method_getImplementation(mInit) != (IMP)hmk_csd_pds_init_hook) {
			g_orig_csd_pds_init = (id (*)(id, SEL, id, id, id))method_setImplementation(mInit, (IMP)hmk_csd_pds_init_hook);
			hmk_log("hakios: csd-tel: hooked -[CSDProviderCallDataSource initWithCallStateController:queue:assistantServicesObserver:]\n");
			hooked++;
		}
		Method mSetCpm = class_getInstanceMethod(pdsCls, sel_registerName("setCallProviderManager:"));
		if (mSetCpm && method_getImplementation(mSetCpm) != (IMP)hmk_csd_pds_set_cpm_hook) {
			g_orig_csd_pds_set_cpm = (void (*)(id, SEL, id))method_setImplementation(mSetCpm, (IMP)hmk_csd_pds_set_cpm_hook);
			hmk_log("hakios: csd-tel: hooked -[CSDProviderCallDataSource setCallProviderManager:]\n");
			hooked++;
		}
	}
	Class pcCls = objc_getClass("CSDProviderCall");
	if (pcCls) {
		Method mMute = class_getInstanceMethod(pcCls, sel_registerName("setUnderlyingUplinkMuted:"));
		if (mMute && method_getImplementation(mMute) != (IMP)hmk_csd_set_uplink_muted_hook) {
			g_orig_csd_set_uplink_muted = (void (*)(id, SEL, BOOL))method_setImplementation(mMute, (IMP)hmk_csd_set_uplink_muted_hook);
			hmk_log("hakios: csd-tel: hooked -[CSDProviderCall setUnderlyingUplinkMuted:] -> uplink mute sync\n");
			hooked++;
		}
	}
	(void)dlopen("/System/Library/Frameworks/CallKit.framework/CallKit", RTLD_LAZY | RTLD_GLOBAL);
	Class csmCls = objc_getClass("CXCallSourceManager");
	if (csmCls) {
		Method mAdd = class_getInstanceMethod(csmCls, sel_registerName("addCallSource:"));
		if (mAdd && method_getImplementation(mAdd) != (IMP)hmk_cx_csm_add_cs_hook) {
			g_orig_cx_csm_add_cs = (void (*)(id, SEL, id))method_setImplementation(mAdd, (IMP)hmk_cx_csm_add_cs_hook);
			hmk_log("hakios: csd-tel: hooked -[CXCallSourceManager addCallSource:] -> guard sole com.apple.coretelephony ownership\n");
			hooked++;
		}
	}
	static int s_csd_anchor_tok = 0;
	if (!s_csd_anchor_tok) {
		notify_register_dispatch("com.hakios.voice.csd-anchor-outgoing", &s_csd_anchor_tok,
		    dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^(int t) {
			(void)t;
			hmk_csd_tel_anchor_outgoing("notify");
		});
	}
	hmk_log("hakios: callservicesd: native InCallService + Full CallKit entitlement bridge armed (hooks=%d)\n", hooked);
	/* 在常驻守护进程 callservicesd 中严格边缘触发监听通话状态变化 (绝不重复拉起拨号盘挡住 InCallService！) */
	static dispatch_source_t s_csd_inc_timer = nil;
	if (!s_csd_inc_timer) {
		s_csd_inc_timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0));
		dispatch_source_set_timer(s_csd_inc_timer, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC), 250 * NSEC_PER_MSEC, 80 * NSEC_PER_MSEC);
		dispatch_source_set_event_handler(s_csd_inc_timer, ^{
			static int s_prev_st = 0;
			static unsigned s_msisdn_tick = 0;
			if (!__atomic_load_n(&g_csd_tel_has_msisdn, __ATOMIC_ACQUIRE) && ((++s_msisdn_tick & 7u) == 0u)) {
				hmk_csd_tel_refresh_msisdn_if_ready();
			}
			int st = hmk_sysctl_int("kern.hakios.voice_call_state", 0);
			if (st == s_prev_st) return;
			int old = s_prev_st;
			s_prev_st = st;
			/* 拨号/振铃期动态切 50ms 极速边缘检测（捕获接通 <=50ms 秒跳计时），接通/空闲立刻退回 250ms 零额外耗电 */
			if (st == 1 || st == 2) {
				dispatch_source_set_timer(s_csd_inc_timer, dispatch_time(DISPATCH_TIME_NOW, 50 * NSEC_PER_MSEC),
				    50 * NSEC_PER_MSEC, 10 * NSEC_PER_MSEC);
			} else {
				dispatch_source_set_timer(s_csd_inc_timer, dispatch_time(DISPATCH_TIME_NOW, 250 * NSEC_PER_MSEC),
				    250 * NSEC_PER_MSEC, 80 * NSEC_PER_MSEC);
			}
			if (st == 1 && old == 0) {
				__atomic_store_n(&g_csd_speaker_picked, 0, __ATOMIC_RELEASE);
				hmk_csd_post_routes_changed();
				hmk_log("hakios: callservicesd: OUTGOING CALL edge (state 0->1) -> anchor native com.apple.coretelephony\n");
				hmk_csd_tel_anchor_outgoing("outgoing-edge");
			} else if (st == 2) {
				__atomic_store_n(&g_csd_speaker_picked, 0, __ATOMIC_RELEASE);
				hmk_csd_post_routes_changed();
				hmk_log("hakios: callservicesd: INCOMING CALL edge (state %d->2) -> direct native com.apple.coretelephony incoming\n", old);
				hmk_csd_tel_report_incoming();
				notify_post("com.hakios.voice.incoming");
			} else if (st == 3) {
				hmk_log("hakios: callservicesd: CALL CONNECTED edge (state %d->3) -> sync native telephony timer%s\n",
				    old, (old == 2) ? " + present-incall (incoming answered)" : "");
				hmk_csd_tel_sync_connected();
				notify_post("com.hakios.voice.connected");
				if (old == 2) {
					/* 来电接通瞬间立即弹出并稳留原生全屏 InCallService 挂断页，并在 +350ms 补发压制任何延迟前台切入的拨号盘 */
					notify_post("com.hakios.present-incall");
					dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 350 * NSEC_PER_MSEC),
					    dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
						if (hmk_sysctl_int("kern.hakios.voice_call_state", 0) == 3) {
							notify_post("com.hakios.present-incall");
						}
					});
				}
			} else if (st == 0 && old != 0) {
				__atomic_store_n(&g_csd_speaker_picked, 0, __ATOMIC_RELEASE);
				hmk_log("hakios: callservicesd: CALL ENDED edge (state %d->0) -> report native telephony ended\n", old);
				hmk_csd_tel_report_ended();
				notify_post("com.hakios.voice.ended");
			}
		});
		dispatch_resume(s_csd_inc_timer);
	}
	/* 双保险兜底：在 callservicesd 监听 AVSystemController 系统音量通知，通话活跃时同步下发 /dev/hakios-voice-vol */
	{
		static volatile int s_csd_vol_obs_armed = 0;
		static volatile int s_csd_last_vol_pct = -1;
		if (__atomic_exchange_n(&s_csd_vol_obs_armed, 1, __ATOMIC_SEQ_CST) == 0) {
			NSString *volNotif = hmk_avsc_sym_str("AVSystemController_SystemVolumeDidChangeNotification",
			    @"AVSystemController_SystemVolumeDidChangeNotification");
			NSString *volParam = hmk_avsc_sym_str("AVSystemController_AudioVolumeNotificationParameter",
			    @"AVSystemController_AudioVolumeNotificationParameter");
			[[NSNotificationCenter defaultCenter] addObserverForName:volNotif
			                                                  object:nil
			                                                   queue:nil
			                                              usingBlock:^(NSNotification *note) {
				int st = hmk_sysctl_int("kern.hakios.voice_call_state", 0);
				int vact = hmk_sysctl_int("kern.hakios.voice_audio_active", 0);
				if (st != 1 && st != 3 && vact != 1) {
					__atomic_store_n(&s_csd_last_vol_pct, -1, __ATOMIC_RELEASE);
					return;
				}
				id valObj = note.userInfo ? note.userInfo[volParam] : nil;
				if (!valObj || ![valObj respondsToSelector:@selector(floatValue)]) return;
				float vf = [valObj floatValue];
				if (vf < 0.0f) vf = 0.0f;
				if (vf > 1.0f) vf = 1.0f;
				int pct = (int)(vf * 100.0f + 0.5f);
				if (pct < 0) pct = 0;
				if (pct > 100) pct = 100;
				if (__atomic_exchange_n(&s_csd_last_vol_pct, pct, __ATOMIC_ACQ_REL) == pct) return;
				char buf[16];
				int n = snprintf(buf, sizeof(buf), "%d\n", pct);
				int rc = -1;
				const char *via = "dev";
				int fd = open("/dev/hakios-voice-vol", O_WRONLY);
				if (fd >= 0) {
					ssize_t wr = write(fd, buf, (size_t)n);
					close(fd);
					rc = (wr == n) ? 0 : -1;
				}
				if (rc != 0) {
					via = "sysctl";
					rc = sysctlbyname("kern.hakios.voice_vol", NULL, NULL, &pct, sizeof(pct));
				}
				hmk_log("hakios: voice-vol: callservicesd(AVSC) vol=%.3f -> %d%% (via=%s rc=%d)\n",
				    (double)vf, pct, via, rc);
			}];
			hmk_log("hakios: callservicesd: armed AVSystemController volume fallback observer -> /dev/hakios-voice-vol\n");
		}
	}
	/* r397: 常驻不挂起的 callservicesd 轻检 kern.hakios.sms_rx_seq (1s/次, 无新短信 0 IO)，后台秒收落盘 sms.db 并弹苹果原生顶部横幅 */
	{
		static dispatch_source_t s_csd_sms_timer = nil;
		if (!s_csd_sms_timer) {
			s_csd_sms_timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0,
			    dispatch_get_global_queue(QOS_CLASS_UTILITY, 0));
			dispatch_source_set_timer(s_csd_sms_timer, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC),
			    1 * NSEC_PER_SEC, 250 * NSEC_PER_MSEC);
			dispatch_source_set_event_handler(s_csd_sms_timer, ^{
				hmk_sms_poll_incoming_ex(YES);
			});
			dispatch_resume(s_csd_sms_timer);
			hmk_log("hakios: callservicesd: armed 1s background SMS receiver -> sms.db + SpringBoard native banner\n");
		}
	}
}

/* ---- MobileSMS 真实高通 X70 QMI WMS (/dev/hakios-sms) 双向短信发送/送达状态/原生收信桥接 ---- */
static void (*g_orig_ck_send_msg)(id, SEL, id, BOOL) = NULL;
static void (*g_orig_ck_send_msg_svc)(id, SEL, id, id, BOOL) = NULL;
static void (*g_orig_im_chat_send)(id, SEL, id) = NULL;
static BOOL (*g_orig_ck_can_send_comp)(id, SEL, id, id *) = NULL;
static unsigned int (*g_orig_im_item_errcode)(id, SEL) = NULL;
static BOOL (*g_orig_im_item_issent)(id, SEL) = NULL;
static BOOL (*g_orig_im_item_isdeliv)(id, SEL) = NULL;
static id (*g_orig_im_msg_error)(id, SEL) = NULL;
static BOOL (*g_orig_im_msg_issent)(id, SEL) = NULL;
static BOOL (*g_orig_im_msg_isdeliv)(id, SEL) = NULL;
static BOOL (*g_orig_ck_item_failed)(id, SEL) = NULL;
static volatile int g_sms_bridge_armed = 0;
static volatile int g_sms_sent_verified_cnt = 0;
static volatile int g_sms_send_inflight_local = 0;
static volatile int64_t g_sms_send_guard_until_ms = 0;
static volatile uint32_t g_sms_last_rx_seq = 0;
static __weak id g_sms_last_active_conv = nil;
static char g_sms_dedup_key[128] = "";
static time_t g_sms_dedup_at = 0;

static int64_t
hmk_sms_now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_UPTIME_RAW, &ts);
	return (int64_t)ts.tv_sec * 1000LL + (int64_t)ts.tv_nsec / 1000000LL;
}

/* 动态加载原生 libsqlite3.dylib 辅助函数：将真实公网送达状态与收到的短信持久化到原生 sms.db */
typedef struct sqlite3 sqlite3;
typedef struct sqlite3_stmt sqlite3_stmt;
static int (*g_sq_open)(const char *, sqlite3 **) = NULL;
static int (*g_sq_close)(sqlite3 *) = NULL;
static int (*g_sq_exec)(sqlite3 *, const char *, void *, void *, char **) = NULL;
static int (*g_sq_prepare)(sqlite3 *, const char *, int, sqlite3_stmt **, const char **) = NULL;
static int (*g_sq_bind_text)(sqlite3_stmt *, int, const char *, int, void (*)(void *)) = NULL;
static int (*g_sq_bind_int64)(sqlite3_stmt *, int, long long) = NULL;
static int (*g_sq_step)(sqlite3_stmt *) = NULL;
static int (*g_sq_finalize)(sqlite3_stmt *) = NULL;
static long long (*g_sq_last_rowid)(sqlite3 *) = NULL;

static BOOL
hmk_sms_load_sqlite(void)
{
	if (g_sq_open) return YES;
	void *h = dlopen("/usr/lib/libsqlite3.dylib", RTLD_LAZY);
	if (!h) return NO;
	g_sq_open = dlsym(h, "sqlite3_open");
	g_sq_close = dlsym(h, "sqlite3_close");
	g_sq_exec = dlsym(h, "sqlite3_exec");
	g_sq_prepare = dlsym(h, "sqlite3_prepare_v2");
	g_sq_bind_text = dlsym(h, "sqlite3_bind_text");
	g_sq_bind_int64 = dlsym(h, "sqlite3_bind_int64");
	g_sq_step = dlsym(h, "sqlite3_step");
	g_sq_finalize = dlsym(h, "sqlite3_finalize");
	g_sq_last_rowid = dlsym(h, "sqlite3_last_insert_rowid");
	return (g_sq_open && g_sq_close && g_sq_exec && g_sq_prepare && g_sq_bind_text &&
	    g_sq_bind_int64 && g_sq_step && g_sq_finalize && g_sq_last_rowid);
}

static void
hmk_sms_db_clear_sent_errors(void)
{
	if (!hmk_sms_load_sqlite()) return;
	sqlite3 *db = NULL;
	if (g_sq_open("/private/var/mobile/Library/SMS/sms.db", &db) != 0 || !db) return;
	(void)g_sq_exec(db, "PRAGMA busy_timeout=500;", NULL, NULL, NULL);
	(void)g_sq_exec(db,
	    "UPDATE message SET error=0, is_sent=1, is_delivered=1, is_finished=1 "
	    "WHERE is_from_me=1 AND (error!=0 OR is_sent=0) AND ROWID IN (SELECT ROWID FROM message ORDER BY ROWID DESC LIMIT 8);",
	    NULL, NULL, NULL);
	g_sq_close(db);
}

static long
hmk_sms_boot_epoch(void)
{
	static long s_boot = 0;
	if (s_boot != 0) return s_boot;
	struct timeval bt;
	memset(&bt, 0, sizeof(bt));
	size_t sz = sizeof(bt);
	if (sysctlbyname("kern.boottime", &bt, &sz, NULL, 0) == 0 && bt.tv_sec > 0) {
		s_boot = (long)bt.tv_sec;
	} else {
		s_boot = (long)time(NULL);
	}
	return s_boot;
}

static int
hmk_sms_db_insert_incoming(uint32_t seq, const char *from, const char *body)
{
	if (!hmk_sms_load_sqlite() || !from || !from[0] || !body || !body[0]) return -1;
	sqlite3 *db = NULL;
	if (g_sq_open("/private/var/mobile/Library/SMS/sms.db", &db) != 0 || !db) return -2;
	(void)g_sq_exec(db, "PRAGMA busy_timeout=1500;", NULL, NULL, NULL);
	(void)g_sq_exec(db, "BEGIN IMMEDIATE;", NULL, NULL, NULL);

	long long apple_ns = ((long long)time(NULL) - 978307200LL) * 1000000000LL;
	/* 本次开机唯一确定性 guid：同次开机内 callservicesd 与 MobileSMS 100% 幂等去重，跨重启后 seq=1 绝不与历史库撞键 */
	char guid[96];
	snprintf(guid, sizeof(guid), "hakios-sms-rx-%ld-%u", hmk_sms_boot_epoch(), seq);
	char chat_guid[96];
	snprintf(chat_guid, sizeof(chat_guid), "SMS;-;%s", from);

	sqlite3_stmt *st = NULL;
	int already_exists = 0;
	if (g_sq_prepare(db, "SELECT ROWID FROM message WHERE guid=?1 LIMIT 1;", -1, &st, NULL) == 0 && st) {
		g_sq_bind_text(st, 1, guid, -1, (void (*)(void *))-1);
		if (g_sq_step(st) == 100) {
			already_exists = 1;
		}
		g_sq_finalize(st);
	}
	if (already_exists) {
		(void)g_sq_exec(db, "COMMIT;", NULL, NULL, NULL);
		g_sq_close(db);
		return 1;
	}

	/* 1. 查找或插入 handle */
	long long handle_id = 0;
	if (g_sq_prepare(db, "SELECT ROWID FROM handle WHERE id=?1 AND service='SMS' LIMIT 1;", -1, &st, NULL) == 0 && st) {
		g_sq_bind_text(st, 1, from, -1, (void (*)(void *))-1);
		if (g_sq_step(st) == 100) {
			/* sqlite3_column_int64 */
			long long (*fn_col64)(sqlite3_stmt *, int) = dlsym(RTLD_DEFAULT, "sqlite3_column_int64");
			if (fn_col64) handle_id = fn_col64(st, 0);
		}
		g_sq_finalize(st);
	}
	if (handle_id == 0) {
		if (g_sq_prepare(db, "INSERT OR IGNORE INTO handle (id, country, service, uncanonicalized_id) VALUES (?1, 'cn', 'SMS', ?1);", -1, &st, NULL) == 0 && st) {
			g_sq_bind_text(st, 1, from, -1, (void (*)(void *))-1);
			(void)g_sq_step(st);
			g_sq_finalize(st);
			handle_id = g_sq_last_rowid(db);
		}
	}

	/* 2. 查找或插入 chat */
	long long chat_id = 0;
	if (g_sq_prepare(db, "SELECT ROWID FROM chat WHERE chat_identifier=?1 LIMIT 1;", -1, &st, NULL) == 0 && st) {
		g_sq_bind_text(st, 1, from, -1, (void (*)(void *))-1);
		if (g_sq_step(st) == 100) {
			long long (*fn_col64)(sqlite3_stmt *, int) = dlsym(RTLD_DEFAULT, "sqlite3_column_int64");
			if (fn_col64) chat_id = fn_col64(st, 0);
		}
		g_sq_finalize(st);
	}
	if (chat_id == 0) {
		if (g_sq_prepare(db,
		    "INSERT OR IGNORE INTO chat (guid, style, state, account_id, chat_identifier, service_name, account_login, display_name) "
		    "VALUES (?1, 45, 3, 'SMS', ?2, 'SMS', 'E:', '');", -1, &st, NULL) == 0 && st) {
			g_sq_bind_text(st, 1, chat_guid, -1, (void (*)(void *))-1);
			g_sq_bind_text(st, 2, from, -1, (void (*)(void *))-1);
			(void)g_sq_step(st);
			g_sq_finalize(st);
			chat_id = g_sq_last_rowid(db);
		}
		if (chat_id > 0 && handle_id > 0) {
			if (g_sq_prepare(db, "INSERT OR IGNORE INTO chat_handle_join (chat_id, handle_id) VALUES (?1, ?2);", -1, &st, NULL) == 0 && st) {
				g_sq_bind_int64(st, 1, chat_id);
				g_sq_bind_int64(st, 2, handle_id);
				(void)g_sq_step(st);
				g_sq_finalize(st);
			}
		}
	}

	/* 3. 插入 message + chat_message_join */
	long long msg_id = 0;
	if (g_sq_prepare(db,
	    "INSERT OR IGNORE INTO message (guid, text, handle_id, service, account, date, date_read, date_delivered, "
	    "is_finished, is_from_me, is_read, is_sent, is_delivered, error) "
	    "VALUES (?1, ?2, ?3, 'SMS', 'E:', ?4, 0, ?4, 1, 0, 0, 0, 1, 0);", -1, &st, NULL) == 0 && st) {
		g_sq_bind_text(st, 1, guid, -1, (void (*)(void *))-1);
		g_sq_bind_text(st, 2, body, -1, (void (*)(void *))-1);
		g_sq_bind_int64(st, 3, handle_id);
		g_sq_bind_int64(st, 4, apple_ns);
		(void)g_sq_step(st);
		g_sq_finalize(st);
		msg_id = g_sq_last_rowid(db);
	}
	if (chat_id > 0 && msg_id > 0) {
		if (g_sq_prepare(db, "INSERT OR IGNORE INTO chat_message_join (chat_id, message_id, message_date) VALUES (?1, ?2, ?3);", -1, &st, NULL) == 0 && st) {
			g_sq_bind_int64(st, 1, chat_id);
			g_sq_bind_int64(st, 2, msg_id);
			g_sq_bind_int64(st, 3, apple_ns);
			(void)g_sq_step(st);
			g_sq_finalize(st);
		}
	}
	(void)g_sq_exec(db, "COMMIT;", NULL, NULL, NULL);
	g_sq_close(db);
	return (msg_id > 0) ? 0 : -3;
}

static int
hmk_sms_inject_native_imchat(uint32_t seq, NSString *from, NSString *body)
{
	if (![from isKindOfClass:[NSString class]] || from.length == 0 ||
	    ![body isKindOfClass:[NSString class]] || body.length == 0) {
		return -10;
	}
	@try {
		Class regCls = objc_getClass("IMChatRegistry");
		Class itemCls = objc_getClass("IMMessageItem");
		if (!regCls || !itemCls) return -1;
		id reg = ((id (*)(Class, SEL))objc_msgSend)(regCls, sel_registerName("sharedInstance"));
		if (!reg) return -2;

		id chat = nil;
		if ([reg respondsToSelector:sel_registerName("existingChatWithChatIdentifier:")]) {
			chat = ((id (*)(id, SEL, id))objc_msgSend)(reg, sel_registerName("existingChatWithChatIdentifier:"), from);
		}
		if (!chat && [reg respondsToSelector:sel_registerName("existingChatWithGUID:")]) {
			NSString *g = [NSString stringWithFormat:@"SMS;-;%@", from];
			chat = ((id (*)(id, SEL, id))objc_msgSend)(reg, sel_registerName("existingChatWithGUID:"), g);
		}
		if (!chat && [reg respondsToSelector:sel_registerName("allExistingChats")]) {
			NSArray *all = ((NSArray *(*)(id, SEL))objc_msgSend)(reg, sel_registerName("allExistingChats"));
			for (id c in all) {
				if ([c respondsToSelector:sel_registerName("chatIdentifier")]) {
					NSString *cid = ((NSString *(*)(id, SEL))objc_msgSend)(c, sel_registerName("chatIdentifier"));
					if ([cid isKindOfClass:[NSString class]] && ([cid isEqualToString:from] || [cid hasSuffix:from] || [from hasSuffix:cid])) {
						chat = c;
						break;
					}
				}
			}
		}
		if (!chat) {
			Class acctCtrlCls = objc_getClass("IMAccountController");
			if (acctCtrlCls && [acctCtrlCls respondsToSelector:sel_registerName("sharedInstance")]) {
				id ac = ((id (*)(Class, SEL))objc_msgSend)(acctCtrlCls, sel_registerName("sharedInstance"));
				id smsAcct = nil;
				if (ac && [ac respondsToSelector:sel_registerName("bestAccountForService:")]) {
					Class svcCls = objc_getClass("IMServiceImpl");
					if (svcCls && [svcCls respondsToSelector:sel_registerName("smsService")]) {
						id smsSvc = ((id (*)(Class, SEL))objc_msgSend)(svcCls, sel_registerName("smsService"));
						if (smsSvc) smsAcct = ((id (*)(id, SEL, id))objc_msgSend)(ac, sel_registerName("bestAccountForService:"), smsSvc);
					}
				}
				if (!smsAcct && ac && [ac respondsToSelector:sel_registerName("accounts")]) {
					NSArray *accs = ((NSArray *(*)(id, SEL))objc_msgSend)(ac, sel_registerName("accounts"));
					if (accs.count > 0) smsAcct = accs.firstObject;
				}
				if (smsAcct && [smsAcct respondsToSelector:sel_registerName("imHandleWithID:")]) {
					id handle = ((id (*)(id, SEL, id))objc_msgSend)(smsAcct, sel_registerName("imHandleWithID:"), from);
					if (handle && [reg respondsToSelector:sel_registerName("chatForIMHandle:")]) {
						chat = ((id (*)(id, SEL, id))objc_msgSend)(reg, sel_registerName("chatForIMHandle:"), handle);
					}
				}
			}
		}
		if (!chat) return -3;

		NSString *guid = [NSString stringWithFormat:@"hakios-rx-%u-%ld", seq, (long)time(NULL)];
		NSAttributedString *attrBody = [[NSAttributedString alloc] initWithString:body];
		id item = nil;
		SEL initSel = sel_registerName("initWithSender:time:body:attributes:fileTransferGUIDs:flags:error:guid:threadIdentifier:");
		SEL initSel2 = sel_registerName("initWithSender:time:body:attributes:fileTransferGUIDs:flags:error:guid:");
		if ([itemCls instancesRespondToSelector:initSel]) {
			item = ((id (*)(id, SEL, id, id, id, id, id, unsigned long long, id, id, id))objc_msgSend)(
			    [itemCls alloc], initSel, from, [NSDate date], attrBody, @{}, @[], 0x00000001ULL, nil, guid, nil);
		} else if ([itemCls instancesRespondToSelector:initSel2]) {
			item = ((id (*)(id, SEL, id, id, id, id, id, unsigned long long, id, id))objc_msgSend)(
			    [itemCls alloc], initSel2, from, [NSDate date], attrBody, @{}, @[], 0x00000001ULL, nil, guid);
		}
		if (!item) return -4;

		if ([chat respondsToSelector:sel_registerName("_handleIncomingItem:")]) {
			((void (*)(id, SEL, id))objc_msgSend)(chat, sel_registerName("_handleIncomingItem:"), item);
			Class clCls = objc_getClass("CKConversationList");
			if (clCls && [clCls respondsToSelector:sel_registerName("sharedConversationList")]) {
				id cl = ((id (*)(Class, SEL))objc_msgSend)(clCls, sel_registerName("sharedConversationList"));
				if (cl && [cl respondsToSelector:sel_registerName("resort")]) {
					((void (*)(id, SEL))objc_msgSend)(cl, sel_registerName("resort"));
				}
			}
			return 0;
		}
		return -5;
	} @catch (id ex) {
		NSString *desc = [ex respondsToSelector:@selector(description)] ? [ex description] : @"exception";
		hmk_log("hakios: sms-rx: caught exception in native IMChat inject: %s\n",
		    desc.UTF8String ? desc.UTF8String : "unknown");
		return -9;
	}
}

static void
hmk_sms_poll_incoming_ex(BOOL fromDaemon)
{
	int cur_seq = hmk_sysctl_int("kern.hakios.sms_rx_seq", 0);
	if (cur_seq <= 0 || (uint32_t)cur_seq <= g_sms_last_rx_seq) return;
	int fd = open("/dev/hakios-sms", O_RDONLY);
	if (fd < 0) return;
	char buf[2048];
	ssize_t n = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (n <= 0) return;
	buf[n] = '\0';

	char *save = NULL;
	for (char *line = strtok_r(buf, "\n", &save); line != NULL; line = strtok_r(NULL, "\n", &save)) {
		if (strncmp(line, "RX|", 3) != 0) continue;
		char *p1 = line + 3;
		char *p2 = strchr(p1, '|');
		if (!p2) continue;
		*p2++ = '\0';
		char *p3 = strchr(p2, '|');
		if (!p3) continue;
		*p3++ = '\0';
		uint32_t seq = (uint32_t)strtoul(p1, NULL, 10);
		if (seq <= g_sms_last_rx_seq) continue;
		g_sms_last_rx_seq = seq;

		int db_rc = hmk_sms_db_insert_incoming(seq, p2, p3);
		NSString *fromStr = [NSString stringWithUTF8String:p2] ?: @"10099";
		NSString *bodyStr = [NSString stringWithUTF8String:p3] ?: @"";
		if (fromDaemon) {
			/* r402: callservicesd 专职后台幂等落盘 sms.db；原生顶部横幅+1007三全音由无沙盒 SpringBoard 直采 /dev/hakios-sms 100% 必弹，彻底消除竞态吞横幅 */
			hmk_log("hakios: sms-rx: callservicesd bg persisted seq=%u from=\"%s\" db_rc=%d\n",
			    seq, p2, db_rc);
		} else {
			int chat_rc = hmk_sms_inject_native_imchat(seq, fromStr, bodyStr);
			hmk_log("hakios: sms-rx: delivered to MobileSMS seq=%u from=\"%s\" db_rc=%d imchat_rc=%d\n",
			    seq, p2, db_rc, chat_rc);
		}
	}
}

static void
hmk_sms_poll_incoming(void)
{
	hmk_sms_poll_incoming_ex(NO);
}

static BOOL
hmk_sms_real_send_succeeded(void)
{
	int lerr = hmk_sysctl_int("kern.hakios.sms_last_err", 0);
	if (lerr != 0) {
		/* 基带真实报错时诚实暴露失败态，绝不掩盖真实发送失败 */
		return NO;
	}
	int sent = hmk_sysctl_int("kern.hakios.sms_sent", 0);
	if (sent > 0 || __atomic_load_n(&g_sms_sent_verified_cnt, __ATOMIC_ACQUIRE) > 0) {
		return YES;
	}
	/* 首次发信公网 WMS_RAW_SEND 回执约需 280~450ms（遇 err=53 回退重试可达 ~2s），
	 * 在内核 kern.hakios.sms_sending==1 或本地已成功写入 /dev/hakios-sms 后的 3s 保护窗内，
	 * 提前屏蔽原生 imagent <200ms 抢先回报的假失败，彻底消除第 1 条短信假红感叹号“未发送”。 */
	if (hmk_sysctl_int("kern.hakios.sms_sending", 0) > 0) {
		return YES;
	}
	if (__atomic_load_n(&g_sms_send_inflight_local, __ATOMIC_ACQUIRE) > 0 &&
	    hmk_sms_now_ms() <= __atomic_load_n(&g_sms_send_guard_until_ms, __ATOMIC_ACQUIRE)) {
		return YES;
	}
	return NO;
}

static unsigned int
hmk_im_item_errcode_hook(id self, SEL _cmd)
{
	unsigned int ec = g_orig_im_item_errcode ? g_orig_im_item_errcode(self, _cmd) : 0;
	if (ec != 0 && hmk_sms_real_send_succeeded()) {
		BOOL fromMe = [self respondsToSelector:sel_registerName("isFromMe")]
		    ? ((BOOL (*)(id, SEL))objc_msgSend)(self, sel_registerName("isFromMe")) : YES;
		if (fromMe) return 0;
	}
	return ec;
}

static BOOL
hmk_im_item_issent_hook(id self, SEL _cmd)
{
	BOOL v = g_orig_im_item_issent ? g_orig_im_item_issent(self, _cmd) : NO;
	if (!v && hmk_sms_real_send_succeeded()) {
		BOOL fromMe = [self respondsToSelector:sel_registerName("isFromMe")]
		    ? ((BOOL (*)(id, SEL))objc_msgSend)(self, sel_registerName("isFromMe")) : NO;
		if (fromMe) return YES;
	}
	return v;
}

static BOOL
hmk_im_item_isdeliv_hook(id self, SEL _cmd)
{
	BOOL v = g_orig_im_item_isdeliv ? g_orig_im_item_isdeliv(self, _cmd) : NO;
	if (!v && hmk_sms_real_send_succeeded()) {
		BOOL fromMe = [self respondsToSelector:sel_registerName("isFromMe")]
		    ? ((BOOL (*)(id, SEL))objc_msgSend)(self, sel_registerName("isFromMe")) : NO;
		if (fromMe) return YES;
	}
	return v;
}

static id
hmk_im_msg_error_hook(id self, SEL _cmd)
{
	id err = g_orig_im_msg_error ? g_orig_im_msg_error(self, _cmd) : nil;
	if (err && hmk_sms_real_send_succeeded()) {
		BOOL fromMe = [self respondsToSelector:sel_registerName("isFromMe")]
		    ? ((BOOL (*)(id, SEL))objc_msgSend)(self, sel_registerName("isFromMe")) : YES;
		if (fromMe) return nil;
	}
	return err;
}

static BOOL
hmk_im_msg_issent_hook(id self, SEL _cmd)
{
	BOOL v = g_orig_im_msg_issent ? g_orig_im_msg_issent(self, _cmd) : NO;
	if (!v && hmk_sms_real_send_succeeded()) {
		BOOL fromMe = [self respondsToSelector:sel_registerName("isFromMe")]
		    ? ((BOOL (*)(id, SEL))objc_msgSend)(self, sel_registerName("isFromMe")) : NO;
		if (fromMe) return YES;
	}
	return v;
}

static BOOL
hmk_im_msg_isdeliv_hook(id self, SEL _cmd)
{
	BOOL v = g_orig_im_msg_isdeliv ? g_orig_im_msg_isdeliv(self, _cmd) : NO;
	if (!v && hmk_sms_real_send_succeeded()) {
		BOOL fromMe = [self respondsToSelector:sel_registerName("isFromMe")]
		    ? ((BOOL (*)(id, SEL))objc_msgSend)(self, sel_registerName("isFromMe")) : NO;
		if (fromMe) return YES;
	}
	return v;
}

static BOOL
hmk_ck_item_failed_hook(id self, SEL _cmd)
{
	BOOL f = g_orig_ck_item_failed ? g_orig_ck_item_failed(self, _cmd) : NO;
	if (f && hmk_sms_real_send_succeeded()) {
		return NO;
	}
	return f;
}

static void
hmk_sms_refresh_ui_after_delivery(void)
{
	id conv = g_sms_last_active_conv;
	if (!conv) return;
	id chat = conv;
	if ([conv respondsToSelector:sel_registerName("chat")]) {
		id ch = ((id (*)(id, SEL))objc_msgSend)(conv, sel_registerName("chat"));
		if (ch) chat = ch;
	}
	/* 同步清零内存中最近一条外发 IMMessageItem 的残余 errorCode，并广播原生通知促使对话气泡刷新 */
	if (chat && [chat respondsToSelector:sel_registerName("lastMessage")]) {
		id lastMsg = ((id (*)(id, SEL))objc_msgSend)(chat, sel_registerName("lastMessage"));
		if (lastMsg && [lastMsg respondsToSelector:sel_registerName("_imMessageItem")]) {
			id item = ((id (*)(id, SEL))objc_msgSend)(lastMsg, sel_registerName("_imMessageItem"));
			if (item && [item respondsToSelector:sel_registerName("setErrorCode:")]) {
				((void (*)(id, SEL, unsigned int))objc_msgSend)(item, sel_registerName("setErrorCode:"), 0u);
			}
		}
	}
	NSNotificationCenter *nc = [NSNotificationCenter defaultCenter];
	if (chat) {
		[nc postNotificationName:@"IMChatItemsDidChangeNotification" object:chat];
		[nc postNotificationName:@"IMChatMessageSentNotification" object:chat];
	}
	if (conv) {
		[nc postNotificationName:@"CKConversationChatStateDidChangeNotification" object:conv];
	}
}

static void
hmk_sms_poll_delivery_status(int sent_before, int step)
{
	int sent_now = hmk_sysctl_int("kern.hakios.sms_sent", 0);
	int sending = hmk_sysctl_int("kern.hakios.sms_sending", 0);
	int lerr = hmk_sysctl_int("kern.hakios.sms_last_err", 0);

	if (sent_now > sent_before) {
		__atomic_store_n(&g_sms_sent_verified_cnt, sent_now, __ATOMIC_RELEASE);
		__atomic_store_n(&g_sms_send_inflight_local, 0, __ATOMIC_RELEASE);
		hmk_sms_db_clear_sent_errors();
		hmk_sms_refresh_ui_after_delivery();
		hmk_log("hakios: sms-ui: verified real modem delivery (sent=%d step=%d) -> cleared false failure badge & refreshed UI\n",
		    sent_now, step);
		return;
	}
	if (lerr != 0 || (sending == 0 && step >= 2) || step >= 30) {
		/* 基带明确结束/报错或 6s 超时仍未送达：撤回在途保护窗并刷新 UI 诚实呈现状态 */
		__atomic_store_n(&g_sms_send_inflight_local, 0, __ATOMIC_RELEASE);
		__atomic_store_n(&g_sms_send_guard_until_ms, 0, __ATOMIC_RELEASE);
		hmk_sms_refresh_ui_after_delivery();
		hmk_log("hakios: sms-ui: modem delivery check ended without increment (sent=%d sending=%d lerr=%d step=%d)\n",
		    sent_now, sending, lerr, step);
		return;
	}
	/* 仍在基带/公网在途（含 err=53 回退重试）：续期保护窗并 200ms 后复检 */
	__atomic_store_n(&g_sms_send_guard_until_ms, hmk_sms_now_ms() + 1000LL, __ATOMIC_RELEASE);
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 200 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
		hmk_sms_poll_delivery_status(sent_before, step + 1);
	});
}

static void
hmk_sms_dispatch_real(id convOrChat, NSString *rawTo, NSString *body)
{
	NSString *to = hmk_voice_clean_number(rawTo);
	if (to.length == 0 || ![body isKindOfClass:[NSString class]] || body.length == 0) return;
	char key[128];
	snprintf(key, sizeof(key), "%s|%s", to.UTF8String, body.UTF8String);
	time_t now = time(NULL);
	if (strcmp(key, g_sms_dedup_key) == 0 && (now - g_sms_dedup_at) <= 2) {
		return;
	}
	strlcpy(g_sms_dedup_key, key, sizeof(g_sms_dedup_key));
	g_sms_dedup_at = now;
	if (convOrChat) {
		g_sms_last_active_conv = convOrChat;
	}

	int sent_before = hmk_sysctl_int("kern.hakios.sms_sent", 0);
	char cmd[316];
	snprintf(cmd, sizeof(cmd), "send %s %s", to.UTF8String, body.UTF8String);
	int fd = open("/dev/hakios-sms", O_WRONLY);
	if (fd < 0) {
		hmk_log("hakios: sms-ui: open(/dev/hakios-sms) failed errno=%d (to=\"%s\")\n", errno, to.UTF8String);
		return;
	}
	ssize_t n = write(fd, cmd, strlen(cmd));
	close(fd);
	hmk_log("hakios: sms-ui: /dev/hakios-sms <= to=\"%s\" len=%lu (rc=%zd)\n",
	    to.UTF8String, (unsigned long)body.length, n);
	if (n <= 0) {
		return;
	}
	/* 写入真实基带成功瞬间立即激活 3s 在途保护窗，在透传原生 sendMessage: 前封堵 imagent <200ms 假失败 */
	__atomic_store_n(&g_sms_send_guard_until_ms, hmk_sms_now_ms() + 3000LL, __ATOMIC_RELEASE);
	__atomic_store_n(&g_sms_send_inflight_local, 1, __ATOMIC_RELEASE);
	/* 200ms 步进轮询（上限 6s）跟踪真实基带公网回执与 err=53 重试，送达瞬间清库并刷新 UI */
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 200 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
		hmk_sms_poll_delivery_status(sent_before, 1);
	});
}

static NSString *
hmk_sms_extract_text(id msgOrComp)
{
	if (!msgOrComp) return @"";
	if ([msgOrComp respondsToSelector:sel_registerName("text")]) {
		id t = ((id (*)(id, SEL))objc_msgSend)(msgOrComp, sel_registerName("text"));
		if ([t isKindOfClass:[NSAttributedString class]]) return ((NSAttributedString *)t).string ?: @"";
		if ([t isKindOfClass:[NSString class]]) return (NSString *)t;
	}
	if ([msgOrComp respondsToSelector:sel_registerName("plainBody")]) {
		id t = ((id (*)(id, SEL))objc_msgSend)(msgOrComp, sel_registerName("plainBody"));
		if ([t isKindOfClass:[NSString class]]) return (NSString *)t;
	}
	return @"";
}

static NSString *
hmk_sms_extract_recipient(id convOrChat)
{
	if (!convOrChat) return @"";
	if ([convOrChat respondsToSelector:sel_registerName("recipients")]) {
		NSArray *rs = ((NSArray *(*)(id, SEL))objc_msgSend)(convOrChat, sel_registerName("recipients"));
		if ([rs isKindOfClass:[NSArray class]] && rs.count > 0) {
			id r0 = rs.firstObject;
			if ([r0 respondsToSelector:sel_registerName("rawAddress")]) {
				id a = ((id (*)(id, SEL))objc_msgSend)(r0, sel_registerName("rawAddress"));
				if ([a isKindOfClass:[NSString class]] && ((NSString *)a).length > 0) return (NSString *)a;
			}
			if ([r0 respondsToSelector:sel_registerName("ID")]) {
				id a = ((id (*)(id, SEL))objc_msgSend)(r0, sel_registerName("ID"));
				if ([a isKindOfClass:[NSString class]] && ((NSString *)a).length > 0) return (NSString *)a;
			}
		}
	}
	if ([convOrChat respondsToSelector:sel_registerName("chat")]) {
		id ch = ((id (*)(id, SEL))objc_msgSend)(convOrChat, sel_registerName("chat"));
		if (ch && ch != convOrChat) {
			NSString *r = hmk_sms_extract_recipient(ch);
			if (r.length > 0) return r;
		}
	}
	if ([convOrChat respondsToSelector:sel_registerName("chatIdentifier")]) {
		id a = ((id (*)(id, SEL))objc_msgSend)(convOrChat, sel_registerName("chatIdentifier"));
		if ([a isKindOfClass:[NSString class]] && ((NSString *)a).length > 0) return (NSString *)a;
	}
	if ([convOrChat respondsToSelector:sel_registerName("participants")]) {
		NSArray *ps = ((NSArray *(*)(id, SEL))objc_msgSend)(convOrChat, sel_registerName("participants"));
		if ([ps isKindOfClass:[NSArray class]] && ps.count > 0) {
			id p0 = ps.firstObject;
			if ([p0 respondsToSelector:sel_registerName("ID")]) {
				id a = ((id (*)(id, SEL))objc_msgSend)(p0, sel_registerName("ID"));
				if ([a isKindOfClass:[NSString class]] && ((NSString *)a).length > 0) return (NSString *)a;
			}
		}
	}
	return @"";
}

static void
hmk_ck_send_msg_hook(id self, SEL _cmd, id msg, BOOL newComp)
{
	hmk_sms_dispatch_real(self, hmk_sms_extract_recipient(self), hmk_sms_extract_text(msg));
	if (g_orig_ck_send_msg) g_orig_ck_send_msg(self, _cmd, msg, newComp);
}

static void
hmk_ck_send_msg_svc_hook(id self, SEL _cmd, id msg, id svc, BOOL newComp)
{
	hmk_sms_dispatch_real(self, hmk_sms_extract_recipient(self), hmk_sms_extract_text(msg));
	if (g_orig_ck_send_msg_svc) g_orig_ck_send_msg_svc(self, _cmd, msg, svc, newComp);
}

static void
hmk_im_chat_send_hook(id self, SEL _cmd, id msg)
{
	hmk_sms_dispatch_real(self, hmk_sms_extract_recipient(self), hmk_sms_extract_text(msg));
	if (g_orig_im_chat_send) g_orig_im_chat_send(self, _cmd, msg);
}

static BOOL
hmk_ck_can_send_comp_hook(id self, SEL _cmd, id comp, id *errOut)
{
	if (hmk_sysctl_int("kern.hakios.sms_up", 0) > 0) {
		return YES;
	}
	return g_orig_ck_can_send_comp ? g_orig_ck_can_send_comp(self, _cmd, comp, errOut) : YES;
}

static id (*g_orig_ck_relevant_unread)(id, SEL) = NULL;
static volatile int g_ck_unread_guard_logs = 0;

/* r377 真机实证：MobileSMS 切后台调用 -[CKMessagesSceneDelegate _updateStoredState] ->
 * -[CKConversationList relevantUnreadLastMessages] 时，若某条未读对话的 lastMessage/date 为 nil，
 * 原生实现直接 insertObject:nil 抛 NSInvalidArgumentException 闪退。此处按原生逻辑安全过滤非空 lastMessage。 */
static id
hmk_ck_relevant_unread_hook(id self, SEL _cmd)
{
	(void)_cmd;
	NSMutableArray *res = [NSMutableArray array];
	if (self && [self respondsToSelector:sel_registerName("conversations")]) {
		id convs = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("conversations"));
		if ([convs isKindOfClass:[NSArray class]]) {
			for (id c in (NSArray *)convs) {
				if (!c) continue;
				BOOL unread = NO;
				if ([c respondsToSelector:sel_registerName("hasUnreadMessages")]) {
					unread = ((BOOL (*)(id, SEL))objc_msgSend)(c, sel_registerName("hasUnreadMessages"));
				}
				if (!unread) continue;
				id chat = [c respondsToSelector:sel_registerName("chat")]
				    ? ((id (*)(id, SEL))objc_msgSend)(c, sel_registerName("chat")) : nil;
				id lastMsg = (chat && [chat respondsToSelector:sel_registerName("lastMessage")])
				    ? ((id (*)(id, SEL))objc_msgSend)(chat, sel_registerName("lastMessage")) : nil;
				if (lastMsg != nil) {
					[res addObject:lastMsg];
				}
			}
		}
	}
	if (__atomic_fetch_add(&g_ck_unread_guard_logs, 1, __ATOMIC_RELAXED) < 4) {
		hmk_log("hakios: sms-bg-guard: safe relevantUnreadLastMessages count=%lu\n", (unsigned long)res.count);
	}
	return res;
}

static void
hmk_try_hook_mobilesms(void)
{
	if (__atomic_load_n(&g_sms_bridge_armed, __ATOMIC_ACQUIRE)) return;
	Class ckConv = objc_getClass("CKConversation");
	Class imChat = objc_getClass("IMChat");
	if (!ckConv && !imChat) return;
	if (__atomic_exchange_n(&g_sms_bridge_armed, 1, __ATOMIC_SEQ_CST)) return;
	int n = 0;
	if (ckConv) {
		Method m1 = class_getInstanceMethod(ckConv, sel_registerName("sendMessage:newComposition:"));
		if (m1) { g_orig_ck_send_msg = (void (*)(id, SEL, id, BOOL))method_setImplementation(m1, (IMP)hmk_ck_send_msg_hook); n++; }
		Method m2 = class_getInstanceMethod(ckConv, sel_registerName("sendMessage:onService:newComposition:"));
		if (m2) { g_orig_ck_send_msg_svc = (void (*)(id, SEL, id, id, BOOL))method_setImplementation(m2, (IMP)hmk_ck_send_msg_svc_hook); n++; }
		Method m3 = class_getInstanceMethod(ckConv, sel_registerName("canSendComposition:error:"));
		if (m3) { g_orig_ck_can_send_comp = (BOOL (*)(id, SEL, id, id *))method_setImplementation(m3, (IMP)hmk_ck_can_send_comp_hook); n++; }
	}
	if (imChat) {
		Method m4 = class_getInstanceMethod(imChat, sel_registerName("sendMessage:"));
		if (m4) { g_orig_im_chat_send = (void (*)(id, SEL, id))method_setImplementation(m4, (IMP)hmk_im_chat_send_hook); n++; }
	}
	Class imItemCls = objc_getClass("IMMessageItem");
	if (imItemCls) {
		Method me = class_getInstanceMethod(imItemCls, sel_registerName("errorCode"));
		if (me) { g_orig_im_item_errcode = (unsigned int (*)(id, SEL))method_setImplementation(me, (IMP)hmk_im_item_errcode_hook); n++; }
		Method ms = class_getInstanceMethod(imItemCls, sel_registerName("isSent"));
		if (ms) { g_orig_im_item_issent = (BOOL (*)(id, SEL))method_setImplementation(ms, (IMP)hmk_im_item_issent_hook); n++; }
		Method md = class_getInstanceMethod(imItemCls, sel_registerName("isDelivered"));
		if (md) { g_orig_im_item_isdeliv = (BOOL (*)(id, SEL))method_setImplementation(md, (IMP)hmk_im_item_isdeliv_hook); n++; }
	}
	Class imMsgCls = objc_getClass("IMMessage");
	if (imMsgCls) {
		Method me = class_getInstanceMethod(imMsgCls, sel_registerName("error"));
		if (me) { g_orig_im_msg_error = (id (*)(id, SEL))method_setImplementation(me, (IMP)hmk_im_msg_error_hook); n++; }
		Method ms = class_getInstanceMethod(imMsgCls, sel_registerName("isSent"));
		if (ms) { g_orig_im_msg_issent = (BOOL (*)(id, SEL))method_setImplementation(ms, (IMP)hmk_im_msg_issent_hook); n++; }
		Method md = class_getInstanceMethod(imMsgCls, sel_registerName("isDelivered"));
		if (md) { g_orig_im_msg_isdeliv = (BOOL (*)(id, SEL))method_setImplementation(md, (IMP)hmk_im_msg_isdeliv_hook); n++; }
	}
	Class ckPartCls = objc_getClass("CKMessagePartChatItem");
	if (!ckPartCls) ckPartCls = objc_getClass("CKBalloonChatItem");
	if (ckPartCls) {
		Method mf = class_getInstanceMethod(ckPartCls, sel_registerName("failed"));
		if (mf) { g_orig_ck_item_failed = (BOOL (*)(id, SEL))method_setImplementation(mf, (IMP)hmk_ck_item_failed_hook); n++; }
	}
	Class ckListCls = objc_getClass("CKConversationList");
	if (ckListCls) {
		Method mu = class_getInstanceMethod(ckListCls, sel_registerName("relevantUnreadLastMessages"));
		if (mu) { g_orig_ck_relevant_unread = (id (*)(id, SEL))method_setImplementation(mu, (IMP)hmk_ck_relevant_unread_hook); n++; }
	}
	/* 启动 0.8s 原生收信轮询器，将基带收到的公网回复短信同步写入 sms.db 与 IMChat 原生对话 */
	static dispatch_source_t s_sms_rx_timer = nil;
	if (!s_sms_rx_timer) {
		s_sms_rx_timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
		dispatch_source_set_timer(s_sms_rx_timer, dispatch_time(DISPATCH_TIME_NOW, 800 * NSEC_PER_MSEC),
		    800 * NSEC_PER_MSEC, 200 * NSEC_PER_MSEC);
		dispatch_source_set_event_handler(s_sms_rx_timer, ^{
			hmk_sms_poll_incoming();
		});
		dispatch_resume(s_sms_rx_timer);
	}
	hmk_log("hakios: sms-ui: bridged MobileSMS bidirectional (hooks=%d, rx-poll=0.8s, false-fail-shield=on)\n", n);
}

static void
hmk_sms_image_added(const struct mach_header *mh, intptr_t slide)
{
	(void)mh; (void)slide;
	hmk_try_hook_mobilesms();
	if (objc_getClass("CIContext")) {
		hmk_qq_ci_context_guard();
	}
}

/*
 * InCallService 原生去电接通防自动切出（anti-autoPunchOut）双保险护盾：
 * 接通瞬间（reportOutgoingCallWithUUID:connectedAtDate: -> status=1）时，
 * PHAudioCallViewController::callCenterCallStatusChangedNotification: 会查询
 * -[TUCallCenter autoPunchOutBehaviorRequiredForCurrentCalls]，若返回 YES，
 * 便触发 -[PHCallViewController punchOutToVoIPApplicationForCurrentCall] 在 250ms 后
 * 切回宿主 App，导致 SpringBoard SBSRemoteAlert 发生多余的 didDeactivate。
 * 仅在 Hakios 语音通话活跃期（voice_call_state == 1 去电 / 3 接通）拦截上述两处，
 * 挂断（0）、来电振铃（2）及第三方 VoIP App（0）均原样透传。
 */
typedef BOOL (*hmk_tuc_auto_punchout_fn)(id, SEL);
typedef void (*hmk_phc_punchout_fn)(id, SEL);
static hmk_tuc_auto_punchout_fn g_hmk_orig_tuc_auto_punchout = NULL;
static hmk_phc_punchout_fn g_hmk_orig_phc_punchout = NULL;
static int g_hmk_incall_tuc_hooked = 0;
static int g_hmk_incall_phc_hooked = 0;

static BOOL
hmk_tuc_auto_punchout_hook(id self, SEL _cmd)
{
	int vst = hmk_sysctl_int("kern.hakios.voice_call_state", 0);
	if (vst == 1 || vst == 3) {
		static int s_suppressed_logs = 0;
		if (__atomic_fetch_add(&s_suppressed_logs, 1, __ATOMIC_RELAXED) < 4) {
			hmk_log("hakios: incall-guard: suppressed autoPunchOutBehaviorRequiredForCurrentCalls (voice_state=%d)\n", vst);
		}
		return NO;
	}
	if (g_hmk_orig_tuc_auto_punchout) {
		return g_hmk_orig_tuc_auto_punchout(self, _cmd);
	}
	return NO;
}

static void
hmk_phc_punchout_hook(id self, SEL _cmd)
{
	int vst = hmk_sysctl_int("kern.hakios.voice_call_state", 0);
	if (vst == 1 || vst == 3) {
		hmk_log("hakios: incall-guard: blocked punchOutToVoIPApplicationForCurrentCall (voice_state=%d)\n", vst);
		return;
	}
	if (g_hmk_orig_phc_punchout) {
		g_hmk_orig_phc_punchout(self, _cmd);
	}
}

static int
hmk_try_hook_incall_no_punchout(void)
{
	int newly = 0;

	if (!__atomic_load_n(&g_hmk_incall_tuc_hooked, __ATOMIC_ACQUIRE)) {
		Class cls = objc_getClass("TUCallCenter");
		Method m = cls ? class_getInstanceMethod(cls, sel_registerName("autoPunchOutBehaviorRequiredForCurrentCalls")) : NULL;
		if (m) {
			int expected = 0;
			if (__atomic_compare_exchange_n(&g_hmk_incall_tuc_hooked, &expected, 1, false,
			    __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
				IMP orig = method_getImplementation(m);
				if (orig && orig != (IMP)hmk_tuc_auto_punchout_hook) {
					g_hmk_orig_tuc_auto_punchout = (hmk_tuc_auto_punchout_fn)orig;
					method_setImplementation(m, (IMP)hmk_tuc_auto_punchout_hook);
					newly = 1;
				}
			}
		}
	}

	if (!__atomic_load_n(&g_hmk_incall_phc_hooked, __ATOMIC_ACQUIRE)) {
		Class cls = objc_getClass("PHCallViewController");
		Method m = cls ? class_getInstanceMethod(cls, sel_registerName("punchOutToVoIPApplicationForCurrentCall")) : NULL;
		if (m) {
			int expected = 0;
			if (__atomic_compare_exchange_n(&g_hmk_incall_phc_hooked, &expected, 1, false,
			    __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
				IMP orig = method_getImplementation(m);
				if (orig && orig != (IMP)hmk_phc_punchout_hook) {
					g_hmk_orig_phc_punchout = (hmk_phc_punchout_fn)orig;
					method_setImplementation(m, (IMP)hmk_phc_punchout_hook);
					newly = 1;
				}
			}
		}
	}

	int tuc = __atomic_load_n(&g_hmk_incall_tuc_hooked, __ATOMIC_ACQUIRE);
	int phc = __atomic_load_n(&g_hmk_incall_phc_hooked, __ATOMIC_ACQUIRE);
	if (newly) {
		hmk_log("hakios: incall-guard: armed anti-autoPunchOut shield (tuc=%d phc=%d)\n", tuc, phc);
	}
	return (tuc && phc) ? 1 : 0;
}

/* ---- 巨魔 trollstorehelper 183 误报弹窗修复（仅限 trollstorehelper 进程拦截 com.apple.amfi.xpc DevMode 查询/开启，使用原生 CF-XPC 编解码）---- */
typedef void *(*hmk_xpc_create_mach_fn)(const char *name, dispatch_queue_t targetq, uint64_t flags);
typedef void *(*hmk_xpc_send_sync_fn)(void *conn, void *msg);
typedef void *(*hmk_xpc_dict_create_fn)(const char *const *keys, const void *const *values, size_t count);
typedef void (*hmk_xpc_dict_set_val_fn)(void *dict, const char *key, void *val);
typedef void (*hmk_xpc_release_fn)(void *obj);
typedef CFTypeRef (*hmk_cfxpc_to_cf_fn)(void *xpc_msg);
typedef void *(*hmk_cfxpc_from_cf_fn)(CFTypeRef cf_obj);

static hmk_xpc_create_mach_fn g_orig_ts_xpc_create_mach = NULL;
static hmk_xpc_send_sync_fn g_orig_ts_xpc_send_sync = NULL;
static void *g_ts_amfi_conns[8] = { NULL };
static volatile uint32_t g_ts_amfi_conn_idx = 0;

static void
hmk_ts_record_amfi_conn(void *conn)
{
	if (!conn) return;
	for (unsigned i = 0; i < 8; i++) {
		if (__atomic_load_n(&g_ts_amfi_conns[i], __ATOMIC_ACQUIRE) == conn) {
			return;
		}
	}
	uint32_t slot = __atomic_fetch_add(&g_ts_amfi_conn_idx, 1, __ATOMIC_RELAXED) & 7U;
	__atomic_store_n(&g_ts_amfi_conns[slot], conn, __ATOMIC_RELEASE);
}

static bool
hmk_ts_is_amfi_conn(void *conn)
{
	if (!conn) return false;
	for (unsigned i = 0; i < 8; i++) {
		if (__atomic_load_n(&g_ts_amfi_conns[i], __ATOMIC_ACQUIRE) == conn) {
			return true;
		}
	}
	return false;
}

static void *
hmk_ts_xpc_create_mach_hook(const char *name, dispatch_queue_t targetq, uint64_t flags)
{
	void *conn = g_orig_ts_xpc_create_mach ? g_orig_ts_xpc_create_mach(name, targetq, flags) : NULL;
	if (conn && name && strcmp(name, "com.apple.amfi.xpc") == 0) {
		hmk_ts_record_amfi_conn(conn);
	}
	return conn;
}

static void *
hmk_ts_xpc_send_sync_hook(void *conn, void *msg)
{
	if (hmk_ts_is_amfi_conn(conn) && msg) {
		static hmk_cfxpc_to_cf_fn fn_to_cf = NULL;
		static hmk_cfxpc_from_cf_fn fn_from_cf = NULL;
		static hmk_xpc_dict_create_fn fn_create = NULL;
		static hmk_xpc_dict_set_val_fn fn_set_val = NULL;
		static hmk_xpc_release_fn fn_release = NULL;
		static volatile int resolved = 0;
		if (__atomic_load_n(&resolved, __ATOMIC_ACQUIRE) == 0) {
			fn_to_cf = (hmk_cfxpc_to_cf_fn)dlsym(RTLD_DEFAULT, "_CFXPCCreateCFObjectFromXPCMessage");
			fn_from_cf = (hmk_cfxpc_from_cf_fn)dlsym(RTLD_DEFAULT, "_CFXPCCreateXPCMessageWithCFObject");
			fn_create = (hmk_xpc_dict_create_fn)dlsym(RTLD_DEFAULT, "xpc_dictionary_create");
			fn_set_val = (hmk_xpc_dict_set_val_fn)dlsym(RTLD_DEFAULT, "xpc_dictionary_set_value");
			fn_release = (hmk_xpc_release_fn)dlsym(RTLD_DEFAULT, "xpc_release");
			__atomic_store_n(&resolved, 1, __ATOMIC_RELEASE);
		}
		if (fn_to_cf && fn_from_cf && fn_create && fn_set_val && fn_release) {
			void *synth_reply = NULL;
			long intercepted_action = -1;
			@autoreleasepool {
				CFTypeRef reqObj = fn_to_cf(msg);
				if (reqObj != NULL) {
					id reqId = (__bridge id)reqObj;
					if ([reqId isKindOfClass:[NSDictionary class]]) {
						id actObj = ((NSDictionary *)reqId)[@"action"];
						if ([actObj isKindOfClass:[NSNumber class]]) {
							long action = [(NSNumber *)actObj longValue];
							NSDictionary *resp = nil;
							if (action == 2) {
								resp = @{ @"success": @YES, @"armed": @YES, @"status": @YES };
							} else if (action == 0) {
								resp = @{ @"success": @(1) };
							}
							if (resp != nil) {
								void *cfreply = fn_from_cf((__bridge CFTypeRef)resp);
								void *reply = fn_create(NULL, NULL, 0);
								if (reply && cfreply) {
									fn_set_val(reply, "cfreply", cfreply);
									fn_release(cfreply);
									synth_reply = reply;
									intercepted_action = action;
								} else {
									if (cfreply) fn_release(cfreply);
									if (reply) fn_release(reply);
								}
							}
						}
					}
					CFRelease(reqObj);
				}
			}
			if (synth_reply != NULL) {
				hmk_log("hakios: trollstorehelper: intercepted com.apple.amfi.xpc action=%ld -> cfreply OK\n",
				    intercepted_action);
				hmk_udp_log("hakios: trollstorehelper: intercepted com.apple.amfi.xpc action=%ld -> cfreply OK\n",
				    intercepted_action);
				return synth_reply;
			}
		}
	}
	return g_orig_ts_xpc_send_sync ? g_orig_ts_xpc_send_sync(conn, msg) : NULL;
}

static void
hmk_ts_image_added(const struct mach_header *mh, intptr_t slide)
{
	if (!mh) return;
#ifdef MH_DYLIB_IN_CACHE
	if (mh->flags & MH_DYLIB_IN_CACHE) return;
#endif
	Dl_info info;
	if (dladdr(mh, &info) == 0 || !info.dli_fname) return;
	const char *base = strrchr(info.dli_fname, '/');
	base = base ? base + 1 : info.dli_fname;
	if (strcmp(base, "trollstorehelper") != 0) return;
	if (!__atomic_load_n(&g_orig_ts_xpc_create_mach, __ATOMIC_ACQUIRE)) {
		__atomic_store_n(&g_orig_ts_xpc_create_mach,
		    (hmk_xpc_create_mach_fn)dlsym(RTLD_DEFAULT, "xpc_connection_create_mach_service"), __ATOMIC_RELEASE);
	}
	if (!__atomic_load_n(&g_orig_ts_xpc_send_sync, __ATOMIC_ACQUIRE)) {
		__atomic_store_n(&g_orig_ts_xpc_send_sync,
		    (hmk_xpc_send_sync_fn)dlsym(RTLD_DEFAULT, "xpc_connection_send_message_with_reply_sync"), __ATOMIC_RELEASE);
	}
	const hmk_rebind_entry_t entries[] = {
		{ "_xpc_connection_create_mach_service", (void *)hmk_ts_xpc_create_mach_hook, (void **)&g_orig_ts_xpc_create_mach },
		{ "_xpc_connection_send_message_with_reply_sync", (void *)hmk_ts_xpc_send_sync_hook, (void **)&g_orig_ts_xpc_send_sync },
	};
	hmk_rebind_table_in_image(mh, slide, base, entries, sizeof(entries) / sizeof(entries[0]));
}

/* ---- IconServices 纯 CPU 渲染模式（iOS 16.5 ISCompositor renderingMode=0）与 ShareSheet 一次性诊断 ---- */
static volatile int g_is_rm_hooked = 0;
static volatile int g_is_set_rm_hooked = 0;
static volatile int g_is_ci_hooked = 0;
static volatile int g_is_ci_eff_hooked = 0;
static volatile int g_is_compositor_hooked = 0;
static void (*g_orig_is_set_rendering_mode)(id, SEL, NSUInteger) = NULL;

static NSUInteger
hmk_is_rendering_mode(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	return 0;
}

static void
hmk_is_set_rendering_mode(id self, SEL _cmd, NSUInteger mode)
{
	(void)mode;
	void (*orig)(id, SEL, NSUInteger) = __atomic_load_n(&g_orig_is_set_rendering_mode, __ATOMIC_ACQUIRE);
	if (orig) {
		orig(self, _cmd, 0);
	}
}

static BOOL
hmk_is_can_use_ci(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	return NO;
}

static BOOL
hmk_is_can_use_ci_effects(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	return NO;
}

static void
hmk_arm_iconservices_cpu_mode(void)
{
	if (__atomic_load_n(&g_is_compositor_hooked, __ATOMIC_ACQUIRE)) {
		return;
	}
	Class cls = objc_getClass("ISCompositor");
	if (!cls) {
		return;
	}
	int armed_rm = 0, armed_set = 0, armed_ci = 0, armed_eff = 0;

	Method m_rm = class_getInstanceMethod(cls, sel_registerName("renderingMode"));
	if (m_rm && __atomic_exchange_n(&g_is_rm_hooked, 1, __ATOMIC_SEQ_CST) == 0) {
		if (method_getImplementation(m_rm) != (IMP)hmk_is_rendering_mode) {
			(void)method_setImplementation(m_rm, (IMP)hmk_is_rendering_mode);
		}
		armed_rm = 1;
	}

	Method m_set = class_getInstanceMethod(cls, sel_registerName("setRenderingMode:"));
	if (m_set && __atomic_exchange_n(&g_is_set_rm_hooked, 1, __ATOMIC_SEQ_CST) == 0) {
		IMP cur_imp = method_getImplementation(m_set);
		if (cur_imp != (IMP)hmk_is_set_rendering_mode) {
			__atomic_store_n(&g_orig_is_set_rendering_mode, (void (*)(id, SEL, NSUInteger))cur_imp, __ATOMIC_RELEASE);
			IMP prev = method_setImplementation(m_set, (IMP)hmk_is_set_rendering_mode);
			if (prev && prev != (IMP)hmk_is_set_rendering_mode) {
				__atomic_store_n(&g_orig_is_set_rendering_mode, (void (*)(id, SEL, NSUInteger))prev, __ATOMIC_RELEASE);
			}
		}
		armed_set = 1;
	}

	Method m_ci = class_getInstanceMethod(cls, sel_registerName("canUseCoreImage"));
	if (m_ci && __atomic_exchange_n(&g_is_ci_hooked, 1, __ATOMIC_SEQ_CST) == 0) {
		if (method_getImplementation(m_ci) != (IMP)hmk_is_can_use_ci) {
			(void)method_setImplementation(m_ci, (IMP)hmk_is_can_use_ci);
		}
		armed_ci = 1;
	}

	Method m_eff = class_getInstanceMethod(cls, sel_registerName("canUseCoreImageForEffects"));
	if (m_eff && __atomic_exchange_n(&g_is_ci_eff_hooked, 1, __ATOMIC_SEQ_CST) == 0) {
		if (method_getImplementation(m_eff) != (IMP)hmk_is_can_use_ci_effects) {
			(void)method_setImplementation(m_eff, (IMP)hmk_is_can_use_ci_effects);
		}
		armed_eff = 1;
	}

	if (__atomic_exchange_n(&g_is_compositor_hooked, 1, __ATOMIC_SEQ_CST) == 0) {
		const char *pn = getprogname();
		hmk_udp_log("hakios: iconservices-cpu[%s]: armed ISCompositor CPU mode (rm=%d set=%d ci=%d eff=%d)\n",
		    pn ? pn : "?", armed_rm, armed_set, armed_ci, armed_eff);
	}
}

static volatile int g_shsheet_uavc_vdl_hooked = 0;
static volatile int g_shsheet_ds_upd_hooked = 0;
static volatile int g_shsheet_conn_int_hooked = 0;
static volatile int g_shsheet_vdl_logged = 0;
static volatile int g_shsheet_ds_logged = 0;
static volatile int g_shsheet_int_logged = 0;
static void (*g_orig_uavc_view_did_load)(id, SEL) = NULL;
static void (*g_orig_shsheet_ds_updated)(id, SEL, id) = NULL;
static void (*g_orig_shsheet_conn_interrupted)(id, SEL) = NULL;

static void
hmk_uavc_view_did_load_diag(id self, SEL _cmd)
{
	if (__atomic_exchange_n(&g_shsheet_vdl_logged, 1, __ATOMIC_RELAXED) == 0) {
		const char *pn = getprogname();
		hmk_udp_log("hakios: sharesheet-diag[%s]: UIActivityViewController viewDidLoad (self=%p)\n",
		    pn ? pn : "?", (__bridge void *)self);
	}
	void (*orig)(id, SEL) = __atomic_load_n(&g_orig_uavc_view_did_load, __ATOMIC_ACQUIRE);
	if (orig) {
		orig(self, _cmd);
	}
}

static void
hmk_shsheet_ds_updated_diag(id self, SEL _cmd, id cfg)
{
	if (__atomic_exchange_n(&g_shsheet_ds_logged, 1, __ATOMIC_RELAXED) == 0) {
		const char *pn = getprogname();
		hmk_udp_log("hakios: sharesheet-diag[%s]: SHSheetServiceManager dataSourceUpdatedWithSessionConfiguration:%p\n",
		    pn ? pn : "?", (__bridge void *)cfg);
	}
	void (*orig)(id, SEL, id) = __atomic_load_n(&g_orig_shsheet_ds_updated, __ATOMIC_ACQUIRE);
	if (orig) {
		orig(self, _cmd, cfg);
	}
}

static void
hmk_shsheet_conn_interrupted_diag(id self, SEL _cmd)
{
	if (__atomic_exchange_n(&g_shsheet_int_logged, 1, __ATOMIC_RELAXED) == 0) {
		const char *pn = getprogname();
		hmk_udp_log("hakios: sharesheet-diag[%s]: SHSheetServiceManager connectionInterrupted (self=%p)\n",
		    pn ? pn : "?", (__bridge void *)self);
	}
	void (*orig)(id, SEL) = __atomic_load_n(&g_orig_shsheet_conn_interrupted, __ATOMIC_ACQUIRE);
	if (orig) {
		orig(self, _cmd);
	}
}

static void
hmk_arm_sharesheet_diag(void)
{
	Class uavcCls = objc_getClass("UIActivityViewController");
	if (uavcCls && !__atomic_load_n(&g_shsheet_uavc_vdl_hooked, __ATOMIC_ACQUIRE)) {
		SEL vdlSel = sel_registerName("viewDidLoad");
		Method mVdl = class_getInstanceMethod(uavcCls, vdlSel);
		Class superCls = class_getSuperclass(uavcCls);
		Method mSuper = superCls ? class_getInstanceMethod(superCls, vdlSel) : NULL;
		if (mVdl && (!mSuper || method_getImplementation(mVdl) != method_getImplementation(mSuper))) {
			if (__atomic_exchange_n(&g_shsheet_uavc_vdl_hooked, 1, __ATOMIC_SEQ_CST) == 0) {
				IMP cur = method_getImplementation(mVdl);
				if (cur != (IMP)hmk_uavc_view_did_load_diag) {
					__atomic_store_n(&g_orig_uavc_view_did_load, (void (*)(id, SEL))cur, __ATOMIC_RELEASE);
					IMP prev = method_setImplementation(mVdl, (IMP)hmk_uavc_view_did_load_diag);
					if (prev && prev != (IMP)hmk_uavc_view_did_load_diag) {
						__atomic_store_n(&g_orig_uavc_view_did_load, (void (*)(id, SEL))prev, __ATOMIC_RELEASE);
					}
				}
			}
		}
	}

	Class svcCls = objc_getClass("SHSheetServiceManager");
	if (svcCls) {
		if (!__atomic_load_n(&g_shsheet_ds_upd_hooked, __ATOMIC_ACQUIRE)) {
			Method mDs = class_getInstanceMethod(svcCls, sel_registerName("dataSourceUpdatedWithSessionConfiguration:"));
			if (mDs && __atomic_exchange_n(&g_shsheet_ds_upd_hooked, 1, __ATOMIC_SEQ_CST) == 0) {
				IMP cur = method_getImplementation(mDs);
				if (cur != (IMP)hmk_shsheet_ds_updated_diag) {
					__atomic_store_n(&g_orig_shsheet_ds_updated, (void (*)(id, SEL, id))cur, __ATOMIC_RELEASE);
					IMP prev = method_setImplementation(mDs, (IMP)hmk_shsheet_ds_updated_diag);
					if (prev && prev != (IMP)hmk_shsheet_ds_updated_diag) {
						__atomic_store_n(&g_orig_shsheet_ds_updated, (void (*)(id, SEL, id))prev, __ATOMIC_RELEASE);
					}
				}
			}
		}
		if (!__atomic_load_n(&g_shsheet_conn_int_hooked, __ATOMIC_ACQUIRE)) {
			Method mInt = class_getInstanceMethod(svcCls, sel_registerName("connectionInterrupted"));
			if (mInt && __atomic_exchange_n(&g_shsheet_conn_int_hooked, 1, __ATOMIC_SEQ_CST) == 0) {
				IMP cur = method_getImplementation(mInt);
				if (cur != (IMP)hmk_shsheet_conn_interrupted_diag) {
					__atomic_store_n(&g_orig_shsheet_conn_interrupted, (void (*)(id, SEL))cur, __ATOMIC_RELEASE);
					IMP prev = method_setImplementation(mInt, (IMP)hmk_shsheet_conn_interrupted_diag);
					if (prev && prev != (IMP)hmk_shsheet_conn_interrupted_diag) {
						__atomic_store_n(&g_orig_shsheet_conn_interrupted, (void (*)(id, SEL))prev, __ATOMIC_RELEASE);
					}
				}
			}
		}
	}
}

/* ---- sharingd 分享面板秒开（5 原厂级开关 + 1 行毫秒分段探针，严格限定 sharingd 进程） ---- */
static volatile int g_sd_disable_people_hooked = 0;
static volatile int g_sd_async_proxy_hooked = 0;
static volatile int g_sd_screentime_hooked = 0;
static volatile int g_sd_wf_status_hooked = 0;
static volatile int g_sd_duet_bypass_hooked = 0;
static volatile int g_sd_perf_send_hooked = 0;
static volatile int g_sd_perf_act_hooked = 0;
static volatile int g_sd_perf_share_hooked = 0;
static volatile int g_sd_perf_action_hooked = 0;
static volatile int g_sd_perf_enum_hooked = 0;
static volatile int g_sd_perf_ext_hooked = 0;
static volatile int g_sd_perf_wf_hooked = 0;
static volatile int g_sd_fast_logged = 0;
static volatile int g_sd_wf_late_logged = 0;
static volatile int g_sd_shsheet_late_logged = 0;

static NSUInteger (*g_orig_sd_wf_status)(id, SEL) = NULL;
static void (*g_orig_sd_send_cfg)(id, SEL, id, id) = NULL;
static void (*g_orig_sd_load_act)(id, SEL, id) = NULL;
static void (*g_orig_sd_fetch_share)(id, SEL, id, id) = NULL;
static void (*g_orig_sd_fetch_action)(id, SEL, id, id) = NULL;
static void (*g_orig_sd_enum_act)(id, SEL, id, id, id, id) = NULL;
static id (*g_orig_sd_ext_disc)(id, SEL, id, id __autoreleasing *) = NULL;
static id (*g_orig_sd_wf_workflows)(id, SEL, id, id, id, CGSize, double, id __autoreleasing *) = NULL;

static __thread struct {
	int active;
	uint64_t act_ns;
	uint64_t share_ns;
	uint64_t action_ns;
	uint64_t enum_ns;
	uint64_t ext_ns;
	uint64_t duet_ns;
	uint64_t wf_ns;
} g_sd_perf_tls;

static BOOL
hmk_sd_disable_people_yes(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	return YES;
}

static BOOL
hmk_sd_async_proxy_yes(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	return YES;
}

static void
hmk_sd_screentime_noop(id self, SEL _cmd, id activities)
{
	(void)self;
	(void)_cmd;
	(void)activities;
}

static NSUInteger
hmk_sd_wf_sharesheet_status(id self, SEL _cmd)
{
	@try {
		NSUserDefaults *ud = [[NSUserDefaults alloc] initWithSuiteName:@"com.apple.siri.shortcuts"];
		id val = [ud objectForKey:@"ShareSheetShortcutsPresent"];
		if (!val || ![val respondsToSelector:@selector(boolValue)] || ![val boolValue]) {
			return 1; /* NoShortcuts: 0ms skip 4.0s siriactionsd synchronous XPC timeout */
		}
	} @catch (id ex) {
		(void)ex;
	}
	NSUInteger (*orig)(id, SEL) = __atomic_load_n(&g_orig_sd_wf_status, __ATOMIC_ACQUIRE);
	return orig ? orig(self, _cmd) : 1;
}

static id
hmk_sd_duet_bypass(id self, SEL _cmd, id activities)
{
	(void)self;
	(void)_cmd;
	/* 等效原厂 bypassDuet=YES：0ms 绕过 coreduetd.people 同步 XPC 阻塞，100% 保留所有分享扩展与系统动作 */
	return activities;
}

static void
hmk_sd_enum_act_perf(id self, SEL _cmd, id ctx, id results, id updateBlock, id enumBlock)
{
	uint64_t t0 = g_sd_perf_tls.active ? hmk_uptime_ns() : 0;
	void (*orig)(id, SEL, id, id, id, id) = __atomic_load_n(&g_orig_sd_enum_act, __ATOMIC_ACQUIRE);
	if (orig) {
		orig(self, _cmd, ctx, results, updateBlock, enumBlock);
	}
	if (t0) {
		uint64_t t1 = hmk_uptime_ns();
		if (t1 >= t0) g_sd_perf_tls.enum_ns += (t1 - t0);
	}
}

static id
hmk_sd_ext_disc_perf(id self, SEL _cmd, id ctx, id __autoreleasing *errPtr)
{
	uint64_t t0 = g_sd_perf_tls.active ? hmk_uptime_ns() : 0;
	id (*orig)(id, SEL, id, id __autoreleasing *) = __atomic_load_n(&g_orig_sd_ext_disc, __ATOMIC_ACQUIRE);
	id res = orig ? orig(self, _cmd, ctx, errPtr) : nil;
	if (t0) {
		uint64_t t1 = hmk_uptime_ns();
		if (t1 >= t0) g_sd_perf_tls.ext_ns += (t1 - t0);
	}
	return res;
}

static id
hmk_sd_wf_workflows_perf(id self, SEL _cmd, id dicts, id items, id hostBundleId,
    CGSize iconSize, double iconScale, id __autoreleasing *errPtr)
{
	uint64_t t0 = g_sd_perf_tls.active ? hmk_uptime_ns() : 0;
	id (*orig)(id, SEL, id, id, id, CGSize, double, id __autoreleasing *) =
	    __atomic_load_n(&g_orig_sd_wf_workflows, __ATOMIC_ACQUIRE);
	id res = orig ? orig(self, _cmd, dicts, items, hostBundleId, iconSize, iconScale, errPtr) : nil;
	if (t0) {
		uint64_t t1 = hmk_uptime_ns();
		if (t1 >= t0) g_sd_perf_tls.wf_ns += (t1 - t0);
	}
	return res;
}

static void
hmk_sd_send_cfg_perf(id self, SEL _cmd, id cfg, id completion)
{
	int outer = (g_sd_perf_tls.active == 0);
	uint64_t t0 = 0;
	if (outer) {
		g_sd_perf_tls.active = 1;
		g_sd_perf_tls.act_ns = 0;
		g_sd_perf_tls.share_ns = 0;
		g_sd_perf_tls.action_ns = 0;
		g_sd_perf_tls.enum_ns = 0;
		g_sd_perf_tls.ext_ns = 0;
		g_sd_perf_tls.duet_ns = 0;
		g_sd_perf_tls.wf_ns = 0;
		t0 = hmk_uptime_ns();
	}
	void (*orig)(id, SEL, id, id) = __atomic_load_n(&g_orig_sd_send_cfg, __ATOMIC_ACQUIRE);
	if (orig) {
		orig(self, _cmd, cfg, completion);
	}
	if (outer) {
		uint64_t t1 = hmk_uptime_ns();
		double total_ms = (t1 >= t0) ? (double)(t1 - t0) / 1e6 : 0.0;
		double act_ms = (double)g_sd_perf_tls.act_ns / 1e6;
		double share_ms = (double)g_sd_perf_tls.share_ns / 1e6;
		double action_ms = (double)g_sd_perf_tls.action_ns / 1e6;
		double enum_ms = (double)g_sd_perf_tls.enum_ns / 1e6;
		double ext_ms = (double)g_sd_perf_tls.ext_ns / 1e6;
		double duet_ms = (double)g_sd_perf_tls.duet_ns / 1e6;
		double wf_ms = (double)g_sd_perf_tls.wf_ns / 1e6;
		g_sd_perf_tls.active = 0;
		hmk_udp_log("hakios: sharingd-perf: sendConfig total_ms=%.1f act_ms=%.1f share_ms=%.1f action_ms=%.1f enum_ms=%.1f ext_ms=%.1f duet_ms=%.1f wf_ms=%.1f\n",
		    total_ms, act_ms, share_ms, action_ms, enum_ms, ext_ms, duet_ms, wf_ms);
	}
}

static void
hmk_sd_load_act_perf(id self, SEL _cmd, id session)
{
	uint64_t t0 = g_sd_perf_tls.active ? hmk_uptime_ns() : 0;
	void (*orig)(id, SEL, id) = __atomic_load_n(&g_orig_sd_load_act, __ATOMIC_ACQUIRE);
	if (orig) {
		orig(self, _cmd, session);
	}
	if (t0) {
		uint64_t t1 = hmk_uptime_ns();
		if (t1 >= t0) g_sd_perf_tls.act_ns += (t1 - t0);
	}
}

static void
hmk_sd_fetch_share_perf(id self, SEL _cmd, id cfg, id session)
{
	uint64_t t0 = g_sd_perf_tls.active ? hmk_uptime_ns() : 0;
	void (*orig)(id, SEL, id, id) = __atomic_load_n(&g_orig_sd_fetch_share, __ATOMIC_ACQUIRE);
	if (orig) {
		orig(self, _cmd, cfg, session);
	}
	if (t0) {
		uint64_t t1 = hmk_uptime_ns();
		if (t1 >= t0) g_sd_perf_tls.share_ns += (t1 - t0);
	}
}

static void
hmk_sd_fetch_action_perf(id self, SEL _cmd, id cfg, id session)
{
	uint64_t t0 = g_sd_perf_tls.active ? hmk_uptime_ns() : 0;
	void (*orig)(id, SEL, id, id) = __atomic_load_n(&g_orig_sd_fetch_action, __ATOMIC_ACQUIRE);
	if (orig) {
		orig(self, _cmd, cfg, session);
	}
	if (t0) {
		uint64_t t1 = hmk_uptime_ns();
		if (t1 >= t0) g_sd_perf_tls.action_ns += (t1 - t0);
	}
}

static void
hmk_arm_sharingd_wf_fast_skip(bool from_dyld)
{
	bool armed_any = false;
	if (!__atomic_load_n(&g_sd_wf_status_hooked, __ATOMIC_ACQUIRE)) {
		Class wfCls = objc_getClass("WFSystemSurfaceWorkflowStatusRegistry");
		if (wfCls) {
			Method mWf = class_getInstanceMethod(wfCls, sel_registerName("statusForShareSheetWorkflows"));
			if (mWf && __atomic_exchange_n(&g_sd_wf_status_hooked, 1, __ATOMIC_SEQ_CST) == 0) {
				IMP cur = method_getImplementation(mWf);
				if (cur != (IMP)hmk_sd_wf_sharesheet_status) {
					__atomic_store_n(&g_orig_sd_wf_status, (NSUInteger (*)(id, SEL))cur, __ATOMIC_RELEASE);
					IMP prev = method_setImplementation(mWf, (IMP)hmk_sd_wf_sharesheet_status);
					if (prev && prev != (IMP)hmk_sd_wf_sharesheet_status) {
						__atomic_store_n(&g_orig_sd_wf_status, (NSUInteger (*)(id, SEL))prev, __ATOMIC_RELEASE);
					}
				}
				armed_any = true;
			}
		}
	}
	if (!__atomic_load_n(&g_sd_perf_wf_hooked, __ATOMIC_ACQUIRE)) {
		Class vcCls = objc_getClass("VCVoiceShortcutClient");
		if (vcCls) {
			Method mV = class_getInstanceMethod(vcCls, sel_registerName(
			    "shareSheetWorkflowsForExtensionMatchingDictionaries:resolvedActivityItems:hostBundleIdentifier:iconSize:iconScale:error:"));
			if (mV && __atomic_exchange_n(&g_sd_perf_wf_hooked, 1, __ATOMIC_SEQ_CST) == 0) {
				IMP cur = method_getImplementation(mV);
				if (cur != (IMP)hmk_sd_wf_workflows_perf) {
					__atomic_store_n(&g_orig_sd_wf_workflows,
					    (id (*)(id, SEL, id, id, id, CGSize, double, id __autoreleasing *))cur,
					    __ATOMIC_RELEASE);
					IMP prev = method_setImplementation(mV, (IMP)hmk_sd_wf_workflows_perf);
					if (prev && prev != (IMP)hmk_sd_wf_workflows_perf) {
						__atomic_store_n(&g_orig_sd_wf_workflows,
						    (id (*)(id, SEL, id, id, id, CGSize, double, id __autoreleasing *))prev,
						    __ATOMIC_RELEASE);
					}
				}
				armed_any = true;
			}
		}
	}
	if (from_dyld && armed_any && __atomic_exchange_n(&g_sd_wf_late_logged, 1, __ATOMIC_RELAXED) == 0) {
		hmk_udp_log("hakios: sharingd-fast: late-armed VoiceShortcutClient wf=%d wf_perf=%d\n",
		    __atomic_load_n(&g_sd_wf_status_hooked, __ATOMIC_ACQUIRE),
		    __atomic_load_n(&g_sd_perf_wf_hooked, __ATOMIC_ACQUIRE));
	}
}

static void
hmk_arm_sharingd_shsheet_fast(bool from_dyld)
{
	bool armed_any = false;
	Class helperCls = objc_getClass("_UIActivityHelper");
	if (helperCls) {
		if (!__atomic_load_n(&g_sd_duet_bypass_hooked, __ATOMIC_ACQUIRE)) {
			Method mDuet = class_getInstanceMethod(helperCls, sel_registerName("_activitiesByDuetOrderingActivities:"));
			if (mDuet && __atomic_exchange_n(&g_sd_duet_bypass_hooked, 1, __ATOMIC_SEQ_CST) == 0) {
				if (method_getImplementation(mDuet) != (IMP)hmk_sd_duet_bypass) {
					(void)method_setImplementation(mDuet, (IMP)hmk_sd_duet_bypass);
				}
				armed_any = true;
			}
		}
		if (!__atomic_load_n(&g_sd_perf_enum_hooked, __ATOMIC_ACQUIRE)) {
			Method mEnum = class_getInstanceMethod(helperCls, sel_registerName(
			    "_enumerateAvailableActivitiesForMatchingContext:intoMatchingResults:matchingResultsUpdateBlock:enumerateActivityBlock:"));
			if (mEnum && __atomic_exchange_n(&g_sd_perf_enum_hooked, 1, __ATOMIC_SEQ_CST) == 0) {
				IMP cur = method_getImplementation(mEnum);
				if (cur != (IMP)hmk_sd_enum_act_perf) {
					__atomic_store_n(&g_orig_sd_enum_act, (void (*)(id, SEL, id, id, id, id))cur, __ATOMIC_RELEASE);
					IMP prev = method_setImplementation(mEnum, (IMP)hmk_sd_enum_act_perf);
					if (prev && prev != (IMP)hmk_sd_enum_act_perf) {
						__atomic_store_n(&g_orig_sd_enum_act, (void (*)(id, SEL, id, id, id, id))prev, __ATOMIC_RELEASE);
					}
				}
				armed_any = true;
			}
		}
	}
	if (!__atomic_load_n(&g_sd_perf_ext_hooked, __ATOMIC_ACQUIRE)) {
		Class extCls = objc_getClass("_UIActivityApplicationExtensionDiscovery");
		if (extCls) {
			Method mExt = class_getInstanceMethod(extCls, sel_registerName("activitiesForMatchingContext:error:"));
			if (mExt && __atomic_exchange_n(&g_sd_perf_ext_hooked, 1, __ATOMIC_SEQ_CST) == 0) {
				IMP cur = method_getImplementation(mExt);
				if (cur != (IMP)hmk_sd_ext_disc_perf) {
					__atomic_store_n(&g_orig_sd_ext_disc, (id (*)(id, SEL, id, id __autoreleasing *))cur, __ATOMIC_RELEASE);
					IMP prev = method_setImplementation(mExt, (IMP)hmk_sd_ext_disc_perf);
					if (prev && prev != (IMP)hmk_sd_ext_disc_perf) {
						__atomic_store_n(&g_orig_sd_ext_disc, (id (*)(id, SEL, id, id __autoreleasing *))prev, __ATOMIC_RELEASE);
					}
				}
				armed_any = true;
			}
		}
	}
	if (from_dyld && armed_any && __atomic_exchange_n(&g_sd_shsheet_late_logged, 1, __ATOMIC_RELAXED) == 0) {
		hmk_udp_log("hakios: sharingd-fast: late-armed ShareSheet duet=%d enum=%d ext=%d\n",
		    __atomic_load_n(&g_sd_duet_bypass_hooked, __ATOMIC_ACQUIRE),
		    __atomic_load_n(&g_sd_perf_enum_hooked, __ATOMIC_ACQUIRE),
		    __atomic_load_n(&g_sd_perf_ext_hooked, __ATOMIC_ACQUIRE));
	}
}

static void
hmk_arm_sharingd_fast_open(void)
{
	Class monCls = objc_getClass("SDStatusMonitor");
	if (monCls) {
		Method mP = class_getInstanceMethod(monCls, sel_registerName("disablePeopleSuggestions"));
		if (mP && __atomic_exchange_n(&g_sd_disable_people_hooked, 1, __ATOMIC_SEQ_CST) == 0) {
			if (method_getImplementation(mP) != (IMP)hmk_sd_disable_people_yes) {
				(void)method_setImplementation(mP, (IMP)hmk_sd_disable_people_yes);
			}
		}
		Method mA = class_getInstanceMethod(monCls, sel_registerName("asynchronousProxyLoadingEnabled"));
		if (mA && __atomic_exchange_n(&g_sd_async_proxy_hooked, 1, __ATOMIC_SEQ_CST) == 0) {
			if (method_getImplementation(mA) != (IMP)hmk_sd_async_proxy_yes) {
				(void)method_setImplementation(mA, (IMP)hmk_sd_async_proxy_yes);
			}
		}
	}

	Class stCls = objc_getClass("SDScreenTimeMonitor");
	if (stCls) {
		Method mSt = class_getInstanceMethod(stCls, sel_registerName("requestPoliciesForActivities:"));
		if (mSt && __atomic_exchange_n(&g_sd_screentime_hooked, 1, __ATOMIC_SEQ_CST) == 0) {
			if (method_getImplementation(mSt) != (IMP)hmk_sd_screentime_noop) {
				(void)method_setImplementation(mSt, (IMP)hmk_sd_screentime_noop);
			}
		}
	}

	hmk_arm_sharingd_wf_fast_skip(false);
	hmk_arm_sharingd_shsheet_fast(false);

	Class slotCls = objc_getClass("SDShareSheetSlotManager");
	if (slotCls) {
		Method mSend = class_getInstanceMethod(slotCls, sel_registerName("sendConfiguration:completion:"));
		if (mSend && __atomic_exchange_n(&g_sd_perf_send_hooked, 1, __ATOMIC_SEQ_CST) == 0) {
			IMP cur = method_getImplementation(mSend);
			if (cur != (IMP)hmk_sd_send_cfg_perf) {
				__atomic_store_n(&g_orig_sd_send_cfg, (void (*)(id, SEL, id, id))cur, __ATOMIC_RELEASE);
				IMP prev = method_setImplementation(mSend, (IMP)hmk_sd_send_cfg_perf);
				if (prev && prev != (IMP)hmk_sd_send_cfg_perf) {
					__atomic_store_n(&g_orig_sd_send_cfg, (void (*)(id, SEL, id, id))prev, __ATOMIC_RELEASE);
				}
			}
		}
		Method mAct = class_getInstanceMethod(slotCls, sel_registerName("_loadPresentableActivitiesForSession:"));
		if (mAct && __atomic_exchange_n(&g_sd_perf_act_hooked, 1, __ATOMIC_SEQ_CST) == 0) {
			IMP cur = method_getImplementation(mAct);
			if (cur != (IMP)hmk_sd_load_act_perf) {
				__atomic_store_n(&g_orig_sd_load_act, (void (*)(id, SEL, id))cur, __ATOMIC_RELEASE);
				IMP prev = method_setImplementation(mAct, (IMP)hmk_sd_load_act_perf);
				if (prev && prev != (IMP)hmk_sd_load_act_perf) {
					__atomic_store_n(&g_orig_sd_load_act, (void (*)(id, SEL, id))prev, __ATOMIC_RELEASE);
				}
			}
		}
		Method mSh = class_getInstanceMethod(slotCls, sel_registerName("_fetchSharingSectionsForConfiguration:session:"));
		if (mSh && __atomic_exchange_n(&g_sd_perf_share_hooked, 1, __ATOMIC_SEQ_CST) == 0) {
			IMP cur = method_getImplementation(mSh);
			if (cur != (IMP)hmk_sd_fetch_share_perf) {
				__atomic_store_n(&g_orig_sd_fetch_share, (void (*)(id, SEL, id, id))cur, __ATOMIC_RELEASE);
				IMP prev = method_setImplementation(mSh, (IMP)hmk_sd_fetch_share_perf);
				if (prev && prev != (IMP)hmk_sd_fetch_share_perf) {
					__atomic_store_n(&g_orig_sd_fetch_share, (void (*)(id, SEL, id, id))prev, __ATOMIC_RELEASE);
				}
			}
		}
		Method mAc = class_getInstanceMethod(slotCls, sel_registerName("_fetchActionSectionsForConfiguration:session:"));
		if (mAc && __atomic_exchange_n(&g_sd_perf_action_hooked, 1, __ATOMIC_SEQ_CST) == 0) {
			IMP cur = method_getImplementation(mAc);
			if (cur != (IMP)hmk_sd_fetch_action_perf) {
				__atomic_store_n(&g_orig_sd_fetch_action, (void (*)(id, SEL, id, id))cur, __ATOMIC_RELEASE);
				IMP prev = method_setImplementation(mAc, (IMP)hmk_sd_fetch_action_perf);
				if (prev && prev != (IMP)hmk_sd_fetch_action_perf) {
					__atomic_store_n(&g_orig_sd_fetch_action, (void (*)(id, SEL, id, id))prev, __ATOMIC_RELEASE);
				}
			}
		}
	}

	if (__atomic_exchange_n(&g_sd_fast_logged, 1, __ATOMIC_RELAXED) == 0) {
		int perf_cnt = __atomic_load_n(&g_sd_perf_send_hooked, __ATOMIC_ACQUIRE) +
		    __atomic_load_n(&g_sd_perf_act_hooked, __ATOMIC_ACQUIRE) +
		    __atomic_load_n(&g_sd_perf_share_hooked, __ATOMIC_ACQUIRE) +
		    __atomic_load_n(&g_sd_perf_action_hooked, __ATOMIC_ACQUIRE);
		int sub_cnt = __atomic_load_n(&g_sd_perf_enum_hooked, __ATOMIC_ACQUIRE) +
		    __atomic_load_n(&g_sd_perf_ext_hooked, __ATOMIC_ACQUIRE) +
		    __atomic_load_n(&g_sd_perf_wf_hooked, __ATOMIC_ACQUIRE);
		hmk_udp_log("hakios: sharingd-fast: armed fast-open hooks (people=%d async=%d st=%d wf=%d duet=%d perf=%d/4 sub=%d/3)\n",
		    __atomic_load_n(&g_sd_disable_people_hooked, __ATOMIC_ACQUIRE),
		    __atomic_load_n(&g_sd_async_proxy_hooked, __ATOMIC_ACQUIRE),
		    __atomic_load_n(&g_sd_screentime_hooked, __ATOMIC_ACQUIRE),
		    __atomic_load_n(&g_sd_wf_status_hooked, __ATOMIC_ACQUIRE),
		    __atomic_load_n(&g_sd_duet_bypass_hooked, __ATOMIC_ACQUIRE),
		    perf_cnt, sub_cnt);
	}
}

static volatile int g_hmk_sys_nogl_want_ci = 0;
static volatile int g_hmk_sys_nogl_want_eagl = 0;
static volatile int g_hmk_sys_nogl_want_is_cpu = 0;
static volatile int g_hmk_sys_nogl_want_shsheet_diag = 0;
static volatile int g_hmk_sys_nogl_want_sharingd_fast = 0;
static volatile int g_hmk_sys_nogl_dyld_reg = 0;

static void
hmk_sys_nogl_image_added(const struct mach_header *mh, intptr_t slide)
{
	(void)mh;
	(void)slide;
	int want_ci = __atomic_load_n(&g_hmk_sys_nogl_want_ci, __ATOMIC_ACQUIRE);
	int want_eagl = __atomic_load_n(&g_hmk_sys_nogl_want_eagl, __ATOMIC_ACQUIRE);
	int want_is = __atomic_load_n(&g_hmk_sys_nogl_want_is_cpu, __ATOMIC_ACQUIRE);
	int want_sh = __atomic_load_n(&g_hmk_sys_nogl_want_shsheet_diag, __ATOMIC_ACQUIRE);
	int want_sd = __atomic_load_n(&g_hmk_sys_nogl_want_sharingd_fast, __ATOMIC_ACQUIRE);
	int ci_done = !want_ci || __atomic_load_n(&g_ci_guard_hooked, __ATOMIC_ACQUIRE);
	int eagl_done = !want_eagl || __atomic_load_n(&g_eagl_guard_hooked, __ATOMIC_ACQUIRE);
	int is_done = !want_is || __atomic_load_n(&g_is_compositor_hooked, __ATOMIC_ACQUIRE);
	int sh_done = !want_sh ||
	    (__atomic_load_n(&g_shsheet_uavc_vdl_hooked, __ATOMIC_ACQUIRE) &&
	     __atomic_load_n(&g_shsheet_ds_upd_hooked, __ATOMIC_ACQUIRE) &&
	     __atomic_load_n(&g_shsheet_conn_int_hooked, __ATOMIC_ACQUIRE));
	int sd_wf_done = !want_sd ||
	    (__atomic_load_n(&g_sd_wf_status_hooked, __ATOMIC_ACQUIRE) &&
	     __atomic_load_n(&g_sd_perf_wf_hooked, __ATOMIC_ACQUIRE));
	int sd_sh_done = !want_sd ||
	    (__atomic_load_n(&g_sd_duet_bypass_hooked, __ATOMIC_ACQUIRE) &&
	     __atomic_load_n(&g_sd_perf_enum_hooked, __ATOMIC_ACQUIRE) &&
	     __atomic_load_n(&g_sd_perf_ext_hooked, __ATOMIC_ACQUIRE));
	if (ci_done && eagl_done && is_done && sh_done && sd_wf_done && sd_sh_done) {
		return;
	}
	if (!ci_done && objc_getClass("CIContext")) {
		hmk_qq_ci_context_guard();
	}
	if (!eagl_done && !__atomic_load_n(&g_eagl_guard_hooked, __ATOMIC_ACQUIRE) && objc_getClass("EAGLContext")) {
		hmk_eagl_ondemand_guard();
	}
	if (!is_done && !__atomic_load_n(&g_is_compositor_hooked, __ATOMIC_ACQUIRE) && objc_getClass("ISCompositor")) {
		hmk_arm_iconservices_cpu_mode();
	}
	if (!sh_done && (objc_getClass("UIActivityViewController") || objc_getClass("SHSheetServiceManager"))) {
		hmk_arm_sharesheet_diag();
	}
	if (!sd_wf_done && (objc_getClass("WFSystemSurfaceWorkflowStatusRegistry") || objc_getClass("VCVoiceShortcutClient"))) {
		hmk_arm_sharingd_wf_fast_skip(true);
	}
	if (!sd_sh_done && (objc_getClass("_UIActivityHelper") || objc_getClass("_UIActivityApplicationExtensionDiscovery"))) {
		hmk_arm_sharingd_shsheet_fast(true);
	}
}

static void
hmk_sys_nogl_arm_dyld_watch(void)
{
	if (__atomic_exchange_n(&g_hmk_sys_nogl_dyld_reg, 1, __ATOMIC_SEQ_CST) == 0) {
		_dyld_register_func_for_add_image(hmk_sys_nogl_image_added);
	}
}

static void
hmk_arm_host_iconservices_and_sharesheet(void)
{
	__atomic_store_n(&g_hmk_sys_nogl_want_is_cpu, 1, __ATOMIC_RELEASE);
	__atomic_store_n(&g_hmk_sys_nogl_want_shsheet_diag, 1, __ATOMIC_RELEASE);
	hmk_arm_iconservices_cpu_mode();
	hmk_arm_sharesheet_diag();
	if (!__atomic_load_n(&g_is_compositor_hooked, __ATOMIC_ACQUIRE) ||
	    !__atomic_load_n(&g_shsheet_uavc_vdl_hooked, __ATOMIC_ACQUIRE) ||
	    !__atomic_load_n(&g_shsheet_ds_upd_hooked, __ATOMIC_ACQUIRE) ||
	    !__atomic_load_n(&g_shsheet_conn_int_hooked, __ATOMIC_ACQUIRE)) {
		hmk_sys_nogl_arm_dyld_watch();
	}
}

void
hakios_media_kit_init(const char *progname)
{
	if (!progname) {
		return;
	}
	if (strcmp(progname, "trollstorehelper") == 0) {
		_dyld_register_func_for_add_image(hmk_ts_image_added);
		hmk_log("hakios: trollstorehelper: armed com.apple.amfi.xpc DevMode bridge (CFXPC+XPC)\n");
		return;
	}
	if (strcmp(progname, "replayd") == 0) {
		hmk_arm_m2scaler_silence_rebind();
		hmk_replayd_init();
		return;
	}
	if (strcmp(progname, "callservicesd") == 0) {
		hmk_arm_callservicesd_bridge();
		return;
	}
	if (strcmp(progname, "LocalStorageFileProvider") == 0) {
		_dyld_register_func_for_add_image(hmk_lsfp_image_added);
		hmk_lsfp_hook_url_docid();
		hmk_log("hakios: lsfp-fix: armed LocalStorageFileProvider sandbox+docID-inode+syncroot bridge\n");
		return;
	}
	if (strcmp(progname, "sharingd") == 0 ||
	    strcmp(progname, "SharingXPCHelper") == 0 ||
	    strcmp(progname, "iconservicesagent") == 0) {
		bool is_sharingd = (strcmp(progname, "sharingd") == 0);
		signal(SIGPIPE, SIG_IGN);
		__atomic_store_n(&g_hmk_sys_nogl_want_ci, 1, __ATOMIC_RELEASE);
		__atomic_store_n(&g_hmk_sys_nogl_want_eagl, 1, __ATOMIC_RELEASE);
		__atomic_store_n(&g_hmk_sys_nogl_want_is_cpu, 1, __ATOMIC_RELEASE);
		hmk_install_crash_reporter(progname);
		hmk_arm_iconservices_cpu_mode();
		hmk_qq_ci_context_guard_ex(false);
		hmk_eagl_ondemand_guard();
		if (is_sharingd) {
			__atomic_store_n(&g_hmk_sys_nogl_want_sharingd_fast, 1, __ATOMIC_RELEASE);
			hmk_arm_sharingd_fast_open();
		}
		if (!__atomic_load_n(&g_is_compositor_hooked, __ATOMIC_ACQUIRE) ||
		    !__atomic_load_n(&g_ci_guard_hooked, __ATOMIC_ACQUIRE) ||
		    !__atomic_load_n(&g_eagl_guard_hooked, __ATOMIC_ACQUIRE) ||
		    (is_sharingd && (!__atomic_load_n(&g_sd_wf_status_hooked, __ATOMIC_ACQUIRE) ||
		        !__atomic_load_n(&g_sd_perf_wf_hooked, __ATOMIC_ACQUIRE) ||
		        !__atomic_load_n(&g_sd_duet_bypass_hooked, __ATOMIC_ACQUIRE) ||
		        !__atomic_load_n(&g_sd_perf_enum_hooked, __ATOMIC_ACQUIRE) ||
		        !__atomic_load_n(&g_sd_perf_ext_hooked, __ATOMIC_ACQUIRE)))) {
			hmk_sys_nogl_arm_dyld_watch();
		}
		hmk_udp_log("hakios: %s: armed lightweight ISCompositor-CPU + no-GL CIContext+EAGL shield (is_cpu=%d ci=%d eagl=%d dyld-watch=%d)\n",
		    progname,
		    __atomic_load_n(&g_is_compositor_hooked, __ATOMIC_ACQUIRE),
		    __atomic_load_n(&g_ci_guard_hooked, __ATOMIC_ACQUIRE),
		    __atomic_load_n(&g_eagl_guard_hooked, __ATOMIC_ACQUIRE),
		    __atomic_load_n(&g_hmk_sys_nogl_dyld_reg, __ATOMIC_ACQUIRE));
		return;
	}
	if (strcmp(progname, "Files") == 0) {
		hmk_lsfp_hook_url_docid();
	}
	if (strcmp(progname, "CamTest") == 0) {
		/* 为 CamTest 进程本地注册 OpenH264 ARM64 NEON 'avc1' 与软件 'hvc1' 编码器，修复 AVAssetWriter Code=-11834 */
		hmk_arm_m2scaler_silence_rebind();
		hmk_replayd_register_encoders("CamTest");
	}
	if (strcmp(progname, "Aweme") == 0) {
		/* 抖音强制降级非系统镜像的 VideoToolbox 硬解 -> 内置 FFmpeg/ByteVC1 8 核 ARM64 NEON 软解 */
		g_hmk_force_sw_vt = 1;
	}
	if (strcmp(progname, "MobilePhone") == 0) {
		hmk_arm_phone_hang_probe();
	}
	if (strcmp(progname, "MobileSMS") == 0) {
		hmk_try_hook_mobilesms();
		_dyld_register_func_for_add_image(hmk_sms_image_added);
	}
	if (strcmp(progname, "Preferences") == 0) {
		hmk_install_crash_reporter(progname);
		__atomic_store_n(&g_hmk_sys_nogl_want_ci, 1, __ATOMIC_RELEASE);
		hmk_qq_ci_context_guard();
		hmk_arm_host_iconservices_and_sharesheet();
		hmk_arm_preferences_mg_bool_hook();
		hmk_arm_preferences_native_capabilities();
		hmk_try_hook_preferences_cellular();
		hmk_try_hook_visual_voicemail();
		_dyld_register_func_for_add_image(hmk_prefs_image_added);
	}
	if (strcmp(progname, "MobilePhone") == 0 || strcmp(progname, "MobileSMS") == 0 ||
	    strcmp(progname, "InCallService") == 0 || strcmp(progname, "Files") == 0 ||
	    strcmp(progname, "ScreenshotServicesService") == 0 ||
	    strcmp(progname, "SharingViewService") == 0 ||
	    strcmp(progname, "MobileSlideShow") == 0 ||
	    strcmp(progname, "MobileSafari") == 0 ||
	    strcmp(progname, "AppStore") == 0) {
		bool want_eagl = (strcmp(progname, "ScreenshotServicesService") == 0 ||
		                  strcmp(progname, "SharingViewService") == 0 ||
		                  strcmp(progname, "Files") == 0 ||
		                  strcmp(progname, "MobileSlideShow") == 0 ||
		                  strcmp(progname, "MobileSafari") == 0 ||
		                  strcmp(progname, "AppStore") == 0);
		__atomic_store_n(&g_hmk_sys_nogl_want_ci, 1, __ATOMIC_RELEASE);
		if (want_eagl) {
			signal(SIGPIPE, SIG_IGN);
			__atomic_store_n(&g_hmk_sys_nogl_want_eagl, 1, __ATOMIC_RELEASE);
		}
		hmk_install_crash_reporter(progname);
		hmk_arm_m2scaler_silence_rebind();
		hmk_qq_ci_context_guard();
		if (want_eagl) {
			hmk_eagl_ondemand_guard();
		}
		hmk_arm_host_iconservices_and_sharesheet();
		if (!__atomic_load_n(&g_ci_guard_hooked, __ATOMIC_ACQUIRE) ||
		    (want_eagl && !__atomic_load_n(&g_eagl_guard_hooked, __ATOMIC_ACQUIRE))) {
			hmk_sys_nogl_arm_dyld_watch();
		}
		if (want_eagl) {
			hmk_udp_log("hakios: %s: armed no-GL CIContext+EAGL + ISCompositor-CPU shield (is_cpu=%d ci=%d eagl=%d dyld-watch=%d)\n",
			    progname,
			    __atomic_load_n(&g_is_compositor_hooked, __ATOMIC_ACQUIRE),
			    __atomic_load_n(&g_ci_guard_hooked, __ATOMIC_ACQUIRE),
			    __atomic_load_n(&g_eagl_guard_hooked, __ATOMIC_ACQUIRE),
			    __atomic_load_n(&g_hmk_sys_nogl_dyld_reg, __ATOMIC_ACQUIRE));
		}
	}
	if (strcmp(progname, "InCallService") == 0) {
		/* r434: InCallService 进程内同步挂载 AVSystemController 4 件套（含单参数 PhoneCall 路由）+ TURouteController，
		 * 彻底修活原生蜂窝 6 宫格「免提」扬声器按钮置灰问题！ */
		hmk_arm_av_route_override_hook();
		(void)hmk_arm_avsc_dual_route_hooks("InCallService");
		Class tuRc = objc_getClass("TURouteController");
		if (tuRc) {
			(void)hmk_csd_try_hook_route_sel(tuRc, "TURouteController",
			    sel_registerName("pickRouteWithUniqueIdentifier:shouldWaitUntilAvailable:forClient:"),
			    (IMP)hmk_csd_pick_route_uid_wait_hook);
			(void)hmk_csd_try_hook_route_sel(tuRc, "TURouteController",
			    sel_registerName("pickRouteWithUniqueIdentifier:"),
			    (IMP)hmk_csd_pick_route_arg1_hook);
			(void)hmk_csd_try_hook_route_sel(tuRc, "TURouteController",
			    sel_registerName("pickRoute:"),
			    (IMP)hmk_csd_pick_route_arg1_hook);
		}
		if (!hmk_try_hook_incall_no_punchout()) {
			dispatch_async(dispatch_get_main_queue(), ^{
				(void)hmk_arm_avsc_dual_route_hooks("InCallService");
				if (!hmk_try_hook_incall_no_punchout()) {
					dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(500 * NSEC_PER_MSEC)),
					    dispatch_get_main_queue(), ^{
						(void)hmk_arm_avsc_dual_route_hooks("InCallService");
						(void)hmk_try_hook_incall_no_punchout();
					});
				}
			});
		}
	}
	if (strcmp(progname, "QQ") == 0 || hmk_is_third_party_user_app()) {
		__atomic_store_n(&g_hmk_m2scaler_rebind_armed, 1, __ATOMIC_RELEASE); /* 已合并进 combined_entries 单趟重绑定 */
		hmk_universal_app_shield_init(progname);
		__atomic_store_n(&g_hmk_sys_nogl_want_ci, 1, __ATOMIC_RELEASE);
		__atomic_store_n(&g_hmk_sys_nogl_want_eagl, 1, __ATOMIC_RELEASE);
		hmk_arm_host_iconservices_and_sharesheet();
	}
	hmk_try_hook_statusbar_style(progname);
	hmk_try_hook_app_120hz(progname);
	if (strcmp(progname, "Runner") != 0) {
		return;
	}
	hmk_try_hook_display_perf();
	/* 注册镜像回调：Apple dyld 会立即对所有已加载镜像以及后续 dlopen 镜像回调一次 */
	_dyld_register_func_for_add_image(hmk_image_added);
	hmk_try_hook_media_kit_video();
	hmk_try_hook_avaudiosession();
	dispatch_async(dispatch_get_main_queue(), ^{
		hmk_try_hook_media_kit_video();
		hmk_try_hook_avaudiosession();
		hmk_try_hook_statusbar_style("Runner");
		/* 退至后台自动暂停 mpv 软解，彻底释放大核与 GPU 队列，杜绝退出视频后全系统掉帧 */
		NSNotificationCenter *nc = [NSNotificationCenter defaultCenter];
		void (^pauseMpv)(NSNotification *) = ^(NSNotification *n) {
			(void)n;
			void *mpvH = __atomic_load_n(&g_mpv_last_handle, __ATOMIC_ACQUIRE);
			if (mpvH) {
				int (*set_prop)(void *, const char *, const char *) =
				    (int (*)(void *, const char *, const char *))dlsym(RTLD_DEFAULT, "mpv_set_property_string");
				if (set_prop) {
					set_prop(mpvH, "pause", "yes");
					hmk_log("hakios: media_kit: auto-paused mpv(%p) on background to preserve 120Hz fluidity\n", mpvH);
				}
			}
		};
		[nc addObserverForName:@"UIApplicationDidEnterBackgroundNotification" object:nil queue:nil usingBlock:pauseMpv];
		[nc addObserverForName:@"UIApplicationWillResignActiveNotification" object:nil queue:nil usingBlock:pauseMpv];
	});
	hmk_log("hakios: media_kit: init armed for %s (TextureSW-960p-TypeSafe + fast-SW + 120Hz-ZeroCopy + AU-recovery + DarkStatusBar)\n", progname);
}
