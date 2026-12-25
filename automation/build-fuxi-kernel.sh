#!/bin/bash
set -euo pipefail

root=/mnt/e/ios2
kernel_name=${FUXI_KERNEL_IMAGE_NAME:-hakios-kernel-fuxi}
[[ "$kernel_name" =~ ^hakios-kernel-fuxi(-r[1-9][0-9]{1,2})?$ ]]
disk=$root/scratch/native
if [ "$(findmnt -n -o SOURCE -T "$disk")" != X: ]; then
    mount -t drvfs X: "$disk" -o metadata,case=dir || test "$(findmnt -n -o SOURCE -T "$disk")" = X:
fi
test "$(findmnt -n -o SOURCE -T "$disk")" = X:
native=$disk/linux
working=$native/build-core
mkdir -p "$working" "$native/tmp" "$native/deps/theos/sdks"
export TMPDIR=$native/tmp THEOS=$native/deps/theos JOBS="${JOBS:-8}"
export GIT_TERMINAL_PROMPT=0
export PATH="$native/host-tools/usr/bin:$PATH"
export autom4te_perllibdir="$native/host-tools/usr/share/autoconf"
export ACLOCAL_PATH="$native/host-tools/usr/share/aclocal"
export Automake_perllibdir="$native/host-tools/usr/share/automake-1.16"
ref=$root/reference
for t in automake aclocal; do
    test -x "$native/host-tools/usr/bin/$t-1.16"
    ln -sfn "$t-1.16" "$native/host-tools/usr/bin/$t"
done
test -x "$native/host-tools/usr/bin/gawk"
ln -sfn gawk "$native/host-tools/usr/bin/awk"
export LD_LIBRARY_PATH="$native/host-tools/usr/lib/x86_64-linux-gnu${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"

# Copy project sources without touching the prepared XNU checkout or the dependency cache.
(cd "$root/hakios-xnu-kernel" && tar --exclude=./uefi --exclude=./.git --exclude=__pycache__ -cf - .) |
    tar -C "$working" -xf -
cd "$working"

# This host already has the corresponding native tools. Reuse them in the local layout.
host=xnu-deps/host/bin
for t in unifdef tcsh; do
    path=$(command -v "$t")
    test -x "$path"
    ln -sfn "$path" "$host/$t"
done
ln -sfn "$(command -v python3)" "$host/python"
base=/opt/unixnu-linux/CommandLineTools/usr
test -x "$base/libexec/migcom"
ln -sfn "$base/libexec/migcom" "$host/migcom"
ln -sfn "$base/bin/mig" "$host/mig"

export XNU_URL=file://$ref/apple-xnu.git HFS_URL=file://$ref/apple-hfs.git
export GIT_CONFIG_COUNT=6
names=(AvailabilityVersions libdispatch libpthread mm_bootstrap_cmds tcsh unifdef)
urls=(https://github.com/apple-oss-distributions/AvailabilityVersions.git
      https://github.com/apple-oss-distributions/libdispatch.git
      https://github.com/apple-oss-distributions/libpthread.git
      https://github.com/markmentovai/bootstrap_cmds
      https://github.com/tcsh-org/tcsh.git
      https://github.com/fanf2/unifdef.git)
for i in "${!names[@]}"; do
    test -f "$ref/xnu-deps/${names[i]}.git/HEAD"
    export "GIT_CONFIG_KEY_$i=url.file://$ref/xnu-deps/${names[i]}.git.insteadOf"
    export "GIT_CONFIG_VALUE_$i=${urls[i]}"
done
if [ ! -d "$THEOS/sdks/iPhoneOS16.5.sdk/usr/include" ]; then
    ln -sfn "$ref/theos-sdks/iPhoneOS16.5.sdk" "$THEOS/sdks/iPhoneOS16.5.sdk"
fi
test -d "$THEOS/sdks/iPhoneOS16.5.sdk/usr/include"
if [ ! -d xnu-deps/MacOSX13.3.sdk/System/Library/Frameworks/Kernel.framework/Headers/DriverKit ]; then
    tar -C xnu-deps -xJf "$ref/MacOSX13.3.sdk.tar.xz" --wildcards '*MacOSX13.3.sdk/System/Library/Frameworks/Kernel.framework*'
fi
make fuxi_defconfig
export KERNEL_LOG="${KERNEL_LOG:-$root/evidence/fuxi-xnu-build.log}"
if [ -d xnu-src/xnu-8796.121.2 ]; then
    for overlay in iokit/Kernel/FuxiPanelTiming.h iokit/Kernel/GenericARMPE.cpp iokit/Kernel/MiniIOMobileFramebuffer.cpp iokit/Kernel/MiniIOSurface.cpp iokit/Kernel/MiniIOSurface.h osfmk/arm64/gic_v3_irq.c bsd/sys/hakios.input.h bsd/sys/hakios.audio.h osfmk/arm64/loader_return.c; do
        cmp -s "xnu/files/$overlay" "xnu-src/xnu-8796.121.2/$overlay" ||
            cp "xnu/files/$overlay" "xnu-src/xnu-8796.121.2/$overlay"
    done
    sysent=xnu-src/xnu-8796.121.2/BUILD/obj/DEVELOPMENT_ARM64_BCM2837/bsd/DEVELOPMENT/init_sysent.c
    if grep -q -F '\(sy_call_t' "$sysent" 2>/dev/null; then
        mv -- "$sysent" "$sysent.mawk-backup"
    fi
fi
# Rerun setup explicitly: the upstream Makefile only checks for ld64, which stage 1 creates.
xnu-deps/setup.sh
make kernel JOBS="$JOBS"
make SHELL=/bin/bash hello
cp -p hakios-kernel "$root/artifacts/$kernel_name"
cp -p userland/hello "$root/artifacts/hakios-hello"
sha256sum "$root/artifacts/$kernel_name" "$root/artifacts/hakios-hello"
