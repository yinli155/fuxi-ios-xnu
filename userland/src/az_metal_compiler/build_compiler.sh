#!/bin/bash
# AdrenoZero-Metal IR3 Compiler 构建脚本（支持 host x86_64 与 ios arm64-apple-ios16.5）
# 零 Vulkan / 零 Turnip / 零 Gallium / 零 DRM / 零 Rust！
set -euo pipefail

MODE=${1:-host}
AZ_STRIP_SPIRV=${AZ_STRIP_SPIRV:-0}
if [ "$MODE" = "ios-aironly" ] || [ "$MODE" = "host-aironly" ]; then
  AZ_STRIP_SPIRV=1
fi
SCRIPT_DIR=$(cd "$(dirname "$0")" && pwd)
REPO_ROOT=$(cd "$SCRIPT_DIR/../../.." && pwd)
BUILD_ROOT=${AZ_MESA_BUILD_ROOT:-/root/az_mesa26_build}
MESA_SRC=$BUILD_ROOT/mesa-src

export PATH=/root/unixnu-gpu16-work/unixnu/.cache/mesa-venv/bin:/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin

MESA_ARCHIVES=(
  src/compiler/air/libair.a
  src/freedreno/ir3/libfreedreno_ir3.a
  src/freedreno/isa/libir3encode.a
  src/freedreno/isa/libir3decode.a
  src/compiler/isaspec/libisaspec.a
  src/compiler/nir/libnir.a
  src/compiler/spirv/libvtn.a
  src/compiler/libcompiler.a
  src/freedreno/fdl/libfreedreno_layout.a
  src/freedreno/common/libfreedreno_common.a
  src/util/libmesa_util.a
  src/util/blake3/libblake3.a
  src/c11/impl/libmesa_util_c11.a
)

MESA_ARCHIVES_AIRONLY=(
  src/compiler/air/libair.a
  src/freedreno/ir3/libfreedreno_ir3.a
  src/freedreno/isa/libir3encode.a
  src/freedreno/isa/libir3decode.a
  src/compiler/isaspec/libisaspec.a
  src/compiler/nir/libnir.a
  src/compiler/libcompiler.a
  src/freedreno/fdl/libfreedreno_layout.a
  src/freedreno/common/libfreedreno_common.a
  src/util/libmesa_util.a
  src/util/blake3/libblake3.a
  src/c11/impl/libmesa_util_c11.a
)

extract_defs() {
  local ninja_file=$1
  grep -m1 -A4 '^build src/freedreno/ir3/libfreedreno_ir3.a.p/ir3.c.o:' "$ninja_file" \
    | grep -m1 ' ARGS = ' \
    | tr ' ' '\n' \
    | grep '^-D' \
    | grep -v 'PACKAGE_' \
    | tr '\n' ' '
}

bundle_static_archive() {
  local out_archive=$1
  local ar_cmd=$2
  local ar_fmt=$3
  local mesa_build=$4
  local extra_obj1=$5
  local extra_obj2=$6
  local stage_dir="$BUILD_ROOT/.bundle_tmp_$MODE"
  rm -rf "$stage_dir"
  mkdir -p "$stage_dir"

  cp "$extra_obj1" "$stage_dir/00_az_ir3_compiler.o"
  cp "$extra_obj2" "$stage_dir/00_az_pipeline_bridge.o"
  local idx=1
  local active_archives=("${MESA_ARCHIVES[@]}")
  if [ "$AZ_STRIP_SPIRV" = "1" ]; then
    active_archives=("${MESA_ARCHIVES_AIRONLY[@]}")
  fi
  for rel in "${active_archives[@]}"; do
    local a="$mesa_build/$rel"
    if [ ! -f "$a" ]; then
      echo "ERROR: missing archive $a" >&2
      exit 1
    fi
    local sub="$stage_dir/$(printf '%02d' $idx)_$(basename "$a" .a)"
    mkdir -p "$sub"
    # Meson on Linux may emit thin archives whose members are relative paths to build dir
    local members
    members=$(llvm-ar t "$a")
    while IFS= read -r m; do
      [ -n "$m" ] || continue
      if [ -f "$m" ]; then
        cp "$m" "$sub/$(basename "$m")"
      elif [ -f "$mesa_build/$m" ]; then
        cp "$mesa_build/$m" "$sub/$(echo "$m" | tr '/' '_')"
      elif [ -f "$(dirname "$a")/$m" ]; then
        cp "$(dirname "$a")/$m" "$sub/$(echo "$m" | tr '/' '_')"
      else
        (cd "$sub" && llvm-ar x "$a" "$m")
      fi
    done <<< "$members"
    idx=$((idx + 1))
  done

  local tmp_archive="${out_archive}.tmp.$$"
  rm -f "$tmp_archive"
  if [ -n "$ar_fmt" ]; then
    find "$stage_dir" -name '*.o' -print0 | xargs -0 "$ar_cmd" "$ar_fmt" rcs "$tmp_archive"
  else
    find "$stage_dir" -name '*.o' -print0 | xargs -0 "$ar_cmd" rcs "$tmp_archive"
  fi
  mv -f "$tmp_archive" "$out_archive"
  rm -rf "$stage_dir"
}

if [ "$MODE" = "host" ] || [ "$MODE" = "host-aironly" ]; then
  MB=$BUILD_ROOT/build-host
  OUT=$BUILD_ROOT/host-x86_64
  mkdir -p "$OUT"
  ACTIVE_ARCHIVES=("${MESA_ARCHIVES[@]}")
  EXTRA_DEFS=""
  ARCHIVE_NAME="libaz_ir3_compiler.a"
  OBJ_NAME="az_ir3_compiler.o"
  if [ "$AZ_STRIP_SPIRV" = "1" ]; then
    ACTIVE_ARCHIVES=("${MESA_ARCHIVES_AIRONLY[@]}")
    EXTRA_DEFS="-DAZ_STRIP_SPIRV=1"
    ARCHIVE_NAME="libaz_ir3_compiler_aironly.a"
    OBJ_NAME="az_ir3_compiler_aironly.o"
  fi
  ninja -C "$MB" "${ACTIVE_ARCHIVES[@]}"

  DEFS=$(extract_defs "$MB/build.ninja")
  INCS=(
    -I"$SCRIPT_DIR"
    -isystem "$MESA_SRC/include"
    -isystem "$MESA_SRC/src"
    -isystem "$MESA_SRC/src/compiler"
    -isystem "$MESA_SRC/src/compiler/nir"
    -isystem "$MESA_SRC/src/compiler/spirv"
    -isystem "$MESA_SRC/src/compiler/air"
    -isystem "$MESA_SRC/src/freedreno"
    -isystem "$MESA_SRC/src/freedreno/common"
    -isystem "$MB/src"
    -isystem "$MB/src/compiler"
    -isystem "$MB/src/compiler/nir"
    -isystem "$MB/src/compiler/spirv"
    -isystem "$MB/src/freedreno"
    -isystem "$MB/src/freedreno/common"
    -isystem "$MB/src/freedreno/isa"
  )

  # shellcheck disable=SC2086
  clang -std=c11 -O2 -Wall -Wextra -Werror $DEFS $EXTRA_DEFS "${INCS[@]}" \
    -c "$SCRIPT_DIR/az_ir3_compiler.c" -o "$OUT/$OBJ_NAME"

  clang -std=c11 -O2 -Wall -Wextra -Werror -I"$SCRIPT_DIR" \
    -c "$SCRIPT_DIR/az_pipeline_bridge.c" -o "$OUT/az_pipeline_bridge.o"

  bundle_static_archive "$OUT/$ARCHIVE_NAME" llvm-ar "" "$MB" \
    "$OUT/$OBJ_NAME" "$OUT/az_pipeline_bridge.o"

  if [ "$AZ_STRIP_SPIRV" = "1" ]; then
    clang -std=c11 -O2 -Wall -Wextra -Werror -DAZ_TEST_EXPECT_STRIP_SPIRV=1 -I"$SCRIPT_DIR" \
      "$SCRIPT_DIR/test_az_m5_compiler.c" "$OUT/$ARCHIVE_NAME" \
      -lz -lm -lpthread -ldl -o "$OUT/test_az_m5_compiler_aironly"
    echo "HOST_AIRONLY_BUILD_OK: $OUT/$ARCHIVE_NAME ($(stat -c %s "$OUT/$ARCHIVE_NAME") B), $OUT/test_az_m5_compiler_aironly ($(stat -c %s "$OUT/test_az_m5_compiler_aironly") B)"
  else
    clang -std=c11 -O2 -Wall -Wextra -Werror -I"$SCRIPT_DIR" \
      "$SCRIPT_DIR/az_ir3_tool.c" "$OUT/$ARCHIVE_NAME" \
      -lz -lm -lpthread -ldl -o "$OUT/az_ir3_tool"

    clang -std=c11 -O2 -Wall -Wextra -Werror -I"$SCRIPT_DIR" \
      "$SCRIPT_DIR/test_az_pipeline_bridge.c" "$OUT/$ARCHIVE_NAME" \
      -lz -lm -lpthread -ldl -o "$OUT/test_az_pipeline_bridge"

    clang -std=c11 -O2 -Wall -Wextra -Werror -I"$SCRIPT_DIR" \
      "$SCRIPT_DIR/test_az_m5_compiler.c" "$OUT/$ARCHIVE_NAME" \
      -lz -lm -lpthread -ldl -o "$OUT/test_az_m5_compiler"

    echo "HOST_BUILD_OK: $OUT/$ARCHIVE_NAME ($(stat -c %s "$OUT/$ARCHIVE_NAME") B), $OUT/az_ir3_tool ($(stat -c %s "$OUT/az_ir3_tool") B), $OUT/test_az_pipeline_bridge ($(stat -c %s "$OUT/test_az_pipeline_bridge") B), $OUT/test_az_m5_compiler ($(stat -c %s "$OUT/test_az_m5_compiler") B)"
  fi

elif [ "$MODE" = "ios" ] || [ "$MODE" = "ios-aironly" ]; then
  MB=$BUILD_ROOT/build-ios
  OUT=$BUILD_ROOT/ios-arm64
  SDK=${AZ_IOS_SDK:-/root/unixnu-ios16-sdk}
  IOS_CLANG=${AZ_IOS_CLANG:-/opt/unixnu-linux/llvm/bin/clang}
  IOS_CLANGXX=${AZ_IOS_CLANGXX:-/opt/unixnu-linux/llvm/bin/clang++}
  IOS_TOOLS=/opt/unixnu-linux/CommandLineTools/usr/bin
  mkdir -p "$OUT"

  cat > "$BUILD_ROOT/ios165.cross" <<INI
[binaries]
c = ['$IOS_CLANG', '-target', 'arm64-apple-ios16.5', '-B$IOS_TOOLS', '-Wno-availability', '-Wno-nullability-completeness']
cpp = ['$IOS_CLANGXX', '-target', 'arm64-apple-ios16.5', '-B$IOS_TOOLS', '-Wno-availability', '-Wno-nullability-completeness']
objc = ['$IOS_CLANG', '-target', 'arm64-apple-ios16.5', '-B$IOS_TOOLS', '-Wno-availability', '-Wno-nullability-completeness']
ar = ['/usr/bin/llvm-ar', '--format=darwin']
strip = '$IOS_TOOLS/strip'
pkg-config = '/usr/bin/false'

[host_machine]
system = 'darwin'
subsystem = 'ios'
cpu_family = 'aarch64'
cpu = 'arm64'
endian = 'little'

[properties]
needs_exe_wrapper = true

[built-in options]
c_args = ['-isysroot', '$SDK', '-fstack-protector-strong']
cpp_args = ['-isysroot', '$SDK', '-fstack-protector-strong']
objc_args = ['-isysroot', '$SDK', '-fstack-protector-strong']
c_link_args = ['-isysroot', '$SDK', '-fstack-protector-strong']
cpp_link_args = ['-isysroot', '$SDK', '-fstack-protector-strong']
objc_link_args = ['-isysroot', '$SDK', '-fstack-protector-strong']
INI

  if [ ! -f "$MB/build.ninja" ]; then
    meson setup "$MB" "$MESA_SRC" --cross-file "$BUILD_ROOT/ios165.cross" --wrap-mode=nofallback \
      --buildtype=release -Db_ndebug=true \
      -Dplatforms= -Dgallium-drivers= -Dvulkan-drivers= \
      -Dopengl=false -Dgles1=disabled -Dgles2=disabled -Dglx=disabled -Degl=disabled -Dgbm=disabled \
      -Dllvm=disabled -Dzstd=disabled -Dxmlconfig=disabled -Dexpat=disabled -Dshader-cache=disabled \
      -Dspirv-tools=disabled \
      -Dvalgrind=disabled -Dlibunwind=disabled -Dglvnd=disabled -Dvideo-codecs= -Dtools= -Dbuild-tests=false
  fi

  ACTIVE_ARCHIVES=("${MESA_ARCHIVES[@]}")
  EXTRA_DEFS=""
  ARCHIVE_NAME="libaz_ir3_compiler.a"
  DYLIB_NAME="libaz_ir3_compiler_verify.dylib"
  OBJ_NAME="az_ir3_compiler.o"
  EXPORTS_NAME="az_ir3_exports.txt"
  if [ "$AZ_STRIP_SPIRV" = "1" ]; then
    ACTIVE_ARCHIVES=("${MESA_ARCHIVES_AIRONLY[@]}")
    EXTRA_DEFS="-DAZ_STRIP_SPIRV=1"
    ARCHIVE_NAME="libaz_ir3_compiler_aironly.a"
    DYLIB_NAME="libaz_ir3_compiler_aironly_verify.dylib"
    OBJ_NAME="az_ir3_compiler_aironly.o"
    EXPORTS_NAME="az_ir3_aironly_exports.txt"
  fi

  ninja -C "$MB" "${ACTIVE_ARCHIVES[@]}"

  DEFS=$(extract_defs "$MB/build.ninja")
  INCS=(
    -I"$SCRIPT_DIR"
    -isystem "$MESA_SRC/include"
    -isystem "$MESA_SRC/src"
    -isystem "$MESA_SRC/src/compiler"
    -isystem "$MESA_SRC/src/compiler/nir"
    -isystem "$MESA_SRC/src/compiler/spirv"
    -isystem "$MESA_SRC/src/compiler/air"
    -isystem "$MESA_SRC/src/freedreno"
    -isystem "$MESA_SRC/src/freedreno/common"
    -isystem "$MB/src"
    -isystem "$MB/src/compiler"
    -isystem "$MB/src/compiler/nir"
    -isystem "$MB/src/compiler/spirv"
    -isystem "$MB/src/freedreno"
    -isystem "$MB/src/freedreno/common"
    -isystem "$MB/src/freedreno/isa"
  )

  # shellcheck disable=SC2086
  "$IOS_CLANG" -target arm64-apple-ios16.5 -B"$IOS_TOOLS" -isysroot "$SDK" \
    -std=c11 -O2 -Wall -Wextra -Werror $DEFS $EXTRA_DEFS "${INCS[@]}" \
    -c "$SCRIPT_DIR/az_ir3_compiler.c" -o "$OUT/$OBJ_NAME"

  "$IOS_CLANG" -target arm64-apple-ios16.5 -B"$IOS_TOOLS" -isysroot "$SDK" \
    -std=c11 -O2 -Wall -Wextra -Werror -I"$SCRIPT_DIR" \
    -c "$SCRIPT_DIR/az_pipeline_bridge.c" -o "$OUT/az_pipeline_bridge.o"

  bundle_static_archive "$OUT/$ARCHIVE_NAME" llvm-ar "--format=darwin" "$MB" \
    "$OUT/$OBJ_NAME" "$OUT/az_pipeline_bridge.o"

  # 提取公开 _az_* 导出列表，交叉链接验证 dylib 以实测 -dead_strip 净体积并审计外部符号
  llvm-nm --defined-only --extern-only "$OUT/$OBJ_NAME" "$OUT/az_pipeline_bridge.o" \
    | awk '{print $3}' | grep '^_az_' | sort -u > "$OUT/$EXPORTS_NAME"

  "$IOS_CLANG" -target arm64-apple-ios16.5 -B"$IOS_TOOLS" -isysroot "$SDK" \
    -dynamiclib -Wl,-dead_strip -Wl,-undefined,dynamic_lookup \
    -Wl,-exported_symbols_list,"$OUT/$EXPORTS_NAME" \
    -Wl,-install_name,@rpath/"$DYLIB_NAME" \
    "$OUT/$OBJ_NAME" "$OUT/az_pipeline_bridge.o" "$OUT/$ARCHIVE_NAME" \
    -lz -o "$OUT/$DYLIB_NAME"

  "$IOS_TOOLS/strip" -x "$OUT/$DYLIB_NAME"
  echo "IOS_BUILD_OK (strip_spirv=$AZ_STRIP_SPIRV): $OUT/$ARCHIVE_NAME ($(stat -c %s "$OUT/$ARCHIVE_NAME") B), $OUT/$DYLIB_NAME ($(stat -c %s "$OUT/$DYLIB_NAME") B)"
else
  echo "Usage: $0 [host|host-aironly|ios|ios-aironly]" >&2
  exit 2
fi
