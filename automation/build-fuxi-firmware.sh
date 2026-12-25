#!/bin/bash
set -euo pipefail

root=/mnt/e/ios2
ref=$root/reference
disk=$root/scratch/native
if [ "$(findmnt -n -o SOURCE -T "$disk")" != X: ]; then
    mount -t drvfs X: "$disk" -o metadata,case=dir || test "$(findmnt -n -o SOURCE -T "$disk")" = X:
fi
native=$disk/linux
uefi=$native/fuxi-fw
edk2=$uefi/Mu_Basecore
fwdeps=$ref/firmware-deps
unixnu=$ref/UniXNU-6ae4c252937ae1920ab68eaded10fc78447e0194
jobs=${JOBS:-12}
revision=${1:?pass a new firmware revision such as r05}
[[ $revision =~ ^r([0-9]{2}|[1-9][0-9]{2})$ ]]
artifact=$root/artifacts/fuxi-silicium-debug-$revision.fd
build_log=$root/evidence/fuxi-firmware-$revision.log
snapshot=$root/scratch/fuxi-$revision-fv
loader=${2:-}
trust=$root/artifacts/fuxi-silicium-debug-$revision.trust.json
test ! -e "$artifact"
test ! -e "$build_log"
test ! -e "$snapshot"
test ! -e "$trust"
mkdir -p "$uefi" "$native/tmp"
export TMPDIR=$native/tmp PYTHONDONTWRITEBYTECODE=1

fetch_tree() {
    local name=$1 dir=$2
    if [ ! -f "$dir/.hakios-unpacked" ]; then
        mkdir -p "$dir"
        tar -xzf "$fwdeps/$name.tar.gz" --strip-components=1 -C "$dir"
        touch "$dir/.hakios-unpacked"
    fi
}

pin=c5793bc2c60a2e2f5d9fbaad8717ed3f2736bfd2
test "$(git -C "$ref/uefi-fuxi" rev-parse HEAD)" = "$pin"
if [ ! -f "$uefi/.hakios-staged" ]; then
    git -C "$ref/uefi-fuxi" archive "$pin" | tar -C "$uefi" -xf -
    touch "$uefi/.hakios-staged"
fi
# The 12 GiB map is restricted to the captured Fuxi unit and stops before its upper reservations.
map_path=Platforms/Xiaomi/fuxiPkg/Library/MemoryMapLib/MemoryMapLib.c
map_source=$ref/uefi-fuxi/$map_path
map_output=$uefi/$map_path
if [ "${FUXI_DDR12:-0}" = 1 ]; then
    python3 "$root/scratch/stage-fuxi-ddr12-map.py" "$map_source" "$map_output"
else
    cmp -s "$map_source" "$map_output" || cp -- "$map_source" "$map_output"
fi
fetch_tree Mu_Basecore "$edk2"
fetch_tree Mu_Plus "$uefi/Common/Mu"
fetch_tree Mu_OEM_Sample "$uefi/Common/Mu_OEM_Sample"
fetch_tree Silicium-ACPI "$uefi/Silicium-ACPI"
fetch_tree OpenSSL "$uefi/Silicon/Silicium/OpensslPkg/Library/OpensslLib/openssl"
fetch_tree DarwinBoot "$native/DarwinBoot"
fetch_tree brotli "$edk2/BaseTools/Source/C/BrotliCompress/brotli"
fetch_tree brotli "$edk2/MdeModulePkg/Library/BrotliCustomDecompressLib/brotli"
fetch_tree libfdt "$edk2/MdePkg/Library/BaseFdtLib/libfdt"
fetch_tree mipisyst "$edk2/MdePkg/Library/MipiSysTLib/mipisyst"
fetch_tree libspdm "$edk2/SecurityPkg/DeviceSecurity/SpdmLib/libspdm"
fetch_tree oniguruma "$edk2/MdeModulePkg/Universal/RegularExpressionDxe/oniguruma"

gic=$uefi/Resources/MuPatches/Gic-Spurious.patch
if git -C "$edk2" apply --check "$gic"; then
    git -C "$edk2" apply "$gic"
else
    git -C "$edk2" apply --reverse --check "$gic"
fi

for volume_patch in "$root/hakios-xnu-kernel/devices/fuxi/firmware"/000*.patch; do
    # The pinned tree and staged WSL copy may use different line endings.
    if git -C "$uefi" apply --ignore-space-change --check "$volume_patch" 2>/dev/null; then
        git -C "$uefi" apply --ignore-space-change "$volume_patch"
    else
        git -C "$uefi" apply --ignore-space-change --reverse --check "$volume_patch"
    fi
    sha256sum "$volume_patch"
done

usb_options=()
if [ "${FUXI_USB_LOG:-0}" = 1 ]; then
    test -n "$loader"
    usb_ref=$ref/fuxi-usb-ref-32b3b57e
    usb_src=$root/hakios-xnu-kernel/devices/fuxi/firmware/usb-log
    samsung=Silicon/Samsung/SamsungPkg
    board=Platforms/Xiaomi/fuxiPkg
    cp "$usb_ref/$samsung/Include/Device/Dwc3.h" "$uefi/$samsung/Include/Device/"
    cp "$usb_ref/$samsung/Include/Library/PlatformUsbfnLib.h" "$uefi/$samsung/Include/Library/"
    cp "$usb_ref/$samsung/Drivers/UsbfnDwc3Dxe/"* "$uefi/$samsung/Drivers/UsbfnDwc3Dxe/"
    mkdir -p "$uefi/$board/Library/FuxiUsbfnLib" "$uefi/$board/Drivers/FuxiUsbLogDxe"
    cp "$usb_ref/$board/Library/FuxiUsbfnLib/"* "$uefi/$board/Library/FuxiUsbfnLib/"
    cp "$usb_src/FuxiUsbLogDxe.c" "$usb_src/FuxiUsbLogDxe.inf" "$usb_src/FuxiUsbLogWire.h" \
        "$uefi/$board/Drivers/FuxiUsbLogDxe/"
    git -C "$uefi" apply --recount --ignore-space-change "$usb_src/driver.patch"
    if git -C "$uefi" apply --recount --ignore-space-change --check "$usb_src/firmware.patch" 2>/dev/null; then
        git -C "$uefi" apply --recount --ignore-space-change "$usb_src/firmware.patch"
    else
        git -C "$uefi" apply --recount --ignore-space-change --reverse --check "$usb_src/firmware.patch"
    fi
    usb_options=(-D FUXI_USB_LOG=1)
fi

export WORKSPACE=$uefi EDK_TOOLS_PATH=$edk2/BaseTools CONF_PATH=$native/fuxi-edk2-conf
export PACKAGES_PATH=$uefi:$uefi/Platforms/Xiaomi:$unixnu/package:$native/DarwinBoot:$edk2:$uefi/Common/Mu:$uefi/Common/Mu_OEM_Sample:$uefi/Silicon/Qualcomm:$uefi/Silicon/Silicium:$uefi/Silicium-ACPI:$uefi/Silicium-ACPI/Platforms/Xiaomi:$uefi/Silicium-ACPI/Silicon/Qualcomm
if [ "${FUXI_USB_LOG:-0}" = 1 ]; then
    PACKAGES_PATH=$PACKAGES_PATH:$uefi/Silicon/Samsung
fi
export PYTHON_COMMAND=python3 CLANG_BIN=/usr/bin/
export SOURCE_DATE_EPOCH=$(git -C "$ref/uefi-fuxi" log -1 --format=%ct "$pin")
export PATH="$EDK_TOOLS_PATH/BinWrappers/PosixLike:$EDK_TOOLS_PATH/Source/C/bin:$native/host-tools/usr/bin:$PATH"
mkdir -p "$CONF_PATH"
for x in target tools_def build_rule; do
    test -f "$CONF_PATH/$x.txt" || cp "$EDK_TOOLS_PATH/Conf/$x.template" "$CONF_PATH/$x.txt"
done
if [ ! -x "$EDK_TOOLS_PATH/Source/C/bin/GenFw" ]; then
    make -C "$EDK_TOOLS_PATH/Source/C" -j"$jobs" >"$root/evidence/fuxi-basetools.log" 2>&1
fi
cd "$uefi"
trust_options=()
if [ -n "$loader" ]; then
    pesign=$native/pesign
    test -x "$pesign/usr/bin/pesign"
    # The pinned platform's existing db is preserved; append only this build's loader digest.
    option=$(LD_LIBRARY_PATH="$pesign/usr/lib/x86_64-linux-gnu${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" \
        python3 "$root/hakios-xnu-kernel/devices/fuxi/trust.py" \
        --keys Silicon/Silicium/SiliciumPkg/SecureBoot-Keys.inc \
        --loader "$loader" --pesign "$pesign/usr/bin/pesign" --report "$trust")
    trust_options=(--pcd "$option")
fi
build -p Platforms/Xiaomi/fuxiPkg/fuxi.dsc -a AARCH64 -b DEBUG -t CLANGPDB -n "$jobs" \
    -D FD_BASE=0xa7100000 -D FD_SIZE=0x300000 -D FD_BLOCKS=768 -D DEVICE_MODEL=fuxi \
    -D ENABLE_SECUREBOOT=1 -D MEMORY_PROTECTION=TRUE -D SHIP_MODE=FALSE -D BUILDID_STRING=hakios-fuxi \
    "${usb_options[@]}" "${trust_options[@]}" >"$build_log" 2>&1
fd=Build/fuxiPkg/DEBUG_CLANGPDB/FV/SILICIUM_UEFI.fd
test "$(stat -c %s "$fd")" = 3145728
if [ -n "$loader" ]; then
    autogen=Build/fuxiPkg/DEBUG_CLANGPDB/AARCH64/MdeModulePkg/Universal/BdsDxe/BdsDxe/DEBUG/AutoGen.c
    python3 - "$trust" "$fd" "$autogen" <<'PY'
import hashlib
import json
from pathlib import Path
import re
import sys
report, fd, autogen = map(Path, sys.argv[1:])
data = json.loads(report.read_text())
match = re.search(r"(?m)\b_gPcd_FixedAtBuild_PcdDefaultDb\[(\d+)\]\s*=\s*\{([^}]+)\};", autogen.read_text())
if not match:
    raise SystemExit("BaseTools did not generate the default db")
compiled = bytes(int(token.strip(), 0) for token in match[2].strip().rstrip(",").split(","))
if (int(match[1]) != len(compiled) or len(compiled) != data["db_bytes"] or
        hashlib.sha256(compiled).hexdigest() != data["db_sha256"]):
    raise SystemExit("The compiled default db does not match the binary trust input")
data["fd_sha256"] = hashlib.sha256(fd.read_bytes()).hexdigest()
report.write_text(json.dumps(data, indent=2) + "\n", encoding="ascii")
print(f"Verified {len(compiled)} compiled db bytes before publishing the firmware.")
PY
fi
mkdir "$snapshot"
cp "$fd" "${fd%/*}/FVMAIN_COMPACT.Fv.map" "$snapshot/"
cp Build/fuxiPkg/DEBUG_CLANGPDB/AARCH64/MdeModulePkg/Core/Dxe/DxeMain/OUTPUT/DxeCore.map "$snapshot/"
cp "$fd" "$artifact"
sha256sum "$artifact"
