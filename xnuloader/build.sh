#!/bin/bash
# Build the XNU loader as a freestanding AArch64 UEFI application.
set -e
cd "$(dirname "$0")"
# the iPhone's identity for XNU, from the device tree of the builder's own IPSW (not in the repository)
[ -f identity.h ] || ./mkidentity.sh

name=loader
flags=()
extra=()
if [ "${DEVICE:-}" = fuxi ]; then
  name=loader-fuxi
  flags+=(-DHAKIOS_PLATFORM_FUXI)
  if [ "${FUXI_DDR12:-0}" = 1 ]; then flags+=(-DHAKIOS_FUXI_DDR12); fi
  if [ -n "${FUXI_EMBEDDED_XNUP:-}" ]; then
    clang --target=aarch64-unknown-windows "-DFUXI_XNUP_PATH=\"$FUXI_EMBEDDED_XNUP\"" \
      -c fuxi_xnup.S -o fuxi-xnup.obj
    extra+=(fuxi-xnup.obj)
    flags+=(-DHAKIOS_FUXI_EMBEDDED_XNUP)
  fi
  if [ -n "${FUXI_USB_LOG_ID:-}" ]; then
    [[ "$FUXI_USB_LOG_ID" =~ ^HKFUXI-[0-9a-f]{32}$ && -n "${FUXI_EMBEDDED_XNUP:-}" ]]
    flags+=("-DHAKIOS_FUXI_USB_LOG_ID=\"$FUXI_USB_LOG_ID\"")
  fi
fi
clang --target=aarch64-unknown-windows -ffreestanding -fno-builtin -fno-stack-protector -fshort-wchar \
  -mgeneral-regs-only -O1 -Wall -Wextra -Wno-unused-parameter "${flags[@]}" -c loader.c -o "$name.obj"
# /base: UEFI loads an image at its preferred address when that is free. The PE default (0x140000000)
# is in the middle of the phone's largest block of RAM, which XNU needs in one piece.
lld-link /subsystem:efi_application /entry:efi_main /nodefaultlib /base:0xA1000000 "/out:$name.efi" \
  "$name.obj" "${extra[@]}"
ls -la "$name.efi"
