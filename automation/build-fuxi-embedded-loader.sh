#!/bin/bash
set -euo pipefail

root=/mnt/e/ios2
repo=$root/hakios-xnu-kernel
art=$root/artifacts
kernel=${FUXI_KERNEL_IMAGE_NAME:-hakios-kernel-fuxi}
[[ "$kernel" =~ ^hakios-kernel-fuxi(-r([0-9]{2}|[1-9][0-9]{2}))?$ ]]
rev=${1:?new revision, e.g. r08}
[[ "$rev" =~ ^r([0-9]{2}|[1-9][0-9]{2})$ ]]
resident_rev=${FUXI_RESIDENT_SOURCE_REV:-$rev}
[[ "$resident_rev" =~ ^r[0-9]{2,3}$ ]]
tmp_root=${FUXI_TMP_ROOT:-$root/scratch}
case "$tmp_root" in
    "$root/scratch"|"$root/scratch/"*) ;;
    *) exit 2 ;;
esac
case "$tmp_root" in
    "$root/scratch/native/"*)
        disk=$root/scratch/native
        if [ "$(findmnt -n -o SOURCE -T "$disk")" != X: ]; then
            mount -t drvfs X: "$disk" -o metadata,case=dir || test "$(findmnt -n -o SOURCE -T "$disk")" = X:
        fi
        ;;
esac
mkdir -p "$tmp_root"
efi=$art/loader-fuxi-$rev.efi
payload=$tmp_root/fuxi-open-$rev.embedded.xnup
test ! -e "$efi"
test ! -e "$payload"
usb_tag_file=$art/fuxi-usb-log-$rev.txt
if [ "${FUXI_USB_LOG:-0}" = 1 ]; then
    test ! -e "$usb_tag_file"
    FUXI_USB_LOG_ID=HKFUXI-$(tr -d '-' </proc/sys/kernel/random/uuid)
    export FUXI_USB_LOG_ID
fi
export PYTHONDONTWRITEBYTECODE=1 TMPDIR=$tmp_root
ramdisk=$art/hakios-hello
cmdline=cpus=1
extra=()
loader_target=loader-open
case "${FUXI_RAM_MODE:-hello}" in
    hello) ;;
    smp-probe)
        test "${FUXI_USB_LOG:-0}" = 1
        ramdisk=$art/fuxi-hello-$rev
        bash "$root/scratch/test-fuxi-hello-entry.sh" "$ramdisk"
        cmdline="cpus=2 hello_wait=30 loader_return_after=8"
        ;;
    apfs-probe|darwin|darwin-smp)
        test "${FUXI_USB_LOG:-0}" = 1
        ramdisk=$art/fuxi-bootstrap-$rev.apfs
        cmdline="cpus=1 rd=md0"
        extra=(--usb-root "$art/fuxi-resident-$resident_rev.apfs")
        if [ "$FUXI_RAM_MODE" = darwin-smp ]; then
            case "${FUXI_SMP_CORES:-2}" in 2|8) ;; *) exit 2 ;; esac
            cmdline="cpus=${FUXI_SMP_CORES:-2} rd=md0 fuxi_gop=1"
        fi
        if [[ "$FUXI_RAM_MODE" == darwin* ]]; then
            cmdline+=" loader_return_after=${FUXI_DARWIN_RETURN_AFTER:-60} epoch=${FUXI_DARWIN_EPOCH:?}"
            if [ "${FUXI_SYSTRACE:-0}" = 1 ]; then
                cmdline+=" systrace=1"
            fi
            disk=$root/scratch/native
            if [ "$(findmnt -n -o SOURCE -T "$disk")" != X: ]; then
                mount -t drvfs X: "$disk" -o metadata,case=dir || test "$(findmnt -n -o SOURCE -T "$disk")" = X:
            fi
            identity=$disk/linux/darwin-20f66/xnuloader/identity.h
            printf '%s  %s\n' dd9ce97930dfe40fae6f01d52085197c679fea09a117a9376df947b0a6d5b59f "$identity" |
                sha256sum -c -
            cp -- "$identity" "$repo/xnuloader/identity.h"
            loader_target=loader
        else
            cmdline+=" systrace=1"
        fi
        ;;
    *) exit 2 ;;
esac
case "${FUXI_TOUCH_PROBE:-0}" in
    0) ;;
    1|2) cmdline+=" fuxi_touch=$FUXI_TOUCH_PROBE" ;;
    *) exit 2 ;;
esac
case "${FUXI_FB_SAMPLE:-0}" in
    0) ;;
    1) cmdline+=" fuxi_fb_sample=1" ;;
    *) exit 2 ;;
esac
case "${FUXI_GPU_PROBE:-0}" in
    0) ;;
    1) cmdline+=" fuxi_gpu_probe=1" ;;
    *) exit 2 ;;
esac
case "${FUXI_UFS_PROBE:-0}" in
    0) ;;
    1|2) cmdline+=" fuxi_ufs_probe=$FUXI_UFS_PROBE" ;;
    *) exit 2 ;;
esac
case "${FUXI_UFS:-0}" in
    0) ;;
    1) cmdline+=" fuxi_ufs=1" ;;
    *) exit 2 ;;
esac
case "${FUXI_UFS_WRITE:-0}" in
    0) ;;
    1)
        test "${FUXI_UFS:-0}" = 1
        cmdline+=" ufs_write=1" ;;
    *) exit 2 ;;
esac
if [ -n "${FUXI_VAR_HFS:-}" ]; then
    cmdline+=" var_hfs=$FUXI_VAR_HFS"
fi
case "${FUXI_WIFI_PROBE:-0}" in
    0) ;;
    1|2|3) cmdline+=" fuxi_wifi_probe=$FUXI_WIFI_PROBE" ;;
    *) exit 2 ;;
esac
case "${FUXI_WIFI_POWER:-0}" in
    0) ;;
    1) cmdline+=" fuxi_wifi_power=1" ;;
    *) exit 2 ;;
esac
case "${FUXI_PCIE:-0}" in
    0) ;;
    [1-8]) cmdline+=" fuxi_pcie=$FUXI_PCIE" ;;
    *) exit 2 ;;
esac
case "${FUXI_BUTTONS:-0}" in
    0) ;;
    1) cmdline+=" buttons=1" ;;
    *) exit 2 ;;
esac
case "${FUXI_PMIC:-0}" in
    0) ;;
    1) cmdline+=" pmic=1" ;;
    2) cmdline+=" pmic=1 pmic_list=0" ;;
    *) exit 2 ;;
esac
case "${FUXI_ADSP:-0}" in
    0) ;;
    1) cmdline+=" adsp=1" ;;
    *) exit 2 ;;
esac
case "${FUXI_MODEM:-0}" in
    0) ;;
    1) cmdline+=" modem=1" ;;
    *) exit 2 ;;
esac
case "${FUXI_CAMERA:-0}" in
    0) ;;
    [1-5]) cmdline+=" cam=$FUXI_CAMERA" ;;
    *) exit 2 ;;
esac
case "${FUXI_TORCH:-0}" in
    0) ;;
    [1-3]) cmdline+=" torch=$FUXI_TORCH" ;;
    *) exit 2 ;;
esac
case "${FUXI_VDEC:-0}" in
    0) ;;
    1) cmdline+=" fuxi_vdec=1" ;;
    *) exit 2 ;;
esac
case "${FUXI_BATTMGR:-}" in
    '') ;;
    0|1|2) cmdline+=" battmgr=$FUXI_BATTMGR" ;;
    *) exit 2 ;;
esac
case "${FUXI_AUDIO:-}" in
    '') ;;
    0|1|2) cmdline+=" fuxi_audio=$FUXI_AUDIO" ;;
    *) exit 2 ;;
esac
case "${FUXI_GPU_STAGE:-0}" in
    0) ;;
    1|2|3) cmdline+=" fuxi_gpu=$FUXI_GPU_STAGE" ;;
    *) exit 2 ;;
esac
if [ -n "${FUXI_GPU_SPEED:-}" ]; then
    [[ "$FUXI_GPU_SPEED" =~ ^[1-8]$ ]]
    cmdline+=" fuxi_gpu_speed=$FUXI_GPU_SPEED"
fi
case "${FUXI_GPU_NOZAP:-0}" in
    0) ;;
    1) cmdline+=" fuxi_gpu_nozap=1" ;;
    *) exit 2 ;;
esac
case "${FUXI_GPU_LOG:-0}" in
    0) ;;
    1) cmdline+=" gpu_log=1" ;;
    *) exit 2 ;;
esac
case "${FUXI_CA_VBL:-0}" in
    0) ;;
    1) cmdline+=" ca_vbl=1" ;;
    *) exit 2 ;;
esac
case "${FUXI_PANEL_PROBE:-0}" in
    0) ;;
    1) cmdline+=" fuxi_panel_probe=1" ;;
    *) exit 2 ;;
esac
case "${FUXI_PANEL_BEAM:-0}" in
    0) ;;
    1) cmdline+=" fuxi_panel_beam=1" ;;
    *) exit 2 ;;
esac
case "${FUXI_PANEL_HZ:-0}" in
    0) ;;
    120)
        test "${FUXI_PANEL_BEAM:-0}" = 1
        cmdline+=" fuxi_panel_hz=120" ;;
    *) exit 2 ;;
esac
case "${FUXI_SCROLL_TRACE:-0}" in
    0) ;;
    1) cmdline+=" fuxi_scroll_trace=1" ;;
    *) exit 2 ;;
esac
case "${FUXI_MISR_REFERENCE:-0}" in
    0) ;;
    1) cmdline+=" fuxi_misr_ref=1" ;;
    *) exit 2 ;;
esac
case "${FUXI_LINK_STATUS:-0}" in
    0) ;;
    1) cmdline+=" fuxi_link_status=1" ;;
    *) exit 2 ;;
esac
if [ -n "${FUXI_SCROLL_RECORD_START:-}" ]; then
    [[ "$FUXI_SCROLL_RECORD_START" =~ ^(0|[1-9][0-9]{0,2})$ ]]
    (( FUXI_SCROLL_RECORD_START <= 105 ))
    record_seconds=${FUXI_SCROLL_RECORD_SECONDS:-7}
    [[ "$record_seconds" =~ ^([1-9]|10)$ ]]
    cmdline+=" rec_secs=$record_seconds rec_start=$FUXI_SCROLL_RECORD_START rec_mb=32 rec_step=8 rec_ring=1"
fi
case "${FUXI_UPSTREAM_TRACE:-0}" in
    0) ;;
    1) cmdline+=" fuxi_upstream_trace=1" ;;
    *) exit 2 ;;
esac
case "${FUXI_NET_NAMES:-0}" in
    0) ;;
    1) cmdline+=" net_names=1" ;;
    *) exit 2 ;;
esac
case "${FUXI_GL_SYSMEM:-0}:${FUXI_GL_NO_UBWC:-0}:${FUXI_GL_FLUSH:-0}" in
    0:0:0) ;;
    1:0:0) cmdline+=" glenv=FD_MESA_DEBUG=sysmem" ;;
    1:1:0) cmdline+=" glenv=FD_MESA_DEBUG=sysmem,noubwc" ;;
    1:0:1) cmdline+=" glenv=FD_MESA_DEBUG=sysmem,flush" ;;
    1:1:1) cmdline+=" glenv=FD_MESA_DEBUG=sysmem,noubwc,flush" ;;
    *) exit 2 ;;
esac
case "${FUXI_GL_NO_FETCH:-0}" in
    0) ;;
    1) cmdline+=" glfetch=0" ;;
    *) exit 2 ;;
esac
case "${FUXI_GL_COPY:-0}" in
    0) ;;
    1) cmdline+=" glcopy=1" ;;
    *) exit 2 ;;
esac
case "${FUXI_GL_WAIT:-0}" in
    0) ;;
    1) cmdline+=" glwait=1" ;;
    *) exit 2 ;;
esac
if [ "${FUXI_GL_PROF:-0}" != 0 ]; then
    [[ "$FUXI_GL_PROF" =~ ^[1-9][0-9]*$ ]] && (( FUXI_GL_PROF >= 100 && FUXI_GL_PROF <= 100000 ))
    cmdline+=" glprof=$FUXI_GL_PROF"
fi
case "${FUXI_FB_NO_FILTER:-0}" in
    0) ;;
    1) cmdline+=" fb_filter=0" ;;
    *) exit 2 ;;
esac
case "${FUXI_FB_QUEUE:-}" in
    '') ;;
    1|2) cmdline+=" fb_queue=$FUXI_FB_QUEUE" ;;
    *) exit 2 ;;
esac
case "${FUXI_FB_NATIVE:-0}" in
    0) ;;
    1) cmdline+=" fbwidth=0 fbheight=0" ;;
    *) exit 2 ;;
esac
case "${FUXI_METAL_APP:-0}" in
    0) ;;
    1) cmdline+=" metal=1 metal_m2v=1 metal_app=1" ;;
    *) exit 2 ;;
esac
if [ "${FUXI_UFS:-0}" != 1 ]; then
    case "$cmdline" in *ufs_write*) echo "ufs_write must not be set without FUXI_UFS=1" >&2; exit 2 ;; esac
fi
if [ -n "${FUXI_MSGBUF:-}" ]; then
    [[ "$FUXI_MSGBUF" =~ ^[0-9]+$ ]] && (( FUXI_MSGBUF >= 65536 && FUXI_MSGBUF <= 4194304 ))
    cmdline+=" msgbuf=$FUXI_MSGBUF"
fi
python3 "$repo/xnuloader/mkpayload.py" -o "$payload" \
    "kernel=$art/$kernel" "ramdisk=$ramdisk" \
    --cmdline "$cmdline" --kernel-version "2.3.4-hakios-darwin22.5-sm8550-$rev" "${extra[@]}"
FUXI_EMBEDDED_XNUP=$payload make -C "$repo" -j1 "$loader_target" DEVICE=fuxi
cp "$repo/xnuloader/loader-fuxi.efi" "$efi"
if [ "${FUXI_USB_LOG:-0}" = 1 ]; then
    printf '%s\n' "$FUXI_USB_LOG_ID" > "$usb_tag_file"
fi
llvm-readobj --file-headers --sections "$efi"
sha256sum "$efi" "$payload"
