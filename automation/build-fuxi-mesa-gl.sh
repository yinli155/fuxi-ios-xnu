#!/bin/bash
set -euo pipefail

root=/mnt/e/ios2
disk=$root/scratch/native
if [ "$(findmnt -n -o SOURCE -T "$disk")" != X: ]; then
    mount -t drvfs X: "$disk" -o metadata,case=dir || test "$(findmnt -n -o SOURCE -T "$disk")" = X:
fi
test "$(findmnt -n -o SOURCE -T "$disk")" = X:
native=$disk/linux
working=$native/build-core
export TMPDIR=$native/tmp
export THEOS=$native/deps/theos-real
SDK=$THEOS/sdks/iPhoneOS16.5.sdk
mkdir -p "$THEOS/sdks"
ln -sfn "$native/deps/theos/toolchain" "$THEOS/toolchain"
if [ ! -L "$SDK/usr/lib/libSystem.tbd" ]; then
    rm -rf "$SDK"
    cp -a "$root/reference/theos-sdks/iPhoneOS16.5.sdk" "$SDK"
    python3 - "$root/reference/theos-sdks" "$THEOS/sdks" <<'PY'
import os, subprocess, sys
repo, out = sys.argv[1], sys.argv[2]
tree = subprocess.check_output(
    ["git", "-c", f"safe.directory={repo}", "-C", repo, "ls-tree", "-r", "HEAD", "iPhoneOS16.5.sdk"],
    text=True,
)
for line in tree.splitlines():
    meta, rel = line.split("\t", 1)
    if meta.startswith("120000 "):
        dst = os.path.join(out, rel)
        if os.path.isfile(dst) and not os.path.islink(dst):
            target = open(dst, "r", encoding="utf-8").read().strip()
            os.unlink(dst)
            os.symlink(target, dst)
PY
    find "$SDK" -type f -name '*.tbd' -exec sed -i 's/\r$//' {} +
fi
export PATH="$native/host-tools/usr/bin:$working/xnu-deps/host/bin:$PATH"
export LD_LIBRARY_PATH="$native/host-tools/usr/lib/x86_64-linux-gnu${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"

# Create lld-backed wrappers for iOS userland linking (handles TAPI v4 .tbd stubs cleanly)
WBIN=$native/tmp/ios-lld-bin
mkdir -p "$WBIN"
cat > "$WBIN/ios-clang" <<'WRAP'
#!/bin/bash
link=1
for a in "$@"; do
    case "$a" in -c|-S|-E|-M|-MM) link=0 ;; esac
done
args=()
for a in "$@"; do
    case "$a" in
        -Werror|-Werror=*|-Weverything|-pedantic-errors) ;;
        *) args+=("$a") ;;
    esac
done
if [ "$link" = 1 ]; then
    exec /usr/bin/clang -target arm64-apple-ios16.5 -fuse-ld=lld -Wl,-platform_version,ios,16.5,16.5 -w "${args[@]}"
else
    exec /usr/bin/clang -target arm64-apple-ios16.5 -w "${args[@]}"
fi
WRAP
cat > "$WBIN/ios-clang++" <<'WRAP'
#!/bin/bash
link=1
for a in "$@"; do
    case "$a" in -c|-S|-E|-M|-MM) link=0 ;; esac
done
args=()
for a in "$@"; do
    case "$a" in
        -Werror|-Werror=*|-Weverything|-pedantic-errors) ;;
        *) args+=("$a") ;;
    esac
done
if [ "$link" = 1 ]; then
    exec /usr/bin/clang++ -target arm64-apple-ios16.5 -fuse-ld=lld -Wl,-platform_version,ios,16.5,16.5 -w "${args[@]}"
else
    exec /usr/bin/clang++ -target arm64-apple-ios16.5 -w "${args[@]}"
fi
WRAP
chmod +x "$WBIN/ios-clang" "$WBIN/ios-clang++"

# Unpack & patch Mesa 25.0.7 identically to tools/mk-mesa.sh
B=$working/xnu-deps/build/mesa
VERSION=25.0.7
SHA256=592272df3cf01e85e7db300c449df5061092574d099da275d19e97ef0510f8a6
mkdir -p "$B/out"
cd "$B"
if [ ! -f mesa-$VERSION.tar.xz ]; then
    cp "$root/reference/mesa-$VERSION.tar.xz" mesa-$VERSION.tar.xz
fi
PATCHES=$(cat "$working"/tools/mesa/*.patch | sha256sum | cut -d' ' -f1)
if [ ! -d mesa-$VERSION ] || [ "$(cat mesa-$VERSION/.hakios-patches 2>/dev/null)" != "$PATCHES" ]; then
    echo "$SHA256  mesa-$VERSION.tar.xz" | sha256sum -c --quiet
    rm -rf mesa-$VERSION build-*
    tar xJf mesa-$VERSION.tar.xz
    for p in "$working"/tools/mesa/*.patch; do patch -s --no-backup-if-mismatch -d mesa-$VERSION -p1 < "$p"; done
    echo "$PATCHES" > mesa-$VERSION/.hakios-patches
fi
rm -rf mesa-$VERSION/src/hakios-drm mesa-$VERSION/src/compiler/air
cp -r "$working/tools/mesa/hakios-drm" mesa-$VERSION/src/hakios-drm
cp -r "$working/tools/mesa/air" mesa-$VERSION/src/compiler/air

cat > cross.ini <<INI
[binaries]
c = ['$WBIN/ios-clang', '-arch', 'arm64', '-isysroot', '$SDK']
cpp = ['$WBIN/ios-clang++', '-arch', 'arm64', '-isysroot', '$SDK', '-fuse-cxa-atexit']
objc = ['$WBIN/ios-clang', '-arch', 'arm64', '-isysroot', '$SDK']
ar = 'llvm-ar'
ranlib = 'llvm-ranlib'
strip = 'llvm-strip'
pkg-config = 'false'

[host_machine]
system = 'darwin'
subsystem = 'ios'
cpu_family = 'aarch64'
cpu = 'arm64'
endian = 'little'

[properties]
needs_exe_wrapper = true
INI

DRIVERS=softpipe,freedreno
BUILD=build-softpipe-freedreno
rm -rf "$BUILD"
meson setup "$BUILD" "mesa-$VERSION" --cross-file cross.ini --wrap-mode=nofallback \
    --prefix=/redwood --libdir=lib --buildtype=release -Db_ndebug=true \
    -Dplatforms= -Dgallium-drivers="$DRIVERS" -Dfreedreno-kmds=msm -Dvulkan-drivers= -Dglx=disabled -Degl=disabled -Dgbm=disabled \
    -Dosmesa=true -Dllvm=disabled -Dshared-glapi=enabled -Dgles1=disabled -Dgles2=enabled -Dopengl=true \
    -Dzstd=disabled -Dxmlconfig=disabled -Dexpat=disabled -Dshader-cache=disabled -Dvalgrind=disabled \
    -Dlibunwind=disabled -Dglvnd=disabled -Dvideo-codecs= -Dtools= -Dgallium-vdpau=disabled -Dgallium-va=disabled \
    -Dgallium-xa=disabled -Dlmsensors=disabled -Dbuild-tests=false > meson-setup.log
ninja -C "$BUILD" > ninja.log

llvm-strip -x -o out/libOSMesa.8.dylib "$BUILD/src/gallium/targets/osmesa/libOSMesa.8.dylib"
install_name_tool -id /redwood/lib/libOSMesa.8.dylib out/libOSMesa.8.dylib
nm -gU out/libOSMesa.8.dylib | awk '$3 ~ /^_gl/ { print substr($3, 2) }' > out/exported-gl.txt
cp "mesa-$VERSION/src/mapi/glapi/registry/gl.xml" out/gl.xml
cat "$working"/tools/mesa/*.patch "$working"/tools/mesa/hakios-drm/* | sha256sum > out/built-from
echo "Mesa $VERSION ($DRIVERS): $(stat -c %s out/libOSMesa.8.dylib) bytes, $(wc -l < out/exported-gl.txt) gl* exports"

# Build libhakios.gl.dylib, gl_test, and u2f_test against libOSMesa.8.dylib
DYN="$WBIN/ios-clang -arch arm64 -isysroot $SDK -O1"
cd "$working/userland"
mkdir -p obj
M=$B/out
./mkeagl.py src/eagl_slots.txt "$M/gl.xml" "$M/exported-gl.txt" src/eagl.c > obj/eagl_gen.h
$DYN -dynamiclib -install_name /redwood/lib/libhakios.gl.dylib -Iobj -framework CoreFoundation \
    -framework IOKit -framework IOSurface -lobjc "$M/libOSMesa.8.dylib" -o obj/libhakios.gl.dylib \
    src/eagl.c src/gl_osmesa.c
$DYN -framework CoreFoundation -framework IOKit "$M/libOSMesa.8.dylib" -o obj/gl_test src/gl_test.c
$DYN "$M/libOSMesa.8.dylib" -o obj/u2f_test src/u2f_test.c

out=$root/artifacts/fuxi-gl
mkdir -p "$out"
cp "$M/libOSMesa.8.dylib" obj/libhakios.gl.dylib obj/gl_test obj/u2f_test "$out/"
ls -lh "$out/"
sha256sum "$out/libOSMesa.8.dylib" "$out/libhakios.gl.dylib" "$out/gl_test" "$out/u2f_test"
