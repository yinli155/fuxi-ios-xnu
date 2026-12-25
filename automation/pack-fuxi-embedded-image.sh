#!/bin/bash
set -euo pipefail

root=/mnt/e/ios2
disk=$root/scratch/native
if [ "$(findmnt -n -o SOURCE -T "$disk")" != X: ]; then
    mount -t drvfs X: "$disk" -o metadata,case=dir || test "$(findmnt -n -o SOURCE -T "$disk")" = X:
fi
tmp_root=${FUXI_TMP_ROOT:-$disk/linux/tmp}
case "$tmp_root" in
    "$root/scratch"|"$root/scratch/"*) ;;
    *) exit 2 ;;
esac
mkdir -p "$tmp_root"
export PYTHONDONTWRITEBYTECODE=1 TMPDIR=$tmp_root
pesign=$disk/linux/pesign
export LD_LIBRARY_PATH="$pesign/usr/lib/x86_64-linux-gnu${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
rev=${1:?new revision, e.g. r08}
[[ "$rev" =~ ^r([0-9]{2}|[1-9][0-9]{2})$ ]]
resident_rev=${FUXI_RESIDENT_SOURCE_REV:-$rev}
[[ "$resident_rev" =~ ^r[0-9]{2,3}$ ]]
art=$root/artifacts
kernel=${FUXI_KERNEL_IMAGE_NAME:-hakios-kernel-fuxi}
[[ "$kernel" =~ ^hakios-kernel-fuxi(-r([0-9]{2}|[1-9][0-9]{2}))?$ ]]
image=$art/fuxi-open-$rev.img
fat=$tmp_root/fuxi-open-$rev.fat.img
fd=$art/fuxi-silicium-debug-$rev
log=$root/evidence/fuxi-$rev-image-check.log
test ! -e "$log"
test ! -e "$fat"
test ! -e "$fat.verified.efi"
bootstrap=(--hello "$art/hakios-hello")
verify=()
case "${FUXI_RAM_MODE:-hello}" in
    hello) ;;
    smp-probe) bootstrap=(--hello "$art/fuxi-hello-$rev" --smp-probe) ;;
    apfs-probe|darwin|darwin-smp)
        verify=(--usb-root "$art/fuxi-resident-$resident_rev.apfs")
        bootstrap=(--ramdisk "$art/fuxi-bootstrap-$rev.apfs" --root-mode "${FUXI_RAM_MODE%-smp}" "${verify[@]}")
        if [[ "$resident_rev" != "$rev" ]]; then bootstrap+=(--usb-root-source-revision "$resident_rev"); fi
        if [[ "$FUXI_RAM_MODE" == darwin* ]]; then
            bootstrap+=(--epoch "${FUXI_DARWIN_EPOCH:?}" --return-after "${FUXI_DARWIN_RETURN_AFTER:-60}")
        fi
        if [ "$FUXI_RAM_MODE" = darwin-smp ]; then
            bootstrap+=(--smp-probe --gop-snapshot)
            if [[ ${FUXI_SMP_CORES:-2} == 8 ]]; then bootstrap+=(--all-cores); fi
        fi
        ;;
    *) exit 2 ;;
esac
case "${FUXI_TOUCH_PROBE:-0}" in
    0) ;;
    1) bootstrap+=(--touch-probe) ;;
    2) bootstrap+=(--touch-input) ;;
    *) exit 2 ;;
esac
case "${FUXI_FB_SAMPLE:-0}" in
    0) ;;
    1) bootstrap+=(--fb-sample) ;;
    *) exit 2 ;;
esac
if [ "${FUXI_DDR12:-0}" = 1 ]; then bootstrap+=(--ddr12); fi
case "${FUXI_GPU_PROBE:-0}" in
    0) ;;
    1) bootstrap+=(--gpu-probe) ;;
    *) exit 2 ;;
esac
case "${FUXI_UFS_PROBE:-0}" in
    0) ;;
    1|2) bootstrap+=(--ufs-probe "$FUXI_UFS_PROBE") ;;
    *) exit 2 ;;
esac
case "${FUXI_UFS:-0}" in
    0) ;;
    1) bootstrap+=(--fuxi-ufs 1) ;;
    *) exit 2 ;;
esac
case "${FUXI_UFS_WRITE:-0}" in
    0) ;;
    1)
        test "${FUXI_UFS:-0}" = 1
        bootstrap+=(--ufs-write) ;;
    *) exit 2 ;;
esac
if [ -n "${FUXI_VAR_HFS:-}" ]; then
    bootstrap+=(--var-hfs "$FUXI_VAR_HFS")
fi
case "${FUXI_WIFI_PROBE:-0}" in
    0) ;;
    1|2|3) bootstrap+=(--wifi-probe "$FUXI_WIFI_PROBE") ;;
    *) exit 2 ;;
esac
case "${FUXI_WIFI_POWER:-0}" in
    0) ;;
    1) bootstrap+=(--wifi-power) ;;
    *) exit 2 ;;
esac
case "${FUXI_PCIE:-0}" in
    0) ;;
    [1-8]) bootstrap+=(--pcie "$FUXI_PCIE") ;;
    *) exit 2 ;;
esac
case "${FUXI_BUTTONS:-0}" in
    0) ;;
    1) bootstrap+=(--buttons) ;;
    *) exit 2 ;;
esac
case "${FUXI_PMIC:-0}" in
    0) ;;
    1|2) bootstrap+=(--pmic "$FUXI_PMIC") ;;
    *) exit 2 ;;
esac
case "${FUXI_ADSP:-0}" in
    0) ;;
    1) bootstrap+=(--adsp 1) ;;
    *) exit 2 ;;
esac
case "${FUXI_MODEM:-0}" in
    0) ;;
    1) bootstrap+=(--modem 1) ;;
    *) exit 2 ;;
esac
case "${FUXI_CAMERA:-0}" in
    0) ;;
    [1-5]) bootstrap+=(--cam "$FUXI_CAMERA") ;;
    *) exit 2 ;;
esac
case "${FUXI_TORCH:-0}" in
    0) ;;
    [1-3]) bootstrap+=(--torch "$FUXI_TORCH") ;;
    *) exit 2 ;;
esac
case "${FUXI_VDEC:-0}" in
    0) ;;
    1) bootstrap+=(--vdec 1) ;;
    *) exit 2 ;;
esac
case "${FUXI_BATTMGR:-}" in
    '') ;;
    0|1|2) bootstrap+=(--battmgr "$FUXI_BATTMGR") ;;
    *) exit 2 ;;
esac
case "${FUXI_AUDIO:-}" in
    '') ;;
    0|1|2) bootstrap+=(--fuxi-audio "$FUXI_AUDIO") ;;
    *) exit 2 ;;
esac
case "${FUXI_GPU_STAGE:-0}" in
    0) ;;
    1|2|3) bootstrap+=(--fuxi-gpu "$FUXI_GPU_STAGE") ;;
    *) exit 2 ;;
esac
if [ -n "${FUXI_GPU_SPEED:-}" ]; then
    [[ "$FUXI_GPU_SPEED" =~ ^[1-8]$ ]]
    bootstrap+=(--fuxi-gpu-speed "$FUXI_GPU_SPEED")
fi
case "${FUXI_GPU_NOZAP:-0}" in
    0) ;;
    1) bootstrap+=(--fuxi-gpu-nozap) ;;
    *) exit 2 ;;
esac
case "${FUXI_GPU_LOG:-0}" in
    0) ;;
    1) bootstrap+=(--gpu-log) ;;
    *) exit 2 ;;
esac
case "${FUXI_CA_VBL:-0}" in
    0) ;;
    1) bootstrap+=(--ca-vbl) ;;
    *) exit 2 ;;
esac
case "${FUXI_PANEL_PROBE:-0}" in
    0) ;;
    1) bootstrap+=(--panel-probe) ;;
    *) exit 2 ;;
esac
case "${FUXI_PANEL_BEAM:-0}" in
    0) ;;
    1) bootstrap+=(--panel-beam) ;;
    *) exit 2 ;;
esac
case "${FUXI_PANEL_HZ:-0}" in
    0) ;;
    120) bootstrap+=(--panel-120) ;;
    *) exit 2 ;;
esac
case "${FUXI_SCROLL_TRACE:-0}" in
    0) ;;
    1) bootstrap+=(--scroll-trace) ;;
    *) exit 2 ;;
esac
case "${FUXI_MISR_REFERENCE:-0}" in
    0) ;;
    1) bootstrap+=(--misr-reference) ;;
    *) exit 2 ;;
esac
case "${FUXI_LINK_STATUS:-0}" in
    0) ;;
    1) bootstrap+=(--link-status) ;;
    *) exit 2 ;;
esac
if [ -n "${FUXI_SCROLL_RECORD_START:-}" ]; then
    bootstrap+=(--scroll-record-start "$FUXI_SCROLL_RECORD_START"
                --scroll-record-seconds "${FUXI_SCROLL_RECORD_SECONDS:-7}")
fi
case "${FUXI_UPSTREAM_TRACE:-0}" in
    0) ;;
    1) bootstrap+=(--upstream-trace) ;;
    *) exit 2 ;;
esac
case "${FUXI_NET_NAMES:-0}" in
    0) ;;
    1) bootstrap+=(--net-names) ;;
    *) exit 2 ;;
esac
case "${FUXI_GL_SYSMEM:-0}:${FUXI_GL_NO_UBWC:-0}:${FUXI_GL_FLUSH:-0}" in
    0:0:0) ;;
    1:0:0) bootstrap+=(--gl-sysmem) ;;
    1:1:0) bootstrap+=(--gl-sysmem --gl-no-ubwc) ;;
    1:0:1) bootstrap+=(--gl-sysmem --gl-flush) ;;
    1:1:1) bootstrap+=(--gl-sysmem --gl-no-ubwc --gl-flush) ;;
    *) exit 2 ;;
esac
case "${FUXI_GL_COPY:-0}" in
    0) ;;
    1) bootstrap+=(--gl-copy) ;;
    *) exit 2 ;;
esac
case "${FUXI_GL_NO_FETCH:-0}" in
    0) ;;
    1) bootstrap+=(--gl-no-fetch) ;;
    *) exit 2 ;;
esac
case "${FUXI_GL_WAIT:-0}" in
    0) ;;
    1) bootstrap+=(--gl-wait) ;;
    *) exit 2 ;;
esac
if [ "${FUXI_GL_PROF:-0}" != 0 ]; then
    [[ "$FUXI_GL_PROF" =~ ^[1-9][0-9]*$ ]] && (( FUXI_GL_PROF >= 100 && FUXI_GL_PROF <= 100000 ))
    bootstrap+=(--gl-prof "$FUXI_GL_PROF")
fi
case "${FUXI_FB_NO_FILTER:-0}" in
    0) ;;
    1) bootstrap+=(--fb-no-filter) ;;
    *) exit 2 ;;
esac
case "${FUXI_FB_QUEUE:-}" in
    '') ;;
    1|2) bootstrap+=(--fb-queue "$FUXI_FB_QUEUE") ;;
    *) exit 2 ;;
esac
case "${FUXI_FB_NATIVE:-0}" in
    0) ;;
    1) bootstrap+=(--fb-native) ;;
    *) exit 2 ;;
esac
case "${FUXI_METAL_APP:-0}" in
    0) ;;
    1) bootstrap+=(--metal-app) ;;
    *) exit 2 ;;
esac
if [ -n "${FUXI_MSGBUF:-}" ]; then
    [[ "$FUXI_MSGBUF" =~ ^[0-9]+$ ]] && (( FUXI_MSGBUF >= 65536 && FUXI_MSGBUF <= 4194304 ))
    bootstrap+=(--msgbuf-bytes "$FUXI_MSGBUF")
fi
python3 "$root/hakios-xnu-kernel/devices/fuxi/pack.py" \
    --uefi "$root/reference/uefi-fuxi" --unixnu "$root/reference/UniXNU-6ae4c252937ae1920ab68eaded10fc78447e0194" \
    --firmware "$fd.fd" --trust "$fd.trust.json" \
    --loader "$art/loader-fuxi-$rev.efi" --kernel "$art/$kernel" \
    "${bootstrap[@]}" --temp-dir "$tmp_root" --kernel-version "2.3.4-hakios-darwin22.5-sm8550-$rev" \
    --output "$image"
python3 "$root/scratch/verify-fuxi-image.py" "$image" --fat "$fat" \
    --pesign "$pesign/usr/bin/pesign" "${verify[@]}" | tee "$log"
