#!/bin/bash
set -euo pipefail

root=/mnt/e/ios2
disk=$root/scratch/native
if [ "$(findmnt -n -o SOURCE -T "$disk")" != X: ]; then
    mount -t drvfs X: "$disk" -o metadata,case=dir || test "$(findmnt -n -o SOURCE -T "$disk")" = X:
fi
inputs=$root/reference/qemu-fuxi-inputs
work=$disk/linux/qemu-fuxi-builder
mkdir -p "$work/source" "$work/sysroot" "$work/build" "$work/tmp"
export TMPDIR="$work/tmp" PYTHONDONTWRITEBYTECODE=1 LC_ALL=C

if [ ! -f "$work/source/.hakios-unpacked" ]; then
    archive="$inputs/qemu_8.2.2+ds.orig.tar.xz"
    printf '%s  %s\n' '5e692dd20950a819ff6550cd3974e00319a93f47c0a15f808c58df1a9e4d2478' "$archive" | sha256sum -c
    tar -xJf "$archive" --strip-components=1 -C "$work/source"
    touch "$work/source/.hakios-unpacked"
fi
if [ ! -f "$work/sysroot/.hakios-unpacked" ]; then
    for pkg in "$inputs"/debs/*.deb "$root"/scratch/libpixman-1-0_*.deb; do
        dpkg-deb -x "$pkg" "$work/sysroot"
    done
    touch "$work/sysroot/.hakios-unpacked"
fi
if [ ! -f "$work/sysroot/.hakios-python-unpacked" ]; then
    for pkg in "$inputs"/py-debs/*.deb; do
        dpkg-deb -x "$pkg" "$work/sysroot"
    done
    touch "$work/sysroot/.hakios-python-unpacked"
fi

src=$work/source
patch=$root/scratch/qemu-fuxi-gic-fixture.patch
if git -C "$src" apply --recount --check "$patch" 2>/dev/null; then
    git -C "$src" apply --recount "$patch"
else
    for file in hw/arm/virt.c meson.build; do
        if git -C "$src" apply --recount --include "$file" --check "$patch" 2>/dev/null; then
            git -C "$src" apply --recount --include "$file" "$patch"
        fi
    done
    if ! git -C "$src" apply --recount --reverse --check "$patch" 2>/dev/null; then
        # The USB-absent fixture extends context inside the first fixture patch.
        git -C "$src" apply --reverse --check "$root/scratch/qemu-fuxi-usb-absent.patch"
    fi
fi
sha256sum "$patch"
usb_patch=$root/scratch/qemu-fuxi-usb-absent.patch
if git -C "$src" apply --check "$usb_patch" 2>/dev/null; then
    git -C "$src" apply "$usb_patch"
else
    git -C "$src" apply --reverse --check "$usb_patch"
fi
smp_patch=$root/scratch/qemu-fuxi-smp.patch
if git -C "$src" apply --recount --check "$smp_patch" 2>/dev/null; then
    git -C "$src" apply --recount "$smp_patch"
else
    git -C "$src" apply --recount --reverse --check "$smp_patch"
fi
sha256sum "$smp_patch"
tsens_patch=$root/scratch/qemu-fuxi-tsens.patch
if git -C "$src" apply --recount --check "$tsens_patch" 2>/dev/null; then
    git -C "$src" apply --recount "$tsens_patch"
else
    git -C "$src" apply --recount --reverse --check "$tsens_patch"
fi
sha256sum "$tsens_patch"

sys=$work/sysroot
lib="$sys/usr/lib/x86_64-linux-gnu"
for so in libglib-2.0.so.0 libfdt.so.1; do
    ln -sfn "/usr/lib/x86_64-linux-gnu/$so" "$lib/$so"
done
export PATH="$sys/usr/bin:$PATH"
export PKG_CONFIG_PATH="$lib/pkgconfig" PKG_CONFIG_SYSROOT_DIR="$sys"
export LD_LIBRARY_PATH="$lib"
export PYTHONPATH="$sys/usr/lib/python3/dist-packages"
pkg-config --modversion glib-2.0 pixman-1
cd "$work/build"
if [ ! -f build.ninja ]; then
    "$src/configure" --target-list=aarch64-softmmu --without-default-features \
        --disable-download --disable-docs --disable-guest-agent --disable-tools \
        --disable-werror --disable-kvm --disable-install-blobs \
        --enable-tcg --enable-fdt=system --enable-pixman \
        --with-pkgversion=hakios-fuxi-gic-fixture \
        --extra-cflags="-I$sys/usr/include" --extra-ldflags="-L$lib"
fi
ninja -j "${JOBS:-10}" qemu-system-aarch64
./qemu-system-aarch64 --version
sha256sum qemu-system-aarch64
