# Xiaomi 13 (fuxi, SM8550)

The first stage is an open, RAM-only boot on one CPU. It uses HakiOS XNU and
the small `hello` program. It does not include an IPSW, use stock partitions
as a root filesystem, or enable a redwood or QEMU peripheral driver.

| Item | Source / setting |
|---|---|
| GICD, GICR | Live Android FDT: `0x17100000`, `0x17180000`; redistributor region `0x200000`, stride `0x40000` |
| Timer, PSCI | Virtual timer INTID 27 and PSCI via SMC. The two-CPU profile starts MPIDR `0x100` from boot MPIDR `0x0`. |
| Display | Fuxi Silicium SimpleFbDxe: `0xb8000000`, `1080x2400`, BGR8888, 4320 bytes per line |
| Android wrapper | Header v0, page size 4096, ARM64 `text_offset=0`; Fuxi-specific selection DTB |
| EFI | A read-only RAM FAT volume supplied by FuxiBootMemoryDxe. The Fuxi loader requires EL1 and the board's GOP. Its kernel and `hello` are in the authenticated EFI executable. |
| DDR | Use only free EFI descriptors inside `0x8c0000000..0xa00000000`, present in both the 8 GiB reference DTB and the measured 12 GiB unit. |

`soc.args` was derived from the stock FDT for future driver work. It is
**not** used by this boot profile; the SC7280 modem and GPU stacks cannot
be carried over by just changing addresses. Touch (ST FTM5), Adreno 740,
UFS, USB in XNU, audio, Wi-Fi and other peripherals require separate bring-up.

## Build and inspect

With the dependencies in `docs/getting-started/building.md` installed:

```sh
make fuxi_defconfig
make kernel
make SHELL=/bin/bash hello
version="$(python3 tools/kernel-version.py)"
python3 xnuloader/mkpayload.py -o "$PWD/fuxi-smoke.xnup" \
  kernel=hakios-kernel ramdisk=userland/hello --cmdline cpus=1 --kernel-version "$version"
FUXI_EMBEDDED_XNUP="$PWD/fuxi-smoke.xnup" make loader-open DEVICE=fuxi
python3 tools/hakios-device.py check fuxi
```

The shared EFI memory-map selector has a host regression fixture in
`tools/fuxi-loader-memory-test.c`; no hardware access is needed to run it.

`loader-fuxi.efi` is separate from `loader.efi`. `make phone DEVICE=fuxi`
is not supported because `xl` defaults to the redwood protocol and image
layout. For Fuxi, use the `pack.py` entry point and only the temporary boot
workflow. It takes the board firmware and BootShim sources from
`OddlyLabs/uefi-fuxi` at `c5793bc2c60a2e2f5d9fbaad8717ed3f2736bfd2`; the
separate `OddlyLabs/UniXNU` checkout at `6ae4c252937ae1920ab68eaded10fc78447e0194`
provides the Android v0 packaging tool and the firmware front end, not
the kernel. Build the firmware with its default vendor hardware-disabled
profile. Before building, apply
[`0001-keep-appended-payload-volume.patch`](firmware/0001-keep-appended-payload-volume.patch)
and [`0002-reserve-appended-boot-volume.patch`](firmware/0002-reserve-appended-boot-volume.patch)
in order to the staged `uefi-fuxi` sources (`git apply --ignore-space-change`
handles the upstream CRLF files). The first prevents an ABL-provided initrd
from replacing the published FAT volume. The second reserves the appended
volume in SEC if it lies in otherwise allocatable RAM. It uses the ARM64
image size and the 512-byte BootShim layout checked by the packer.

With Secure Boot enabled, the pinned platform's default `db` does not
authorize the project loader. Build Fuxi firmware with the unchanged
`PK`, `KEK`, and `dbx`, and a `db` that appends only the Authenticode
SHA-256 digest of the exact self-contained loader. `trust.py` consumes
the pinned `SiliciumPkg/SecureBoot-Keys.inc` and generates the BaseTools
`--pcd` argument and the build's trust report. Once the firmware is built,
record its SHA-256 as `fd_sha256` in that report. The workspace scripts
`build-fuxi-embedded-loader.sh` and `build-fuxi-firmware.sh` carry out
these steps. Keep the reports paired with their artifacts. Rebuilding the
EFI or changing its embedded XNUP requires generating the firmware and
report again.

The EFI loads XNUP exclusively from its read-only `.fxp` section. Do not
enroll the older external-payload loader: it does not bind the XNU bytes
to the authenticated EFI. `--legacy-unsigned-fixture` exists only to
reproduce the old layout in an emulator.

```sh
python3 devices/fuxi/pack.py \
  --uefi /path/to/uefi-fuxi --unixnu /path/to/UniXNU \
  --firmware /path/to/SILICIUM_UEFI.fd --trust /path/to/firmware.trust.json \
  --loader xnuloader/loader-fuxi.efi --kernel hakios-kernel \
  --hello userland/hello --kernel-version "$version" \
  --output /path/to/fuxi-open.img
```

The image is accompanied by a JSON report of input and output hashes.
`hardware_tested: false` in that generated report means the packer only
round-tripped the payload, FAT volume and Android image. An opened fastboot
session or `OKAY` does not verify EFI or XNU. The on-screen success criterion is
`FUXI OPEN: user space reached; XNU returned`. After reporting the outcome,
the loader requests a cold reset with a 15-second delay. The test is only
complete after a verified return to the original Android system with its
active slot and boot partitions unchanged. Do not flash this image.

## Hardware baseline

On 2026-11-21, r09 (SHA-256
`c35d1d414cefbba1753af410a9fdc5aa48fd2667bf70723e657148341a0390d3`)
was issued once with `fastboot boot` on a 12 GiB Xiaomi 13 (`2211133C`).
The phone displayed the open-user-space success marker and the EFI loader
reported 22,350 bytes returned by XNU. The open `hello` probe ends the run
by exiting PID 1, which triggers the kernel's panic-and-return path.
The phone returned to `OS3.0.309.0.WMCCNXM`, slot `_b`, with a new Android boot
ID and all 12 boot-related partition digests unchanged. This verifies the
temporary, single-CPU `hello` path, not `launchd`, a native USB console, or
other peripherals.

## Unattended diagnostics (experimental)

The opt-in USB logger sends the staged EFI and XNU log over CDC-ACM before
the existing reset, under the `HKFUXI-` USB identity. A separate optional
`HKFRAM-` session receives a single APFS container into claimed DDR. The
authenticated XNUP specifies the expected byte count and SHA-256; the
firmware verifies the received bytes and requires the controller to stop
before entering XNU. Neither session provides a command interface.
Both use the independently sourced Fuxi DWC3 and board PHY adapter
from `mouse233/uefi-fuxi` at `32b3b57e4bb542136e1a932062e5b10c81b5f287`.
This is a warm ABL hardware handoff, not a Linux USB driver or support for
USB transfers while XNU is running. An early kernel hang can still prevent
the logger from running.

In the `E:\ios2` workspace, use `scratch/build-fuxi-usb-revision.sh` with a
fresh revision. Test the packed image and its no-device path with
`scratch/run-fuxi-sec-regression.sh` (`chain-usb-absent` and
`reject-payload-change`). The Windows `scratch/fuxi-unattended.ps1` runner
arms the capture before a single temporary boot and requires the tagged,
CRC-checked log and the original Android recovery. `scratch/trace-fuxi-usb.ps1`
uses the same runner with an additional Windows USB enumeration trace.
`E:\ios2\scratch\run-fuxi-revision.ps1` runs the build and host gates for a
revision. `-RamMode` selects `hello`, `apfs-probe`, `darwin`, `smp-probe`,
or `darwin-smp`. The APFS and Darwin profiles require matching bootstrap
and resident APFS inputs. Pass an explicit
`-BootOnce` to arm the capture and issue one qualified image. The runner
rejects a revision already attempted on the phone and keeps receipts,
raw USB bytes, the runtime verdict, and recovery evidence under
`E:\ios2\evidence`. After a boot attempt the runner appends the recorded
USB and Android recovery outcomes to `E:\ios2\PORT_PROGRESS.md`.

The `darwin-smp` profile also requests `fuxi_gop=1`. The EFI loader samples
the board's 1080×2400 GOP before entry and again after XNU returns, before
resuming console output. The host decodes the returned 270×600 RGB sample
into `framebuffer.png` and records its digest and the count of changed sample
pixels alongside the runtime result.
If the automatic return times out and the same phone can be verified in
bootloader Fastboot on its original slot, the unattended runner can request
one normal reboot to Android. It never repeats `fastboot boot` and cannot
recover a hang in which no matching transport is reachable.

On 2026-11-21, r12 delivered a complete frame over USB without operator
input. The verified body was 23,621 bytes, including 22,364 bytes returned by
XNU. It contained the build tag, `hello` and PID 1 evidence, and passed CRC32.
The same phone returned to the original Android slot with all 12 boot-related
partition digests unchanged. This was a post-return capture on one device,
not a live console during XNU execution or a `launchd` test.

r15 also verified the uploaded 4 MiB APFS system fixture on the same phone.
XNU mounted it as `md0`, mounted the embedded bootstrap as `md1`, ran the
open `hello` as PID 1, and returned a complete 24,691-byte log before the
same Android recovery checks passed. r14 diagnosed an unaligned initial
user stack; `hello-entry.S` aligns the incoming SP before any C stack use.

On 2026-11-21, r17 booted Darwin 22.5.0 user space (20F66) from RAM on
the same phone. The firmware verified the uploaded 2,476,720,128-byte
system APFS volume in 101.023 seconds. XNU mounted both volumes, ran
`/sbin/launchd.darwin` and the `com.hakios.demo` job, then returned to EFI
on its 60-second timer. The Windows runner kept the complete 509,799-byte
CRC-checked log and verified the original Android slot and all 12 digests.
This was one boot CPU with a stock-display framebuffer, not a persistent
installation or proof of hardware support beyond the tested paths.

r18 ran the open `hello` test with two CPUs. On the return timer, CPU 1
signaled CPU 0 to return to EFI. EFI called PSCI `AFFINITY_INFO` and
confirmed that CPU 1 was off. The runner captured the 15,888-byte log and
verified Android recovery with all 12 boot partition digests.

r19 verified the same two-core scheduler and shutdown path while running
20F66. The phone verified the entire 2,476,720,128-byte APFS volume, ran
the launchd demo job, and sent 541,166 CRC-checked log bytes after the
60-second return. It then booted the original Android slot with all 12
boot partition digests verified.

r20 read SoC ID 519 (SM8550 revision 2.0) from the phone's SMEM. r21 read
41 valid temperatures across all three SM8550 TSENS monitor blocks.
Both runs returned USB logs and passed the Android recovery checks.

## FTM5 touch

Fuxi uses QUP SPI4 and the ST FingerTip FTM5. The board reports its FIFO
interface disabled, so the driver uses SE DMA with a temporary SMMUv2
mapping for two transfer pages. The Fuxi firmware leaves the kernel's
memory allocated through the cold reset when this driver is enabled.

Use `FUXI_TOUCH_PROBE=1` when building a chip-identification image, or
`FUXI_TOUCH_PROBE=2` to enable sensing and post contacts to
`/dev/hakios-touch`. A timed or thermal return stops sensing, removes
the DMA mapping, and releases the board's two power votes before stopping
the secondary CPU.

r25 read chip ID `36 40` over DMA at a configured 12 MHz. r29 ran 851
FIFO polls during a dual-core boot, stopped sensing, released the DMA
mapping and both power votes, and restored Android. The unattended run
recorded zero physical contacts.

The controller code comes from FuxiFtsTouch at
`a923703792a94196cefaf49293c162a4919e202a`, with QcomGeniSpi from
`eac47baefe6a5d2368a70351e6ad1b6361bedbe2` and board data from
`reference/unixnu-fuxi` in this workspace. The redistributable source
notices are in `licenses/`.

r30 is the verified combined image. It booted dual-core Darwin 20F66,
ran the launchd demo job, and completed 6,549 FTM5 FIFO polls. The
60-second return stopped touch DMA and the secondary CPU. USB returned
555,834 bytes of log and a GOP sample, and the host verified the original
Android and all 12 partition digests. The sample shows the startup logo.
Builds, test evidence, and follow-up items are indexed in the workspace's
`PORT_PROGRESS.md`.
