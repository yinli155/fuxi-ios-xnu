#!/usr/bin/env bash
#
# AdrenoZero-Metal 三叉戟 ARM64 全量合龙构建与符号审计脚本 (build_az_metal.sh)
#
# 聚合三大纯洁净室模块为统一 iOS 16.5 ARM64 引擎静态库，并实测 -dead_strip 动态库闭环链接：
#   1. 前端 (az_metal_frontend/): 7 单元 (az_cmd_stream.c + 6 MRC ObjC .m)
#   2. 后端 (az_metal_core.c + az_metal_backend/): 7 单元 (底座 + 描述符 + 内存 + 队列 + A740 Compute/3D/GMEM PM4)
#   3. 编译器 (libaz_ir3_compiler.a 或 AZ_STRIP_SPIRV=1 时的纯 AIR 生产库 libaz_ir3_compiler_aironly.a)
#
# 产出：
#   - ${AZ_OUT_DIR:-/root/az_mesa26_build/ios-arm64}/libadrenozero_metal.a (AZ_STRIP_SPIRV=1 时为 libadrenozero_metal_aironly.a)
#   - ${AZ_OUT_DYLIB:-${AZ_LINKCHECK_DYLIB:-/tmp/AdrenoZeroMetal_linkcheck.dylib}}
#   - ${AZ_OUT_SELFTEST:-/tmp/az_metal_3d_selftest} (始终链接完整版编译器，保留 5 项 SPIR-V 黄金自测)
#   - 纯单轨模式 (参数 "standalone" 或 AZ_METAL_ONLY=1 或设置 AZ_STANDALONE_BUNDLE_DIR)：
#     ${AZ_STANDALONE_BUNDLE_DIR:-/tmp/AdrenoZeroMetal.bundle}/HakiosMetal (+ Info.plist)
#
# 严格红线：真 -Wall -Wextra -Werror (绝不走 -w 掩盖)，0 未解析内部 _az_*，0 重复符号，0 Vulkan/Turnip/DRM/m2v 依赖；
#           AZ_STRIP_SPIRV=1 时额外硬门断言 0 _spirv_to_nir / _vtn_* 符号残留。
#
set -euo pipefail

MODE="${1:-all}"
if [ "$MODE" = "standalone" ] || [ -n "${AZ_METAL_ONLY:-}" ]; then
	DO_STANDALONE=1
elif [ -n "${AZ_STANDALONE_BUNDLE_DIR:-}" ]; then
	DO_STANDALONE=1
else
	DO_STANDALONE=0
fi
STANDALONE_BUNDLE_DIR="${AZ_STANDALONE_BUNDLE_DIR:-/tmp/AdrenoZeroMetal.bundle}"

SCRIPT_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
USERLAND_SRC=$(cd "$SCRIPT_DIR/.." && pwd)
REPO_ROOT=$(cd "$USERLAND_SRC/../.." && pwd)
BACKEND_DIR="$USERLAND_SRC/az_metal_backend"
COMPILER_DIR="$USERLAND_SRC/az_metal_compiler"

IOS_CLANG="${AZ_IOS_CLANG:-/opt/unixnu-linux/llvm/bin/clang}"
IOS_TOOLS="${AZ_IOS_TOOLS:-/opt/unixnu-linux/CommandLineTools/usr/bin}"
LLVM_NM="${AZ_LLVM_NM:-llvm-nm}"
LLVM_AR="${AZ_LLVM_AR:-llvm-ar}"
DARWIN_LIBTOOL="$IOS_TOOLS/libtool"
DARWIN_OTOOL="$IOS_TOOLS/otool"
DARWIN_STRIP="$IOS_TOOLS/strip"
DARWIN_SIZE="$IOS_TOOLS/size"

STRIP_SPIRV="${AZ_STRIP_SPIRV:-0}"
COMPILER_LIB_FULL="${AZ_COMPILER_LIB:-/root/az_mesa26_build/ios-arm64/libaz_ir3_compiler.a}"
COMPILER_LIB_AIRONLY="${AZ_COMPILER_LIB_AIRONLY:-/root/az_mesa26_build/ios-arm64/libaz_ir3_compiler_aironly.a}"
OUT_DIR="${AZ_OUT_DIR:-/root/az_mesa26_build/ios-arm64}"
if [ "$STRIP_SPIRV" = "1" ]; then
	COMPILER_LIB="$COMPILER_LIB_AIRONLY"
	OUT_ARCHIVE="$OUT_DIR/libadrenozero_metal_aironly.a"
else
	COMPILER_LIB="$COMPILER_LIB_FULL"
	OUT_ARCHIVE="$OUT_DIR/libadrenozero_metal.a"
fi
LINKCHECK_DYLIB="${AZ_OUT_DYLIB:-${AZ_LINKCHECK_DYLIB:-/tmp/AdrenoZeroMetal_linkcheck.dylib}}"
INSTALL_NAME="${AZ_INSTALL_NAME:-/redwood/lib/libAdrenoZeroMetal.dylib}"
OUT_SELFTEST="${AZ_OUT_SELFTEST:-/tmp/az_metal_3d_selftest}"
OBJ_DIR="${AZ_OBJ_DIR:-/tmp/az_metal_trident_obj}"

# 自动选择软链接完好且含 Metal/IOKit/IOSurface 的 iPhoneOS 16.5 SDK
pick_ios_sdk() {
	if [ -n "${AZ_IOS_SDK:-}" ] && [ -d "$AZ_IOS_SDK" ]; then
		echo "$AZ_IOS_SDK"
		return 0
	fi
	for cand in \
		"/mnt/x/linux/deps/theos-real/sdks/iPhoneOS16.5.sdk" \
		"/root/unixnu-ios16-sdk" \
		"${THEOS:-$HOME/theos}/sdks/iPhoneOS16.5.sdk" \
		"$REPO_ROOT/../reference/theos-sdks/iPhoneOS16.5.sdk"; do
		if [ -d "$cand" ] && [ -f "$cand/usr/include/pthread.h" ] && \
		   ! head -n 1 "$cand/usr/include/pthread.h" 2>/dev/null | grep -qx 'pthread/pthread.h'; then
			echo "$cand"
			return 0
		fi
	done
	return 1
}

IOS_SDK=$(pick_ios_sdk) || {
	echo "ERROR: iPhoneOS16.5.sdk not found; set AZ_IOS_SDK" >&2
	exit 1
}

if [ ! -x "$IOS_CLANG" ]; then
	echo "ERROR: IOS_CLANG not executable: $IOS_CLANG" >&2
	exit 1
fi
if [ ! -f "$COMPILER_LIB" ]; then
	echo "ERROR: compiler archive missing: $COMPILER_LIB (run $COMPILER_DIR/build_compiler.sh ios first)" >&2
	exit 1
fi
if [ "$OUT_SELFTEST" != "none" ] && [ -f "$BACKEND_DIR/az_metal_3d_selftest.c" ] && [ ! -f "$COMPILER_LIB_FULL" ]; then
	echo "ERROR: full compiler archive missing for selftest: $COMPILER_LIB_FULL" >&2
	exit 1
fi

rm -rf "$OBJ_DIR"
mkdir -p "$OBJ_DIR/frontend" "$OBJ_DIR/backend" "$OUT_DIR"

COMMON_FLAGS=(
	-arch arm64
	-target arm64-apple-ios16.5
	"-B$IOS_TOOLS"
	-isysroot "$IOS_SDK"
	-O2
	-Wall
	-Wextra
	-Werror
)

echo "=== [1/5] AdrenoZero-Metal Trident Toolchain ==="
echo "  CLANG   : $IOS_CLANG"
echo "  SDK     : $IOS_SDK"
echo "  PROFILE : STRIP_SPIRV=$STRIP_SPIRV"
echo "  COMPILER: $COMPILER_LIB ($(stat -c %s "$COMPILER_LIB") B)"
if [ "$STRIP_SPIRV" = "1" ] && [ -f "$COMPILER_LIB_FULL" ]; then
	echo "  COMP_ST : $COMPILER_LIB_FULL ($(stat -c %s "$COMPILER_LIB_FULL") B, selftest only)"
fi
echo "  OUT_LIB : $OUT_ARCHIVE"
echo "  DYLIB   : $LINKCHECK_DYLIB (install_name=$INSTALL_NAME)"
echo "  SELFTEST: $OUT_SELFTEST"

echo "=== [2/5] Compiling Frontend (7 units: 1 C11 + 6 MRC ObjC) ==="
FE_OBJS=()
"$IOS_CLANG" "${COMMON_FLAGS[@]}" -std=c11 \
	-I"$SCRIPT_DIR" \
	-c "$SCRIPT_DIR/az_cmd_stream.c" -o "$OBJ_DIR/frontend/az_cmd_stream.o"
FE_OBJS+=("$OBJ_DIR/frontend/az_cmd_stream.o")
echo "  [OK] az_cmd_stream.c ($(stat -c %s "$OBJ_DIR/frontend/az_cmd_stream.o") B)"

for m in az_sync.m az_resource.m az_library.m az_command.m az_device.m az_router.m; do
	obj="$OBJ_DIR/frontend/${m%.m}.o"
	"$IOS_CLANG" "${COMMON_FLAGS[@]}" -fno-objc-arc \
		-I"$SCRIPT_DIR" \
		-c "$SCRIPT_DIR/$m" -o "$obj"
	FE_OBJS+=("$obj")
	echo "  [OK] $m ($(stat -c %s "$obj") B)"
done

echo "=== [3/5] Compiling Backend (7 C11 units: core + A740 M3-Alpha/Beta + M4-GMEM) ==="
BE_OBJS=()
BE_SRCS=(
	"$USERLAND_SRC/az_metal_core.c"
	"$BACKEND_DIR/az_a740_desc.c"
	"$BACKEND_DIR/az_core_mem.c"
	"$BACKEND_DIR/az_queue_exec.c"
	"$BACKEND_DIR/az_pm4_a740_compute.c"
	"$BACKEND_DIR/az_pm4_a740_3d.c"
	"$BACKEND_DIR/az_pm4_a740_gmem.c"
)
# /root/unixnu-ios16-sdk 中 mach/task.h 与 mach/mach_init.h 存在 mach_task_is_self 声明冲突，
# az_metal_core.c 仅使用 mach_task_self() 与基础类型，检测冲突时精准跳过冲突 MIG 头。
CORE_EXTRA_FLAGS=()
if [ -f "$IOS_SDK/usr/include/mach/task.h" ] && [ -f "$IOS_SDK/usr/include/mach/mach_init.h" ] && \
   grep -q 'kern_return_t mach_task_is_self' "$IOS_SDK/usr/include/mach/task.h" && \
   grep -q 'boolean_t mach_task_is_self' "$IOS_SDK/usr/include/mach/mach_init.h"; then
	CORE_EXTRA_FLAGS+=(-D_task_user_=1)
fi

for src in "${BE_SRCS[@]}"; do
	base=$(basename "$src" .c)
	obj="$OBJ_DIR/backend/${base}.o"
	extra=()
	if [ "$base" = "az_metal_core" ] && [ "${#CORE_EXTRA_FLAGS[@]}" -gt 0 ]; then
		extra=("${CORE_EXTRA_FLAGS[@]}")
	fi
	"$IOS_CLANG" "${COMMON_FLAGS[@]}" -std=c11 "${extra[@]}" \
		-I"$USERLAND_SRC" \
		-I"$SCRIPT_DIR" \
		-I"$BACKEND_DIR" \
		-I"$COMPILER_DIR" \
		-c "$src" -o "$obj"
	BE_OBJS+=("$obj")
	echo "  [OK] $(basename "$src") ($(stat -c %s "$obj") B)"
done

echo "=== [4/5] Pre-linking Backend (resolve M3-Beta strong over M3-Alpha weak) & Archiving ==="
BE_MERGED="$OBJ_DIR/backend/az_backend_merged.o"
"$IOS_TOOLS/ld" -r -arch arm64 "${BE_OBJS[@]}" -o "$BE_MERGED" 2>&1 | grep -v "directory not found for option '-F" || true
if [ ! -f "$BE_MERGED" ]; then
	echo "ERROR: failed to pre-link backend object $BE_MERGED" >&2
	exit 1
fi
echo "  [OK] az_backend_merged.o ($(stat -c %s "$BE_MERGED") B)"

rm -f "$OUT_ARCHIVE"
if [ -x "$DARWIN_LIBTOOL" ]; then
	"$DARWIN_LIBTOOL" -static -o "$OUT_ARCHIVE" \
		"${FE_OBJS[@]}" "$BE_MERGED" "$COMPILER_LIB"
else
	# 无 Darwin libtool 时的便携回退路径：按唯一前缀解包编译器成员后归档
	UNPACK="$OBJ_DIR/compiler_unpack"
	mkdir -p "$UNPACK"
	(cd "$UNPACK" && "$LLVM_AR" x "$COMPILER_LIB")
	"$LLVM_AR" --format=darwin rcs "$OUT_ARCHIVE" \
		"${FE_OBJS[@]}" "$BE_MERGED" "$UNPACK"/*.o
fi
ARCHIVE_SIZE=$(stat -c %s "$OUT_ARCHIVE")
echo "  [OK] $(basename "$OUT_ARCHIVE") = $ARCHIVE_SIZE B ($((ARCHIVE_SIZE / 1024)) KiB)"

echo "=== [5/5] Closed-Link Verification Dylib (-dead_strip, ZERO dynamic_lookup) ==="
EXPORTS_FILE="$OBJ_DIR/az_frontend_exports.txt"
cat > "$EXPORTS_FILE" <<'EOF'
_az_metal_try_open_for_port
_az_metal_device_open
_az_metal_should_use_for_current_process
_OBJC_CLASS_$_AZMetalDevice
EOF

# 选择完整 Apple .tbd 链接存根库（若 theos-sdks 检出在 NTFS 上，自动在临时目录补全标准 .tbd 软链）
LINK_SDK="$IOS_SDK"
THEOS_TBD_SDK=""
for cand in \
	"${AZ_IOS_LINK_SDK:-}" \
	"/mnt/x/linux/deps/theos-real/sdks/iPhoneOS16.5.sdk" \
	"$REPO_ROOT/../reference/theos-sdks/iPhoneOS16.5.sdk" \
	"/mnt/e/ios2/reference/theos-sdks/iPhoneOS16.5.sdk" \
	"${THEOS:-$HOME/theos}/sdks/iPhoneOS16.5.sdk"; do
	if [ -n "$cand" ] && [ -f "$cand/usr/lib/libSystem.B.tbd" ] && \
	   [ -f "$cand/System/Library/Frameworks/Metal.framework/Metal.tbd" ]; then
		THEOS_TBD_SDK="$cand"
		break
	fi
done

if [ -n "$THEOS_TBD_SDK" ]; then
	if head -n 1 "$THEOS_TBD_SDK/usr/lib/libSystem.tbd" 2>/dev/null | grep -qx 'libSystem.B.tbd'; then
		LINK_SDK="$OBJ_DIR/link_sdk"
		mkdir -p "$LINK_SDK/usr/lib/system" "$LINK_SDK/System/Library/Frameworks" "$LINK_SDK/System/Library/PrivateFrameworks"
		# 复制/软链全部一级与 system .tbd（剥离 NTFS 检出可能引入的 CR）
		python3 - "$THEOS_TBD_SDK" "$LINK_SDK" <<'PY'
import os, sys
src_root, dst_root = sys.argv[1], sys.argv[2]

def link_or_strip_cr(src, dst):
    os.makedirs(os.path.dirname(dst), exist_ok=True)
    data = open(src, 'rb').read()
    if data.startswith(b'--- '):
        if b'\r' in data:
            open(dst, 'wb').write(data.replace(b'\r\n', b'\n'))
        else:
            if os.path.lexists(dst): os.remove(dst)
            os.symlink(src, dst)
        return True
    return False

# 1. usr/lib 及 usr/lib/system 下的真实 .tbd
for sub in ['usr/lib', 'usr/lib/system']:
    sdir = os.path.join(src_root, sub)
    ddir = os.path.join(dst_root, sub)
    if not os.path.isdir(sdir): continue
    for fn in os.listdir(sdir):
        if fn.endswith('.tbd'):
            link_or_strip_cr(os.path.join(sdir, fn), os.path.join(ddir, fn))

# 2. 标准短名软链
for alias, target in [
    ('usr/lib/libSystem.tbd', 'libSystem.B.tbd'),
    ('usr/lib/libm.tbd', 'libSystem.B.tbd'),
    ('usr/lib/libobjc.tbd', 'libobjc.A.tbd'),
    ('usr/lib/libz.tbd', 'libz.1.tbd'),
    ('usr/lib/libc++.tbd', 'libc++.1.tbd'),
]:
    p = os.path.join(dst_root, alias)
    if os.path.lexists(p): os.remove(p)
    if os.path.exists(os.path.join(os.path.dirname(p), target)):
        os.symlink(target, p)

# 3. 必需 Frameworks (处理 IOKit Versions/A/IOKit.tbd 这类 NTFS 文本软链)
for sub in ['System/Library/Frameworks', 'System/Library/PrivateFrameworks']:
    sdir = os.path.join(src_root, sub)
    ddir = os.path.join(dst_root, sub)
    if not os.path.isdir(sdir): continue
    for fw in os.listdir(sdir):
        if not fw.endswith('.framework'): continue
        base = fw[:-len('.framework')]
        fw_src = os.path.join(sdir, fw)
        tbd_src = os.path.join(fw_src, base + '.tbd')
        tbd_dst = os.path.join(ddir, fw, base + '.tbd')
        if os.path.isfile(tbd_src):
            if not link_or_strip_cr(tbd_src, tbd_dst):
                # 文本软链，解析目标（如 Versions/Current/IOKit.tbd -> Versions/A/IOKit.tbd）
                alt = os.path.join(fw_src, 'Versions', 'A', base + '.tbd')
                if os.path.isfile(alt):
                    link_or_strip_cr(alt, tbd_dst)
PY
	else
		LINK_SDK="$THEOS_TBD_SDK"
	fi
fi
echo "  LINK_SDK: $LINK_SDK"

rm -f "$LINKCHECK_DYLIB"
LLD_BIN="${AZ_LLD_BIN:-$(command -v lld 2>/dev/null || true)}"
if [ -n "$LLD_BIN" ] && [ -f "$LINK_SDK/usr/lib/libSystem.B.tbd" ]; then
	echo "  LINKER  : $LLD_BIN -flavor darwin (STRICT ZERO dynamic_lookup)"
	"$LLD_BIN" -flavor darwin \
		-dylib \
		-arch arm64 \
		-platform_version ios 16.5.0 16.5.0 \
		-syslibroot "$LINK_SDK" \
		-dead_strip \
		-t \
		-exported_symbols_list "$EXPORTS_FILE" \
		-install_name "$INSTALL_NAME" \
		"$OUT_ARCHIVE" \
		-framework Foundation \
		-framework Metal \
		-framework IOSurface \
		-framework CoreFoundation \
		-framework IOKit \
		-lobjc -lz -lm -lSystem \
		-o "$LINKCHECK_DYLIB" > "$OBJ_DIR/link_trace.txt"
else
	echo "  LINKER  : $IOS_CLANG (-B$IOS_TOOLS)"
	"$IOS_CLANG" \
		-arch arm64 \
		-target arm64-apple-ios16.5 \
		"-B$IOS_TOOLS" \
		-isysroot "$LINK_SDK" \
		-dynamiclib \
		-Wl,-dead_strip \
		-Wl,-t \
		-Wl,-exported_symbols_list,"$EXPORTS_FILE" \
		-Wl,-install_name,"$INSTALL_NAME" \
		"$OUT_ARCHIVE" \
		-framework Foundation \
		-framework Metal \
		-framework IOSurface \
		-framework CoreFoundation \
		-framework IOKit \
		-lobjc -lz -lm \
		-o "$LINKCHECK_DYLIB" > "$OBJ_DIR/link_trace.txt"
fi

RAW_DYLIB_SIZE=$(stat -c %s "$LINKCHECK_DYLIB")
# 在 strip -x 之前先验证强符号落地（防止 M3-Beta 3D/Compute 或 Group 2 IR3 桥接掉入 weak stub）
UNSTRIPPED_SYMS=$("$IOS_TOOLS/nm" -m "$LINKCHECK_DYLIB")
"$DARWIN_STRIP" -x "$LINKCHECK_DYLIB"
STRIPPED_DYLIB_SIZE=$(stat -c %s "$LINKCHECK_DYLIB")
echo "  [OK] linkcheck dylib: raw=$RAW_DYLIB_SIZE B -> stripped=$STRIPPED_DYLIB_SIZE B ($(awk "BEGIN{printf \"%.2f\", $STRIPPED_DYLIB_SIZE/1048576}") MiB)"

echo "=== [AUDIT 1] Duplicate Strong Global Symbols across FE + BE ==="
DUP_OUT=$(
	"$IOS_TOOLS/nm" -m "${FE_OBJS[@]}" "${BE_OBJS[@]}" \
		| awk '/\(__TEXT,|\(__DATA,/ && / external / && !/ weak external / && !/ weak private external / && !/ non-external / { print $NF }' \
		| grep -v '^__OBJC_' \
		| sort | uniq -d
)
if [ -n "$DUP_OUT" ]; then
	echo "FAIL: duplicate strong global symbols detected:" >&2
	echo "$DUP_OUT" >&2
	exit 1
fi
echo "  [PASS] 0 duplicate strong global symbols across FE(7) + BE(7) objects"

echo "=== [AUDIT 2] Undefined Internal _az_* Symbols in Linked Dylib ==="
UNDEF_AZ=$("$LLVM_NM" -u -j "$LINKCHECK_DYLIB" | grep '^_az_' || true)
if [ -n "$UNDEF_AZ" ]; then
	echo "FAIL: unresolved internal _az_* symbols:" >&2
	echo "$UNDEF_AZ" >&2
	exit 1
fi
echo "  [PASS] 0 unresolved _az_* symbols (100% closed across FE + BE + IR3 Compiler!)"

echo "=== [AUDIT 3] Strong Override Check (M3-Beta 3D/Compute + M4-GMEM + Group 2 IR3 Bridge + Uber-Spec) ==="
for sym in _az_exec_compute_pass _az_exec_render_pass _az_exec_render_pass_gmem _az_pm4_ensure_gfx_static_init _az_render_pso_get_ir3 _az_compute_pso_get_ir3 _az_render_pso_spec_binding _az_render_pso_get_ir3_specialized; do
	line=$(echo "$UNSTRIPPED_SYMS" | grep -E " ${sym}$" | head -n 1 || true)
	if [ -z "$line" ]; then
		echo "FAIL: expected strong implementation symbol missing after dead_strip: $sym" >&2
		exit 1
	fi
	if echo "$line" | grep -q 'weak'; then
		echo "FAIL: symbol resolved to WEAK stub instead of strong implementation: $line" >&2
		exit 1
	fi
	echo "  [STRONG] $line"
done
for mem in az_backend_merged.o 00_az_ir3_compiler.o 00_az_pipeline_bridge.o az_device.o az_command.o az_router.o; do
	if ! grep -q "($mem)" "$OBJ_DIR/link_trace.txt"; then
		echo "FAIL: archive member not loaded into linked dylib: $mem" >&2
		exit 1
	fi
done
echo "  [PASS] All trident core members loaded & all weak stubs overridden by strong implementations"

echo "=== [AUDIT 4] Forbidden Legacy/Vulkan/Turnip/DRM/m2v Symbols & Dylibs ==="
FORBIDDEN_SYMS=$(
	"$LLVM_NM" -u -j "$LINKCHECK_DYLIB" \
		| grep -Ei '(_vk_|^_vk[A-Z]|vulkan|_tu_|turnip|_drm|fd_bo_|fd_device_|hakios_metal|native_bridge_metal|m2v|_MTLCommandEncoder)' || true
)
if [ -n "$FORBIDDEN_SYMS" ]; then
	echo "FAIL: forbidden legacy/vulkan/private-encoder symbols found:" >&2
	echo "$FORBIDDEN_SYMS" >&2
	exit 1
fi
OTOOL_DEPS=$("$DARWIN_OTOOL" -L "$LINKCHECK_DYLIB")
echo "$OTOOL_DEPS"
FORBIDDEN_DEPS=$(echo "$OTOOL_DEPS" | grep -Ei 'vulkan|turnip|freedreno|mesa|m2v|hakios\.gl|OSMesa' || true)
if [ -n "$FORBIDDEN_DEPS" ]; then
	echo "FAIL: forbidden dynamic library dependencies:" >&2
	echo "$FORBIDDEN_DEPS" >&2
	exit 1
fi
echo "  [PASS] 0 Vulkan / Turnip / DRM / m2v symbols & dylib dependencies"
if [ "$STRIP_SPIRV" = "1" ]; then
	SPV_LEAK=$(echo "$UNSTRIPPED_SYMS" | grep -E ' (_spirv_to_nir|_vtn_)' || true)
	if [ -n "$SPV_LEAK" ]; then
		echo "FAIL: SPIRV_ZERO_AIRONLY violated in dylib:" >&2
		echo "$SPV_LEAK" | head -n 20 >&2
		exit 1
	fi
	echo "  [PASS] SPIRV_ZERO_AIRONLY: 0 _spirv_to_nir / _vtn_* symbols in unstripped dylib"
fi

echo "=== [AUDIT 5] Exported Entry Symbols & Mach-O Segment Sizes ==="
"$LLVM_NM" -gU -j "$LINKCHECK_DYLIB" | sed 's/^/  EXPORT: /'
if [ -x "$DARWIN_SIZE" ]; then
	"$DARWIN_SIZE" -m "$LINKCHECK_DYLIB" | head -n 20 | sed 's/^/  /'
fi

echo "=== [AUDIT 6] Platform/MinOS Load Command ==="
if [ -x "$IOS_TOOLS/vtool" ]; then
	"$IOS_TOOLS/vtool" -show-build "$LINKCHECK_DYLIB" | sed 's/^/  /'
fi

SELFTEST_SUMMARY=""
if [ "$OUT_SELFTEST" != "none" ] && [ -f "$BACKEND_DIR/az_metal_3d_selftest.c" ]; then
	echo "=== [6/6] Building On-Device 8-Test Pixel Golden Tool: $OUT_SELFTEST ==="
	ST_OBJ="$OBJ_DIR/backend/az_metal_3d_selftest.o"
	"$IOS_CLANG" "${COMMON_FLAGS[@]}" -std=c11 \
		-I"$USERLAND_SRC" \
		-I"$SCRIPT_DIR" \
		-I"$BACKEND_DIR" \
		-I"$COMPILER_DIR" \
		-c "$BACKEND_DIR/az_metal_3d_selftest.c" -o "$ST_OBJ"
	mkdir -p "$(dirname "$OUT_SELFTEST")"
	rm -f "$OUT_SELFTEST"
	if [ -n "$LLD_BIN" ] && [ -f "$LINK_SDK/usr/lib/libSystem.B.tbd" ]; then
		"$LLD_BIN" -flavor darwin \
			-execute \
			-arch arm64 \
			-platform_version ios 16.5.0 16.5.0 \
			-syslibroot "$LINK_SDK" \
			-dead_strip \
			"$ST_OBJ" \
			"$OBJ_DIR/frontend/az_cmd_stream.o" \
			"$BE_MERGED" \
			"$COMPILER_LIB_FULL" \
			-framework CoreFoundation \
			-framework IOSurface \
			-framework IOKit \
			-lz -lm -lSystem \
			-o "$OUT_SELFTEST"
	else
		"$IOS_CLANG" \
			-arch arm64 \
			-target arm64-apple-ios16.5 \
			"-B$IOS_TOOLS" \
			-isysroot "$LINK_SDK" \
			-Wl,-dead_strip \
			"$ST_OBJ" \
			"$OBJ_DIR/frontend/az_cmd_stream.o" \
			"$BE_MERGED" \
			"$COMPILER_LIB_FULL" \
			-framework CoreFoundation \
			-framework IOSurface \
			-framework IOKit \
			-lz -lm \
			-o "$OUT_SELFTEST"
	fi
	"$DARWIN_STRIP" -x "$OUT_SELFTEST"
	chmod +x "$OUT_SELFTEST"
	if command -v "${LDID:-ldid}" >/dev/null 2>&1; then
		"${LDID:-ldid}" -S "$OUT_SELFTEST" 2>/dev/null || true
	fi
	ST_UNDEF_AZ=$("$LLVM_NM" -u -j "$OUT_SELFTEST" | grep '^_az_' || true)
	if [ -n "$ST_UNDEF_AZ" ]; then
		echo "FAIL: selftest has unresolved _az_* symbols: $ST_UNDEF_AZ" >&2
		exit 1
	fi
	ST_FORBID=$("$LLVM_NM" -u -j "$OUT_SELFTEST" | grep -Ei '(_vk_|^_vk[A-Z]|vulkan|_tu_|turnip|_drm|fd_bo_|fd_device_|hakios_metal|native_bridge_metal|m2v)' || true)
	if [ -n "$ST_FORBID" ]; then
		echo "FAIL: selftest has forbidden legacy/vulkan symbols: $ST_FORBID" >&2
		exit 1
	fi
	"$DARWIN_OTOOL" -L "$OUT_SELFTEST"
	ST_SIZE=$(stat -c %s "$OUT_SELFTEST")
	echo "  [PASS] selftest=$OUT_SELFTEST ($ST_SIZE B, 0 _az_* undef, 0 Vulkan/Turnip/DRM/m2v)"
	SELFTEST_SUMMARY=" selftest=$OUT_SELFTEST ($ST_SIZE B)"
fi

STANDALONE_SUMMARY=""
build_standalone_bundle() {
	local bdir="$1"
	local bbin="$bdir/HakiosMetal"
	local bplist="$bdir/Info.plist"
	local sobj="$OBJ_DIR/frontend/az_standalone_bundle.o"
	local sexp="$OBJ_DIR/az_standalone_exports.txt"

	echo "=== [SOLO] Building Pure Single-Track Bundle (AZ_METAL_ONLY=1): $bdir ==="
	"$IOS_CLANG" "${COMMON_FLAGS[@]}" -fno-objc-arc \
		-I"$SCRIPT_DIR" \
		-c "$SCRIPT_DIR/az_standalone_bundle.m" -o "$sobj"
	echo "  [OK] az_standalone_bundle.m ($(stat -c %s "$sobj") B)"

	cat > "$sexp" <<'EOF'
_OBJC_CLASS_$_HakiosMetalDevice
_OBJC_METACLASS_$_HakiosMetalDevice
_OBJC_CLASS_$_AZMetalDevice
_az_metal_device_open
_az_metal_try_open_for_port
_az_metal_should_use_for_current_process
EOF

	rm -rf "$bdir"
	mkdir -p "$bdir"

	if [ -n "$LLD_BIN" ] && [ -f "$LINK_SDK/usr/lib/libSystem.B.tbd" ]; then
		"$LLD_BIN" -flavor darwin \
			-bundle \
			-arch arm64 \
			-platform_version ios 16.5.0 16.5.0 \
			-syslibroot "$LINK_SDK" \
			-dead_strip \
			-exported_symbols_list "$sexp" \
			"$sobj" \
			"$OUT_ARCHIVE" \
			-framework Foundation \
			-framework Metal \
			-framework IOSurface \
			-framework CoreFoundation \
			-framework IOKit \
			-lobjc -lz -lm -lSystem \
			-o "$bbin"
	else
		"$IOS_CLANG" \
			-arch arm64 \
			-target arm64-apple-ios16.5 \
			"-B$IOS_TOOLS" \
			-isysroot "$LINK_SDK" \
			-bundle \
			-Wl,-dead_strip \
			-Wl,-exported_symbols_list,"$sexp" \
			"$sobj" \
			"$OUT_ARCHIVE" \
			-framework Foundation \
			-framework Metal \
			-framework IOSurface \
			-framework CoreFoundation \
			-framework IOKit \
			-lobjc -lz -lm \
			-o "$bbin"
	fi

	local solo_unstripped
	solo_unstripped=$("$IOS_TOOLS/nm" -m "$bbin")
	local solo_raw_sz
	solo_raw_sz=$(stat -c %s "$bbin")
	"$DARWIN_STRIP" -x "$bbin"
	chmod +x "$bbin"
	if command -v "${LDID:-ldid}" >/dev/null 2>&1; then
		"${LDID:-ldid}" -S "$bbin" 2>/dev/null || true
	fi
	local solo_sz
	solo_sz=$(stat -c %s "$bbin")

	cat > "$bplist" <<'EOF'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
	<key>CFBundleIdentifier</key>
	<string>com.adrenozero.metal</string>
	<key>CFBundleName</key>
	<string>HakiosMetal</string>
	<key>CFBundleExecutable</key>
	<string>HakiosMetal</string>
	<key>CFBundlePackageType</key>
	<string>BNDL</string>
	<key>CFBundleInfoDictionaryVersion</key>
	<string>6.0</string>
	<key>CFBundleVersion</key>
	<string>1</string>
	<key>CFBundleSupportedPlatforms</key>
	<array>
		<string>iPhoneOS</string>
	</array>
	<key>NSPrincipalClass</key>
	<string>HakiosMetalDevice</string>
</dict>
</plist>
EOF

	# 纯单轨 5 重硬门审计
	local s_undef_az
	s_undef_az=$("$LLVM_NM" -u -j "$bbin" | grep '^_az_' || true)
	if [ -n "$s_undef_az" ]; then
		echo "FAIL: standalone bundle has unresolved _az_* symbols: $s_undef_az" >&2
		exit 1
	fi
	local s_forbid
	s_forbid=$("$LLVM_NM" -u -j "$bbin" | grep -Ei '(_vk_|^_vk[A-Z]|vulkan|_tu_|turnip|_drm|fd_bo_|fd_device_|hakios_metal|native_bridge_metal|m2v|OSMesa|_MTLCommandEncoder)' || true)
	if [ -n "$s_forbid" ]; then
		echo "FAIL: standalone bundle has forbidden legacy/vulkan/private-encoder symbols: $s_forbid" >&2
		exit 1
	fi
	for sym in _az_exec_compute_pass _az_exec_render_pass _az_exec_render_pass_gmem _az_render_pso_get_ir3 _az_compute_pso_get_ir3 _az_render_pso_spec_binding _az_render_pso_get_ir3_specialized; do
		local line
		line=$(echo "$solo_unstripped" | grep -E " ${sym}$" | head -n 1 || true)
		if [ -z "$line" ] || echo "$line" | grep -q 'weak'; then
			echo "FAIL: standalone bundle missing strong symbol $sym ($line)" >&2
			exit 1
		fi
		echo "  [SOLO-STRONG] $line"
	done
	if ! "$LLVM_NM" -gU -j "$bbin" | grep -qx '_OBJC_CLASS_$_HakiosMetalDevice'; then
		echo "FAIL: standalone bundle missing exported _OBJC_CLASS_\$_HakiosMetalDevice" >&2
		exit 1
	fi
	local s_deps
	s_deps=$("$DARWIN_OTOOL" -L "$bbin")
	echo "$s_deps"
	if echo "$s_deps" | grep -Ei 'vulkan|turnip|freedreno|mesa|m2v|hakios\.gl|OSMesa' >/dev/null; then
		echo "FAIL: standalone bundle links forbidden legacy/vulkan dylib!" >&2
		exit 1
	fi
	if [ "$STRIP_SPIRV" = "1" ]; then
		local s_spv_leak
		s_spv_leak=$(echo "$solo_unstripped" | grep -E ' (_spirv_to_nir|_vtn_)' || true)
		if [ -n "$s_spv_leak" ]; then
			echo "FAIL: SPIRV_ZERO_AIRONLY violated in standalone bundle:" >&2
			echo "$s_spv_leak" | head -n 20 >&2
			exit 1
		fi
		echo "  [PASS] SPIRV_ZERO_AIRONLY: 0 _spirv_to_nir / _vtn_* symbols in unstripped standalone bundle"
	fi
	if [ -x "$IOS_TOOLS/vtool" ]; then
		"$IOS_TOOLS/vtool" -show-build "$bbin" | sed 's/^/  /'
	fi
	local solo_mib
	solo_mib=$(awk "BEGIN{printf \"%.2f\", $solo_sz/1048576}")
	local saved_pct
	saved_pct=$(awk "BEGIN{printf \"%.1f\", (1.0 - $solo_sz / (37.0 * 1048576.0)) * 100.0}")
	echo "  [PASS] SOLO BUNDLE: $bbin raw=$solo_raw_sz B -> stripped=$solo_sz B (${solo_mib} MiB, -${saved_pct}% vs ~37 MiB HakiosMetal+Turnip, strip_spirv=$STRIP_SPIRV, 0 Vulkan/Turnip/DRM/m2v/Mesa25!)"
	STANDALONE_SUMMARY=" standalone=$bbin ($solo_sz B)"
}

if [ "$DO_STANDALONE" -eq 1 ]; then
	build_standalone_bundle "$STANDALONE_BUNDLE_DIR"
fi

echo "TRIDENT_LINK_ALL_PASSED: strip_spirv=$STRIP_SPIRV archive=$OUT_ARCHIVE ($ARCHIVE_SIZE B) dylib=$LINKCHECK_DYLIB ($STRIPPED_DYLIB_SIZE B)${SELFTEST_SUMMARY}${STANDALONE_SUMMARY}"
