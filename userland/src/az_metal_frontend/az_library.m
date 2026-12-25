/*
 * AdrenoZero-Metal 着色器库、函数特化、管线状态与反射 MRC 壳层 (az_library.m)
 *
 * 关键特性：
 *   1. 薄解 MTLB 容器（含 externFunctionNames TYPE=5 CoreImage DAG 查询），编译工作全交底层 az_ir3_compiler；
 *   2. iOS 16.5 系统 MTLCompiler.framework 实时 MSL 编译与 Function Stitching 桥接：
 *      - 独立 16 MiB pthread 栈防止 libGPUCompilerImplLazy 递归爆栈；
 *      - 严格封顶 -std=metal3.0（彻底根治 m2v 硬传 -std=metal3.1 导致 QQ 编译失败）；
 *      - SHA-256 磁盘缓存 (Library/Caches/az-msl-cache/) 避免二次冷编译；
 *   3. 完整支持 MTLFunctionConstantValues (index/name + zero_rest 重试) 与 Pipeline Reflection。
 */
#include "az_frontend_internal.h"

#include <CommonCrypto/CommonDigest.h>
#include <dlfcn.h>
#include <mach-o/dyld.h>
#include <mach-o/getsect.h>
#include <mach-o/loader.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

Class g_az_cls_func = Nil;
Class g_az_cls_render_pso = Nil;
Class g_az_cls_compute_pso = Nil;

/* ---- iOS 16.5 MTLFunctionConstantValues 私有安全访问协议 ---- */
@interface MTLFunctionConstantValues (AZPrivateAccess)
- (NSArray *)newIndexedConstantArray;
- (NSArray *)newNamedConstantArray;
@end

@protocol AZConstantValueItem
- (NSUInteger)dataType;
- (void *)data;
- (NSUInteger)index;
- (NSString *)name;
@end

@protocol AZDeviceStitchingSPI
- (NSString *)newDagStringWithGraphs:(NSArray<MTLFunctionStitchingGraph *> *)graphs;
@end

static bool
az_check_method_abi(id obj, SEL sel, const char *expected_enc)
{
	if (obj == nil) {
		return false;
	}
	Method m = class_getInstanceMethod(object_getClass(obj), sel);
	return m != NULL && method_getTypeEncoding(m) != NULL && strcmp(method_getTypeEncoding(m), expected_enc) == 0;
}

static uint32_t
az_constant_type_bytes(NSUInteger dt)
{
	switch ((uint32_t)dt) {
	case 3:  case 29: case 33: return 4u;  /* Float / Int / UInt */
	case 4:  case 30: case 34: return 8u;  /* Float2 / Int2 / UInt2 */
	case 5:  case 31: case 35: return 12u; /* Float3 / Int3 / UInt3 */
	case 6:  case 32: case 36: return 16u; /* Float4 / Int4 / UInt4 */
	case 16: case 37: case 41: return 2u;  /* Half / Short / UShort */
	case 17: case 38: case 42: return 4u;  /* Half2 / Short2 / UShort2 */
	case 18: case 39: case 43: return 6u;  /* Half3 / Short3 / UShort3 */
	case 19: case 40: case 44: return 8u;  /* Half4 / Short4 / UShort4 */
	case 45: case 49: case 53: return 1u;  /* Char / UChar / Bool */
	case 46: case 50: case 54: return 2u;  /* Char2 / UChar2 / Bool2 */
	case 47: case 51: case 55: return 3u;  /* Char3 / UChar3 / Bool3 */
	case 48: case 52: case 56: return 4u;  /* Char4 / UChar4 / Bool4 */
	case 81: case 85: return 8u;           /* Long / ULong */
	case 82: case 86: return 16u;          /* Long2 / ULong2 */
	case 84: case 88: return 32u;          /* Long4 / ULong4 */
	default: return 0u;
	}
}

/* ============================================================================
 * iOS 16.5 MTLCompiler.framework 桥接 (16 MiB 栈 + SHA-256 磁盘缓存 + -std=metal3.0)
 * ============================================================================ */

typedef void (^az_codegen_reply_t)(int32_t status, const void *reply, size_t length, const char *message);
typedef void *(*az_cg_create_fn)(const char *name);
typedef void (*az_cg_build_fn)(void *svc, void *ctx, uint32_t req_type, const void *req, size_t len, az_codegen_reply_t reply);

typedef struct az_stack_run_arg {
	void (^block)(void);
} az_stack_run_arg_t;

static void *
az_large_stack_entry(void *raw)
{
	az_stack_run_arg_t *arg = (az_stack_run_arg_t *)raw;
	NSAutoreleasePool *pool = [[NSAutoreleasePool alloc] init];
	if (arg != NULL && arg->block != nil) {
		arg->block();
	}
	[pool drain];
	return NULL;
}

static void
az_run_on_16mb_stack(void (^body)(void))
{
	pthread_attr_t attr;
	pthread_t tid;
	if (pthread_attr_init(&attr) != 0) {
		body();
		return;
	}
	az_stack_run_arg_t arg = { body };
	bool spawned = (pthread_attr_setstacksize(&attr, 16u << 20) == 0 &&
	                pthread_create(&tid, &attr, az_large_stack_entry, &arg) == 0);
	pthread_attr_destroy(&attr);
	if (spawned) {
		pthread_join(tid, NULL);
	} else {
		body();
	}
}

typedef struct az_msl_cache_hdr {
	uint32_t magic;
	uint32_t warning_bytes;
	uint64_t metallib_bytes;
	uint8_t  digest[CC_SHA256_DIGEST_LENGTH];
} az_msl_cache_hdr_t;

#define AZ_MSL_CACHE_MAGIC 0x31435A41u /* "AZC1" */

static NSString *
az_msl_cache_file_path(const uint8_t uuid[16], uint32_t req_type, const void *req, size_t req_len)
{
	static NSString *s_dir = nil;
	static dispatch_once_t s_once;
	dispatch_once(&s_once, ^{
		if (getenv("AZ_METAL_NO_MSL_CACHE") != NULL) {
			return;
		}
		NSArray *dirs = NSSearchPathForDirectoriesInDomains(NSCachesDirectory, NSUserDomainMask, YES);
		NSString *base = [dirs count] > 0 ? [dirs objectAtIndex:0] : NSTemporaryDirectory();
		NSString *path = [base stringByAppendingPathComponent:@"az-msl-cache"];
		if ([[NSFileManager defaultManager] createDirectoryAtPath:path withIntermediateDirectories:YES
		                                               attributes:nil error:nil]) {
			s_dir = [path retain];
		}
	});
	if (s_dir == nil) {
		return nil;
	}
	CC_SHA256_CTX ctx;
	CC_SHA256_Init(&ctx);
	CC_SHA256_Update(&ctx, uuid, 16u);
	CC_SHA256_Update(&ctx, &req_type, (CC_LONG)sizeof(req_type));
	CC_SHA256_Update(&ctx, req, (CC_LONG)req_len);
	uint8_t digest[CC_SHA256_DIGEST_LENGTH];
	CC_SHA256_Final(digest, &ctx);

	char hex[CC_SHA256_DIGEST_LENGTH * 2 + 8];
	for (size_t i = 0u; i < CC_SHA256_DIGEST_LENGTH; i++) {
		snprintf(hex + i * 2u, 3u, "%02x", digest[i]);
	}
	strlcat(hex, ".reply", sizeof(hex));
	return [s_dir stringByAppendingPathComponent:[NSString stringWithUTF8String:hex]];
}

static bool
az_msl_cache_read(NSString *path, NSData **outLib, NSString **outWarn)
{
	if (path == nil) {
		return false;
	}
	NSData *file = [NSData dataWithContentsOfFile:path options:NSDataReadingMappedIfSafe error:nil];
	if (file == nil || [file length] < sizeof(az_msl_cache_hdr_t)) {
		return false;
	}
	az_msl_cache_hdr_t hdr;
	memcpy(&hdr, [file bytes], sizeof(hdr));
	if (hdr.magic != AZ_MSL_CACHE_MAGIC || hdr.metallib_bytes == 0ULL ||
	    sizeof(hdr) + (uint64_t)hdr.warning_bytes + hdr.metallib_bytes != [file length]) {
		return false;
	}
	const uint8_t *payload = (const uint8_t *)[file bytes] + sizeof(hdr);
	uint8_t digest[CC_SHA256_DIGEST_LENGTH];
	CC_SHA256(payload, (CC_LONG)(hdr.warning_bytes + hdr.metallib_bytes), digest);
	if (memcmp(digest, hdr.digest, sizeof(digest)) != 0) {
		return false;
	}
	if (outWarn != NULL) {
		*outWarn = hdr.warning_bytes > 0u
		    ? [[[NSString alloc] initWithBytes:payload length:hdr.warning_bytes encoding:NSUTF8StringEncoding] autorelease]
		    : nil;
	}
	*outLib = [NSData dataWithBytes:payload + hdr.warning_bytes length:(NSUInteger)hdr.metallib_bytes];
	return true;
}

static void
az_msl_cache_write(NSString *path, NSData *metallib, NSString *warnings)
{
	if (path == nil || [metallib length] == 0u) {
		return;
	}
	NSData *warnData = warnings != nil ? [warnings dataUsingEncoding:NSUTF8StringEncoding] : nil;
	az_msl_cache_hdr_t hdr;
	memset(&hdr, 0, sizeof(hdr));
	hdr.magic = AZ_MSL_CACHE_MAGIC;
	hdr.warning_bytes = (uint32_t)[warnData length];
	hdr.metallib_bytes = (uint64_t)[metallib length];

	NSMutableData *buf = [NSMutableData dataWithCapacity:sizeof(hdr) + hdr.warning_bytes + [metallib length]];
	[buf appendBytes:&hdr length:sizeof(hdr)];
	if ([warnData length] > 0u) {
		[buf appendData:warnData];
	}
	[buf appendData:metallib];
	uint8_t *raw = (uint8_t *)[buf mutableBytes];
	CC_SHA256(raw + sizeof(hdr), (CC_LONG)(hdr.warning_bytes + hdr.metallib_bytes),
	    ((az_msl_cache_hdr_t *)raw)->digest);

	NSString *tmp = [path stringByAppendingFormat:@".%d.%u.tmp", getpid(), (unsigned)pthread_mach_thread_np(pthread_self())];
	if (![buf writeToFile:tmp atomically:NO] || rename([tmp fileSystemRepresentation], [path fileSystemRepresentation]) != 0) {
		unlink([tmp fileSystemRepresentation]);
	}
}

static NSData *
az_codegen_request(uint32_t req_type, const void *req, size_t req_len, NSString **outWarn, NSString **outErr)
{
	static void *s_svc = NULL;
	static az_cg_build_fn s_build = NULL;
	static uint8_t s_uuid[16];
	static pthread_mutex_t s_lock = PTHREAD_MUTEX_INITIALIZER;
	static dispatch_once_t s_once;

	dispatch_once(&s_once, ^{
		static const char kFw[] = "/System/Library/PrivateFrameworks/MTLCompiler.framework";
		char path[512];
		snprintf(path, sizeof(path), "%s/MTLCompiler", kFw);
		void *lib = dlopen(path, RTLD_NOW);
		if (lib == NULL) {
			static const char kPre[] = "/System/Library/PrivateFrameworks/MTLCompiler.framework/Versions/";
			for (uint32_t i = 0u, n = _dyld_image_count(); i < n && lib == NULL; i++) {
				const char *img = _dyld_get_image_name(i);
				if (img == NULL || strstr(img, "/Metal.framework/") == NULL) {
					continue;
				}
				unsigned long sz = 0u;
				const char *strs = (const char *)getsectiondata(
				    (const struct mach_header_64 *)_dyld_get_image_header(i), "__TEXT", "__cstring", &sz);
				for (unsigned long at = 0u; strs != NULL && at + sizeof(kPre) < sz;) {
					const char *s = strs + at;
					size_t l = strnlen(s, sz - at);
					if (strncmp(s, kPre, sizeof(kPre) - 1u) == 0 && l > sizeof(kPre) &&
					    strcmp(s + l - 12u, "/MTLCompiler") == 0) {
						strlcpy(path, s, sizeof(path));
						lib = dlopen(path, RTLD_NOW);
						break;
					}
					at += l + 1u;
				}
			}
		}
		if (lib == NULL) {
			snprintf(path, sizeof(path), "%s/Versions/Current/MTLCompiler", kFw);
			lib = dlopen(path, RTLD_NOW);
		}
		if (lib != NULL) {
			az_cg_create_fn create = (az_cg_create_fn)dlsym(lib, "MTLCodeGenServiceCreate");
			s_build = (az_cg_build_fn)dlsym(lib, "MTLCodeGenServiceBuildRequest");
			if (create != NULL && s_build != NULL) {
				s_svc = create("adrenozero-metal");
				Dl_info info;
				if (dladdr((const void *)s_build, &info) != 0 && info.dli_fbase != NULL) {
					const struct mach_header_64 *mh = (const struct mach_header_64 *)info.dli_fbase;
					const uint8_t *lc = (const uint8_t *)(mh + 1);
					for (uint32_t k = 0u; k < mh->ncmds; k++) {
						const struct load_command *c = (const struct load_command *)lc;
						if (c->cmd == LC_UUID) {
							memcpy(s_uuid, ((const struct uuid_command *)c)->uuid, 16u);
							break;
						}
						lc += c->cmdsize;
					}
				}
			}
		}
	});

	if (s_svc == NULL || s_build == NULL) {
		if (outErr != NULL) {
			*outErr = @"MTLCompiler.framework unavailable";
		}
		return nil;
	}

	NSString *cachePath = az_msl_cache_file_path(s_uuid, req_type, req, req_len);
	NSData *cachedLib = nil;
	NSString *cachedWarn = nil;
	if (az_msl_cache_read(cachePath, &cachedLib, &cachedWarn)) {
		if (outWarn != NULL) {
			*outWarn = cachedWarn;
		}
		return cachedLib;
	}

	__block NSData *resultLib = nil;
	__block NSString *resultWarn = nil;
	__block NSString *resultErr = nil;
	__block bool answered = false;

	pthread_mutex_lock(&s_lock);
	az_run_on_16mb_stack(^{
		s_build(s_svc, NULL, req_type, req, req_len,
		    ^(int32_t status, const void *reply, size_t length, const char *why) {
			answered = true;
			uint32_t hdr_sz = 0u, warn_sz = 0u;
			if (reply != NULL && length >= 16u) {
				memcpy(&hdr_sz, (const uint8_t *)reply + 8u, 4u);
				memcpy(&warn_sz, (const uint8_t *)reply + 12u, 4u);
			}
			if (status != 0 || reply == NULL || length < 16u || (uint64_t)hdr_sz + warn_sz > length) {
				resultErr = (why != NULL && why[0] != '\0')
				    ? [[NSString alloc] initWithUTF8String:why]
				    : [[NSString alloc] initWithFormat:@"MTLCompiler failed (status %d)", status];
				return;
			}
			if (warn_sz > 0u) {
				resultWarn = [[NSString alloc] initWithBytes:(const uint8_t *)reply + hdr_sz
				                                      length:warn_sz
				                                    encoding:NSUTF8StringEncoding];
			}
			resultLib = [[NSData alloc] initWithBytes:(const uint8_t *)reply + hdr_sz + warn_sz
			                                   length:length - hdr_sz - warn_sz];
		});
	});
	pthread_mutex_unlock(&s_lock);

	if (!answered && resultErr == nil) {
		resultErr = [@"MTLCompiler did not respond" retain];
	}
	if (outWarn != NULL) {
		*outWarn = [resultWarn autorelease];
	} else {
		[resultWarn release];
	}
	if (resultErr != nil) {
		if (outErr != NULL) {
			*outErr = [resultErr autorelease];
		} else {
			[resultErr release];
		}
		[resultLib release];
		return nil;
	}
	if (resultLib != nil) {
		az_msl_cache_write(cachePath, resultLib, outWarn != NULL ? *outWarn : nil);
	}
	return [resultLib autorelease];
}

static NSString *
az_quote_compile_arg(NSString *s)
{
	NSCharacterSet *cs = [NSCharacterSet characterSetWithCharactersInString:@" \t\"\\'"];
	if ([s rangeOfCharacterFromSet:cs].location == NSNotFound) {
		return s;
	}
	NSString *esc = [[s stringByReplacingOccurrencesOfString:@"\\" withString:@"\\\\"]
	    stringByReplacingOccurrencesOfString:@"\"" withString:@"\\\""];
	return [NSString stringWithFormat:@"\"%@\"", esc];
}

NSData *
az_fe_compile_msl_source(NSString *source, MTLCompileOptions *options, NSString **outWarnings, NSString **outError)
{
	if (source == nil) {
		if (outError != NULL) {
			*outError = @"nil MSL source";
		}
		return nil;
	}
	NSMutableArray *args = [NSMutableArray arrayWithObjects:@"--driver-mode=metal", @"-x", @"metal", nil];

	/* 关键修复：iOS 16.5 MTLCompiler 最高支持 metal3.0，绝不传递 metal3.1（彻底消除 QQ 编译报错） */
	uint32_t ver = (options != nil) ? (uint32_t)[options languageVersion] : 0u;
	char stdFlag[32];
	az_cmd_format_msl_std_flag(ver, stdFlag, sizeof(stdFlag));
	[args addObject:[NSString stringWithUTF8String:stdFlag]];

	BOOL fastMath = YES;
	if (options != nil && [options respondsToSelector:@selector(fastMathEnabled)]) {
		fastMath = ((BOOL (*)(id, SEL))objc_msgSend)(options, @selector(fastMathEnabled));
	}
	[args addObject:fastMath ? @"-ffast-math" : @"-fno-fast-math"];
	if (options != nil && [options preserveInvariance]) {
		[args addObject:@"-fpreserve-invariance"];
	}
	if (options != nil && [options respondsToSelector:@selector(optimizationLevel)]) {
		NSInteger opt = ((NSInteger (*)(id, SEL))objc_msgSend)(options, @selector(optimizationLevel));
		if (opt == 1) {
			[args addObject:@"-Os"];
		}
	}
	NSDictionary *macros = options != nil ? [options preprocessorMacros] : nil;
	for (NSString *k in macros) {
		id v = [macros objectForKey:k];
		[args addObject:az_quote_compile_arg([NSString stringWithFormat:@"-D%@=%@", k, v])];
	}
	NSString *modCache = [NSTemporaryDirectory() stringByAppendingPathComponent:@"az-msl-mods"];
	[args addObject:az_quote_compile_arg([@"-fmodules-cache-path=" stringByAppendingString:modCache])];

	NSString *argStr = [args componentsJoinedByString:@" "];
	NSData *srcData = [source dataUsingEncoding:NSUTF8StringEncoding];
	const char *optC = [argStr UTF8String];
	uint64_t srcBytes = ([srcData length] + 1ULL + 3ULL) & ~3ULL;
	uint64_t optBytes = strlen(optC) + 1ULL;
	size_t total = (size_t)(16ULL + srcBytes + optBytes);
	uint8_t *req = (uint8_t *)calloc(1u, total);
	if (req == NULL) {
		if (outError != NULL) {
			*outError = @"out of memory preparing MSL request";
		}
		return nil;
	}
	memcpy(req, &srcBytes, 8u);
	memcpy(req + 8u, &optBytes, 8u);
	memcpy(req + 16u, [srcData bytes], [srcData length]);
	memcpy(req + 16u + srcBytes, optC, (size_t)optBytes);

	NSData *out = az_codegen_request(13u, req, total, outWarnings, outError);
	free(req);
	return out;
}

NSData *
az_fe_stitch_library(id deviceObj, MTLStitchedLibraryDescriptor *desc, NSString **outWarnings, NSString **outError)
{
	NSArray *graphs = [desc functionGraphs];
	NSArray *funcs = [desc functions];
	if ([graphs count] == 0u || [funcs count] == 0u) {
		if (outError != NULL) {
			*outError = @"stitched library requires graphs and functions";
		}
		return nil;
	}
	if (![deviceObj respondsToSelector:@selector(newDagStringWithGraphs:)]) {
		if (outError != NULL) {
			*outError = @"device lacks newDagStringWithGraphs:";
		}
		return nil;
	}
	NSString *dag = [(id<AZDeviceStitchingSPI>)deviceObj newDagStringWithGraphs:graphs];
	if ([dag length] == 0u) {
		[dag release];
		if (outError != NULL) {
			*outError = @"empty DAG string";
		}
		return nil;
	}

	NSMutableData *req = [NSMutableData dataWithCapacity:4096u];
	uint32_t tag = 0x64616720u; /* 'dag ' */
	const char *dagC = [dag UTF8String];
	[req appendBytes:&tag length:4u];
	[req appendBytes:dagC length:strlen(dagC) + 1u];
	[dag release];

	tag = 0x6e756d66u; /* 'numf' */
	uint32_t fcnt = (uint32_t)[funcs count];
	[req appendBytes:&tag length:4u];
	[req appendBytes:&fcnt length:4u];

	for (id f in funcs) {
		if (!az_is_func_obj(f)) {
			if (outError != NULL) {
				*outError = @"foreign function in stitched descriptor";
			}
			return nil;
		}
		AZMetalFunction *fn = (AZMetalFunction *)f;
		size_t bcLen = 0u;
		const void *bc = fn->_handle != NULL ? az_func_bitcode(fn->_handle, &bcLen) : NULL;
		if (bc == NULL || bcLen == 0u) {
			if (outError != NULL) {
				*outError = @"stitched function missing bitcode";
			}
			return nil;
		}
		tag = 0x62697463u; /* 'bitc' */
		uint32_t bsz = (uint32_t)bcLen;
		[req appendBytes:&tag length:4u];
		[req appendBytes:&bsz length:4u];
		[req appendBytes:bc length:bcLen];
	}

	return az_codegen_request(14u, [req bytes], [req length], outWarnings, outError);
}

/* ============================================================================
 * AZMetalFunction
 * ============================================================================ */

@implementation AZMetalFunction

+ (void)initialize
{
	if (self == [AZMetalFunction class]) {
		g_az_cls_func = self;
		az_fe_adopt_protocol(self, @protocol(MTLFunction), "MTLFunction");
		az_fe_adopt_protocol(self, objc_getProtocol("MTLFunctionSPI"), "MTLFunctionSPI");
	}
}

- (instancetype)initWithDevice:(AZMetalDevice *)device library:(AZMetalLibrary *)library
                        handle:(az_func_t *)handle name:(NSString *)name
                          type:(MTLFunctionType)type constValues:(MTLFunctionConstantValues *)constValues
{
	self = [super init];
	if (self != nil) {
		_device = [device retain];
		_library = [library retain];
		_handle = handle;
		_name = [name copy];
		_functionType = type;
		_constValues = [constValues copy];
	}
	return self;
}

- (void)dealloc
{
	if (_handle != NULL) {
		az_func_release(_handle);
		_handle = NULL;
	}
	[_constValues release];
	[_label release];
	[_name release];
	[_library release];
	[_device release];
	[super dealloc];
}

- (id<MTLDevice>)device { return (id<MTLDevice>)_device; }
- (NSString *)name { return _name; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label
{
	if (_label != label) {
		NSString *copy = [label copy];
		[_label release];
		_label = copy;
	}
}
- (MTLFunctionType)functionType { return _functionType; }
- (MTLFunctionOptions)options { return MTLFunctionOptionNone; }
- (MTLPatchType)patchType { return MTLPatchTypeNone; }
- (NSInteger)patchControlPointCount { return -1; }
- (NSArray<MTLVertexAttribute *> *)vertexAttributes { return nil; }
- (NSArray<MTLAttribute *> *)stageInputAttributes { return nil; }
- (NSDictionary<NSString *, MTLFunctionConstant *> *)functionConstantsDictionary { return [NSDictionary dictionary]; }

- (NSData *)bitcodeData
{
	size_t sz = 0u;
	const void *bc = _handle != NULL ? az_func_bitcode(_handle, &sz) : NULL;
	if (bc == NULL || sz == 0u) {
		return nil;
	}
	return [NSData dataWithBytes:bc length:sz];
}

- (const void *)bitCodeHash
{
	if (!_hasHash) {
		size_t sz = 0u;
		const void *bc = _handle != NULL ? az_func_bitcode(_handle, &sz) : NULL;
		if (bc != NULL && sz > 0u) {
			CC_SHA256(bc, (CC_LONG)sz, _bitcodeHash);
		} else {
			const char *n = _name != nil ? [_name UTF8String] : "";
			CC_SHA256(n, (CC_LONG)strlen(n), _bitcodeHash);
		}
		_hasHash = YES;
	}
	return _bitcodeHash;
}

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
- (id<MTLArgumentEncoder>)newArgumentEncoderWithBufferIndex:(NSUInteger)bufferIndex
{
	return [self newArgumentEncoderWithBufferIndex:bufferIndex reflection:NULL];
}

- (id<MTLArgumentEncoder>)newArgumentEncoderWithBufferIndex:(NSUInteger)bufferIndex
                                                 reflection:(MTLAutoreleasedArgument *)reflection
{
	(void)bufferIndex;
	if (reflection != NULL) {
		*reflection = nil;
	}
	AZ_FE_ONCE("AZMetalFunction newArgumentEncoderWithBufferIndex: not implemented yet, returning nil");
	return nil;
}
#pragma clang diagnostic pop

AZ_FE_SAFE_FORWARDING_WITH_BASE("_MTLFunction")

@end

/* ============================================================================
 * AZMetalLibrary
 * ============================================================================ */

@implementation AZMetalLibrary

+ (void)initialize
{
	if (self == [AZMetalLibrary class]) {
		az_fe_adopt_protocol(self, @protocol(MTLLibrary), "MTLLibrary");
		az_fe_adopt_protocol(self, objc_getProtocol("MTLLibrarySPI"), "MTLLibrarySPI");
	}
}

- (instancetype)initWithDevice:(AZMetalDevice *)device handle:(az_lib_t *)handle
                       storage:(id)storage bytes:(const uint8_t *)bytes length:(size_t)length
{
	self = [super init];
	if (self != nil) {
		_device = [device retain];
		_handle = handle;
		_backingStorage = [storage retain];
		_bytes = bytes;
		_length = length;
	}
	return self;
}

- (void)dealloc
{
	if (_handle != NULL) {
		az_lib_release(_handle);
		_handle = NULL;
	}
	[_label release];
	[_backingStorage release];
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
- (MTLLibraryType)type { return MTLLibraryTypeExecutable; }
- (NSString *)installName { return nil; }

- (NSArray<NSString *> *)functionNames
{
	if (_handle == NULL) {
		return [NSArray array];
	}
	uint32_t n = az_lib_function_count(_handle);
	NSMutableArray *arr = [NSMutableArray arrayWithCapacity:n];
	for (uint32_t i = 0u; i < n; i++) {
		const char *nm = az_lib_function_name(_handle, i);
		if (nm != NULL) {
			[arr addObject:[NSString stringWithUTF8String:nm]];
		}
	}
	return arr;
}

/* 扫描 MTLB 中外部链接 TYPE=5 条目，支持 CoreImage precompiled DAG */
- (NSArray<NSString *> *)externFunctionNames
{
	if (_bytes == NULL || _length < 88u || memcmp(_bytes, "MTLB", 4u) != 0) {
		return [NSArray array];
	}
	uint64_t listAt = 0ULL;
	memcpy(&listAt, _bytes + 24u, 8u);
	if (listAt > _length - 4u) {
		return [NSArray array];
	}
	uint32_t count = 0u;
	memcpy(&count, _bytes + listAt, 4u);
	size_t at = (size_t)listAt + 4u;
	NSMutableArray *out = [NSMutableArray array];

	for (uint32_t i = 0u; i < count && at + 4u <= _length; i++) {
		uint32_t recSz = 0u;
		memcpy(&recSz, _bytes + at, 4u);
		if (recSz < 8u || recSz > _length - at) {
			break;
		}
		size_t end = at + recSz;
		const char *namePtr = NULL;
		size_t nameLen = 0u;
		int ftype = -1;
		for (size_t t = at + 4u; t + 4u <= end && memcmp(_bytes + t, "ENDT", 4u) != 0;) {
			if (t + 6u > end) {
				break;
			}
			uint16_t n = 0u;
			memcpy(&n, _bytes + t + 4u, 2u);
			if (n > end - (t + 6u)) {
				break;
			}
			const uint8_t *v = _bytes + t + 6u;
			if (memcmp(_bytes + t, "NAME", 4u) == 0) {
				namePtr = (const char *)v;
				nameLen = strnlen(namePtr, n);
			} else if (memcmp(_bytes + t, "TYPE", 4u) == 0 && n >= 1u) {
				ftype = (int)v[0];
			}
			t += 6u + n;
		}
		if (ftype == 5 && namePtr != NULL && nameLen > 0u) {
			NSString *s = [[NSString alloc] initWithBytes:namePtr length:nameLen encoding:NSUTF8StringEncoding];
			if (s != nil) {
				[out addObject:s];
				[s release];
			}
		}
		at = end;
	}
	return out;
}

- (id<MTLFunction>)newFunctionWithName:(NSString *)functionName
{
	if (_handle == NULL || functionName == nil) {
		return nil;
	}
	az_func_t *fh = az_func_create(_handle, [functionName UTF8String], NULL, 0u, false);
	if (fh == NULL) {
		return nil;
	}
	return (id<MTLFunction>)[[AZMetalFunction alloc] initWithDevice:_device library:self handle:fh
	                                                           name:functionName
	                                                           type:(MTLFunctionType)az_func_type(fh)
	                                                    constValues:nil];
}

- (id<MTLFunction>)azNewFunctionWithName:(NSString *)name constantValues:(MTLFunctionConstantValues *)values
                                zeroRest:(BOOL)zeroRest error:(NSError **)error
{
	if (_handle == NULL || name == nil) {
		if (error != NULL) {
			*error = az_fe_make_error(MTLLibraryErrorDomain, MTLLibraryErrorFunctionNotFound, @"missing function name");
		}
		return nil;
	}

	az_func_const_t stackConsts[32];
	az_func_const_t *consts = stackConsts;
	uint32_t constCap = 32u;
	uint32_t constCnt = 0u;
	MTLFunctionConstantValues *snap = values != nil ? [values copy] : nil;

	NSArray *indexed = nil;
	NSArray *named = nil;
	if (snap != nil &&
	    az_check_method_abi(snap, @selector(newIndexedConstantArray), "@16@0:8") &&
	    az_check_method_abi(snap, @selector(newNamedConstantArray), "@16@0:8")) {
		indexed = [snap newIndexedConstantArray];
		named = [snap newNamedConstantArray];
		NSArray *groups[2] = { indexed, named };

		for (int g = 0; g < 2; g++) {
			for (id item in groups[g]) {
				if (!az_check_method_abi(item, @selector(dataType), "Q16@0:8") ||
				    !az_check_method_abi(item, @selector(data), "^v16@0:8")) {
					continue;
				}
				id<AZConstantValueItem> cv = (id<AZConstantValueItem>)item;
				uint32_t blen = az_constant_type_bytes([cv dataType]);
				void *ptr = [cv data];
				if (blen == 0u || blen > 32u || ptr == NULL) {
					continue;
				}
				if (constCnt == constCap) {
					uint32_t nextCap = constCap * 2u;
					az_func_const_t *grown = (az_func_const_t *)calloc(nextCap, sizeof(az_func_const_t));
					if (grown == NULL) {
						break;
					}
					memcpy(grown, consts, constCnt * sizeof(az_func_const_t));
					if (consts != stackConsts) {
						free(consts);
					}
					consts = grown;
					constCap = nextCap;
				}
				az_func_const_t *dst = &consts[constCnt++];
				memset(dst, 0, sizeof(*dst));
				dst->data_type = (uint32_t)[cv dataType];
				dst->byte_len = blen;
				memcpy(dst->bytes, ptr, blen);
				if (g == 0) {
					dst->index = (uint32_t)[cv index];
					dst->name = NULL;
				} else {
					dst->index = 0u;
					dst->name = [[cv name] UTF8String];
				}
			}
		}
	}

	/* 必须在 az_func_create 读取完 dst->name 之后再释放 indexed/named，杜绝命名函数常量 UTF8String UAF */
	az_func_t *fh = az_func_create(_handle, [name UTF8String], constCnt > 0u ? consts : NULL, constCnt, zeroRest ? true : false);
	[indexed release];
	[named release];
	if (consts != stackConsts) {
		free(consts);
	}
	if (fh == NULL) {
		[snap release];
		if (error != NULL) {
			*error = az_fe_make_error(MTLLibraryErrorDomain, MTLLibraryErrorFunctionNotFound,
			    [NSString stringWithFormat:@"function %@ failed: %s", name, az_last_error()]);
		}
		return nil;
	}
	AZMetalFunction *fn = [[AZMetalFunction alloc] initWithDevice:_device library:self handle:fh name:name
	                                                         type:(MTLFunctionType)az_func_type(fh) constValues:snap];
	[snap release];
	if (error != NULL) {
		*error = nil;
	}
	return (id<MTLFunction>)fn;
}

- (id<MTLFunction>)newFunctionWithName:(NSString *)name constantValues:(MTLFunctionConstantValues *)constantValues
                                 error:(NSError **)error
{
	return [self azNewFunctionWithName:name constantValues:constantValues zeroRest:NO error:error];
}

/* iOS 16 MTLPipelineLibrary builder SPI */
- (id<MTLFunction>)newFunctionWithName:(NSString *)name constantValues:(MTLFunctionConstantValues *)constantValues
                         functionCache:(id)cache error:(NSError **)error
{
	(void)cache;
	return constantValues != nil
	    ? [self newFunctionWithName:name constantValues:constantValues error:error]
	    : [self newFunctionWithName:name];
}

- (void)newFunctionWithName:(NSString *)name constantValues:(MTLFunctionConstantValues *)constantValues
          completionHandler:(void (^)(id<MTLFunction>, NSError *))completionHandler
{
	NSError *err = nil;
	id<MTLFunction> fn = [self newFunctionWithName:name constantValues:constantValues error:&err];
	if (completionHandler != nil) {
		completionHandler(fn, err);
	}
	[fn release];
}

- (id<MTLFunction>)newFunctionWithDescriptor:(MTLFunctionDescriptor *)descriptor error:(NSError **)error
{
	if (descriptor == nil || [descriptor name] == nil) {
		if (error != NULL) {
			*error = az_fe_make_error(MTLLibraryErrorDomain, MTLLibraryErrorFunctionNotFound, @"nil function descriptor");
		}
		return nil;
	}
	if ([descriptor constantValues] != nil) {
		return [self newFunctionWithName:[descriptor name] constantValues:[descriptor constantValues] error:error];
	}
	id<MTLFunction> fn = [self newFunctionWithName:[descriptor name]];
	if (fn == nil && error != NULL) {
		*error = az_fe_make_error(MTLLibraryErrorDomain, MTLLibraryErrorFunctionNotFound,
		    [NSString stringWithFormat:@"function %@ not found", [descriptor name]]);
	}
	return fn;
}

- (void)newFunctionWithDescriptor:(MTLFunctionDescriptor *)descriptor
                completionHandler:(void (^)(id<MTLFunction>, NSError *))completionHandler
{
	NSError *err = nil;
	id<MTLFunction> fn = [self newFunctionWithDescriptor:descriptor error:&err];
	if (completionHandler != nil) {
		completionHandler(fn, err);
	}
	[fn release];
}

- (id<MTLFunction>)newIntersectionFunctionWithDescriptor:(MTLIntersectionFunctionDescriptor *)descriptor
                                                   error:(NSError **)error
{
	(void)descriptor;
	if (error != NULL) {
		*error = az_fe_make_error(MTLLibraryErrorDomain, MTLLibraryErrorUnsupported,
		    @"intersection functions are not supported");
	}
	return nil;
}

- (void)newIntersectionFunctionWithDescriptor:(MTLIntersectionFunctionDescriptor *)descriptor
                            completionHandler:(void (^)(id<MTLFunction>, NSError *))completionHandler
{
	NSError *err = nil;
	id<MTLFunction> fn = [self newIntersectionFunctionWithDescriptor:descriptor error:&err];
	if (completionHandler != nil) {
		completionHandler(fn, err);
	}
	[fn release];
}

AZ_FE_SAFE_FORWARDING_WITH_BASE("_MTLLibrary")

@end

/* ============================================================================
 * 轻量反射子类 (MTLArgument / MTLRenderPipelineReflection / MTLComputePipelineReflection)
 * ============================================================================ */

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"

@interface AZMetalArgument : MTLArgument {
@public
	NSString *        _name;
	MTLArgumentType   _type;
	MTLArgumentAccess _access;
	NSUInteger        _index;
	MTLDataType       _bufDataType;
	NSUInteger        _bufDataSize;
	MTLTextureType    _texType;
}
- (instancetype)initWithRes:(const az_shader_res_t *)r;
@end

@implementation AZMetalArgument

- (instancetype)initWithRes:(const az_shader_res_t *)r
{
	self = [super init];
	if (self != nil && r != NULL) {
		_name = [[NSString alloc] initWithUTF8String:r->name[0] != '\0' ? r->name : "arg"];
		_index = r->metal_index;
		_access = (MTLArgumentAccess)r->access;
		_bufDataType = (MTLDataType)r->data_type;
		_bufDataSize = r->size_bytes;
		_texType = (MTLTextureType)r->texture_type;
		switch (r->kind) {
		case AZ_REFLECT_TEXTURE:
		case AZ_REFLECT_IMAGE:
			_type = MTLArgumentTypeTexture;
			break;
		case AZ_REFLECT_SAMPLER:
			_type = MTLArgumentTypeSampler;
			break;
		case AZ_REFLECT_THREADGROUP_BUFFER:
			_type = MTLArgumentTypeThreadgroupMemory;
			break;
		default:
			_type = MTLArgumentTypeBuffer;
			break;
		}
	}
	return self;
}

- (void)dealloc
{
	[_name release];
	[super dealloc];
}

- (NSString *)name { return _name; }
- (MTLArgumentType)type { return _type; }
- (MTLArgumentAccess)access { return _access; }
- (NSUInteger)index { return _index; }
- (BOOL)isActive { return YES; }
- (BOOL)isUsed { return YES; }
- (NSUInteger)bufferAlignment { return 16u; }
- (NSUInteger)bufferDataSize { return _bufDataSize; }
- (MTLDataType)bufferDataType { return _bufDataType; }
- (MTLTextureType)textureType { return _texType; }
- (MTLDataType)textureDataType { return MTLDataTypeFloat; }

@end

@interface AZMetalRenderReflection : MTLRenderPipelineReflection {
@public
	NSArray *_vertexArgs;
	NSArray *_fragmentArgs;
}
- (instancetype)initWithVertexArgs:(NSArray *)v fragmentArgs:(NSArray *)f;
@end

@implementation AZMetalRenderReflection

- (instancetype)initWithVertexArgs:(NSArray *)v fragmentArgs:(NSArray *)f
{
	self = [super init];
	if (self != nil) {
		_vertexArgs = [v retain];
		_fragmentArgs = [f retain];
	}
	return self;
}

- (void)dealloc
{
	[_vertexArgs release];
	[_fragmentArgs release];
	[super dealloc];
}

- (NSArray<MTLArgument *> *)vertexArguments { return _vertexArgs; }
- (NSArray<MTLArgument *> *)fragmentArguments { return _fragmentArgs; }
- (NSArray *)vertexBindings { return _vertexArgs; }
- (NSArray *)fragmentBindings { return _fragmentArgs; }

@end

@interface AZMetalComputeReflection : MTLComputePipelineReflection {
@public
	NSArray *_args;
}
- (instancetype)initWithArgs:(NSArray *)args;
@end

@implementation AZMetalComputeReflection

- (instancetype)initWithArgs:(NSArray *)args
{
	self = [super init];
	if (self != nil) {
		_args = [args retain];
	}
	return self;
}

- (void)dealloc
{
	[_args release];
	[super dealloc];
}

- (NSArray<MTLArgument *> *)arguments { return _args; }
- (NSArray *)bindings { return _args; }

@end

static NSArray *
az_build_arg_array(const az_shader_reflection_t *ref)
{
	if (ref == NULL || ref->resources == NULL || ref->resource_count == 0u) {
		return [NSArray array];
	}
	NSMutableArray *arr = [NSMutableArray arrayWithCapacity:ref->resource_count];
	for (uint32_t i = 0u; i < ref->resource_count; i++) {
		AZMetalArgument *a = [[AZMetalArgument alloc] initWithRes:&ref->resources[i]];
		if (a != nil) {
			[arr addObject:a];
			[a release];
		}
	}
	return arr;
}

id
az_fe_make_render_reflection(az_render_pso_t *pso)
{
	az_shader_reflection_t vr, fr;
	memset(&vr, 0, sizeof(vr));
	memset(&fr, 0, sizeof(fr));
	if (pso != NULL) {
		az_render_pso_reflection(pso, AZ_BIND_STAGE_VERTEX, &vr);
		az_render_pso_reflection(pso, AZ_BIND_STAGE_FRAGMENT, &fr);
	}
	return [[[AZMetalRenderReflection alloc] initWithVertexArgs:az_build_arg_array(&vr)
	                                               fragmentArgs:az_build_arg_array(&fr)] autorelease];
}

id
az_fe_make_compute_reflection(az_compute_pso_t *pso)
{
	az_shader_reflection_t cr;
	memset(&cr, 0, sizeof(cr));
	if (pso != NULL) {
		az_compute_pso_reflection(pso, &cr);
	}
	return [[[AZMetalComputeReflection alloc] initWithArgs:az_build_arg_array(&cr)] autorelease];
}

#pragma clang diagnostic pop

/* ============================================================================
 * AZMetalRenderPipelineState / AZMetalComputePipelineState
 * ============================================================================ */

@implementation AZMetalRenderPipelineState

+ (void)initialize
{
	if (self == [AZMetalRenderPipelineState class]) {
		g_az_cls_render_pso = self;
		az_fe_adopt_protocol(self, @protocol(MTLRenderPipelineState), "MTLRenderPipelineState");
		az_fe_adopt_protocol(self, objc_getProtocol("MTLRenderPipelineStateSPI"), "MTLRenderPipelineStateSPI");
	}
}

- (instancetype)initWithAZDevice:(AZMetalDevice *)device descriptor:(MTLRenderPipelineDescriptor *)descriptor
                          handle:(az_render_pso_t *)handle color0Format:(uint32_t)color0Format
{
	self = [super initWithDevice:device pipelineStateDescriptor:descriptor];
	if (self == nil) {
		if (handle != NULL) {
			az_render_pso_release(handle);
		}
		return nil;
	}
	_azDevice = [device retain];
	_azHandle = handle;
	_color0Format = color0Format;
	_azUniqueID = az_fe_next_resource_id();
	return self;
}

- (void)dealloc
{
	if (_azHandle != NULL) {
		az_render_pso_release(_azHandle);
		_azHandle = NULL;
	}
	[_azDevice release];
	[super dealloc];
}

- (uint64_t)uniqueIdentifier { return _azUniqueID; }
- (MTLResourceID)gpuResourceID { MTLResourceID rid = { _azUniqueID }; return rid; }
- (NSUInteger)maxTotalThreadsPerThreadgroup { return 1024u; }
- (BOOL)threadgroupSizeMatchesTileSize { return NO; }
- (NSUInteger)imageblockSampleLength { return 0u; }
- (NSUInteger)imageblockMemoryLengthForDimensions:(MTLSize)dims { (void)dims; return 0u; }

AZ_FE_SAFE_FORWARDING

@end

@implementation AZMetalComputePipelineState

+ (void)initialize
{
	if (self == [AZMetalComputePipelineState class]) {
		g_az_cls_compute_pso = self;
		az_fe_adopt_protocol(self, @protocol(MTLComputePipelineState), "MTLComputePipelineState");
		az_fe_adopt_protocol(self, objc_getProtocol("MTLComputePipelineStateSPI"), "MTLComputePipelineStateSPI");
	}
}

- (instancetype)initWithAZDevice:(AZMetalDevice *)device descriptor:(MTLComputePipelineDescriptor *)descriptor
                          handle:(az_compute_pso_t *)handle
{
	self = [super initWithDevice:device pipelineStateDescriptor:descriptor];
	if (self == nil) {
		if (handle != NULL) {
			az_compute_pso_release(handle);
		}
		return nil;
	}
	_azDevice = [device retain];
	_azHandle = handle;
	_azUniqueID = az_fe_next_resource_id();
	_maxThreads = handle != NULL ? az_compute_pso_max_threads(handle) : 1024u;
	_simdWidth = handle != NULL ? az_compute_pso_simd_width(handle) : 64u;
	_staticTgMem = handle != NULL ? az_compute_pso_static_tg_mem(handle) : 0u;
	if (_maxThreads == 0u) _maxThreads = 1024u;
	if (_simdWidth == 0u) _simdWidth = 64u;
	return self;
}

- (void)dealloc
{
	if (_azHandle != NULL) {
		az_compute_pso_release(_azHandle);
		_azHandle = NULL;
	}
	[_azDevice release];
	[super dealloc];
}

- (uint64_t)uniqueIdentifier { return _azUniqueID; }
- (MTLResourceID)gpuResourceID { MTLResourceID rid = { _azUniqueID }; return rid; }
- (BOOL)supportIndirectCommandBuffers { return NO; }
- (NSUInteger)maxTotalThreadsPerThreadgroup { return _maxThreads; }
- (NSUInteger)threadExecutionWidth { return _simdWidth; }
- (NSUInteger)staticThreadgroupMemoryLength { return _staticTgMem; }

AZ_FE_SAFE_FORWARDING

@end
