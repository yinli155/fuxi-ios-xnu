#!/bin/bash
# Stage the pinned upstream Darwin reference build on this workspace's NTFS VHDX.
set -euo pipefail
if [[ $# -ne 1 || ( "$1" != --check && "$1" != --prepare && "$1" != --repack-root ) ]]; then
    printf 'Usage: %s --check|--prepare|--repack-root\n' "$0" >&2
    exit 2
fi

root=/mnt/e/ios2
disk=$root/scratch/native
if [ "$(findmnt -n -o SOURCE -T "$disk")" != X: ]; then
    mount -t drvfs X: "$disk" -o metadata,case=dir || test "$(findmnt -n -o SOURCE -T "$disk")" = X:
fi
test "$(findmnt -n -o SOURCE -T "$disk")" = X:
native=$disk/linux
tools=$native/darwin-tools
stage=$native/darwin-20f66
pin=63fc2b4633bac3af8e57dadab9f5a8d4cb940438
ref=$root/reference
repo=$root/hakios-xnu-kernel
ipsw=$ref/iPhone10,3,iPhone10,6_16.5_20F66_Restore.ipsw
export TMPDIR=$native/tmp LC_ALL=C.UTF-8 PYTHONDONTWRITEBYTECODE=1
mkdir -p "$TMPDIR" "$tools/bin" "$stage"
exec 9>"$stage/.prepare.lock"
flock -n 9 || { printf 'Darwin preparation is already running\n' >&2; exit 1; }
export PATH="$tools/bin:$tools/usr/bin:$PATH"

if [ ! -x "$tools/usr/lib/7zip/7z" ]; then
    dpkg-deb -x "$ref/7zip_23.01+dfsg-11_amd64.deb" "$tools"
fi
if [ ! -x "$tools/usr/bin/lz4" ]; then
    dpkg-deb -x "$ref/lz4_1.9.4-1build1.1_amd64.deb" "$tools"
fi
# The Ubuntu 7z executable needs its full path to locate the codec module on WSL1.
export DARWIN_7Z="$tools/usr/lib/7zip/7z"
7z() { "$DARWIN_7Z" "$@"; }
export -f 7z
7z i | grep -F 'APFS'
lz4 -V
if [ ! -x "$tools/bin/lzfse" ]; then
    lzfse=$ref/lzfse-1.0
    test "$(git -c safe.directory="$lzfse" -C "$lzfse" rev-parse HEAD)" = 88e2d2788b4021d0b2eb9fe2d97352ae9190f128
    make -C "$lzfse" -j4
    install -m 755 "$lzfse/build/bin/lzfse" "$tools/bin/lzfse"
fi
test -x "$tools/bin/lzfse"
if [ ! -f "$stage/.source-$pin" ]; then
    git -c safe.directory="$repo" -C "$repo" archive "$pin" | tar -xf - -C "$stage"
    touch "$stage/.source-$pin"
fi
cd "$stage"
test -s prebuilt/hakios-kernel
test -s prebuilt/userland/stage0
awk '$2 ~ /^prebuilt\// { print }' prebuilt/SHA256SUMS | sha256sum --strict -c -
printf 'Prepared upstream %s at %s\n' "$pin" "$stage"
if [ "$1" = --check ]; then
    exit 0
fi
repack_root() (
    cd userland
    test -f root/LaunchDaemons/com.hakios.demo.plist
    mkdir -p launchd-mode
    # WSL1 DrvFs can report 0777 even after chmod. Set the guest modes explicitly.
    {
        printf '040755\t0\t0\tLaunchDaemons\n'
        for plist in root/LaunchDaemons/*.plist; do
            test -f "$plist" && test ! -L "$plist" || exit 1
            printf '100644\t0\t0\t%s\n' "${plist#root/}"
        done
    } > launchd-mode/manifest
    HAKIOS_APFS_THREADS=1 python3 ../tools/apfs/mkapfs.py -z --plain fw \
        -o launchd-mode/root.apfs redwood=root,manifest=launchd-mode/manifest
    mv -f -- launchd-mode/root.apfs root.apfs
)
if [ "$1" = --repack-root ]; then
    test -s userland/system.apfs
    repack_root
    sha256sum userland/root.apfs
    exit 0
fi
if [ ! -f "$ipsw" ]; then
    printf 'Verified IPSW not yet present: %s\n' "$ipsw" >&2
    exit 1
fi
printf '%s  %s\n' c1091c401f67e3aa7cdfeb2cc19e6c79be3c957aae4e097a019e9ccea07d52f2 "$ipsw" | sha256sum -c -
sysimage/unpack.sh "$ipsw"
cp "$repo/tools/apfs/mkapfs.py" tools/apfs/mkapfs.py
HAKIOS_APFS_THREADS=1 PREBUILT=1 REST=1 INJECT= SHARE=1 bash -o pipefail userland/build.sh
repack_root
xnuloader/mkidentity.sh sysimage/DeviceTree.d22ap.im4p
make -j1 loader DEVICE=qemu
sha256sum prebuilt/hakios-kernel userland/root.apfs userland/system.apfs xnuloader/loader.efi
