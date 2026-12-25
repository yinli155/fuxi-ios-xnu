/*
 * cam_test.m: 小米 13 (fuxi) 双摄真实传感器自动化验收前台应用 (CamTest.app, com.hakios.cam-test)
 *
 * 严格遵循真实性铁律（严禁任何 mock / 彩条 / 假帧）：
 *   1. cam_back_preview: 打开后置主摄 (IMX800 + AK7314)，接收实时预览帧，验证图像非黑且多帧存在真实传感器光子/热噪声波动
 *   2. cam_photo:        通过 AVCapturePhotoOutput 触发真实快门 (StillImageCaptureNow)，保存 JPEG (>10KB) 并用 CGImageSource 解码校验像素
 *   3. cam_video:        将后置实时相机帧通过 AVAssetWriter (H.264) 录制 >=2.2s MOV 视频，并用 AVURLAsset 校验视频轨道与时长 >=2.0s
 *   4. cam_front_preview:动态切换至前置摄像头 (OV32C)，接收实时预览帧，验证图像非黑且多帧存在真实传感器光子/热噪声波动
 */
#import <UIKit/UIKit.h>
#import <AVFoundation/AVFoundation.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <ImageIO/ImageIO.h>
#import <CoreGraphics/CoreGraphics.h>
#include <fcntl.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static int g_console_fd = -1;
static NSMutableString *g_log_lines = nil;
static dispatch_queue_t g_log_q = nil;

static void
cam_log(const char *fmt, ...)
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
	NSString *line = [[NSString alloc] initWithBytes:buf length:len encoding:NSUTF8StringEncoding];
	if (line && g_log_q) {
		dispatch_sync(g_log_q, ^{
			[g_log_lines appendString:line];
		});
	}
}

static double
mono_sec(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

enum CamPhase {
	PHASE_IDLE = 0,
	PHASE_BACK_PREVIEW = 1,
	PHASE_BACK_VIDEO = 2,
	PHASE_FRONT_PREVIEW = 3,
	PHASE_DONE = 4,
};

@interface CamTestController : UIViewController <AVCaptureVideoDataOutputSampleBufferDelegate, AVCapturePhotoCaptureDelegate> {
@public
	AVCaptureSession *_session;
	AVCaptureDeviceInput *_currentInput;
	AVCaptureVideoDataOutput *_videoOutput;
	AVCapturePhotoOutput *_photoOutput;
	AVCaptureVideoPreviewLayer *_previewLayer;
	dispatch_queue_t _sampleQueue;

	volatile int _phase;

	/* 后置预览统计 */
	int _backFrames;
	int _backWidth;
	int _backHeight;
	double _backMeanLuma;
	int _backMinLuma;
	int _backMaxLuma;
	size_t _backRefCount;
	uint8_t *_backRefGrid;
	size_t _backMaxChangedSamples;

	/* 拍照统计 */
	dispatch_semaphore_t _photoSem;
	NSData *_photoJPEGData;
	NSError *_photoError;

	/* 录像状态 */
	AVAssetWriter *_assetWriter;
	AVAssetWriterInput *_writerInput;
	BOOL _writerSessionStarted;
	CMTime _videoFirstPTS;
	CMTime _videoLastPTS;
	int _videoFramesWritten;
	dispatch_semaphore_t _videoSem;

	/* 前置预览统计 */
	int _frontFrames;
	int _frontWidth;
	int _frontHeight;
	double _frontMeanLuma;
	int _frontMinLuma;
	int _frontMaxLuma;
	size_t _frontRefCount;
	uint8_t *_frontRefGrid;
	size_t _frontMaxChangedSamples;
}
@property (nonatomic, strong) UILabel *statusLabel;
@end

@implementation CamTestController

- (void)viewDidLoad
{
	[super viewDidLoad];
	self.view.backgroundColor = [UIColor blackColor];

	_session = [[AVCaptureSession alloc] init];
	_previewLayer = [AVCaptureVideoPreviewLayer layerWithSession:_session];
	_previewLayer.videoGravity = AVLayerVideoGravityResizeAspectFill;
	_previewLayer.frame = self.view.bounds;
	[self.view.layer addSublayer:_previewLayer];

	self.statusLabel = [[UILabel alloc] initWithFrame:CGRectMake(20, 60, self.view.bounds.size.width - 40, 120)];
	self.statusLabel.numberOfLines = 0;
	self.statusLabel.textColor = [UIColor greenColor];
	self.statusLabel.font = [UIFont boldSystemFontOfSize:16.0];
	self.statusLabel.text = @"CamTest: Initializing real MIPI camera hardware...";
	[self.view addSubview:self.statusLabel];

	_sampleQueue = dispatch_queue_create("com.hakios.camtest.sample", DISPATCH_QUEUE_SERIAL);
}

- (void)viewDidAppear:(BOOL)animated
{
	[super viewDidAppear:animated];
	static dispatch_once_t onceToken;
	dispatch_once(&onceToken, ^{
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(0.6 * NSEC_PER_SEC)),
		    dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			[self runCameraAutotestSuite];
		});
	});
}

- (void)updateBanner:(NSString *)msg
{
	dispatch_async(dispatch_get_main_queue(), ^{
		self.statusLabel.text = msg;
	});
}

- (AVCaptureDevice *)findCameraAtPosition:(AVCaptureDevicePosition)pos
{
	AVCaptureDeviceDiscoverySession *ds = [AVCaptureDeviceDiscoverySession
	    discoverySessionWithDeviceTypes:@[ AVCaptureDeviceTypeBuiltInWideAngleCamera ]
	                          mediaType:AVMediaTypeVideo
	                           position:pos];
	for (AVCaptureDevice *d in ds.devices) {
		if (d.position == pos) {
			return d;
		}
	}
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
	for (AVCaptureDevice *d in [AVCaptureDevice devicesWithMediaType:AVMediaTypeVideo]) {
		if (d.position == pos) {
			return d;
		}
	}
#pragma clang diagnostic pop
	return nil;
}

static void
sample_frame_luma(CVPixelBufferRef pb, int *out_w, int *out_h, double *out_mean, int *out_min, int *out_max,
    uint8_t **ref_grid, size_t *ref_count, int frame_idx, size_t *max_changed)
{
	if (CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess) {
		return;
	}
	size_t w = CVPixelBufferGetWidth(pb);
	size_t h = CVPixelBufferGetHeight(pb);
	OSType pf = CVPixelBufferGetPixelFormatType(pb);
	bool is_nv12 = (pf == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange ||
	                pf == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange);
	size_t bpr = is_nv12 ? CVPixelBufferGetBytesPerRowOfPlane(pb, 0) : CVPixelBufferGetBytesPerRow(pb);
	const uint8_t *base = (const uint8_t *)(is_nv12
	    ? CVPixelBufferGetBaseAddressOfPlane(pb, 0)
	    : CVPixelBufferGetBaseAddress(pb));
	if (!base || w < 64 || h < 64 || bpr < (is_nv12 ? w : w * 4)) {
		CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
		return;
	}

	const size_t step = 8;
	size_t gw = w / step;
	size_t gh = h / step;
	size_t total = gw * gh;
	uint8_t *cur = malloc(total);
	if (!cur) {
		CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
		return;
	}

	uint64_t sum = 0;
	int min_v = 255, max_v = 0;
	size_t idx = 0;
	for (size_t gy = 0; gy < gh; gy++) {
		const uint8_t *row = base + (gy * step) * bpr;
		for (size_t gx = 0; gx < gw; gx++) {
			int luma;
			if (is_nv12) {
				luma = (int)row[gx * step];
			} else {
				const uint8_t *px = row + (gx * step) * 4;
				luma = ((int)px[2] * 77 + (int)px[1] * 150 + (int)px[0] * 29) >> 8;
			}
			cur[idx++] = (uint8_t)luma;
			sum += (uint64_t)luma;
			if (luma < min_v) min_v = luma;
			if (luma > max_v) max_v = luma;
		}
	}
	CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);

	*out_w = (int)w;
	*out_h = (int)h;
	*out_mean = total > 0 ? (double)sum / (double)total : 0.0;
	*out_min = min_v;
	*out_max = max_v;

	/* 第 4 帧建立基准网格，后续帧比对真实传感器噪声差异 */
	if (frame_idx == 4 || (*ref_grid == NULL && frame_idx >= 2)) {
		free(*ref_grid);
		*ref_grid = cur;
		*ref_count = total;
		return;
	}
	if (*ref_grid != NULL && *ref_count == total && frame_idx > 4) {
		size_t diff = 0;
		for (size_t i = 0; i < total; i++) {
			if (abs((int)cur[i] - (int)(*ref_grid)[i]) >= 1) {
				diff++;
			}
		}
		if (diff > *max_changed) {
			*max_changed = diff;
		}
	}
	free(cur);
}

- (void)captureOutput:(AVCaptureOutput *)output
didOutputSampleBuffer:(CMSampleBufferRef)sampleBuffer
       fromConnection:(AVCaptureConnection *)connection
{
	(void)output;
	(void)connection;
	CVImageBufferRef pb = CMSampleBufferGetImageBuffer(sampleBuffer);
	if (!pb) {
		return;
	}
	int ph = _phase;
	if (ph == PHASE_BACK_PREVIEW) {
		int idx = ++_backFrames;
		sample_frame_luma(pb, &_backWidth, &_backHeight, &_backMeanLuma, &_backMinLuma, &_backMaxLuma,
		    &_backRefGrid, &_backRefCount, idx, &_backMaxChangedSamples);
	} else if (ph == PHASE_BACK_VIDEO) {
		_backFrames++;
		if (_assetWriter && _writerInput && _assetWriter.status == AVAssetWriterStatusWriting) {
			CMTime pts = CMSampleBufferGetPresentationTimeStamp(sampleBuffer);
			if (CMTIME_IS_VALID(pts)) {
				if (!_writerSessionStarted) {
					[_assetWriter startSessionAtSourceTime:pts];
					_writerSessionStarted = YES;
					_videoFirstPTS = pts;
					_videoLastPTS = pts;
				}
				if (_writerInput.readyForMoreMediaData) {
					if ([_writerInput appendSampleBuffer:sampleBuffer]) {
						_videoLastPTS = pts;
						_videoFramesWritten++;
						double dur = CMTimeGetSeconds(CMTimeSubtract(_videoLastPTS, _videoFirstPTS));
						if (dur >= 2.25 && _videoFramesWritten >= 20 && _videoSem != nil) {
							_phase = PHASE_IDLE;
							dispatch_semaphore_signal(_videoSem);
						}
					}
				}
			}
		}
	} else if (ph == PHASE_FRONT_PREVIEW) {
		int idx = ++_frontFrames;
		sample_frame_luma(pb, &_frontWidth, &_frontHeight, &_frontMeanLuma, &_frontMinLuma, &_frontMaxLuma,
		    &_frontRefGrid, &_frontRefCount, idx, &_frontMaxChangedSamples);
	}
}

- (void)captureOutput:(AVCapturePhotoOutput *)output
didFinishProcessingPhoto:(AVCapturePhoto *)photo
                error:(NSError *)error
{
	(void)output;
	_photoError = error;
	if (!error && photo) {
		_photoJPEGData = [photo fileDataRepresentation];
	}
	if (_photoSem) {
		dispatch_semaphore_signal(_photoSem);
	}
}

static bool
verify_jpeg_data(NSData *jpeg, int *out_w, int *out_h, double *out_mean)
{
	*out_w = 0;
	*out_h = 0;
	*out_mean = 0.0;
	if (!jpeg || jpeg.length <= 10240) {
		return false;
	}
	CGImageSourceRef src = CGImageSourceCreateWithData((__bridge CFDataRef)jpeg, NULL);
	if (!src) {
		return false;
	}
	CGImageRef img = CGImageSourceCreateImageAtIndex(src, 0, NULL);
	CFRelease(src);
	if (!img) {
		return false;
	}
	size_t w = CGImageGetWidth(img);
	size_t h = CGImageGetHeight(img);
	*out_w = (int)w;
	*out_h = (int)h;
	if (w < 640 || h < 480) {
		CGImageRelease(img);
		return false;
	}

	/* 缩略绘制到 64x64 画布校验解码后真实像素非全黑 */
	uint8_t thumb[64 * 64 * 4];
	memset(thumb, 0, sizeof(thumb));
	CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
	CGContextRef ctx = CGBitmapContextCreate(thumb, 64, 64, 8, 64 * 4, cs,
	    kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big);
	CGColorSpaceRelease(cs);
	if (!ctx) {
		CGImageRelease(img);
		return false;
	}
	CGContextDrawImage(ctx, CGRectMake(0, 0, 64, 64), img);
	CGContextRelease(ctx);
	CGImageRelease(img);

	uint64_t sum = 0;
	int nonzero = 0;
	for (int i = 0; i < 64 * 64; i++) {
		int r = thumb[i * 4 + 0], g = thumb[i * 4 + 1], b = thumb[i * 4 + 2];
		int y = (r * 77 + g * 150 + b * 29) >> 8;
		sum += (uint64_t)y;
		if (r + g + b > 0) {
			nonzero++;
		}
	}
	*out_mean = (double)sum / (64.0 * 64.0);
	return nonzero > 3600 && *out_mean > 0.5;
}

- (void)runCameraAutotestSuite
{
	cam_log("[cam-test] === STARTING REAL DUAL-CAMERA HARDWARE AUTOTEST ===\n");
	unlink("/private/var/tmp/cam_autotest.txt");
	unlink("/private/var/tmp/cam_back_photo.jpg");
	unlink("/private/var/tmp/cam_back_video.mov");

	bool back_preview_ok = false;
	bool photo_ok = false;
	bool video_ok = false;
	bool front_preview_ok = false;

	do {
	/* ---- 1. 后置主摄 IMX800 预览帧流测试 ---- */
	[self updateBanner:@"CamTest [1/4]: Back Camera (IMX800) Preview..."];
	AVCaptureDevice *backDev = [self findCameraAtPosition:AVCaptureDevicePositionBack];
	if (!backDev) {
		cam_log("[cam-test] FAIL: No back camera device found!\n");
		break;
	}
	cam_log("[cam-test] Back device: name=\"%s\" id=%s\n", backDev.localizedName.UTF8String, backDev.uniqueID.UTF8String);

	NSError *err = nil;
	_currentInput = [AVCaptureDeviceInput deviceInputWithDevice:backDev error:&err];
	if (!_currentInput || err) {
		cam_log("[cam-test] FAIL: back deviceInput error: %s\n", err ? err.localizedDescription.UTF8String : "nil");
		break;
	}

	_videoOutput = [[AVCaptureVideoDataOutput alloc] init];
	/* 使用原生 420v (NV12) 输出：零色彩空间转换直通 OpenH264 NEON，彻底绕开无硬件的 AppleM2ScalerCSCDriver */
	_videoOutput.videoSettings = @{ (id)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange) };
	_videoOutput.alwaysDiscardsLateVideoFrames = YES;
	[_videoOutput setSampleBufferDelegate:self queue:_sampleQueue];

	_photoOutput = [[AVCapturePhotoOutput alloc] init];

	[_session beginConfiguration];
	if ([_session canSetSessionPreset:AVCaptureSessionPresetPhoto]) {
		_session.sessionPreset = AVCaptureSessionPresetPhoto;
	}
	if ([_session canAddInput:_currentInput]) {
		[_session addInput:_currentInput];
	}
	if ([_session canAddOutput:_videoOutput]) {
		[_session addOutput:_videoOutput];
	}
	if ([_session canAddOutput:_photoOutput]) {
		[_session addOutput:_photoOutput];
	}
	[_session commitConfiguration];

	_phase = PHASE_BACK_PREVIEW;
	[_session startRunning];

	double dl = mono_sec() + 12.0;
	while (mono_sec() < dl) {
		if (_backFrames >= 14 && _backMaxChangedSamples >= 500) {
			break;
		}
		usleep(100000);
	}
	cam_log("[cam-test] Back preview: frames=%d size=%dx%d mean=%.2f range=[%d..%d] changed_grid=%zu/%zu\n",
	    _backFrames, _backWidth, _backHeight, _backMeanLuma, _backMinLuma, _backMaxLuma,
	    _backMaxChangedSamples, _backRefCount);
	back_preview_ok = (_backFrames >= 10 && _backWidth >= 640 && _backHeight >= 480 &&
	    _backMeanLuma > 0.5 && _backMaxChangedSamples >= 500);

	/* ---- 2. 后置主摄 IMX800 拍照输出真实 JPEG ---- */
	if (back_preview_ok) {
		[self updateBanner:@"CamTest [2/4]: Back Camera Still Photo JPEG..."];
		_photoSem = dispatch_semaphore_create(0);
		_photoJPEGData = nil;
		_photoError = nil;
		AVCapturePhotoSettings *ps = [AVCapturePhotoSettings photoSettings];
		[_photoOutput capturePhotoWithSettings:ps delegate:self];
		long wait_rc = dispatch_semaphore_wait(_photoSem, dispatch_time(DISPATCH_TIME_NOW, (int64_t)(12.0 * NSEC_PER_SEC)));
		int jpg_w = 0, jpg_h = 0;
		double jpg_mean = 0.0;
		if (wait_rc == 0 && _photoJPEGData != nil && _photoError == nil) {
			[_photoJPEGData writeToFile:@"/private/var/tmp/cam_back_photo.jpg" atomically:YES];
			photo_ok = verify_jpeg_data(_photoJPEGData, &jpg_w, &jpg_h, &jpg_mean);
		}
		cam_log("[cam-test] Back photo: wait_rc=%ld bytes=%lu err=%s decoded=%dx%d mean=%.2f ok=%d\n",
		    wait_rc, (unsigned long)(_photoJPEGData ? _photoJPEGData.length : 0),
		    _photoError ? _photoError.localizedDescription.UTF8String : "none",
		    jpg_w, jpg_h, jpg_mean, (int)photo_ok);
	}

	/* ---- 3. 后置主摄录制 >=2.2s 真实 H.264 MOV 视频 ---- */
	if (back_preview_ok) {
		[self updateBanner:@"CamTest [3/4]: Recording 2.3s H.264 MOV Video..."];
		NSURL *movURL = [NSURL fileURLWithPath:@"/private/var/tmp/cam_back_video.mov"];
		NSError *werr = nil;
		_assetWriter = [[AVAssetWriter alloc] initWithURL:movURL fileType:AVFileTypeQuickTimeMovie error:&werr];
		/* 与摄像头实际预览分辨率精确对齐，零缩放直通 OpenH264 编码器，不触发 AppleM2ScalerCSCDriver */
		int enc_w = (_backWidth >= 640 ? _backWidth : 1504) & ~1;
		int enc_h = (_backHeight >= 480 ? _backHeight : 1128) & ~1;
		NSDictionary *vset = @{
			AVVideoCodecKey: AVVideoCodecTypeH264,
			AVVideoWidthKey: @(enc_w),
			AVVideoHeightKey: @(enc_h),
			AVVideoCompressionPropertiesKey: @{
				AVVideoAverageBitRateKey: @(4000000),
				AVVideoMaxKeyFrameIntervalKey: @(30),
			},
		};
		_writerInput = [AVAssetWriterInput assetWriterInputWithMediaType:AVMediaTypeVideo outputSettings:vset];
		_writerInput.expectsMediaDataInRealTime = YES;
		if (_assetWriter && !werr && [_assetWriter canAddInput:_writerInput]) {
			[_assetWriter addInput:_writerInput];
			if ([_assetWriter startWriting]) {
				_writerSessionStarted = NO;
				_videoFramesWritten = 0;
				_videoSem = dispatch_semaphore_create(0);
				_phase = PHASE_BACK_VIDEO;

				(void)dispatch_semaphore_wait(_videoSem, dispatch_time(DISPATCH_TIME_NOW, (int64_t)(10.0 * NSEC_PER_SEC)));
				_phase = PHASE_IDLE;
				_videoSem = nil;

				dispatch_semaphore_t finSem = dispatch_semaphore_create(0);
				[_writerInput markAsFinished];
				[_assetWriter finishWritingWithCompletionHandler:^{
					dispatch_semaphore_signal(finSem);
				}];
				(void)dispatch_semaphore_wait(finSem, dispatch_time(DISPATCH_TIME_NOW, (int64_t)(6.0 * NSEC_PER_SEC)));
			}
		}

		struct stat st;
		long long mov_bytes = (stat("/private/var/tmp/cam_back_video.mov", &st) == 0) ? (long long)st.st_size : 0;
		AVURLAsset *asset = [AVURLAsset URLAssetWithURL:movURL options:nil];
		NSArray *vtracks = [asset tracksWithMediaType:AVMediaTypeVideo];
		double dur_sec = CMTimeGetSeconds(asset.duration);
		if (isnan(dur_sec) || isinf(dur_sec)) {
			dur_sec = 0.0;
		}
		video_ok = (mov_bytes > 10240 && vtracks.count >= 1 && dur_sec >= 2.0 && _videoFramesWritten >= 20);
		NSError *finalErr = _assetWriter ? _assetWriter.error : werr;
		cam_log("[cam-test] Back video: size=%dx%d frames_written=%d bytes=%lld tracks=%lu duration=%.2fs writer_status=%ld err=%s ok=%d\n",
		    enc_w, enc_h, _videoFramesWritten, mov_bytes, (unsigned long)vtracks.count, dur_sec,
		    (long)(_assetWriter ? _assetWriter.status : -1),
		    finalErr ? finalErr.description.UTF8String : "none", (int)video_ok);
		_assetWriter = nil;
		_writerInput = nil;
	}

	/* ---- 4. 切换前置摄像头 OV32C 预览帧流测试 ---- */
	[self updateBanner:@"CamTest [4/4]: Switching to Front Camera (OV32C)..."];
	AVCaptureDevice *frontDev = [self findCameraAtPosition:AVCaptureDevicePositionFront];
	if (!frontDev) {
		cam_log("[cam-test] FAIL: No front camera device found!\n");
	} else {
		cam_log("[cam-test] Front device: name=\"%s\" id=%s\n", frontDev.localizedName.UTF8String, frontDev.uniqueID.UTF8String);
		NSError *ferr = nil;
		AVCaptureDeviceInput *frontInput = [AVCaptureDeviceInput deviceInputWithDevice:frontDev error:&ferr];
		if (!frontInput || ferr) {
			cam_log("[cam-test] FAIL: front deviceInput error: %s\n", ferr ? ferr.localizedDescription.UTF8String : "nil");
		} else {
			_phase = PHASE_IDLE;
			[_session beginConfiguration];
			if (_currentInput) {
				[_session removeInput:_currentInput];
			}
			if ([_session canAddInput:frontInput]) {
				[_session addInput:frontInput];
				_currentInput = frontInput;
			}
			[_session commitConfiguration];

			_frontFrames = 0;
			_frontMaxChangedSamples = 0;
			_phase = PHASE_FRONT_PREVIEW;

			double fdl = mono_sec() + 12.0;
			while (mono_sec() < fdl) {
				if (_frontFrames >= 12 && _frontMaxChangedSamples >= 500) {
					break;
				}
				usleep(100000);
			}
			_phase = PHASE_IDLE;
			cam_log("[cam-test] Front preview: frames=%d size=%dx%d mean=%.2f range=[%d..%d] changed_grid=%zu/%zu\n",
			    _frontFrames, _frontWidth, _frontHeight, _frontMeanLuma, _frontMinLuma, _frontMaxLuma,
			    _frontMaxChangedSamples, _frontRefCount);
			front_preview_ok = (_frontFrames >= 8 && _frontWidth >= 640 && _frontHeight >= 480 &&
			    _frontMeanLuma > 0.5 && _frontMaxChangedSamples >= 500);
		}
	}
	} while (0);

	_phase = PHASE_DONE;
	if (_session.running) {
		[_session stopRunning];
	}
	free(_backRefGrid);
	_backRefGrid = NULL;
	free(_frontRefGrid);
	_frontRefGrid = NULL;

	cam_log("cam_back_preview=%s\n", back_preview_ok ? "PASS" : "FAIL");
	cam_log("cam_photo=%s\n", photo_ok ? "PASS" : "FAIL");
	cam_log("cam_video=%s\n", video_ok ? "PASS" : "FAIL");
	cam_log("cam_front_preview=%s\n", front_preview_ok ? "PASS" : "FAIL");
	cam_log("DONE=1\n");

	__block NSString *reportText = nil;
	dispatch_sync(g_log_q, ^{
		reportText = [g_log_lines copy];
	});
	[reportText writeToFile:@"/private/var/tmp/cam_autotest.txt.tmp"
	             atomically:NO
	               encoding:NSUTF8StringEncoding
	                  error:nil];
	rename("/private/var/tmp/cam_autotest.txt.tmp", "/private/var/tmp/cam_autotest.txt");
	sync();

	[self updateBanner:[NSString stringWithFormat:@"CamTest Done:\nback=%s photo=%s\nvideo=%s front=%s",
	    back_preview_ok ? "PASS" : "FAIL",
	    photo_ok ? "PASS" : "FAIL",
	    video_ok ? "PASS" : "FAIL",
	    front_preview_ok ? "PASS" : "FAIL"]];
	usleep(500000);
	exit((back_preview_ok && photo_ok && video_ok && front_preview_ok) ? 0 : 1);
}

@end

@interface CamTestAppDelegate : UIResponder <UIApplicationDelegate>
@property (nonatomic, strong) UIWindow *window;
@end

@implementation CamTestAppDelegate
- (BOOL)application:(UIApplication *)application didFinishLaunchingWithOptions:(NSDictionary *)launchOptions
{
	(void)application;
	(void)launchOptions;
	self.window = [[UIWindow alloc] initWithFrame:[UIScreen mainScreen].bounds];
	self.window.rootViewController = [[CamTestController alloc] init];
	[self.window makeKeyAndVisible];
	return YES;
}
@end

int
main(int argc, char *argv[])
{
	setvbuf(stdout, NULL, _IONBF, 0);
	g_console_fd = open("/dev/console", O_WRONLY | O_NOCTTY);
	g_log_q = dispatch_queue_create("com.hakios.camtest.log", DISPATCH_QUEUE_SERIAL);
	g_log_lines = [[NSMutableString alloc] init];
	@autoreleasepool {
		return UIApplicationMain(argc, argv, nil, NSStringFromClass([CamTestAppDelegate class]));
	}
}
