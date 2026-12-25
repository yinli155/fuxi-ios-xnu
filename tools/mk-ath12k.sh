#!/bin/bash
# A trial build of the driver of the Xiaomi 13's (fuxi) Wi-Fi radio, the WCN7850 on PCIe 0, on the
# layer that carries ath11k on redwood (tools/mk-ath11k.sh): Linux's ath12k as it is, compiled as
# FreeBSD kernel code on FreeBSD's LinuxKPI headers, with wifi/lx/include and, for what ath12k asks
# beyond ath11k, wifi/lx/ath12k-include (searched first; nothing of ath11k's build reads it).
#
# Nothing here is linked into the kernel: xnu-build.sh looks for ath11k's object only, and the
# output goes to $B (default ~/ath12k-build, in the WSL home: exFAT is too slow for a build tree).
# The script says how far the driver compiles and what it then still wants.
#
# Three bodies of Linux code are needed for the WCN7850, and they are not alike:
#
#   ath12k            drivers/net/wireless/ath/ath12k (and wifi7/): BSD-3-Clause-Clear, as ath11k.
#                     Compiled here, the way ath11k is.
#   MHI host          drivers/bus/mhi/host: GPL-2.0. The bus on which the PCIe radio's firmware is
#   QRTR, qrtr-mhi    net/qrtr: GPL-2.0.             loaded (SBL, then AMSS by BHIe), its powe
#   QMI helpers       drivers/soc/qcom/qmi_*.c: GPL. states run (M0..M3) and QMI is carried (IPCR).
#                     Compiled with "check" only, to measure what they would need; never tied into
#                     anything: GPL code cannot go into the APSL kernel. The kernel has its own QMI
#                     helpers (bsd/sys/hakios.qmi.h) and QRTR (hakios.wifi.c, over GLINK); an MHI
#                     host and a QRTR-over-MHI transport must be written for it the same way, to the
#                     interface wifi/lx/ath12k-include/linux/mhi.h declares.
#
#   VERSION   of Linux: 7.0.14, the same as ath11k's, because LinuxKPI 15.1's 802.11 headers follow
#             Linux 7.0's mac80211. reference/linux-ath12k-v6.12 is there to read, not to build.
#
# usage: tools/mk-ath12k.sh [build|fetch|check]
#   build   (default) compile ath12k, wifi7 and wifi/lx runtime and link out/ath12k.o
#   fetch   stop when the sources are unpacked
#   check   also compile MHI, QRTR and the QMI helpers (never linked), to list their gaps
# Output in $B: src/ (untouched sources; the GPL ones under src/gpl), obj/*.err (each file's
# errors), out/status.txt, out/gaps.txt (missing headers, types, functions, counted) and
# out/undefined.txt (what the compiled objects ask for and none of them defines).
set -e
VERSION=7.0.14
SHA256=de9999b784d2293f00d39c62d8f92a08ab8a54bc4e80ffd250a0c09cb07a0f98
FREEBSD=15.1
FREEBSD_SHA256=cf5762da53fd52e1eaf0f9ceee9bf58cbe314c821031d0d9ffa76823185a89e1
ROOT=$(cd "$(dirname "$(readlink -f "$0")")/.." && pwd)
B=${B:-$HOME/ath12k-build}
ATH=drivers/net/wireless/ath
W=$ROOT/wifi/lx
W12=$ROOT/wifi/lx/ath12k-include
MODE=$1
mkdir -p "$B"
cd "$B"

# --- the archives: mk-ath11k.sh's copy is used where it is (read only), else they are fetched
fetch() {	# fetch FILE URL SHA256
	local f=$1 url=$2 sum=$3
	if [ ! -f "$f" ]; then
		if [ -f "$ROOT/xnu-deps/build/ath11k/$f" ]; then
			ln -sf "$ROOT/xnu-deps/build/ath11k/$f" "$f"
		elif [ -f "/mnt/x/linux/build-core/xnu-deps/build/ath11k/$f" ]; then
			ln -sf "/mnt/x/linux/build-core/xnu-deps/build/ath11k/$f" "$f"
		else
			curl -sL --fail -o "$f" "$url"
		fi
	fi
	echo "$sum  $f" | sha256sum -c --quiet
}

PARTS="$ATH/ath12k $ATH/ath.h $ATH/spectral_common.h drivers/bus/mhi net/qrtr
	drivers/soc/qcom/qmi_interface.c drivers/soc/qcom/qmi_encdec.c
	include/linux/mhi.h include/linux/soc/qcom/qmi.h include/uapi/linux/qrtr.h"
if [ "$(cat src/.release 2>/dev/null)" != "$VERSION $SHA256" ]; then
	fetch linux-$VERSION.tar.xz https://cdn.kernel.org/pub/linux/kernel/v${VERSION%%.*}.x/linux-$VERSION.tar.xz $SHA256
	rm -rf src unpacked
	mkdir unpacked
	tar xJf linux-$VERSION.tar.xz -C unpacked --strip-components=1 $(for p in $PARTS; do echo linux-$VERSION/$p; done)
	for f in unpacked/$ATH/ath12k/*.[ch] unpacked/$ATH/ath12k/wifi7/*.[ch]; do
		case "$(head -6 "$f")" in
		*"SPDX-License-Identifier: BSD-3-Clause-Clear"*) ;;
		*) echo "mk-ath12k.sh: $f does not carry the licence expected" >&2; exit 1 ;;
		esac
	done
	mkdir -p src/gpl/include/linux/soc/qcom src/gpl/include/uapi/linux
	mv unpacked/$ATH/ath12k src/ath12k
	mv unpacked/$ATH/ath.h unpacked/$ATH/spectral_common.h src/
	# the GPL parts apart, so that nothing takes them for the driver's
	mv unpacked/drivers/bus/mhi src/gpl/mhi
	mv unpacked/net/qrtr src/gpl/qrtr
	mv unpacked/drivers/soc/qcom src/gpl/qmi
	mv unpacked/include/linux/mhi.h src/gpl/include/linux/
	mv unpacked/include/linux/soc/qcom/qmi.h src/gpl/include/linux/soc/qcom/
	mv unpacked/include/uapi/linux/qrtr.h src/gpl/include/uapi/linux/
	rm -rf unpacked
	echo "$VERSION $SHA256" > src/.release
fi
[ "$MODE" = fetch ] && { echo "mk-ath12k.sh: ath12k of Linux $VERSION: $B/src/ath12k"; exit 0; }

# then wifi/lx/ath12k-patches: the members ath12k asks of mac80211/cfg80211 beyond ath11k (applied
# to this tree only; mk-ath11k.sh never reads them)
FSYS="compat/linuxkpi sys arm64/include net net80211 netinet netinet6 vm kern tools libkern ddb
	security fs/pseudofs crypto opencrypto geom bsm isa cam rpc xdr x86/include ofed/include
	dev/pci dev/ofw dev/fdt dev/acpica dev/usb dev/iicbus dev/backlight
	contrib/ck/include contrib/dev/acpica/include contrib/libnv"
PATCHES=$(cat "$W"/patches/*.patch "$W"/ath12k-patches/*.patch 2>/dev/null | sha256sum | cut -d' ' -f1)
if [ "$(cat freebsd/.release 2>/dev/null)" != "$FREEBSD $FREEBSD_SHA256 $PATCHES" ]; then
	fetch freebsd-$FREEBSD-src.txz https://download.freebsd.org/releases/amd64/$FREEBSD-RELEASE/src.txz $FREEBSD_SHA256
	rm -rf freebsd gen obj
	mkdir freebsd
	tar xJf freebsd-$FREEBSD-src.txz -C freebsd --strip-components=2 usr/src/COPYRIGHT \
		$(for d in $FSYS; do echo usr/src/sys/$d; done)
	for p in "$W"/patches/*.patch "$W"/ath12k-patches/*.patch; do
		[ -f "$p" ] && patch -s --no-backup-if-mismatch -d freebsd -p1 < "$p"
	done
	echo "$FREEBSD $FREEBSD_SHA256 $PATCHES" > freebsd/.release
fi
S=$B/freebsd/sys
if [ ! -d gen ]; then
	mkdir gen
	(
		cd gen
		ln -s $S/arm64/include machine
		for m in kern/device_if.m kern/bus_if.m dev/pci/pci_if.m dev/pci/pci_iov_if.m dev/pci/pcib_if.m \
			dev/iicbus/iicbus_if.m dev/iicbus/iicbb_if.m dev/backlight/backlight_if.m dev/usb/usb_if.m \
			dev/ofw/ofw_bus_if.m; do
			awk -f $S/tools/makeobjops.awk $S/$m -h
		done
		for o in h p q; do awk -f $S/tools/vnode_if.awk $S/kern/vnode_if.src -$o; done
		for o in $(grep -rhoE "opt_[a-z0-9_]+[.]h" $S | sort -u) lkpi_iic_if.h; do : > $o; done
		printf '#define INET 1\n#define INET6 1\n' > opt_inet.h
		printf '#define INET6 1\n' > opt_inet6.h
		printf '#define SMP 1\n' > opt_global.h
	)
fi

# --- compile: ath12k's Makefile for a PCI radio (no AHB, debugfs, ACPI, tracing, PM/WoW, coredump,
# testmode), and wifi7/ (in Linux its own module, ath12k_wifi7)
DRIVER="core hal wmi mac reg htc qmi dp dp_tx dp_rx dp_htt dp_peer debug ce peer dbring mhi pci dp_mon fw p2p"
WIFI7="core pci wmi mhi ce hw hal_tx hal_rx dp_rx dp_tx dp dp_mon hal hal_qcn9274 hal_wcn7850 hal_qcc2072"
LAYER="lx_base lx_80211 lx_wpa lx_pci lx_mhi lx12_glue"
CC="clang -target arm64-apple-ios16.5"
LD=${LD:-$ROOT/xnu-deps/host/bin/ld64}
[ -x "$LD" ] || LD=/mnt/x/linux/build-core/xnu-deps/host/bin/ld64
CFLAGS="-mkernel -mgeneral-regs-only -fno-builtin -fno-common -ffreestanding -fno-strict-aliasing
	-funsigned-char -nostdinc -std=gnu17 -O2 -g -w -ferror-limit=0
	-D__FreeBSD__=15 -D_KERNEL -DKLD_MODULE -DHAVE_KERNEL_OPTION_HEADERS -include opt_global.h
	-I$W12 -I$W/include -I$B/gen -I$S -I$S/contrib/ck/include
	-I$S/compat/linuxkpi/common/include -I$S/compat/linuxkpi/dummy/include
	-include $S/compat/linuxkpi/common/include/linux/kconfig.h -DLINUXKPI_VERSION=70000"
# the kernel's headers, read from the repository (no kernel tree needed)
LXH=$ROOT/xnu/files/bsd/sys/hakios.lx.h
LXPCIH=$ROOT/xnu/files/bsd/sys/hakios.lx_pci.h
QMIH=$ROOT/xnu/files/bsd/sys/hakios.qmi.h
DFLAGS="-I$B/src/ath12k -I$B/src -include $W12/lx12_prelude.h -DKBUILD_MODNAME=\"ath12k\"
	-DCONFIG_ATH12K_DEBUG=1 -DLX12_BUILD -DLX_HAKIOS_LX_H=\"$LXH\" -DLX_HAKIOS_LX_PCI_H=\"$LXPCIH\" -DLX_HAKIOS_QMI_H=\"$QMIH\""
GFLAGS="-I$B/src/gpl/include -DKBUILD_MODNAME=\"lxgpl\""
mkdir -p obj out
rm -f obj/*.err
compile() {
	local src=$1 obj=$2
	shift 2
	if [ -f "$obj" ] && [ -f "$obj.d" ] && [ -z "$(find $(sed -e 's/^[^:]*://' -e 's/[\\]$//' "$obj.d") "$0" -newer "$obj" 2>/dev/null | head -1)" ]; then
		: > "$obj.err"
		return
	fi
	$CC $CFLAGS "$@" -MMD -MF "$obj.d" -c "$src" -o "$obj" 2> "$obj.err" || rm -f "$obj"
}
n=0
job() { compile "$@" & n=$((n + 1)); [ $((n % 16)) -ne 0 ] || wait; }
for f in $DRIVER; do job src/ath12k/$f.c obj/ath12k_$f.o $DFLAGS; done
for f in $WIFI7; do job src/ath12k/wifi7/$f.c obj/ath12k_wifi7_$f.o $DFLAGS; done
for f in $LAYER; do job "$W/src/$f.c" obj/lx_$f.o $DFLAGS -I$W/src; done
if [ "$MODE" = check ]; then
	for f in init main pm boot; do job src/gpl/mhi/host/$f.c obj/gpl_mhi_$f.o $GFLAGS; done
	for f in af_qrtr ns mhi; do job src/gpl/qrtr/$f.c obj/gpl_qrtr_$f.o $GFLAGS; done
	for f in qmi_interface qmi_encdec; do job src/gpl/qmi/$f.c obj/gpl_$f.o $GFLAGS; done
fi
wait

# --- what came of it
ok=0
bad=0
: > out/status.txt
for e in obj/*.err; do
	o=${e%.err}
	if [ -f "$o" ]; then
		ok=$((ok + 1)); echo "ok   $(basename "$o" .o)" >> out/status.txt
	else
		bad=$((bad + 1)); echo "FAIL $(basename "$o" .o): $(grep -ac 'error:' "$e") errors" >> out/status.txt
	fi
done
cat obj/*.err 2>/dev/null | grep -a 'error:' | sed -E 's/^[^:]+:[0-9]+:[0-9]+: (fatal )?error: //' |
	sed -E -e "s/^'([^']+)' file not found/missing header: \1/" \
		-e "s/^call to undeclared function '([^']+)'.*/undeclared function: \1/" \
		-e "s/^unknown type name '([^']+)'/unknown type: \1/" \
		-e "s/^use of undeclared identifier '([^']+)'.*/undeclared identifier: \1/" \
		-e "s/^(incomplete definition of|variable has incomplete) type '([^']+)'/incomplete type: \2/" \
		-e "s/^no member named '([^']+)' in '([^']+)'/no member: \2 . \1/" |
	sort | uniq -c | sort -rn > out/gaps.txt
: > out/defined.txt
: > out/undefined.txt
objs=$(ls obj/ath12k_*.o obj/lx_*.o 2>/dev/null || true)
if [ -n "$objs" ]; then
	llvm-nm --defined-only --format=just-symbols $objs 2>/dev/null | grep -v ':$' | sed 's/^_//' | sort -u > out/defined.txt
	llvm-nm -u --format=just-symbols $objs 2>/dev/null | grep -v ':$' | sed 's/^_//' | sort -u |
		comm -23 - out/defined.txt > out/undefined.txt
fi
echo "mk-ath12k.sh: $ok files compiled, $bad did not (out/status.txt); $(wc -l < out/gaps.txt) distinct" \
	"errors (out/gaps.txt); $(wc -l < out/undefined.txt) names asked for and not defined (out/undefined.txt)"
if [ "$bad" -eq 0 ] && [ "$MODE" != "check" ] && [ -x "$LD" ]; then
	KERNEL="memcmp memcpy memmove memset strcmp strncmp strlen strchr strrchr strlcpy strlcat bzero
		snprintf vsnprintf __stack_chk_fail __stack_chk_guard"
	"$LD" -r -arch arm64 $objs -o out/all.o 2> out/ld.err || { cat out/ld.err; exit 1; }
	llvm-nm -u --format=just-symbols out/all.o | sed 's/^_//' | sort -u > out/undefined.txt
	missing=
	for s in $(cat out/undefined.txt); do
		case " $(echo $KERNEL) " in *" $s "*) continue ;; esac
		case $s in
		lx_os_*|lx_pci_*|qmi_*|hakios_qmi_*|section\$*) continue ;;
		*) echo "mk-ath12k.sh: unexpected undefined symbol: $s" >&2; missing=1 ;;
		esac
	done
	[ -z "$missing" ] || exit 1
	printf '_lx_prepare\n_lx_start\n_lx_stop\n_lx_transmit\n' > out/exported.txt
	"$LD" -r -arch arm64 -exported_symbols_list out/exported.txt out/all.o -o out/ath12k.o 2> out/ld.err ||
		{ cat out/ld.err; exit 1; }
	rm -f out/all.o
	echo "mk-ath12k.sh: linked out/ath12k.o ($(llvm-size out/ath12k.o | awk 'NR == 2 { print $1 + $2 }') bytes)"
fi
