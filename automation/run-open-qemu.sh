#!/bin/bash
set -euo pipefail

root=/mnt/e/ios2
disk=$root/scratch/native
if [ "$(findmnt -n -o SOURCE -T "$disk")" != X: ]; then
    mount -t drvfs X: "$disk" -o metadata,case=dir || test "$(findmnt -n -o SOURCE -T "$disk")" = X:
fi
q=$disk/linux/qemu
export LD_LIBRARY_PATH="$q/usr/lib/x86_64-linux-gnu:$q/lib/x86_64-linux-gnu"
export TMPDIR=$disk/linux/tmp

out=${1:?output directory}
efi=${2:?loader}
payload=${3:?XNUP payload}
mode=${4:-esp}
if (( $# >= 4 )); then shift 4; else shift 3; fi
mkdir -p "$out/esp/EFI/BOOT" "$out/esp/EFI/hakios"
cp "$efi" "$out/esp/EFI/BOOT/BOOTAA64.EFI"

esp=()
case "$mode" in
esp) cp "$payload" "$out/esp/EFI/hakios/payload.bin" ;;
memory) esp=(-device "loader,file=$payload,addr=0xF0000000,force-raw=on") ;;
*) echo "invalid payload mode: $mode" >&2; exit 1 ;;
esac
cp "$q/usr/share/AAVMF/AAVMF_VARS.fd" "$out/vars.fd"
timeout "${QEMU_SECONDS:-120}" "$q/usr/bin/qemu-system-aarch64" -L "$q/usr/share/qemu" \
    -M virt,gic-version=3 -cpu cortex-a76 -m "${QEMU_RAM:-6G}" -smp 1 -accel tcg,tb-size=384 -nic none \
    -drive "if=pflash,format=raw,readonly=on,file=$q/usr/share/AAVMF/AAVMF_CODE.fd" \
    -drive "if=pflash,format=raw,file=$out/vars.fd" \
    -drive "file=fat:$out/esp,format=raw,if=virtio,readonly=on" "${esp[@]}" \
    -display none -serial stdio -monitor none -no-reboot "$@"
