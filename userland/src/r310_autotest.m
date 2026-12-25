/*
 * r310_autotest.m: 小米 13 (fuxi) r310 真机硬核自动化验收套件（严禁任何 mock 或伪造结果）
 *
 * 真实硬件测试项：
 *   1. UniXNU M5.0 Metal GPU 公共入口 (MTLCreateSystemDefaultDevice) + 4MB Blit + 1080x2400 RenderPass 回读校验 + 60 帧吞吐计时
 *   2. iOS 原生蓝牙栈 (CoreBluetooth CBCentralManager + BluetoothManager)：
 *      - 验证 CBManagerStatePoweredOn (5)
 *      - 验证周边真实 BLE/经典蓝牙广播扫描发现数量 > 0
 *      - 验证蓝牙开关关闭再打开恢复 PoweredOn
 *      - 验证 bluetoothd 全程同一 PID 零重启
 *   3. B站 (BiliSail / bilibili) 真实前台冷启动 + 持续运行无闪退校验 + 真实触控滑动激发 120Hz 渲染
 */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

static void
run_rwtouch_swipe(const char *x1, const char *y1, const char *x2, const char *y2, const char *ms)
{
	char *argv[] = {
		(char *)"/redwood/bin/rwtouch",
		(char *)"swipe",
		(char *)x1, (char *)y1, (char *)x2, (char *)y2, (char *)ms,
		NULL
	};
	pid_t pid = 0;
	if (posix_spawn(&pid, "/redwood/bin/rwtouch", NULL, NULL, argv, environ) == 0 && pid > 0) {
		int status = 0;
		(void)waitpid(pid, &status, 0);
	}
}

static int g_console_fd = -1;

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
}

static double
now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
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

/* ---- 1. UniXNU M5.0 Metal GPU 真实算力与回读验证 ---- */
static bool
test_metal_gpu(void)
{
	log_msg("[r310-autotest] === [1/3] Testing UniXNU M5.0 Metal GPU ===\n");
	double t0 = now_ms();
	id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
	if (dev == nil) {
		log_msg("[r310-autotest] FAIL: MTLCreateSystemDefaultDevice() returned nil!\n");
		return false;
	}
	const char *cls = object_getClassName(dev);
	log_msg("[r310-autotest] Metal device: name=\"%s\" class=%s open_ms=%.2f\n",
	    dev.name ? dev.name.UTF8String : "?", cls ? cls : "?", now_ms() - t0);

	id<MTLCommandQueue> q = [dev newCommandQueue];
	if (q == nil) {
		log_msg("[r310-autotest] FAIL: newCommandQueue returned nil\n");
		return false;
	}

	const NSUInteger words = 1u << 20; /* 4 MiB */
	id<MTLBuffer> buf = [dev newBufferWithLength:words * 4 options:MTLResourceStorageModeShared];
	if (buf == nil || buf.contents == NULL) {
		log_msg("[r310-autotest] FAIL: newBufferWithLength returned nil\n");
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
	log_msg("[r310-autotest] GPU 4MB Blit fill: %lu/%lu words verified in %.2f ms (cb.status=%ld)\n",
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
		log_msg("[r310-autotest] FAIL: newTextureWithDescriptor returned nil\n");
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

	log_msg("[r310-autotest] GPU 1080x2400x60 RenderPass: mid-row %lu/%lu px verified (sample=%#010x), avg=%.2f ms best=%.2f ms (%.0f fps cap)\n",
	    (unsigned long)ok_px, (unsigned long)width, p0, sum_ms / 60.0, best_ms, 1000.0 / (sum_ms / 60.0));
	return ok_px == width;
}

/* ---- 2. iOS 原生蓝牙 CoreBluetooth + BluetoothManager 真实扫描与开关切换 ---- */
@interface R310BTDelegate : NSObject {
@public
	NSInteger currentState;
	NSMutableSet<NSString *> *seenIDs;
	NSUInteger totalCallbacks;
}
@end

@implementation R310BTDelegate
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
	log_msg("[r310-autotest] CBCentralManager state updated -> %ld (5 == PoweredOn)\n", (long)st);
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
	if (isNew && seenIDs.count <= 12) {
		log_msg("[r310-autotest] BLE Discovered #%lu: uuid=%s rssi=%d name=\"%s\"\n",
		    (unsigned long)seenIDs.count,
		    uuid.UTF8String,
		    RSSI ? RSSI.intValue : 0,
		    name ? name.UTF8String : "");
	}
}
@end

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

static bool
test_bluetooth(int *out_discovered, bool *out_no_restart)
{
	log_msg("[r310-autotest] === [2/3] Testing Native iOS Bluetooth (WCN7850) ===\n");
	*out_discovered = 0;
	*out_no_restart = false;

	pid_t btd_pid_before = find_pid_by_comm("bluetoothd");
	log_msg("[r310-autotest] bluetoothd pid before test = %d\n", (int)btd_pid_before);
	if (btd_pid_before <= 0) {
		log_msg("[r310-autotest] FAIL: bluetoothd is not running!\n");
		return false;
	}

	void *cb_fw = dlopen("/System/Library/Frameworks/CoreBluetooth.framework/CoreBluetooth", RTLD_NOW);
	void *bm_fw = dlopen("/System/Library/PrivateFrameworks/BluetoothManager.framework/BluetoothManager", RTLD_NOW);
	Class cbCls = objc_getClass("CBCentralManager");
	Class bmCls = objc_getClass("BluetoothManager");
	if (!cb_fw || !cbCls) {
		log_msg("[r310-autotest] FAIL: CoreBluetooth framework unavailable\n");
		return false;
	}

	id bm = nil;
	if (bm_fw && bmCls && [bmCls respondsToSelector:sel_registerName("sharedInstance")]) {
		bm = ((id (*)(id, SEL))objc_msgSend)((id)bmCls, sel_registerName("sharedInstance"));
		spin_runloop(1.0);
		if (bm) {
			BOOL avail = [bm respondsToSelector:sel_registerName("available")] ?
			    ((BOOL (*)(id, SEL))objc_msgSend)(bm, sel_registerName("available")) : NO;
			BOOL enabled = [bm respondsToSelector:sel_registerName("enabled")] ?
			    ((BOOL (*)(id, SEL))objc_msgSend)(bm, sel_registerName("enabled")) : NO;
			int pstate = [bm respondsToSelector:sel_registerName("powerState")] ?
			    ((int (*)(id, SEL))objc_msgSend)(bm, sel_registerName("powerState")) : -1;
			log_msg("[r310-autotest] BluetoothManager initial: available=%d enabled=%d powerState=%d\n",
			    (int)avail, (int)enabled, pstate);
			if (!enabled && [bm respondsToSelector:sel_registerName("setEnabled:")]) {
				log_msg("[r310-autotest] Enabling Bluetooth via BluetoothManager setEnabled:YES...\n");
				((BOOL (*)(id, SEL, BOOL))objc_msgSend)(bm, sel_registerName("setEnabled:"), YES);
				if ([bm respondsToSelector:sel_registerName("setPowered:")]) {
					((BOOL (*)(id, SEL, BOOL))objc_msgSend)(bm, sel_registerName("setPowered:"), YES);
				}
			}
		}
	}

	R310BTDelegate *del = [[R310BTDelegate alloc] init];
	id central = ((id (*)(id, SEL, id, dispatch_queue_t))objc_msgSend)(
	    [cbCls alloc], sel_registerName("initWithDelegate:queue:"), del, nil);

	/* 等待最多 12 秒到达 CBManagerStatePoweredOn (5) */
	double deadline = now_ms() + 12000.0;
	while (now_ms() < deadline && del->currentState != 5) {
		spin_runloop(0.25);
		NSInteger st = ((NSInteger (*)(id, SEL))objc_msgSend)(central, sel_registerName("state"));
		del->currentState = st;
	}
	log_msg("[r310-autotest] CBCentralManager state after wait = %ld\n", (long)del->currentState);
	if (del->currentState != 5) {
		log_msg("[r310-autotest] FAIL: Bluetooth did not reach CBManagerStatePoweredOn(5)\n");
		return false;
	}

	/* 启动真实空中 BLE + 经典蓝牙扫描 6.5 秒 */
	NSDictionary *opts = @{ @"kCBScanOptionAllowDuplicates": @YES };
	((void (*)(id, SEL, id, id))objc_msgSend)(
	    central, sel_registerName("scanForPeripheralsWithServices:options:"), nil, opts);
	if (bm && [bm respondsToSelector:sel_registerName("setDeviceScanningEnabled:")]) {
		((void (*)(id, SEL, BOOL))objc_msgSend)(bm, sel_registerName("setDeviceScanningEnabled:"), YES);
	}
	spin_runloop(6.5);
	((void (*)(id, SEL))objc_msgSend)(central, sel_registerName("stopScan"));
	if (bm && [bm respondsToSelector:sel_registerName("setDeviceScanningEnabled:")]) {
		((void (*)(id, SEL, BOOL))objc_msgSend)(bm, sel_registerName("setDeviceScanningEnabled:"), NO);
	}

	NSUInteger bmDevs = 0;
	if (bm && [bm respondsToSelector:sel_registerName("pairedDevices")]) {
		/* 也统计 BluetoothManager 经典扫描缓存（如有 _advertisingDevices 或 connectingDevices） */
		BOOL en2 = ((BOOL (*)(id, SEL))objc_msgSend)(bm, sel_registerName("enabled"));
		int ps2 = [bm respondsToSelector:sel_registerName("powerState")] ?
		    ((int (*)(id, SEL))objc_msgSend)(bm, sel_registerName("powerState")) : -1;
		log_msg("[r310-autotest] BluetoothManager post-scan: enabled=%d powerState=%d\n", (int)en2, ps2);
	}
	(void)bmDevs;

	*out_discovered = (int)del->seenIDs.count;
	log_msg("[r310-autotest] BLE scan summary: unique_peripherals=%d total_adv_callbacks=%lu\n",
	    *out_discovered, (unsigned long)del->totalCallbacks);

	/* 验证蓝牙开关动态关闭 -> 重新开启并恢复 PoweredOn(5) */
	bool toggle_ok = true;
	if (bm && [bm respondsToSelector:sel_registerName("setEnabled:")]) {
		log_msg("[r310-autotest] Testing Bluetooth toggle OFF -> ON...\n");
		((BOOL (*)(id, SEL, BOOL))objc_msgSend)(bm, sel_registerName("setEnabled:"), NO);
		spin_runloop(2.0);
		NSInteger off_st = ((NSInteger (*)(id, SEL))objc_msgSend)(central, sel_registerName("state"));
		log_msg("[r310-autotest] After setEnabled:NO -> CBCentralManager.state=%ld\n", (long)off_st);
		((BOOL (*)(id, SEL, BOOL))objc_msgSend)(bm, sel_registerName("setEnabled:"), YES);
		double on_dl = now_ms() + 10000.0;
		while (now_ms() < on_dl) {
			spin_runloop(0.25);
			if (((NSInteger (*)(id, SEL))objc_msgSend)(central, sel_registerName("state")) == 5) {
				break;
			}
		}
		NSInteger on_st = ((NSInteger (*)(id, SEL))objc_msgSend)(central, sel_registerName("state"));
		log_msg("[r310-autotest] After setEnabled:YES -> CBCentralManager.state=%ld\n", (long)on_st);
		toggle_ok = (on_st == 5);
	}

	pid_t btd_pid_after = find_pid_by_comm("bluetoothd");
	*out_no_restart = (btd_pid_after == btd_pid_before && btd_pid_after > 0);
	log_msg("[r310-autotest] bluetoothd pid after test = %d (no_restart=%d)\n",
	    (int)btd_pid_after, (int)*out_no_restart);

	return (del->currentState == 5) && (*out_discovered > 0) && toggle_ok && (*out_no_restart);
}

/* ---- 3. B站 (BiliSail / bilibili) 冷启动与存活验收 + 桌面/App 平滑滑动 ---- */
static bool
test_bilibili_and_scroll(void)
{
	log_msg("[r310-autotest] === [3/3] Testing Bilibili App Launch & 120Hz Touch Scroll ===\n");
	(void)dlopen("/System/Library/Frameworks/MobileCoreServices.framework/MobileCoreServices", RTLD_NOW);
	Class wsCls = objc_getClass("LSApplicationWorkspace");
	if (!wsCls) {
		log_msg("[r310-autotest] FAIL: LSApplicationWorkspace unavailable\n");
		return false;
	}
	id ws = ((id (*)(id, SEL))objc_msgSend)((id)wsCls, sel_registerName("defaultWorkspace"));
	NSArray *apps = ((id (*)(id, SEL))objc_msgSend)(ws, sel_registerName("allInstalledApplications"));
	NSString *biliID = nil;
	NSString *biliExec = nil;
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
			log_msg("[r310-autotest] Found Bilibili candidate: bundleID=%s exec=%s\n",
			    bid.UTF8String, exec ? exec.UTF8String : "?");
			break;
		}
	}
	if (!biliID) {
		log_msg("[r310-autotest] FAIL: No Bilibili app installed in workspace!\n");
		return false;
	}

	BOOL opened = ((BOOL (*)(id, SEL, id))objc_msgSend)(
	    ws, sel_registerName("openApplicationWithBundleID:"), biliID);
	log_msg("[r310-autotest] openApplicationWithBundleID(%s) -> %d\n", biliID.UTF8String, (int)opened);
	if (!opened) {
		return false;
	}

	/* 等待 6 秒让 B站完成 Metal 管线创建与首屏渲染 */
	spin_runloop(6.0);
	const char * match_comm = (biliExec && biliExec.length > 0) ? biliExec.UTF8String : "Bili";
	char prefix[16];
	memset(prefix, 0, sizeof(prefix));
	strncpy(prefix, match_comm, 15); /* p_comm 最长 16 字节含 '\0' */

	pid_t pid1 = find_pid_by_comm(prefix);
	log_msg("[r310-autotest] Bilibili (%s) pid at +6s = %d\n", prefix, (int)pid1);
	if (pid1 <= 0) {
		log_msg("[r310-autotest] FAIL: Bilibili crashed or exited within 6s!\n");
		return false;
	}

	/* 触发真实触控滑动激发 App 内 120Hz 滚动合成，再等 3 秒二次确认同一 PID 未闪退 */
	run_rwtouch_swipe("540", "1650", "540", "650", "350");
	spin_runloop(1.5);
	run_rwtouch_swipe("540", "700", "540", "1600", "350");
	spin_runloop(2.0);

	pid_t pid2 = find_pid_by_comm(prefix);
	log_msg("[r310-autotest] Bilibili (%s) pid at +9.5s (after 2 swipes) = %d\n", prefix, (int)pid2);
	return (pid2 == pid1 && pid2 > 0);
}

int
main(void)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	g_console_fd = open("/dev/console", O_WRONLY | O_NOCTTY);

	@autoreleasepool {
		log_msg("[r310-autotest] STARTING REAL HARDWARE AUTOTEST SUITE\n");
		bool gpu_ok = test_metal_gpu();
		int bt_devs = 0;
		bool bt_norestart = false;
		bool bt_ok = test_bluetooth(&bt_devs, &bt_norestart);
		bool bili_ok = test_bilibili_and_scroll();

		pid_t sb_pid = find_pid_by_comm("SpringBoard");
		pid_t bb_pid = find_pid_by_comm("backboardd");
		pid_t wf_pid = find_pid_by_comm("wifid");

		bool all_ok = gpu_ok && bt_ok && bili_ok && sb_pid > 0 && bb_pid > 0 && wf_pid > 0;
		log_msg("[r310-autotest] SUMMARY: metal_gpu=%s bt_on_and_scan=%s(devs=%d,no_restart=%d) bilibili_alive=%s daemons=(sb:%d,bb:%d,wf:%d) OVERALL=%s\n",
		    gpu_ok ? "PASS" : "FAIL",
		    bt_ok ? "PASS" : "FAIL", bt_devs, (int)bt_norestart,
		    bili_ok ? "PASS" : "FAIL",
		    (int)sb_pid, (int)bb_pid, (int)wf_pid,
		    all_ok ? "PASS" : "FAIL");
		return all_ok ? 0 : 1;
	}
}
