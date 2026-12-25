/*
 * eagl_r942_bili_fbo_shield.h — R942-GL-BILI-FBO-SHIELD
 *
 * 根治真机 r939/r940/r941 B站（bili-universal / Kntr / bili_chronos+）在切后台驻留
 * （r925-bg-demote 后 1.3s~5.6s）及进入/切换视频播放页时抛出未捕获异常：
 *   std::runtime_error: [external/bili_chronos+/chronos/cron/gpu/framebuffer.cc (79)]
 *   OpenGL error: could not create framebuffer.
 *
 * 二进制反汇编与真机日志闭合铁证：
 *   1. 20F66 OpenGLES.framework/OpenGLES 反汇编证实：
 *      - _glGenFramebuffers (+0x3270): 读取 TPIDRRO_EL0[0xf0] (TSD[30])，若为 NULL 直接 ret，
 *        不写 *framebuffers（保持 0）且永不进入 e->table；
 *      - _glCheckFramebufferStatus (+0x304c): 若 TSD[30] == NULL 直接返回 0 (!= 0x8CD5) 且永不进入
 *        my_glCheckFramebufferStatus（100% 吻合 r941 live.log 中 bgl_log UDP 正常但 [r941-gl-fbo] 0 命中！）。
 *      当 B站退后台（UIApplicationDidEnterBackground 解绑 setCurrentContext:nil 或跳过绑定）或
 *      播放器实例切换销毁旧 EAGLContext 后，Chronos CFRunLoop 工作线程执行 Framebuffer 构造即必然触发。
 *   2. 跨上下文/未物化纹理绑定（no-owner ctx=3 ns=3）：当 glFramebufferTexture2D 传入当前 Mesa
 *      命名空间尚不存在的 texture ID 时，Mesa _mesa_lookup_texture 返回 NULL 并置 GL_INVALID_OPERATION，
 *      COLOR_ATTACHMENT0 仍为 GL_NONE；若紧随其后执行 glClear / clear_now（在 my_glBindFramebuffer(0)
 *      内冲刷延迟清屏）而未先走 glCheckFramebufferStatus，Mesa 置 GL_INVALID_FRAMEBUFFER_OPERATION (0x0506)，
 *      且 my_glBindFramebuffer(0) 未排空错误，直接导致 framebuffer.cc(79) glGetError() 抛异常。
 *   3. my_glTexImage2D 在 pixels != NULL 或尺寸越界/为 0 时未做安全钳制与回退；my_glTexParameteri/f
 *      在 ES3 (api==3) 下未排空扩展枚举错误；my_glCheckFramebufferStatus 缺少第 4 级终极兜底。
 *
 * 逃生舱（双开关，默认启用）：
 *   - boot-arg: r942_gl_bili_fbo=0
 *   - 环境变量: HAKIOS_R942_GL_BILI_FBO=0
 */

#ifndef HAKIOS_EAGL_R942_BILI_FBO_SHIELD_H
#define HAKIOS_EAGL_R942_BILI_FBO_SHIELD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define EAGL_R942_GL_BOOTARG_DISABLE  "r942_gl_bili_fbo=0"
#define EAGL_R942_GL_ENV              "HAKIOS_R942_GL_BILI_FBO"
#define EAGL_R942_GL_NULL_ALL_ENV     "HAKIOS_R942_GL_NULL_SHIELD_ALL"

#define EAGL_R942_GL_NO_ERROR                         0x0000u
#define EAGL_R942_GL_INVALID_FRAMEBUFFER_OPERATION    0x0506u
#define EAGL_R942_GL_TEXTURE_2D                       0x0DE1u
#define EAGL_R942_GL_UNSIGNED_BYTE                    0x1401u
#define EAGL_R942_GL_TEXTURE                          0x1702u
#define EAGL_R942_GL_RGBA                             0x1908u
#define EAGL_R942_GL_VENDOR                           0x1F00u
#define EAGL_R942_GL_RENDERER                         0x1F01u
#define EAGL_R942_GL_VERSION                          0x1F02u
#define EAGL_R942_GL_EXTENSIONS                       0x1F03u
#define EAGL_R942_GL_NEAREST                          0x2600u
#define EAGL_R942_GL_LINEAR                           0x2601u
#define EAGL_R942_GL_RGBA8                            0x8058u
#define EAGL_R942_GL_TEXTURE_BINDING_2D               0x8069u
#define EAGL_R942_GL_CLAMP_TO_EDGE                    0x812Fu
#define EAGL_R942_GL_DEPTH_STENCIL                    0x84F9u
#define EAGL_R942_GL_UNSIGNED_INT_24_8                0x84FAu
#define EAGL_R942_GL_TEXTURE_CUBE_MAP                 0x8513u
#define EAGL_R942_GL_TEXTURE_BINDING_CUBE_MAP         0x8514u
#define EAGL_R942_GL_TEXTURE_CUBE_MAP_POSITIVE_X      0x8515u
#define EAGL_R942_GL_TEXTURE_CUBE_MAP_NEGATIVE_Z      0x851Au
#define EAGL_R942_GL_SHADING_LANGUAGE_VERSION         0x8B8Cu
#define EAGL_R942_GL_IMPLEMENTATION_COLOR_READ_TYPE   0x8B9Au
#define EAGL_R942_GL_IMPLEMENTATION_COLOR_READ_FORMAT 0x8B9Bu
#define EAGL_R942_GL_DEPTH24_STENCIL8                 0x88F0u
#define EAGL_R942_GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE 0x8CD0u
#define EAGL_R942_GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME 0x8CD1u
#define EAGL_R942_GL_FRAMEBUFFER_COMPLETE             0x8CD5u
#define EAGL_R942_GL_COLOR_ATTACHMENT0                0x8CE0u
#define EAGL_R942_GL_DEPTH_ATTACHMENT                 0x8D00u
#define EAGL_R942_GL_STENCIL_ATTACHMENT               0x8D20u
#define EAGL_R942_GL_DEPTH_STENCIL_ATTACHMENT         0x821Au
#define EAGL_R942_GL_FRAMEBUFFER                      0x8D40u
#define EAGL_R942_GL_RENDERBUFFER                     0x8D41u
#define EAGL_R942_GL_ALREADY_SIGNALED                 0x911Au

#define EAGL_R942_GL_VIEWPORT                         0x0BA2u
#define EAGL_R942_GL_SCISSOR_BOX                      0x0C10u
#define EAGL_R942_GL_MAX_TEXTURE_SIZE                 0x0D33u
#define EAGL_R942_GL_MAX_VIEWPORT_DIMS                0x0D3Au
#define EAGL_R942_GL_MAX_RENDERBUFFER_SIZE            0x84E8u
#define EAGL_R942_GL_MAX_CUBE_MAP_TEXTURE_SIZE        0x851Cu
#define EAGL_R942_GL_MAX_VERTEX_ATTRIBS               0x8869u
#define EAGL_R942_GL_MAX_TEXTURE_IMAGE_UNITS          0x8872u
#define EAGL_R942_GL_MAX_DRAW_BUFFERS                 0x8824u
#define EAGL_R942_GL_MAX_COLOR_ATTACHMENTS            0x8CDFu
#define EAGL_R942_GL_MAX_COMBINED_TEXTURE_IMAGE_UNITS 0x8B4Du
#define EAGL_R942_GL_NUM_EXTENSIONS                   0x821Du

#define EAGL_R942_GL_DELETE_STATUS                    0x8B80u
#define EAGL_R942_GL_COMPILE_STATUS                   0x8B81u
#define EAGL_R942_GL_LINK_STATUS                      0x8B82u
#define EAGL_R942_GL_VALIDATE_STATUS                  0x8B83u
#define EAGL_R942_GL_INFO_LOG_LENGTH                  0x8B84u
#define EAGL_R942_GL_SHADER_SOURCE_LENGTH             0x8B88u

#define EAGL_R942_MAX_SAFE_TEX_DIM                    8192
#define EAGL_R942_FBO_SHIELD_TICKS                    32u

static inline bool
eagl_r942_has_bootarg_token(const char *bootargs, const char *token)
{
	if (bootargs == NULL || token == NULL || token[0] == '\0') {
		return false;
	}
	const size_t tlen = strlen(token);
	const char *p = bootargs;
	while ((p = strstr(p, token)) != NULL) {
		const bool head_ok = (p == bootargs) || (p[-1] == ' ' || p[-1] == '\t' || p[-1] == '\n');
		const char tail = p[tlen];
		const bool tail_ok = (tail == '\0' || tail == ' ' || tail == '\t' || tail == '\n');
		if (head_ok && tail_ok) {
			return true;
		}
		p += tlen;
	}
	return false;
}

static inline bool
eagl_r942_bili_fbo_should_enable(const char *bootargs, const char *env_val)
{
	if (eagl_r942_has_bootarg_token(bootargs, EAGL_R942_GL_BOOTARG_DISABLE)) {
		return false;
	}
	if (env_val != NULL) {
		if (strcmp(env_val, "0") == 0 ||
		    strcmp(env_val, "false") == 0 ||
		    strcmp(env_val, "FALSE") == 0 ||
		    strcmp(env_val, "off") == 0 ||
		    strcmp(env_val, "OFF") == 0 ||
		    strcmp(env_val, "no") == 0 ||
		    strcmp(env_val, "NO") == 0) {
			return false;
		}
	}
	return true;
}

static inline bool
eagl_r942_null_tsd_shield_should_enable(bool r942_on, const char *progname, const char *env_null_all)
{
	if (!r942_on) {
		return false;
	}
	if (progname != NULL && strcmp(progname, "backboardd") == 0) {
		return false;
	}
	if (progname != NULL && strcmp(progname, "bili-universal") == 0) {
		return true;
	}
	if (env_null_all != NULL &&
	    (strcmp(env_null_all, "1") == 0 ||
	     strcmp(env_null_all, "true") == 0 ||
	     strcmp(env_null_all, "TRUE") == 0 ||
	     strcmp(env_null_all, "on") == 0 ||
	     strcmp(env_null_all, "ON") == 0)) {
		return true;
	}
	return false;
}

/*
 * 1. 无上下文 / 后台解绑线程 TSD[30] 护盾（零锁、零分配、跨任意并发后台线程 100% 安全）：
 *    确保 OpenGLES.framework C 跳板在 currentContext == nil 时：
 *      - glGenFramebuffers / glGenTextures / glGenRenderbuffers 产出永不为 0 的唯一句柄；
 *      - glCheckFramebufferStatus 恒返回 GL_FRAMEBUFFER_COMPLETE (0x8CD5)；
 *      - glGetError 恒返回 GL_NO_ERROR (0)；
 *      - +[EAGLContext currentContext] 仍读取独立 eagl_thread_ctx_key 返回 nil（严格符合 Apple 规范）。
 */
static inline uint32_t
eagl_r942_null_next_id(uint32_t *seq_atomic)
{
	if (seq_atomic == NULL) {
		return 1u;
	}
	uint32_t v = __atomic_add_fetch(seq_atomic, 1u, __ATOMIC_RELAXED);
	if (v == 0u || v >= 0x7FFFFFF0u) {
		(void)__atomic_compare_exchange_n(seq_atomic, &v, 1u, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
		v = __atomic_add_fetch(seq_atomic, 1u, __ATOMIC_RELAXED);
		if (v == 0u) {
			v = 1u;
		}
	}
	return v;
}

static inline void
eagl_r942_null_gen_ids(uint32_t *seq_atomic, int32_t n, uint32_t *out_ids)
{
	if (n <= 0 || out_ids == NULL) {
		return;
	}
	for (int32_t i = 0; i < n; i++) {
		out_ids[i] = eagl_r942_null_next_id(seq_atomic);
	}
}

static inline uint32_t
eagl_r942_null_check_fbo_status(uint32_t target)
{
	(void)target;
	return EAGL_R942_GL_FRAMEBUFFER_COMPLETE;
}

static inline void
eagl_r942_null_query_int(uint32_t pname, int32_t *params)
{
	if (params == NULL) {
		return;
	}
	switch (pname) {
	case EAGL_R942_GL_MAX_TEXTURE_SIZE:
	case EAGL_R942_GL_MAX_RENDERBUFFER_SIZE:
	case EAGL_R942_GL_MAX_CUBE_MAP_TEXTURE_SIZE:
		params[0] = EAGL_R942_MAX_SAFE_TEX_DIM;
		break;
	case EAGL_R942_GL_MAX_VIEWPORT_DIMS:
		params[0] = EAGL_R942_MAX_SAFE_TEX_DIM;
		params[1] = EAGL_R942_MAX_SAFE_TEX_DIM;
		break;
	case EAGL_R942_GL_VIEWPORT:
	case EAGL_R942_GL_SCISSOR_BOX:
		params[0] = 0;
		params[1] = 0;
		params[2] = 1080;
		params[3] = 2400;
		break;
	case EAGL_R942_GL_MAX_VERTEX_ATTRIBS:
	case EAGL_R942_GL_MAX_TEXTURE_IMAGE_UNITS:
		params[0] = 16;
		break;
	case EAGL_R942_GL_MAX_COMBINED_TEXTURE_IMAGE_UNITS:
		params[0] = 32;
		break;
	case EAGL_R942_GL_MAX_DRAW_BUFFERS:
	case EAGL_R942_GL_MAX_COLOR_ATTACHMENTS:
		params[0] = 4;
		break;
	case EAGL_R942_GL_IMPLEMENTATION_COLOR_READ_FORMAT:
		params[0] = (int32_t)EAGL_R942_GL_RGBA;
		break;
	case EAGL_R942_GL_IMPLEMENTATION_COLOR_READ_TYPE:
		params[0] = (int32_t)EAGL_R942_GL_UNSIGNED_BYTE;
		break;
	case EAGL_R942_GL_NUM_EXTENSIONS:
		params[0] = 4;
		break;
	default:
		params[0] = 0;
		break;
	}
}

static inline void
eagl_r942_null_query_shader_iv(uint32_t pname, int32_t *params)
{
	if (params == NULL) {
		return;
	}
	switch (pname) {
	case EAGL_R942_GL_COMPILE_STATUS:
		params[0] = 1;
		break;
	case EAGL_R942_GL_DELETE_STATUS:
	case EAGL_R942_GL_INFO_LOG_LENGTH:
	case EAGL_R942_GL_SHADER_SOURCE_LENGTH:
	default:
		params[0] = 0;
		break;
	}
}

static inline void
eagl_r942_null_query_program_iv(uint32_t pname, int32_t *params)
{
	if (params == NULL) {
		return;
	}
	switch (pname) {
	case EAGL_R942_GL_LINK_STATUS:
	case EAGL_R942_GL_VALIDATE_STATUS:
		params[0] = 1;
		break;
	case EAGL_R942_GL_DELETE_STATUS:
	case EAGL_R942_GL_INFO_LOG_LENGTH:
	default:
		params[0] = 0;
		break;
	}
}

static inline void
eagl_r942_null_query_fb_attachment_iv(uint32_t pname, int32_t *params)
{
	if (params == NULL) {
		return;
	}
	if (pname == EAGL_R942_GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE) {
		params[0] = (int32_t)EAGL_R942_GL_TEXTURE;
	} else if (pname == EAGL_R942_GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME) {
		params[0] = 1;
	} else {
		params[0] = 0;
	}
}

static inline const unsigned char *
eagl_r942_null_get_string(uint32_t name)
{
	switch (name) {
	case EAGL_R942_GL_VENDOR:
	case EAGL_R942_GL_RENDERER:
		return (const unsigned char *)"HakiosNullGL";
	case EAGL_R942_GL_VERSION:
		return (const unsigned char *)"OpenGL ES 3.0";
	case EAGL_R942_GL_SHADING_LANGUAGE_VERSION:
		return (const unsigned char *)"OpenGL ES GLSL ES 3.00";
	case EAGL_R942_GL_EXTENSIONS:
		return (const unsigned char *)"GL_OES_packed_depth_stencil GL_EXT_texture_format_BGRA8888 GL_OES_rgb8_rgba8 GL_OES_depth24";
	default:
		return (const unsigned char *)"";
	}
}

/*
 * 2. 跨上下文 / 未定义纹理绑定到 FBO 时的即时物化判定：
 *    当 glFramebufferTexture2D(..., texture != 0, level) 后附件类型不为 GL_TEXTURE (0x1702) 时，
 *    说明该 texture 属于另一非共享 EAGLContext (如 no-owner 跨组) 或尚未在当前 Mesa 实例创建，
 *    立即在当前上下文物化对应 2D / CubeMap 纹理存储并重绑。
 */
static inline bool
eagl_r942_classify_fbo_tex_materialize(
    uint32_t gl_api,
    uint32_t attachment,
    uint32_t textarget,
    uint32_t texture,
    int32_t level,
    int32_t actual_att_kind,
    uint32_t *out_bind_target,
    uint32_t *out_binding_query,
    uint32_t *out_attach_textarget,
    int32_t *out_internal,
    uint32_t *out_format,
    uint32_t *out_type,
    int32_t *out_filter)
{
	(void)level;
	if (texture == 0u || actual_att_kind == (int32_t)EAGL_R942_GL_TEXTURE) {
		return false;
	}
	const bool is_cube_face =
	    (textarget >= EAGL_R942_GL_TEXTURE_CUBE_MAP_POSITIVE_X &&
	     textarget <= EAGL_R942_GL_TEXTURE_CUBE_MAP_NEGATIVE_Z);
	const uint32_t bind_tgt = is_cube_face ? EAGL_R942_GL_TEXTURE_CUBE_MAP : EAGL_R942_GL_TEXTURE_2D;
	const uint32_t bind_q = is_cube_face ? EAGL_R942_GL_TEXTURE_BINDING_CUBE_MAP : EAGL_R942_GL_TEXTURE_BINDING_2D;
	const uint32_t att_tgt = is_cube_face ? textarget : EAGL_R942_GL_TEXTURE_2D;

	const bool is_ds =
	    (attachment == EAGL_R942_GL_DEPTH_ATTACHMENT ||
	     attachment == EAGL_R942_GL_STENCIL_ATTACHMENT ||
	     attachment == EAGL_R942_GL_DEPTH_STENCIL_ATTACHMENT);

	int32_t int_fmt;
	uint32_t fmt;
	uint32_t typ;
	int32_t filt;
	if (is_ds) {
		int_fmt = (gl_api >= 3u) ? (int32_t)EAGL_R942_GL_DEPTH24_STENCIL8 : (int32_t)EAGL_R942_GL_DEPTH_STENCIL;
		fmt = EAGL_R942_GL_DEPTH_STENCIL;
		typ = EAGL_R942_GL_UNSIGNED_INT_24_8;
		filt = (int32_t)EAGL_R942_GL_NEAREST;
	} else {
		int_fmt = (gl_api >= 3u) ? (int32_t)EAGL_R942_GL_RGBA8 : (int32_t)EAGL_R942_GL_RGBA;
		fmt = EAGL_R942_GL_RGBA;
		typ = EAGL_R942_GL_UNSIGNED_BYTE;
		filt = (int32_t)EAGL_R942_GL_LINEAR;
	}

	if (out_bind_target != NULL) *out_bind_target = bind_tgt;
	if (out_binding_query != NULL) *out_binding_query = bind_q;
	if (out_attach_textarget != NULL) *out_attach_textarget = att_tgt;
	if (out_internal != NULL) *out_internal = int_fmt;
	if (out_format != NULL) *out_format = fmt;
	if (out_type != NULL) *out_type = typ;
	if (out_filter != NULL) *out_filter = filt;
	return true;
}

/*
 * 3. glTexImage2D 内存安全尺寸钳制（兼容 pixels != NULL）：
 *    - 正常 1..8192 尺寸绝不触碰 pixels 指针与原始格式（保护 3Bpp RGB / 1Bpp LUMINANCE 步长）；
 *    - 若 width <= 0 || height <= 0 或 > 8192，钳制到 [1, 8192] 并强制将 pixels 置 NULL，
 *      既消灭 GL_INVALID_VALUE，又杜绝从 0 字节调用方缓冲区越界读取导致 SIGSEGV！
 */
static inline bool
eagl_r942_sanitize_tex2d_dims_and_pixels(
    int32_t width,
    int32_t height,
    const void *pixels,
    int32_t *out_w,
    int32_t *out_h,
    const void **out_pixels)
{
	int32_t w = width;
	int32_t h = height;
	const void *px = pixels;
	bool clamped = false;

	if (w <= 0) {
		w = 1;
		clamped = true;
	} else if (w > EAGL_R942_MAX_SAFE_TEX_DIM) {
		w = EAGL_R942_MAX_SAFE_TEX_DIM;
		clamped = true;
	}

	if (h <= 0) {
		h = 1;
		clamped = true;
	} else if (h > EAGL_R942_MAX_SAFE_TEX_DIM) {
		h = EAGL_R942_MAX_SAFE_TEX_DIM;
		clamped = true;
	}

	if (clamped) {
		px = NULL;
	}
	if (out_w != NULL) *out_w = w;
	if (out_h != NULL) *out_h = h;
	if (out_pixels != NULL) *out_pixels = px;
	return clamped;
}

/*
 * 4. FBO 事务窗口 glGetError() 护盾状态机：
 *    在 glGenFramebuffers / glBindFramebuffer / glFramebufferTexture2D / glFramebufferRenderbuffer /
 *    glRenderbufferStorage* / glCheckFramebufferStatus 后开启 32-call 护盾窗口；
 *    窗口内任何残留非零 GL 错误以及任何时刻的 GL_INVALID_FRAMEBUFFER_OPERATION (0x0506)
 *    均被排空并净化为 GL_NO_ERROR，彻底阻断 framebuffer.cc(79) 因前序/解绑期错误抛 std::runtime_error。
 */
static inline bool
eagl_r942_is_fbo_setup_slot(uint32_t slot_offset)
{
	switch (slot_offset) {
	case 0x14d8u: /* glBindRenderbuffer */
	case 0x14e8u: /* glGenRenderbuffers */
	case 0x14f0u: /* glRenderbufferStorage */
	case 0x1508u: /* glBindFramebuffer */
	case 0x1518u: /* glGenFramebuffers */
	case 0x1520u: /* glCheckFramebufferStatus */
	case 0x1530u: /* glFramebufferTexture2D */
	case 0x1540u: /* glFramebufferRenderbuffer */
	case 0x17a8u: /* glRenderbufferStorageMultisample */
		return true;
	default:
		return false;
	}
}

static inline void
eagl_r942_fbo_shield_arm(uint32_t *ticks)
{
	if (ticks != NULL) {
		*ticks = EAGL_R942_FBO_SHIELD_TICKS;
	}
}

static inline void
eagl_r942_fbo_shield_tick(uint32_t *ticks, uint32_t slot_offset)
{
	if (ticks == NULL) {
		return;
	}
	if (eagl_r942_is_fbo_setup_slot(slot_offset)) {
		*ticks = EAGL_R942_FBO_SHIELD_TICKS;
	} else if (slot_offset != 0x0338u /* glGetError */ && *ticks > 0u) {
		*ticks -= 1u;
	}
}

static inline bool
eagl_r942_should_suppress_gl_error(bool r942_on, uint32_t raw_err, uint32_t shield_ticks)
{
	if (!r942_on || raw_err == EAGL_R942_GL_NO_ERROR) {
		return false;
	}
	if (raw_err == EAGL_R942_GL_INVALID_FRAMEBUFFER_OPERATION) {
		return true;
	}
	return shield_ticks > 0u;
}

#endif /* HAKIOS_EAGL_R942_BILI_FBO_SHIELD_H */
