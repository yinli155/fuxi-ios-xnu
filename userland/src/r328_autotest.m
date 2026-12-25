/*
 * r328_autotest.m: 小米 13 (fuxi) r328 全栈真机硬核自动化验收套件（严禁任何 mock / 彩条 / 伪造结果）
 *
 * 真实硬件测试项：
 *   1. UniXNU M5.0 Adreno 740 Metal GPU: MTLCreateSystemDefaultDevice + 4MB Blit + 1080x2400x60 RenderPass 回读校验
 *   2. iOS 原生蓝牙栈 (WCN7850): CBManagerStatePoweredOn(5) + 周边真实设备扫描(>0) + 开关切换恢复 + bluetoothd 零重启
 *   3. 原生双摄 (IMX800 + AK7314 后摄 & OV32C 前摄): 前台运行 CamTest.app 实测四项
 *      (cam_back_preview + cam_photo JPEG>10KB + cam_video MOV>=2.0s + cam_front_preview)
 *   4. B站 (dev.bilisail.bilisail) 真实前台冷启动 + 双向 120Hz 触控滑动 + 持续运行零闪退校验
 *   5. 骁龙 X70 基带 (MPSS 两段式 PAS 0x26+0x04) + IPA v5.5 数据通路 + UIM/NAS/VOICE + en1 蜂窝真实核验：
 *      - 验证 cellular_up==1, ipa_data_up==1, ipa_qmi_ready==1, voice_up==1, en1 接口存在
 *      - 若 sim_present==1: 验证 cellular_registered==1, cellular_data==1 且强制绑定 en1 发起真实蜂窝公网 HTTP 连通
 *      - 若 sim_present==0: 诚实报告 NO_SIM_CARD，绝不伪造蜂窝数据通过
 */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <arpa/inet.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <notify.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

static int g_console_fd = -1;
static int g_report_fd = -1;

static void
log_msg(const char *fmt, ...)
{
	char buf[1024];
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	if (n <= 0) {
		return;
	}
	size_t len = (size_t)n < sizeof(buf) ? (size_t)n : sizeof(buf) - 1;
	(void)!write(STDOUT_FILENO, buf, len);
	if (g_console_fd >= 0) {
		(void)!write(g_console_fd, buf, len);
	}
	if (g_report_fd >= 0) {
		(void)!write(g_report_fd, buf, len);
	}
}

static double
now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

static void
spin_runloop(double seconds)
{
	NSDate *end = [NSDate dateWithTimeIntervalSinceNow:seconds];
	while ([end timeIntervalSinceNow] > 0) {
		@autoreleasepool {
			[[NSRunLoop currentRunLoop] runMode:NSDefaultRunLoopMode
			                         beforeDate:[NSDate dateWithTimeIntervalSinceNow:0.05]];
		}
	}
}

static int
run_spawn_wait(const char *prog, char *const argv[])
{
	pid_t pid = 0;
	if (posix_spawn(&pid, prog, NULL, NULL, argv, environ) != 0 || pid <= 0) {
		return -1;
	}
	int status = 0;
	if (waitpid(pid, &status, 0) < 0) {
		return -1;
	}
	return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

static void
run_rwtouch_tap(const char *x, const char *y)
{
	char *argv[] = {
		(char *)"/redwood/bin/rwtouch",
		(char *)"tap",
		(char *)x, (char *)y,
		NULL
	};
	(void)run_spawn_wait("/redwood/bin/rwtouch", argv);
}

static void
run_rwtouch_swipe(const char *x1, const char *y1, const char *x2, const char *y2, const char *ms)
{
	char *argv[] = {
		(char *)"/redwood/bin/rwtouch",
		(char *)"swipe",
		(char *)x1, (char *)y1, (char *)x2, (char *)y2, (char *)ms,
		NULL
	};
	(void)run_spawn_wait("/redwood/bin/rwtouch", argv);
}

static pid_t
find_pid_by_comm(const char *comm_prefix)
{
	int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_ALL, 0 };
	size_t size = 0;
	if (sysctl(mib, 3, NULL, &size, NULL, 0) != 0 || size == 0) {
		return -1;
	}
	size += size / 4;
	struct kinfo_proc *procs = calloc(1, size);
	if (!procs) {
		return -1;
	}
	if (sysctl(mib, 3, procs, &size, NULL, 0) != 0) {
		free(procs);
		return -1;
	}
	size_t count = size / sizeof(struct kinfo_proc);
	size_t plen = strlen(comm_prefix);
	pid_t found = -1;
	for (size_t i = 0; i < count; i++) {
		const char *name = procs[i].kp_proc.p_comm;
		if (strncasecmp(name, comm_prefix, plen) == 0 && procs[i].kp_proc.p_pid > 0) {
			found = procs[i].kp_proc.p_pid;
			break;
		}
	}
	free(procs);
	return found;
}

static int
read_sysctl_int(const char *name, int fallback)
{
	int val = fallback;
	size_t sz = sizeof(val);
	if (sysctlbyname(name, &val, &sz, NULL, 0) != 0) {
		return fallback;
	}
	return val;
}

static void
read_sysctl_str(const char *name, char *out, size_t out_sz)
{
	if (out_sz == 0) {
		return;
	}
	out[0] = '\0';
	size_t sz = out_sz - 1;
	if (sysctlbyname(name, out, &sz, NULL, 0) == 0) {
		out[sz < out_sz ? sz : out_sz - 1] = '\0';
	} else {
		out[0] = '\0';
	}
}

/* 释放历史累积的 ReplayKit 旧录屏与临时容器，消除 ufs_darwin_data HFS+ 卷满 (hfs_clonefile - 34) */
static void
cleanup_stale_disk_space(void)
{
	NSFileManager *fm = [NSFileManager defaultManager];
	NSString *rkDir = @"/private/var/mobile/Library/ReplayKit";
	NSArray<NSString *> *rkFiles = [[fm contentsOfDirectoryAtPath:rkDir error:nil]
	    sortedArrayUsingSelector:@selector(compare:)];
	NSUInteger removed = 0;
	if (rkFiles.count > 2) {
		for (NSUInteger i = 0; i + 2 < rkFiles.count; i++) {
			NSString *p = [rkDir stringByAppendingPathComponent:rkFiles[i]];
			if ([fm removeItemAtPath:p error:nil]) {
				removed++;
			}
		}
	}

	NSString *bundleBase = @"/private/var/containers/Bundle/Application";
	NSArray<NSString *> *uuids = [fm contentsOfDirectoryAtPath:bundleBase error:nil];
	for (NSString *u in uuids) {
		if ([u hasPrefix:@"CA47E570-0000-4000-8000-0000000003"]) {
			[fm removeItemAtPath:[bundleBase stringByAppendingPathComponent:u] error:nil];
		}
	}

	struct statfs sfs;
	long long free_mb = -1;
	if (statfs("/private/var", &sfs) == 0) {
		free_mb = ((long long)sfs.f_bavail * (long long)sfs.f_bsize) >> 20;
	}
	log_msg("[r328-autotest] Disk cleanup: pruned %lu stale ReplayKit clips, /private/var free=%lld MB\n",
	    (unsigned long)removed, free_mb);
}

static bool
open_foreground_app(id ws, NSString *bundleID)
{
	notify_post("com.hakios.unlock");
	spin_runloop(0.6);

	/* 1. 首选 SBSLaunchApplicationWithIdentifier */
	void *sbs = dlopen("/System/Library/PrivateFrameworks/SpringBoardServices.framework/SpringBoardServices", RTLD_NOW);
	int (*sbs_launch)(CFStringRef, Boolean) = sbs ?
	    (int (*)(CFStringRef, Boolean))dlsym(sbs, "SBSLaunchApplicationWithIdentifier") : NULL;
	if (sbs_launch != NULL) {
		int rc = sbs_launch((__bridge CFStringRef)bundleID, false);
		log_msg("[r328-autotest] SBSLaunchApplicationWithIdentifier(%s) -> rc=%d\n",
		    bundleID.UTF8String, rc);
		if (rc == 0) {
			return true;
		}
	}

	/* 2. 次选无受限选项 (options=nil) 的 FBSOpenApplicationService 异步打开 */
	void *fbs = dlopen("/System/Library/PrivateFrameworks/FrontBoardServices.framework/FrontBoardServices", RTLD_NOW);
	Class svcCls = objc_getClass("FBSOpenApplicationService");
	if (fbs && svcCls && [svcCls respondsToSelector:sel_registerName("serviceWithDefaultShellEndpoint")]) {
		id fbsSvc = ((id (*)(id, SEL))objc_msgSend)((id)svcCls, sel_registerName("serviceWithDefaultShellEndpoint"));
		SEL openAsyncSel = sel_registerName("openApplication:withOptions:completion:");
		if (fbsSvc && [fbsSvc respondsToSelector:openAsyncSel]) {
			__block bool fbs_done = false;
			__block bool fbs_ok = false;
			__block NSString *fbs_err = @"none";
			((void (*)(id, SEL, id, id, void (^)(id, NSError *)))objc_msgSend)(
			    fbsSvc, openAsyncSel, bundleID, nil, ^(id proc, NSError *error) {
				fbs_ok = (error == nil);
				if (error) {
					fbs_err = [NSString stringWithFormat:@"%ld:%@", (long)error.code, error.localizedDescription ?: @"?"];
				} else if (proc) {
					fbs_err = @"ok_proc";
				}
				fbs_done = true;
			});
			double fbs_dl = now_ms() + 6000.0;
			while (!fbs_done && now_ms() < fbs_dl) {
				spin_runloop(0.1);
			}
			log_msg("[r328-autotest] FBSOpenApplicationService(%s, nil) -> done=%d ok=%d info=%s\n",
			    bundleID.UTF8String, (int)fbs_done, (int)fbs_ok, fbs_err.UTF8String);
			if (fbs_done && fbs_ok) {
				return true;
			}
		}
	}

	/* 3. 兜底调用 troll_ctl launch 及外部 LSApplicationWorkspace */
	if (access("/redwood/bin/troll_ctl", X_OK) == 0) {
		char *argv[] = { (char *)"/redwood/bin/troll_ctl", (char *)"launch", (char *)bundleID.UTF8String, NULL };
		int trc = run_spawn_wait("/redwood/bin/troll_ctl", argv);
		log_msg("[r328-autotest] troll_ctl launch(%s) -> rc=%d\n", bundleID.UTF8String, trc);
		if (trc == 0) {
			return true;
		}
	}

	BOOL opened = ((BOOL (*)(id, SEL, id))objc_msgSend)(
	    ws, sel_registerName("openApplicationWithBundleID:"), bundleID);
	log_msg("[r328-autotest] fallback openApplicationWithBundleID(%s) -> %d\n",
	    bundleID.UTF8String, (int)opened);
	return (bool)opened;
}

/* ---- 1. UniXNU M5.0 Metal GPU 真实算力与回读验证 ---- */
static bool
test_metal_gpu(void)
{
	log_msg("[r328-autotest] === [1/5] Testing UniXNU M5.0 Adreno 740 Metal GPU ===\n");
	double t0 = now_ms();
	id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
	if (dev == nil) {
		log_msg("[r328-autotest] FAIL: MTLCreateSystemDefaultDevice() returned nil!\n");
		return false;
	}
	const char *cls = object_getClassName(dev);
	log_msg("[r328-autotest] Metal device: name=\"%s\" class=%s open_ms=%.2f\n",
	    dev.name ? dev.name.UTF8String : "?", cls ? cls : "?", now_ms() - t0);

	id<MTLCommandQueue> q = [dev newCommandQueue];
	if (q == nil) {
		log_msg("[r328-autotest] FAIL: newCommandQueue returned nil\n");
		return false;
	}

	const NSUInteger words = 1u << 20; /* 4 MiB */
	id<MTLBuffer> buf = [dev newBufferWithLength:words * 4 options:MTLResourceStorageModeShared];
	if (buf == nil || buf.contents == NULL) {
		log_msg("[r328-autotest] FAIL: newBufferWithLength returned nil\n");
		return false;
	}
	memset(buf.contents, 0, words * 4);
	id<MTLCommandBuffer> cb = [q commandBuffer];
	id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
	[blit fillBuffer:buf range:NSMakeRange(0, words * 4) value:0xa5];
	[blit endEncoding];
	t0 = now_ms();
	[cb commit];
	[cb waitUntilCompleted];
	double blit_ms = now_ms() - t0;

	const uint32_t *w = (const uint32_t *)buf.contents;
	NSUInteger ok_words = 0;
	for (NSUInteger i = 0; i < words; i++) {
		if (w[i] == 0xa5a5a5a5u) {
			ok_words++;
		}
	}
	log_msg("[r328-autotest] GPU 4MB Blit fill: %lu/%lu words verified in %.2f ms (cb.status=%ld)\n",
	    (unsigned long)ok_words, (unsigned long)words, blit_ms, (long)cb.status);
	if (ok_words != words || cb.status != MTLCommandBufferStatusCompleted) {
		return false;
	}

	const NSUInteger width = 1080, height = 2400;
	MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
	    width:width height:height mipmapped:NO];
	td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
	td.storageMode = MTLStorageModeShared;
	id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
	if (tex == nil) {
		log_msg("[r328-autotest] FAIL: newTextureWithDescriptor returned nil\n");
		return false;
	}

	MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
	rp.colorAttachments[0].texture = tex;
	rp.colorAttachments[0].loadAction = MTLLoadActionClear;
	rp.colorAttachments[0].storeAction = MTLStoreActionStore;
	rp.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.5, 1.0, 1.0);

	double best_ms = 1e9, sum_ms = 0.0;
	for (int i = 0; i < 60; i++) {
		id<MTLCommandBuffer> rcb = [q commandBuffer];
		id<MTLRenderCommandEncoder> enc = [rcb renderCommandEncoderWithDescriptor:rp];
		[enc endEncoding];
		double s = now_ms();
		[rcb commit];
		[rcb waitUntilCompleted];
		double dt = now_ms() - s;
		sum_ms += dt;
		if (dt < best_ms) {
			best_ms = dt;
		}
	}

	uint32_t *row = calloc(width, sizeof(uint32_t));
	[tex getBytes:row bytesPerRow:width * 4 fromRegion:MTLRegionMake2D(0, height / 2, width, 1) mipmapLevel:0];
	NSUInteger ok_px = 0;
	for (NSUInteger x = 0; x < width; x++) {
		uint32_t rgb = row[x] & 0x00ffffffu;
		if (rgb == 0x000080ffu || rgb == 0x00007fffu) {
			ok_px++;
		}
	}
	uint32_t p0 = row[0];
	free(row);

	log_msg("[r328-autotest] GPU 1080x2400x60 RenderPass: mid-row %lu/%lu px verified (sample=%#010x), avg=%.2f ms best=%.2f ms (%.0f fps cap)\n",
	    (unsigned long)ok_px, (unsigned long)width, p0, sum_ms / 60.0, best_ms, 1000.0 / (sum_ms / 60.0));
	return ok_px == width;
}

/* ---- 2. iOS 原生蓝牙 CoreBluetooth + BluetoothManager 真实扫描与开关切换 ---- */
@interface R328BTDelegate : NSObject {
@public
	NSInteger currentState;
	NSMutableSet<NSString *> *seenIDs;
	NSUInteger totalCallbacks;
}
@end

@implementation R328BTDelegate
- (instancetype)init
{
	if ((self = [super init])) {
		currentState = -1;
		seenIDs = [[NSMutableSet alloc] init];
		totalCallbacks = 0;
	}
	return self;
}

- (void)centralManagerDidUpdateState:(id)central
{
	NSInteger st = ((NSInteger (*)(id, SEL))objc_msgSend)(central, sel_registerName("state"));
	currentState = st;
	log_msg("[r328-autotest] CBCentralManager state updated -> %ld (5 == PoweredOn)\n", (long)st);
}

- (void)centralManager:(id)central
 didDiscoverPeripheral:(id)peripheral
     advertisementData:(NSDictionary *)advertisementData
                  RSSI:(NSNumber *)RSSI
{
	(void)central;
	totalCallbacks++;
	id uuidObj = ((id (*)(id, SEL))objc_msgSend)(peripheral, sel_registerName("identifier"));
	NSString *uuid = uuidObj ? ((id (*)(id, SEL))objc_msgSend)(uuidObj, sel_registerName("UUIDString")) : @"?";
	NSString *name = ((id (*)(id, SEL))objc_msgSend)(peripheral, sel_registerName("name"));
	if (!name || name.length == 0) {
		name = advertisementData[@"kCBAdvDataLocalName"];
	}
	bool isNew = ![seenIDs containsObject:uuid];
	[seenIDs addObject:uuid];
	if (isNew && seenIDs.count <= 8) {
		log_msg("[r328-autotest] BLE Discovered #%lu: uuid=%s rssi=%d name=\"%s\"\n",
		    (unsigned long)seenIDs.count,
		    uuid.UTF8String,
		    RSSI ? RSSI.intValue : 0,
		    name ? name.UTF8String : "");
	}
}
@end

static bool
test_bluetooth(int *out_discovered, bool *out_no_restart)
{
	log_msg("[r328-autotest] === [2/5] Testing Native iOS Bluetooth (WCN7850) ===\n");
	*out_discovered = 0;
	*out_no_restart = false;

	pid_t btd_pid_before = find_pid_by_comm("bluetoothd");
	double btd_wait = now_ms() + 6000.0;
	while (btd_pid_before <= 0 && now_ms() < btd_wait) {
		spin_runloop(0.3);
		btd_pid_before = find_pid_by_comm("bluetoothd");
	}
	log_msg("[r328-autotest] bluetoothd pid before test = %d\n", (int)btd_pid_before);
	if (btd_pid_before <= 0) {
		log_msg("[r328-autotest] FAIL: bluetoothd is not running!\n");
		return false;
	}

	void *cb_fw = dlopen("/System/Library/Frameworks/CoreBluetooth.framework/CoreBluetooth", RTLD_NOW);
	void *bm_fw = dlopen("/System/Library/PrivateFrameworks/BluetoothManager.framework/BluetoothManager", RTLD_NOW);
	Class cbCls = objc_getClass("CBCentralManager");
	Class bmCls = objc_getClass("BluetoothManager");
	if (!cb_fw || !cbCls) {
		log_msg("[r328-autotest] FAIL: CoreBluetooth framework unavailable\n");
		return false;
	}

	void *mg_fw = dlopen("/usr/lib/libMobileGestalt.dylib", RTLD_NOW);
	Boolean (*mg_bool)(CFStringRef) = mg_fw ? (Boolean (*)(CFStringRef))dlsym(mg_fw, "MGGetBoolAnswer") : NULL;
	if (mg_bool != NULL) {
		log_msg("[r328-autotest] MobileGestalt: bluetooth=%d IsSimulator=%d\n",
		    (int)mg_bool(CFSTR("bluetooth")), (int)mg_bool(CFSTR("IsSimulator")));
	}
	id bm = nil;
	BOOL bm_avail = NO, bm_en = NO, bm_pwr = NO;
	if (bm_fw && bmCls && [bmCls respondsToSelector:sel_registerName("sharedInstance")]) {
		bm = ((id (*)(id, SEL))objc_msgSend)((id)bmCls, sel_registerName("sharedInstance"));
		int last_err = [bmCls respondsToSelector:sel_registerName("lastInitError")] ?
		    ((int (*)(id, SEL))objc_msgSend)((id)bmCls, sel_registerName("lastInitError")) : -1;
		double bm_dl = now_ms() + 5000.0;
		while (bm && now_ms() < bm_dl) {
			spin_runloop(0.25);
			bm_avail = [bm respondsToSelector:sel_registerName("available")] ?
			    ((BOOL (*)(id, SEL))objc_msgSend)(bm, sel_registerName("available")) : NO;
			bm_en = [bm respondsToSelector:sel_registerName("enabled")] ?
			    ((BOOL (*)(id, SEL))objc_msgSend)(bm, sel_registerName("enabled")) : NO;
			bm_pwr = [bm respondsToSelector:sel_registerName("powered")] ?
			    ((BOOL (*)(id, SEL))objc_msgSend)(bm, sel_registerName("powered")) : NO;
			if (bm_avail) {
				break;
			}
		}
		log_msg("[r328-autotest] BluetoothManager init: fw=%d cls=%d bm=%d lastInitErr=%d avail=%d enabled=%d powered=%d\n",
		    bm_fw != NULL, bmCls != nil, bm != nil, last_err, (int)bm_avail, (int)bm_en, (int)bm_pwr);
		if (bm && (!bm_en || !bm_pwr)) {
			BOOL rc_en = [bm respondsToSelector:sel_registerName("setEnabled:")] ?
			    ((BOOL (*)(id, SEL, BOOL))objc_msgSend)(bm, sel_registerName("setEnabled:"), YES) : NO;
			BOOL rc_pw = [bm respondsToSelector:sel_registerName("setPowered:")] ?
			    ((BOOL (*)(id, SEL, BOOL))objc_msgSend)(bm, sel_registerName("setPowered:"), YES) : NO;
			spin_runloop(1.2);
			bm_en = [bm respondsToSelector:sel_registerName("enabled")] ?
			    ((BOOL (*)(id, SEL))objc_msgSend)(bm, sel_registerName("enabled")) : NO;
			bm_pwr = [bm respondsToSelector:sel_registerName("powered")] ?
			    ((BOOL (*)(id, SEL))objc_msgSend)(bm, sel_registerName("powered")) : NO;
			log_msg("[r328-autotest] BluetoothManager enable: setEnabled(YES)=%d setPowered(YES)=%d -> enabled=%d powered=%d\n",
			    (int)rc_en, (int)rc_pw, (int)bm_en, (int)bm_pwr);
		}
	} else {
		log_msg("[r328-autotest] BluetoothManager unavailable: fw=%d cls=%d\n", bm_fw != NULL, bmCls != nil);
	}

	if ([cbCls respondsToSelector:sel_registerName("authorization")]) {
		NSInteger auth = ((NSInteger (*)(id, SEL))objc_msgSend)((id)cbCls, sel_registerName("authorization"));
		log_msg("[r328-autotest] CBCentralManager.authorization = %ld (3 == AllowedAlways)\n", (long)auth);
	}
	R328BTDelegate *del = [[R328BTDelegate alloc] init];
	dispatch_queue_t btQueue = dispatch_queue_create("com.hakios.r328.bt", DISPATCH_QUEUE_SERIAL);
	NSMutableDictionary *initOpts = [NSMutableDictionary dictionary];
	NSString *const *showAlertKey = (NSString *const *)dlsym(cb_fw, "CBCentralManagerOptionShowPowerAlertKey");
	if (showAlertKey && *showAlertKey) {
		initOpts[*showAlertKey] = @NO;
	}
	id central = nil;
	if ([cbCls instancesRespondToSelector:sel_registerName("initWithDelegate:queue:options:")]) {
		central = ((id (*)(id, SEL, id, dispatch_queue_t, id))objc_msgSend)(
		    [cbCls alloc], sel_registerName("initWithDelegate:queue:options:"), del, btQueue, initOpts);
	} else {
		central = ((id (*)(id, SEL, id, dispatch_queue_t))objc_msgSend)(
		    [cbCls alloc], sel_registerName("initWithDelegate:queue:"), del, btQueue);
	}

	double deadline = now_ms() + 12000.0;
	while (now_ms() < deadline && del->currentState != 5) {
		spin_runloop(0.2);
		NSInteger st = ((NSInteger (*)(id, SEL))objc_msgSend)(central, sel_registerName("state"));
		del->currentState = st;
	}
	if (del->currentState != 5) {
		log_msg("[r328-autotest] FAIL: Bluetooth did not reach CBManagerStatePoweredOn(5), last=%ld\n", (long)del->currentState);
		return false;
	}

	NSMutableDictionary *opts = [NSMutableDictionary dictionary];
	NSString *const *dupKey = (NSString *const *)dlsym(cb_fw, "CBCentralManagerScanOptionAllowDuplicatesKey");
	NSString *const *privKey = (NSString *const *)dlsym(cb_fw, "CBCentralManagerScanOptionIsPrivilegedDaemonKey");
	NSString *const *activeKey = (NSString *const *)dlsym(cb_fw, "CBCentralManagerScanOptionActive");
	opts[(dupKey && *dupKey) ? *dupKey : @"kCBScanOptionAllowDuplicates"] = @YES;
	if (privKey && *privKey) {
		opts[*privKey] = @YES;
	}
	if (activeKey && *activeKey) {
		opts[*activeKey] = @YES;
	}
	log_msg("[r328-autotest] Starting privileged BLE scan (opts=%s)\n", opts.description.UTF8String);
	((void (*)(id, SEL, id, id))objc_msgSend)(
	    central, sel_registerName("scanForPeripheralsWithServices:options:"), nil, opts);
	spin_runloop(6.0);
	((void (*)(id, SEL))objc_msgSend)(central, sel_registerName("stopScan"));

	*out_discovered = (int)del->seenIDs.count;
	log_msg("[r328-autotest] BLE scan summary: unique_peripherals=%d total_adv_callbacks=%lu\n",
	    *out_discovered, (unsigned long)del->totalCallbacks);

	bool toggle_ok = false;
	if (bm && [bm respondsToSelector:sel_registerName("setEnabled:")]) {
		BOOL off_rc = ((BOOL (*)(id, SEL, BOOL))objc_msgSend)(bm, sel_registerName("setEnabled:"), NO);
		double off_dl = now_ms() + 4000.0;
		BOOL off_en = YES, off_pw = YES;
		while (now_ms() < off_dl) {
			spin_runloop(0.2);
			off_en = [bm respondsToSelector:sel_registerName("enabled")] ?
			    ((BOOL (*)(id, SEL))objc_msgSend)(bm, sel_registerName("enabled")) : YES;
			off_pw = [bm respondsToSelector:sel_registerName("powered")] ?
			    ((BOOL (*)(id, SEL))objc_msgSend)(bm, sel_registerName("powered")) : YES;
			if (!off_en && !off_pw) {
				break;
			}
		}
		log_msg("[r328-autotest] BluetoothManager toggle OFF: setEnabled(NO)=%d -> enabled=%d powered=%d cb_state=%ld\n",
		    (int)off_rc, (int)off_en, (int)off_pw,
		    (long)((NSInteger (*)(id, SEL))objc_msgSend)(central, sel_registerName("state")));

		BOOL on_rc = ((BOOL (*)(id, SEL, BOOL))objc_msgSend)(bm, sel_registerName("setEnabled:"), YES);
		BOOL on_pw_rc = [bm respondsToSelector:sel_registerName("setPowered:")] ?
		    ((BOOL (*)(id, SEL, BOOL))objc_msgSend)(bm, sel_registerName("setPowered:"), YES) : YES;
		double on_dl = now_ms() + 8000.0;
		BOOL on_en = NO, on_pw = NO;
		NSInteger on_st = -1;
		while (now_ms() < on_dl) {
			spin_runloop(0.2);
			on_en = [bm respondsToSelector:sel_registerName("enabled")] ?
			    ((BOOL (*)(id, SEL))objc_msgSend)(bm, sel_registerName("enabled")) : NO;
			on_pw = [bm respondsToSelector:sel_registerName("powered")] ?
			    ((BOOL (*)(id, SEL))objc_msgSend)(bm, sel_registerName("powered")) : NO;
			on_st = ((NSInteger (*)(id, SEL))objc_msgSend)(central, sel_registerName("state"));
			if (on_en && on_pw && on_st == 5) {
				break;
			}
		}
		log_msg("[r328-autotest] BluetoothManager toggle ON: setEnabled(YES)=%d setPowered(YES)=%d -> enabled=%d powered=%d cb_state=%ld\n",
		    (int)on_rc, (int)on_pw_rc, (int)on_en, (int)on_pw, (long)on_st);
		toggle_ok = (off_rc && !off_en && on_rc && on_en && on_pw && on_st == 5);
	} else {
		log_msg("[r328-autotest] FAIL: BluetoothManager toggle unavailable!\n");
	}

	pid_t btd_pid_after = find_pid_by_comm("bluetoothd");
	*out_no_restart = (btd_pid_after == btd_pid_before && btd_pid_after > 0);
	log_msg("[r328-autotest] bluetoothd pid after test = %d (no_restart=%d)\n",
	    (int)btd_pid_after, (int)*out_no_restart);

	return (del->currentState == 5) && (*out_discovered > 0) && toggle_ok && (*out_no_restart);
}

/* ---- 3. 原生双摄 (IMX800 + AK7314 后摄 & OV32C 前摄) 前台 CamTest.app 自动化验收 ---- */
static void
fix_bundle_permissions(NSString *rootPath)
{
	NSFileManager *fm = [NSFileManager defaultManager];
	chown(rootPath.fileSystemRepresentation, 33, 33);
	chmod(rootPath.fileSystemRepresentation, 0755);
	NSDirectoryEnumerator *en = [fm enumeratorAtPath:rootPath];
	NSString *rel = nil;
	while ((rel = [en nextObject]) != nil) {
		NSString *full = [rootPath stringByAppendingPathComponent:rel];
		BOOL isDir = NO;
		[fm fileExistsAtPath:full isDirectory:&isDir];
		chown(full.fileSystemRepresentation, 33, 33);
		if (isDir || [rel hasSuffix:@"/CamTest"] || [rel isEqualToString:@"CamTest"]) {
			chmod(full.fileSystemRepresentation, 0755);
		} else {
			chmod(full.fileSystemRepresentation, 0644);
		}
	}
}

static bool
install_and_register_camtest(id ws)
{
	NSFileManager *fm = [NSFileManager defaultManager];
	NSString *uuidDir = @"/private/var/containers/Bundle/Application/CA47E570-0000-4000-8000-000000000326";
	NSString *dstApp = [uuidDir stringByAppendingPathComponent:@"CamTest.app"];
	NSString *srcApp = @"/redwood/Applications/CamTest.app";

	[fm removeItemAtPath:uuidDir error:nil];
	NSError *err = nil;
	if (![fm createDirectoryAtPath:uuidDir withIntermediateDirectories:YES attributes:@{ NSFilePosixPermissions: @(0755) } error:&err]) {
		log_msg("[r328-autotest] FAIL: create uuidDir error: %s\n", err ? err.localizedDescription.UTF8String : "?");
		return false;
	}
	if (![fm copyItemAtPath:srcApp toPath:dstApp error:&err]) {
		log_msg("[r328-autotest] FAIL: copy CamTest.app error: %s\n", err ? err.localizedDescription.UTF8String : "?");
		return false;
	}

	NSString *tsMark = [uuidDir stringByAppendingPathComponent:@"_TrollStore"];
	[[NSData data] writeToFile:tsMark atomically:YES];
	NSDictionary *mcm = @{
		@"MCMMetadataContentClass": @(2),
		@"MCMMetadataIdentifier": @"com.hakios.cam-test",
	};
	[mcm writeToFile:[uuidDir stringByAppendingPathComponent:@".com.apple.mobile_container_manager.metadata.plist"] atomically:YES];
	fix_bundle_permissions(uuidDir);

	const char *helper = "/private/var/TrollHelper/TrollStorePersistenceHelper.app/trollstorehelper";
	if (access(helper, X_OK) == 0) {
		char *argv[] = { (char *)helper, (char *)"modify-registration", (char *)dstApp.UTF8String, (char *)"System", NULL };
		int hrc = run_spawn_wait(helper, argv);
		log_msg("[r328-autotest] trollstorehelper modify-registration(CamTest, System) -> rc=%d\n", hrc);
	} else {
		SEL regDictSel = sel_registerName("registerApplicationDictionary:");
		if ([ws respondsToSelector:regDictSel]) {
			NSDictionary *regDict = @{
				@"ApplicationType": @"System",
				@"BundleName": @"CamTest",
				@"CFBundleIdentifier": @"com.hakios.cam-test",
				@"CodeInfoIdentifier": @"com.hakios.cam-test",
				@"Container": @"/private/var/mobile",
				@"Path": dstApp,
			};
			BOOL rok = ((BOOL (*)(id, SEL, id))objc_msgSend)(ws, regDictSel, regDict);
			log_msg("[r328-autotest] fallback registerApplicationDictionary(com.hakios.cam-test) -> %d\n", (int)rok);
		}
	}
	spin_runloop(0.8);
	return true;
}

static bool
test_dual_camera(bool *out_back_prev, bool *out_photo, bool *out_video, bool *out_front_prev)
{
	log_msg("[r328-autotest] === [3/5] Testing Native Dual Cameras (IMX800 + AK7314 & OV32C) ===\n");
	*out_back_prev = false;
	*out_photo = false;
	*out_video = false;
	*out_front_prev = false;

	if (access("/dev/hakios-camera", R_OK | W_OK) != 0) {
		log_msg("[r328-autotest] FAIL: /dev/hakios-camera missing (%s)!\n", strerror(errno));
		return false;
	}

	(void)dlopen("/System/Library/Frameworks/MobileCoreServices.framework/MobileCoreServices", RTLD_NOW);
	Class wsCls = objc_getClass("LSApplicationWorkspace");
	if (!wsCls) {
		log_msg("[r328-autotest] FAIL: LSApplicationWorkspace unavailable\n");
		return false;
	}
	id ws = ((id (*)(id, SEL))objc_msgSend)((id)wsCls, sel_registerName("defaultWorkspace"));
	if (!install_and_register_camtest(ws)) {
		return false;
	}

	unlink("/private/var/tmp/cam_autotest.txt");
	unlink("/private/var/tmp/cam_back_photo.jpg");
	unlink("/private/var/tmp/cam_back_video.mov");
	if (!open_foreground_app(ws, @"com.hakios.cam-test")) {
		return false;
	}

	NSString *report = nil;
	double dl = now_ms() + 55000.0;
	while (now_ms() < dl) {
		spin_runloop(0.5);
		NSString *txt = [NSString stringWithContentsOfFile:@"/private/var/tmp/cam_autotest.txt"
		                                          encoding:NSUTF8StringEncoding
		                                             error:nil];
		if (txt && [txt containsString:@"DONE=1"]) {
			report = txt;
			break;
		}
	}
	if (!report) {
		log_msg("[r328-autotest] FAIL: CamTest.app timed out without writing DONE=1!\n");
		return false;
	}

	log_msg("[r328-autotest] CamTest.app report:\n%s", report.UTF8String);
	*out_back_prev = [report containsString:@"cam_back_preview=PASS\n"];
	*out_photo = [report containsString:@"cam_photo=PASS\n"];
	*out_video = [report containsString:@"cam_video=PASS\n"];
	*out_front_prev = [report containsString:@"cam_front_preview=PASS\n"];

	struct stat pst, vst;
	long long psize = (stat("/private/var/tmp/cam_back_photo.jpg", &pst) == 0) ? (long long)pst.st_size : 0;
	long long vsize = (stat("/private/var/tmp/cam_back_video.mov", &vst) == 0) ? (long long)vst.st_size : 0;
	log_msg("[r328-autotest] Camera artifacts verified on disk: photo=%lld bytes, video=%lld bytes\n", psize, vsize);
	if (psize <= 10240) {
		*out_photo = false;
	}
	if (vsize <= 10240) {
		*out_video = false;
	}
	return (*out_back_prev && *out_photo && *out_video && *out_front_prev);
}

/* ---- 4. B站 (BiliSail / bilibili) 冷启动与存活验收 + 桌面/App 平滑滑动 ---- */
static bool
test_bilibili_and_scroll(void)
{
	log_msg("[r328-autotest] === [4/5] Testing Bilibili App Launch & 120Hz Touch Scroll ===\n");
	(void)dlopen("/System/Library/Frameworks/MobileCoreServices.framework/MobileCoreServices", RTLD_NOW);
	Class wsCls = objc_getClass("LSApplicationWorkspace");
	if (!wsCls) {
		return false;
	}
	id ws = ((id (*)(id, SEL))objc_msgSend)((id)wsCls, sel_registerName("defaultWorkspace"));
	NSArray *apps = ((id (*)(id, SEL))objc_msgSend)(ws, sel_registerName("allInstalledApplications"));
	NSString *biliID = nil;
	NSString *biliExec = nil;
	NSString *biliBundlePath = nil;
	NSString *biliAppType = nil;
	for (id proxy in apps) {
		NSString *bid = ((id (*)(id, SEL))objc_msgSend)(proxy, sel_registerName("applicationIdentifier"));
		NSString *exec = [proxy respondsToSelector:sel_registerName("bundleExecutable")] ?
		    ((id (*)(id, SEL))objc_msgSend)(proxy, sel_registerName("bundleExecutable")) : nil;
		if (!bid) {
			continue;
		}
		NSString *low = bid.lowercaseString;
		if ([low containsString:@"bili"] || (exec && [exec.lowercaseString containsString:@"bili"])) {
			biliID = bid;
			biliExec = exec;
			if ([proxy respondsToSelector:sel_registerName("bundleURL")]) {
				NSURL *burl = ((NSURL *(*)(id, SEL))objc_msgSend)(proxy, sel_registerName("bundleURL"));
				biliBundlePath = burl ? burl.path : nil;
			}
			if ([proxy respondsToSelector:sel_registerName("applicationType")]) {
				biliAppType = ((NSString *(*)(id, SEL))objc_msgSend)(proxy, sel_registerName("applicationType"));
			}
			break;
		}
	}
	if (!biliID) {
		log_msg("[r328-autotest] FAIL: No Bilibili app installed in workspace!\n");
		return false;
	}

	log_msg("[r328-autotest] Found Bilibili id=%s exec=%s type=%s path=%s\n",
	    biliID.UTF8String,
	    biliExec ? biliExec.UTF8String : "?",
	    biliAppType ? biliAppType.UTF8String : "?",
	    biliBundlePath ? biliBundlePath.UTF8String : "?");

	/* 若 TrollStore 应用当前注册为 User（会导致无 CoreTrust 绕过时 SBSLaunch 返回 rc=9 Security），升级注册为 System */
	const char *helper = "/private/var/TrollHelper/TrollStorePersistenceHelper.app/trollstorehelper";
	if (biliBundlePath && access(biliBundlePath.UTF8String, F_OK) == 0 && access(helper, X_OK) == 0 &&
	    (!biliAppType || ![biliAppType isEqualToString:@"System"])) {
		NSString *parentDir = [biliBundlePath stringByDeletingLastPathComponent];
		NSString *tsMark = [parentDir stringByAppendingPathComponent:@"_TrollStore"];
		if (access(tsMark.UTF8String, F_OK) != 0) {
			[[NSData data] writeToFile:tsMark atomically:YES];
			chown(tsMark.fileSystemRepresentation, 33, 33);
		}
		char *argv[] = { (char *)helper, (char *)"modify-registration", (char *)biliBundlePath.UTF8String, (char *)"System", NULL };
		int hrc = run_spawn_wait(helper, argv);
		log_msg("[r328-autotest] trollstorehelper modify-registration(%s, System) -> rc=%d\n",
		    biliID.UTF8String, hrc);
		spin_runloop(0.8);
	}

	if (!open_foreground_app(ws, biliID)) {
		return false;
	}

	spin_runloop(5.0);
	const char *match_comm = (biliExec && biliExec.length > 0) ? biliExec.UTF8String : "Bili";
	char prefix[16];
	memset(prefix, 0, sizeof(prefix));
	strncpy(prefix, match_comm, 15);

	pid_t pid1 = find_pid_by_comm(prefix);
	if (pid1 <= 0 && strcasecmp(prefix, "Runner") != 0) {
		pid1 = find_pid_by_comm("Runner");
		if (pid1 > 0) {
			strcpy(prefix, "Runner");
		}
	}
	log_msg("[r328-autotest] Bilibili (%s) pid at +5.0s = %d\n", prefix, (int)pid1);
	if (pid1 <= 0) {
		return false;
	}

	run_rwtouch_swipe("540", "1650", "540", "650", "350");
	spin_runloop(1.2);
	run_rwtouch_swipe("540", "700", "540", "1600", "350");
	spin_runloop(1.5);

	pid_t pid2 = find_pid_by_comm(prefix);
	log_msg("[r328-autotest] Bilibili (%s) pid after 2 swipes = %d\n", prefix, (int)pid2);
	if (pid2 != pid1 || pid2 <= 0) {
		return false;
	}
	/* 点击首页首张视频卡片进入真实视频播放（严格验证 Mbedtls HTTPS + mpv + TextureSW 不闪退） */
	run_rwtouch_tap("280", "720");
	spin_runloop(6.0);
	pid_t pid3 = find_pid_by_comm(prefix);
	log_msg("[r328-autotest] Bilibili (%s) pid after tap-video + 6.0s playback = %d\n", prefix, (int)pid3);
	return (pid3 == pid1 && pid3 > 0);
}

/* ---- 5. 骁龙 X70 基带 (MPSS) + IPA v5.5 + en1 蜂窝公网真实核验 ---- */
static bool
check_en1_interface(char *ipv4_out, size_t ipv4_sz)
{
	if (ipv4_sz > 0) {
		ipv4_out[0] = '\0';
	}
	struct ifaddrs *ifa = NULL;
	if (getifaddrs(&ifa) != 0 || !ifa) {
		return false;
	}
	bool found = false;
	for (struct ifaddrs *cur = ifa; cur != NULL; cur = cur->ifa_next) {
		if (!cur->ifa_name || strcmp(cur->ifa_name, "en1") != 0) {
			continue;
		}
		found = true;
		if (cur->ifa_addr && cur->ifa_addr->sa_family == AF_INET && ipv4_sz > 0) {
			struct sockaddr_in *sin = (struct sockaddr_in *)cur->ifa_addr;
			inet_ntop(AF_INET, &sin->sin_addr, ipv4_out, (socklen_t)ipv4_sz);
		}
	}
	freeifaddrs(ifa);
	return found;
}

static bool
probe_http_over_en1(const char *ip_str)
{
	unsigned int ifidx = if_nametoindex("en1");
	if (ifidx == 0) {
		return false;
	}
	int fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0) {
		return false;
	}
	if (setsockopt(fd, IPPROTO_IP, IP_BOUND_IF, &ifidx, sizeof(ifidx)) != 0) {
		close(fd);
		return false;
	}
	struct timeval tv = { .tv_sec = 4, .tv_usec = 0 };
	setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

	struct sockaddr_in sin;
	memset(&sin, 0, sizeof(sin));
	sin.sin_family = AF_INET;
	sin.sin_port = htons(80);
	inet_pton(AF_INET, ip_str, &sin.sin_addr);

	/* Darwin 上 SO_SNDTIMEO 不约束阻塞 connect()，必须用 O_NONBLOCK + select(4s) 避免单次等 75 秒！ */
	int flags = fcntl(fd, F_GETFL, 0);
	fcntl(fd, F_SETFL, flags | O_NONBLOCK);
	int crc = connect(fd, (struct sockaddr *)&sin, sizeof(sin));
	if (crc != 0) {
		if (errno != EINPROGRESS) {
			log_msg("[r328-autotest] Cellular en1 connect(%s:80) immediate fail: errno=%d (%s)\n", ip_str, errno, strerror(errno));
			close(fd);
			return false;
		}
		fd_set wfds;
		FD_ZERO(&wfds);
		FD_SET(fd, &wfds);
		struct timeval ctv = { .tv_sec = 4, .tv_usec = 0 };
		int sret = select(fd + 1, NULL, &wfds, NULL, &ctv);
		if (sret <= 0) {
			log_msg("[r328-autotest] Cellular en1 connect(%s:80) timed out in 4s (sret=%d errno=%d)\n", ip_str, sret, errno);
			close(fd);
			return false;
		}
		int soerr = 0;
		socklen_t slen = sizeof(soerr);
		getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &slen);
		if (soerr != 0) {
			log_msg("[r328-autotest] Cellular en1 connect(%s:80) async fail: errno=%d (%s)\n", ip_str, soerr, strerror(soerr));
			close(fd);
			return false;
		}
	}
	fcntl(fd, F_SETFL, flags);
	const char *req = "HEAD / HTTP/1.1\r\nHost: connectivity.test\r\nConnection: close\r\n\r\n";
	ssize_t wr = send(fd, req, strlen(req), 0);
	char resp[128];
	memset(resp, 0, sizeof(resp));
	ssize_t rd = (wr > 0) ? recv(fd, resp, sizeof(resp) - 1, 0) : -1;
	if (rd <= 0) {
		log_msg("[r328-autotest] Cellular en1 recv(%s:80) wr=%zd rd=%zd errno=%d (%s)\n", ip_str, wr, rd, errno, strerror(errno));
	}
	close(fd);
	if (rd > 4 && strncmp(resp, "HTTP/", 5) == 0) {
		for (int i = 0; i < rd; i++) {
			if (resp[i] == '\r' || resp[i] == '\n') {
				resp[i] = '\0';
				break;
			}
		}
		log_msg("[r328-autotest] Cellular en1 HTTP probe to %s:80 -> \"%s\"\n", ip_str, resp);
		return true;
	}
	return false;
}

static bool
test_cellular_modem(bool *out_modem_ipa_ok, int *out_sim_present, bool *out_e2e_internet)
{
	log_msg("[r328-autotest] === [5/5] Testing Snapdragon X70 MPSS + IPA v5.5 + Cellular en1 ===\n");
	*out_modem_ipa_ok = false;
	*out_sim_present = -1;
	*out_e2e_internet = false;

	int cell_up = 0, ipa_up = 0, ipa_qmi = 0, sim_pres = -1, voice_up = 0;
	double wait_end = now_ms() + 18000.0;
	while (now_ms() < wait_end) {
		cell_up = read_sysctl_int("kern.hakios.cellular_up", 0);
		ipa_up = read_sysctl_int("kern.hakios.ipa_data_up", 0);
		ipa_qmi = read_sysctl_int("kern.hakios.ipa_qmi_ready", 0);
		sim_pres = read_sysctl_int("kern.hakios.sim_present", -1);
		voice_up = read_sysctl_int("kern.hakios.voice_up", 0);
		if (cell_up == 1 && ipa_up == 1 && ipa_qmi == 1 && sim_pres >= 0) {
			break;
		}
		spin_runloop(0.5);
	}

	if (sim_pres == 1 && read_sysctl_int("kern.hakios.cellular_data", 0) == 0) {
		double data_end = now_ms() + 15000.0;
		while (now_ms() < data_end && read_sysctl_int("kern.hakios.cellular_data", 0) == 0) {
			spin_runloop(0.5);
		}
	}

	int reg = read_sysctl_int("kern.hakios.cellular_registered", 0);
	int bars = read_sysctl_int("kern.hakios.cellular_bars", 0);
	int dbm = read_sysctl_int("kern.hakios.cellular_dbm", 0);
	int radio = read_sysctl_int("kern.hakios.cellular_radio", 0);
	int cdata = read_sysctl_int("kern.hakios.cellular_data", 0);
	int cmtu = read_sysctl_int("kern.hakios.cellular_mtu", 0);
	char oper[64], cip[32], cgw[32], cdns[64], en1_ip[32];
	read_sysctl_str("kern.hakios.cellular_operator", oper, sizeof(oper));
	read_sysctl_str("kern.hakios.cellular_ip", cip, sizeof(cip));
	read_sysctl_str("kern.hakios.cellular_gateway", cgw, sizeof(cgw));
	read_sysctl_str("kern.hakios.cellular_dns", cdns, sizeof(cdns));
	bool has_en1 = check_en1_interface(en1_ip, sizeof(en1_ip));
	if (sim_pres == 1 && reg == 1 && cdata == 1 && has_en1 && en1_ip[0] == '\0') {
		log_msg("[r328-autotest] en1 missing IPv4 while cellular_data=1, running /redwood/bin/net_test dhcp en1\n");
		char *dargv[] = { (char *)"/redwood/bin/net_test", (char *)"dhcp", (char *)"en1", NULL };
		(void)run_spawn_wait("/redwood/bin/net_test", dargv);
		double dhcp_end = now_ms() + 10000.0;
		while (now_ms() < dhcp_end && en1_ip[0] == '\0') {
			spin_runloop(0.5);
			has_en1 = check_en1_interface(en1_ip, sizeof(en1_ip));
		}
	}

	log_msg("[r328-autotest] Modem/IPA state: cellular_up=%d ipa_data_up=%d ipa_qmi_ready=%d voice_up=%d has_en1=%d(ip=%s) sim_present=%d\n",
	    cell_up, ipa_up, ipa_qmi, voice_up, (int)has_en1, en1_ip[0] ? en1_ip : "none", sim_pres);
	log_msg("[r328-autotest] Radio/Session: registered=%d op=\"%s\" bars=%d dbm=%d radio=%d data=%d ip=%s gw=%s dns=\"%s\" mtu=%d\n",
	    reg, oper, bars, dbm, radio, cdata, cip[0] ? cip : "none", cgw[0] ? cgw : "none", cdns, cmtu);

	*out_modem_ipa_ok = (cell_up == 1 && ipa_up == 1 && ipa_qmi == 1 && has_en1 && voice_up == 1);
	*out_sim_present = sim_pres;

	if (!(*out_modem_ipa_ok)) {
		log_msg("[r328-autotest] FAIL: MPSS or IPA v5.5 handshake incomplete!\n");
		return false;
	}
	if (sim_pres == 0) {
		log_msg("[r328-autotest] NOTE: UIM confirmed all physical SIM slots are ABSENT (no SIM card inserted). Refusing to fake cellular internet PASS!\n");
		*out_e2e_internet = false;
		return false;
	}
	if (sim_pres == 1 && reg == 1 && cdata == 1 && cip[0] != '\0') {
		const char *targets[] = { "223.5.5.5", "119.29.29.29", "1.1.1.1" };
		for (size_t i = 0; i < 3; i++) {
			if (probe_http_over_en1(targets[i])) {
				*out_e2e_internet = true;
				break;
			}
		}
	}
	return *out_e2e_internet;
}

int
main(void)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	g_console_fd = open("/dev/console", O_WRONLY | O_NOCTTY);
	g_report_fd = open("/private/var/tmp/autotest_r328.txt", O_WRONLY | O_CREAT | O_TRUNC, 0644);

	@autoreleasepool {
		log_msg("[r328-autotest] STARTING REAL HARDWARE AUTOTEST SUITE (NO MOCKS)\n");
		cleanup_stale_disk_space();

		bool gpu_ok = test_metal_gpu();
		/* 桌面真实 120Hz 左右翻页滑动采样（连续 8 次覆盖完整 5 秒帧率窗口，供 MiniIOMobileFramebuffer 统计实测桌面帧率） */
		log_msg("[r328-autotest] === [1.5/5] Home Screen 120Hz Swipe Burst (8 swipes / ~6.5s) ===\n");
		notify_post("com.hakios.unlock");
		spin_runloop(1.0);
		for (int s = 0; s < 8; s++) {
			if ((s & 1) == 0) {
				run_rwtouch_swipe("920", "1200", "160", "1200", "260");
			} else {
				run_rwtouch_swipe("160", "1200", "920", "1200", "260");
			}
			spin_runloop(0.55);
		}
		log_msg("[r328-autotest] Home Screen 120Hz swipe burst done\n");

		bool bili_ok = test_bilibili_and_scroll();

		int bt_devs = 0;
		bool bt_norestart = false;
		bool bt_ok = test_bluetooth(&bt_devs, &bt_norestart);

		bool cam_back = false, cam_photo = false, cam_video = false, cam_front = false;
		bool cam_all_ok = test_dual_camera(&cam_back, &cam_photo, &cam_video, &cam_front);

		bool modem_ipa_ok = false, cell_net_ok = false;
		int sim_pres = -1;
		bool cell_full_ok = test_cellular_modem(&modem_ipa_ok, &sim_pres, &cell_net_ok);

		pid_t sb_pid = find_pid_by_comm("SpringBoard");
		pid_t bb_pid = find_pid_by_comm("backboardd");
		pid_t wf_pid = find_pid_by_comm("wifid");
		pid_t ms_pid = find_pid_by_comm("mediaserverd");

		bool all_ok = gpu_ok && bt_ok && cam_all_ok && bili_ok && cell_full_ok &&
		    sb_pid > 0 && bb_pid > 0 && wf_pid > 0 && ms_pid > 0;
		log_msg("[r328-autotest] SUMMARY: metal_gpu=%s bt_on_and_scan=%s(devs=%d,no_restart=%d) cam=(back:%s,photo:%s,video:%s,front:%s) bilibili_alive=%s modem_ipa_hw=%s sim_present=%d cellular_e2e=%s daemons=(sb:%d,bb:%d,wf:%d,ms:%d) OVERALL=%s\n",
		    gpu_ok ? "PASS" : "FAIL",
		    bt_ok ? "PASS" : "FAIL", bt_devs, (int)bt_norestart,
		    cam_back ? "PASS" : "FAIL",
		    cam_photo ? "PASS" : "FAIL",
		    cam_video ? "PASS" : "FAIL",
		    cam_front ? "PASS" : "FAIL",
		    bili_ok ? "PASS" : "FAIL",
		    modem_ipa_ok ? "PASS" : "FAIL", sim_pres,
		    cell_net_ok ? "PASS" : (sim_pres == 0 ? "NO_SIM_CARD" : "FAIL"),
		    (int)sb_pid, (int)bb_pid, (int)wf_pid, (int)ms_pid,
		    all_ok ? "PASS" : "INCOMPLETE");

		/* 无人值守扩展探测：依次拉起抖音(Aweme)、设置(Preferences)、电话(MobilePhone)、短信(MobileSMS)，采集真实渲染/崩溃日志 */
		(void)dlopen("/System/Library/Frameworks/MobileCoreServices.framework/MobileCoreServices", RTLD_NOW);
		Class wsCls2 = objc_getClass("LSApplicationWorkspace");
		id ws2 = wsCls2 ? ((id (*)(id, SEL))objc_msgSend)((id)wsCls2, sel_registerName("defaultWorkspace")) : nil;
		if (ws2) {
			log_msg("[r328-autotest] === [6/6] Unattended Probes: CPU-Gov + 4G/5G-Switch + Voice + Aweme + Post-Video 120Hz + Phone + SMS + Cellular UI ===\n");
			int cpu_mhz = read_sysctl_int("kern.hakios.cpu_freq_mhz", 0);
			int gov_scales = read_sysctl_int("kern.hakios.cpu_gov_scales", 0);
			int ddr_cur = read_sysctl_int("kern.hakios.ddr_vote_cur", 0);
			log_msg("[r328-autotest] Power/CPUFreq Governor: big_freq=%d MHz scales=%d ddr_vote=0x%x\n",
			    cpu_mhz, gov_scales, ddr_cur);

			/* 实测 QMI NAS 4G/5G 真切换 (1=4G LTE -> 0=5G 自动) */
			int m4g = 1, m5g = 0;
			int rc4 = sysctlbyname("kern.hakios.cellular_rat_mode", NULL, NULL, &m4g, sizeof(m4g));
			spin_runloop(2.0);
			int r4 = read_sysctl_int("kern.hakios.cellular_radio", 0);
			int rc5 = sysctlbyname("kern.hakios.cellular_rat_mode", NULL, NULL, &m5g, sizeof(m5g));
			spin_runloop(2.0);
			int r5 = read_sysctl_int("kern.hakios.cellular_radio", 0);
			log_msg("[r328-autotest] 4G/5G RAT switch probe: set_4g_rc=%d(radio=%d) -> set_5g_rc=%d(radio=%d)\n",
			    rc4, r4, rc5, r5);

			/* 实测真实用户拨号全链路：先拉起原生 MobilePhone 并触发与手动点击拨号完全等价的 hmk_voice_trigger_dial("10099") -> CallKit -> callservicesd -> SpringBoard SBSRemoteAlert 原生挂断页，
			 * 严禁使用 DTMF 掩盖上行无声！纯静默持呼 25.0s 真实考验 20.03s "RTP inactivity" 断线死线！ */
			int via_mp = 0;
			if (open_foreground_app(ws2, @"com.apple.mobilephone")) {
				spin_runloop(2.5);
				pid_t mp_pid = find_pid_by_comm("MobilePhone");
				log_msg("[r328-autotest] MobilePhone pid=%d -> posting com.hakios.voice.test-dial-10099\n", (int)mp_pid);
				notify_post("com.hakios.voice.test-dial-10099");
				for (int w0 = 0; w0 < 16; w0++) {
					spin_runloop(0.25);
					int st0 = read_sysctl_int("kern.hakios.voice_call_state", 0);
					if (st0 == 1 || st0 == 3) {
						via_mp = 1;
						break;
					}
				}
			}
			int vfd = open("/dev/hakios-voice", O_RDWR);
			if (vfd >= 0) {
				if (!via_mp) {
					const char *dcmd = "dial 10099\n";
					(void)write(vfd, dcmd, strlen(dcmd));
				}
				int vst = 0;
				for (int w = 0; w < 24; w++) {
					spin_runloop(0.25);
					size_t vsz = sizeof(vst);
					if (sysctlbyname("kern.hakios.voice_call_state", &vst, &vsz, NULL, 0) == 0 && vst == 3) {
						break;
					}
				}
				double alive_s = 0.0;
				int end_st = vst;
				for (int s = 0; s < 50 && end_st == 3; s++) {
					spin_runloop(0.5);
					alive_s += 0.5;
					size_t vsz = sizeof(end_st);
					(void)sysctlbyname("kern.hakios.voice_call_state", &end_st, &vsz, NULL, 0);
				}
				int va_act = read_sysctl_int("kern.hakios.voice_audio_active", -1);
				int va_err = read_sysctl_int("kern.hakios.voice_audio_err", -1);
				int rx_pk  = read_sysctl_int("kern.hakios.voice_rx_pcm_peak", -1);
				int rx_rd  = read_sysctl_int("kern.hakios.voice_rx_tap_reads", -1);
				int ph_dec = read_sysctl_int("kern.hakios.voice_ph_dec_st", -1);
				int ph_enc = read_sysctl_int("kern.hakios.voice_ph_enc_st", -1);
				char vbuf[256] = { 0 };
				ssize_t vr = pread(vfd, vbuf, sizeof(vbuf) - 1, 0);
				if (vr > 0) log_msg("[r328-autotest] Voice NO-DTMF 25s probe (via_mp=%d act=%d err=0x%x rx_peak=%d tap_reads=%d ph_dec=%d ph_enc=%d hold=%.1fs end_st=%d init_st=%d): %s",
				    via_mp, va_act, va_err, rx_pk, rx_rd, ph_dec, ph_enc, alive_s, end_st, vst, vbuf);
				const char *hcmd = "hangup\n";
				(void)write(vfd, hcmd, strlen(hcmd));
				spin_runloop(0.5);
				close(vfd);
			}

			/* 实测 /dev/hakios-sms 真实 QMI WMS + IMSA/IMS PDN 短信发送 (免费查话费号 10099 CXLL) */
			int sfd = open("/dev/hakios-sms", O_RDWR);
			if (sfd >= 0) {
				char sbuf0[512] = { 0 };
				ssize_t sr0 = pread(sfd, sbuf0, sizeof(sbuf0) - 1, 0);
				if (sr0 > 0) log_msg("[r328-autotest] SMS pre-state: %s", sbuf0);
				const char *scmd = "send 10099 CXLL\n";
				(void)write(sfd, scmd, strlen(scmd));
				spin_runloop(6.0);
				char sbuf1[512] = { 0 };
				ssize_t sr1 = pread(sfd, sbuf1, sizeof(sbuf1) - 1, 0);
				if (sr1 > 0) log_msg("[r328-autotest] SMS post-send (+6s): %s", sbuf1);
				close(sfd);
			}
			if (open_foreground_app(ws2, @"com.ss.iphone.ugc.Aweme")) {
				spin_runloop(8.0);
				pid_t aw = find_pid_by_comm("Aweme");
				log_msg("[r328-autotest] Probe Aweme (+8s): pid=%d\n", (int)aw);
			}
			if (open_foreground_app(ws2, @"com.apple.mobilephone")) {
				spin_runloop(3.0);
				pid_t ph = find_pid_by_comm("MobilePhone");
				log_msg("[r328-autotest] Probe MobilePhone (+3s): pid=%d\n", (int)ph);
			}
			if (open_foreground_app(ws2, @"com.apple.MobileSMS")) {
				spin_runloop(3.0);
				pid_t sm = find_pid_by_comm("MobileSMS");
				log_msg("[r328-autotest] Probe MobileSMS (+3s): pid=%d\n", (int)sm);
			}
			if (open_foreground_app(ws2, @"com.apple.Preferences")) {
				spin_runloop(2.0);
				pid_t pr = find_pid_by_comm("Preferences");
				/* B 站与抖音均播放完毕并已切入后台，在原生设置列表执行 6 次 120Hz 滑动回归，验证播后满血 120 FPS 流畅度 */
				log_msg("[r328-autotest] === Post-Video UI 120Hz Swipe Regression (6 swipes in Preferences) ===\n");
				for (int s = 0; s < 6; s++) {
					if ((s & 1) == 0) {
						run_rwtouch_swipe("540", "1750", "540", "750", "260");
					} else {
						run_rwtouch_swipe("540", "750", "540", "1750", "260");
					}
					spin_runloop(0.55);
				}
				log_msg("[r328-autotest] Post-Video UI 120Hz swipe regression done\n");
				pid_t pr_now = find_pid_by_comm("Preferences");
				if (pr_now <= 0) {
					if (open_foreground_app(ws2, @"com.apple.Preferences")) {
						spin_runloop(2.5);
						pr_now = find_pid_by_comm("Preferences");
					}
				}
				pr = pr_now;
				log_msg("[r328-autotest] Probe Preferences: pid=%d -> verifying PSGAboutDataSource & pushing native PSUICellularController\n", (int)pr);
				notify_post("com.hakios.prefs.verify-about");
				spin_runloop(1.2);
				notify_post("com.hakios.prefs.open-cellular");
				spin_runloop(2.0);
				notify_post("com.hakios.prefs.open-notifications");
				spin_runloop(3.0);
				pid_t pr_after = find_pid_by_comm("Preferences");
				log_msg("[r328-autotest] Probe Preferences Notifications (+3s): pid_before=%d pid_after=%d survived=%d\n",
				    (int)pr, (int)pr_after, (pr > 0 && pr == pr_after) ? 1 : 0);
			}
		}
		if (g_report_fd >= 0) {
			fsync(g_report_fd);
			close(g_report_fd);
			g_report_fd = -1;
		}
		sync();
		return all_ok ? 0 : 2;
	}
}
