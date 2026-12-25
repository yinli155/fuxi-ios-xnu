#!/bin/bash
# AdrenoZero-Metal M1-Compiler 宿主机离线端到端验收测试套件
# 测试真实 iOS 16.5 .metallib (VS + FS + CS + VPC 链接 + 磁盘缓存) 与 SPIR-V (VS + FS + CS) -> Adreno 740 (0x43050a01) IR3
set -euo pipefail

TOOL=${1:-/root/az_mesa26_build/host-x86_64/az_ir3_tool}
WORK=/root/az_mesa26_build/test_run
rm -rf "$WORK"
mkdir -p "$WORK/cache" "$WORK/spv"

GL_MTLB=/root/clean_build/rootfs_orig/System/Library/Extensions/AppleMetalGLRenderer.bundle/default.metallib
PF_MTLB=/root/clean_build/rootfs_orig/System/Library/CoreImage/PortraitFilters.cifilter/default.metallib

echo "=== [1/5] Real iOS 16.5 .metallib SWEEP -> Adreno 740 (0x43050a01) ==="
"$TOOL" --metallib "$GL_MTLB" --sweep
"$TOOL" --metallib "$PF_MTLB" --sweep

echo "=== [2/5] Real .metallib VS / FS / CS single compile + disasm + cache verify ==="
"$TOOL" --metallib "$GL_MTLB" --func clearVertex --disasm --cache-dir "$WORK/cache" --test-cache
"$TOOL" --metallib "$GL_MTLB" --func clearFragment01 --disasm --cache-dir "$WORK/cache" --test-cache
"$TOOL" --metallib "$PF_MTLB" --func MetalFaceMask_InitMinMax --disasm --cache-dir "$WORK/cache" --test-cache

echo "=== [3/5] Real .metallib VS + FS VPC linkage (A740) ==="
"$TOOL" --link-metallib "$GL_MTLB" clearVertex clearFragment01

echo "=== [4/5] SPIR-V (glslangValidator) VS / FS / CS -> Adreno 740 (0x43050a01) ==="
cat > "$WORK/spv/add.comp" <<'GLSL'
#version 450
layout(local_size_x = 64, local_size_y = 1, local_size_z = 1) in;
layout(set = 0, binding = 0) readonly buffer InBuf { float a[]; };
layout(set = 0, binding = 1) writeonly buffer OutBuf { float b[]; };
layout(set = 0, binding = 2) uniform Params { float scale; float bias; };
void main() {
    uint i = gl_GlobalInvocationID.x;
    b[i] = a[i] * scale + bias;
}
GLSL

cat > "$WORK/spv/tri.vert" <<'GLSL'
#version 450
layout(location = 0) in vec2 in_pos;
layout(location = 1) in vec4 in_col;
layout(location = 0) out vec4 v_col;
void main() {
    gl_Position = vec4(in_pos, 0.0, 1.0);
    v_col = in_col;
}
GLSL

cat > "$WORK/spv/tri.frag" <<'GLSL'
#version 450
layout(location = 0) in vec4 v_col;
layout(set = 0, binding = 0) uniform sampler2D u_tex;
layout(location = 0) out vec4 out_col;
void main() {
    out_col = texture(u_tex, v_col.xy) * v_col;
}
GLSL

glslangValidator -V "$WORK/spv/add.comp" -o "$WORK/spv/add.comp.spv" >/dev/null
glslangValidator -V "$WORK/spv/tri.vert" -o "$WORK/spv/tri.vert.spv" >/dev/null
glslangValidator -V "$WORK/spv/tri.frag" -o "$WORK/spv/tri.frag.spv" >/dev/null

"$TOOL" --spv "$WORK/spv/add.comp.spv" --stage cs --disasm --cache-dir "$WORK/cache"
"$TOOL" --spv "$WORK/spv/tri.vert.spv" --stage vs --disasm --cache-dir "$WORK/cache"
"$TOOL" --spv "$WORK/spv/tri.frag.spv" --stage fs --disasm --cache-dir "$WORK/cache"

echo "=== [5/7] Group 2 Pipeline Bridge (az_lib / az_func / Render+Compute PSO / Reflection / IR3 Getter) ==="
BRIDGE_TEST=$(dirname "$TOOL")/test_az_pipeline_bridge
"$BRIDGE_TEST" "$GL_MTLB" "$PF_MTLB" "$WORK/cache_bridge"

echo "=== [6/7] M5 Compiler (QQ TexArray + Douyin MTLLinkedFunctions + CoreImage Stitch DAG) ==="
M5_TEST=$(dirname "$TOOL")/test_az_m5_compiler
QQ_TAV=/root/az_mesa26_build/app_metallibs/qq/Payload__QQ.app__TAVEffectKit.metallib
DY_DRB=/root/az_mesa26_build/app_metallibs/douyin/Payload__Aweme.app__DanceUIRenderBox.bundle__DanceUIRenderBoxShader-iphoneos.metallib
PF_STITCH=/root/clean_build/rootfs_orig/System/Library/CoreImage/PortraitFilters.cifilter/portrait_filters.metallib
if [ -x "$M5_TEST" ] && [ -f "$QQ_TAV" ] && [ -f "$DY_DRB" ] && [ -f "$PF_STITCH" ]; then
  mkdir -p "$WORK/cache_m5"
  "$M5_TEST" "$QQ_TAV" "$DY_DRB" "$PF_STITCH" "$WORK/cache_m5"
fi

echo "=== [7/7] Cache files created ==="
ls -lh "$WORK/cache" "$WORK/cache_bridge"
echo "ALL_HOST_COMPILER_TESTS_PASSED"
