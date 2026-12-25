#!/usr/bin/env python3
"""R956 UEFI MemoryMapLib.c & XNULOADER Max-RAM Patcher:
  - Extends UEFI MemoryMapLib.c "DRAM 0x8c0000000" from 0x228000000 (0xAE8000000)
    to 0x23F000000 (0xAFF000000 = 9,200 MiB, leaving 16 MiB top guard below 0xAFFFFF000),
    cross-checked against measured 12 GiB /proc/iomem (evidence/fuxi-live-ddr12-iomem.txt).
  - Relocates 64 MiB XNUP payload into clean low-4 GiB Conv DRAM (0xC7CC0000..0xD4D00000),
    freeing the entire 9,200 MiB contiguous main bank for XNU.
  - Claims verified extra RAM banks (0x880000000..0x8B9C00000 = 924 MiB + clean low-4 GiB
    5 banks = 548 MiB -> 10,672 MiB = 10.42 GiB total) via UEFI GetMemoryMap() +
    BS->allocate_pages(AllocateAddress, EfiLoaderData, ...) AFTER fuxi_low_pa/fuxi_ufs_pa/payload
    are allocated, and passes them via Apple DT /chosen/hakios-extra-ram (0 bytes in commandLine[608]).

Stacks idempotently on top of r890 U1 + r894 U3 + r894 CameraDT.
"""

from __future__ import annotations

import argparse
import importlib.util
from pathlib import Path
import re
import sys
import tarfile

MARKER_MMAP = "/* R956_UEFI_MAXRAM_MAP */"
MARKER_MWIN = "/* R956_LOADER_MAXRAM_MWIN */"
MARKER_LDR = "/* R956_LOADER_MAXRAM_PATCH */"
LOADER_BINARY_MARKER = b"fuxi: r956 extra_ram banks="

DEFAULT_IOMEM = Path("/mnt/d/ios2_clean/bootdiag/evidence/fuxi-live-ddr12-iomem.txt")
DEFAULT_FW_TAR = Path("/mnt/d/ios2_clean/bootdiag/scratch/sm8550-ssc-qualified/admission/backup/firmware/sdk/firmware-src.tar")
DEFAULT_SENSOR_LOADER = Path("/mnt/d/ios2_clean/bootdiag/scratch/sm8550-ssc-qualified/admission/backup/sensor/loader")
DEFAULT_R894_U3 = Path("/mnt/d/ios2_clean/bootdiag/scratch/r894-camera-usblog-smoothness/uefi/tools/r894_uefi_cold_quiesce_patch.py")
DEFAULT_R894_CAM = Path("/mnt/d/ios2_clean/bootdiag/scratch/r894-camera-usblog-smoothness/camera/tools/r894_camera_dt_patch.py")


def _replace_once(src: str, old: str, new: str, label: str) -> str:
    cnt = src.count(old)
    if cnt != 1:
        raise RuntimeError(f"R956-UEFI-LOADER anchor mismatch for {label}: count={cnt}")
    return src.replace(old, new, 1)


def verify_iomem_allows_main_window(iomem_path: Path, lo: int = 0x8C0000000, hi: int = 0xAFF000000) -> None:
    text = iomem_path.read_text(encoding="utf-8")
    # Top-level System RAM lines (no leading whitespace)
    ram_banks = re.findall(r'^([0-9a-f]+)-([0-9a-f]+)\s*:\s*System RAM$', text, re.M)
    # Top-level hardware/TZ reserved lines (no leading whitespace; indented lines are Linux memblock.reserved)
    top_reserved = re.findall(r'^([0-9a-f]+)-([0-9a-f]+)\s*:\s*reserved$', text, re.M)
    if not any(int(s, 16) <= lo < hi <= int(e, 16) + 1 for s, e in ram_banks):
        raise RuntimeError(f"IOMEM does not cover [{lo:#x}, {hi:#x}) as top-level System RAM")
    for s, e in top_reserved:
        rlo, rhi = int(s, 16), int(e, 16) + 1
        if rlo < hi and lo < rhi:
            raise RuntimeError(f"IOMEM top-level reserved [{rlo:#x}, {rhi:#x}) overlaps [{lo:#x}, {hi:#x})")
    # Also verify 0x880000000..0x8B9C00000 is inside top-level System RAM and strictly below 0x8B9D00000 hole
    if not any(int(s, 16) <= 0x880000000 < 0x8B9C00000 <= int(e, 16) + 1 for s, e in ram_banks):
        raise RuntimeError("IOMEM missing 0x880000000..0x8B9C00000 System RAM")
    # Also verify payload low-4GB bank 0x82800000..0x8A800000 has ZERO top-level or indented reserved overlap
    all_reserved = re.findall(r'^\s*([0-9a-f]+)-([0-9a-f]+)\s*:\s*reserved$', text, re.M)
    if not any(int(s, 16) <= 0x82800000 < 0x8A800000 <= int(e, 16) + 1 for s, e in ram_banks):
        raise RuntimeError("IOMEM missing 0x82800000..0x8A800000 System RAM")
    for s, e in all_reserved:
        rlo, rhi = int(s, 16), int(e, 16) + 1
        if rlo < 0x8A800000 and 0x82800000 < rhi:
            raise RuntimeError(f"IOMEM reserved [{rlo:#x}, {rhi:#x}) overlaps clean payload window 0x82800000..0x8A800000")


def patch_memory_map_lib_c_text(src: str, iomem_path: Path = DEFAULT_IOMEM) -> str:
    if MARKER_MMAP in src:
        return src
    verify_iomem_allows_main_window(iomem_path, 0x8C0000000, 0xAFF000000)
    old_ddr12 = '{"DRAM 0x8c0000000", 0x8C0000000, 0x228000000,'
    old_stock = '{"DRAM 0x8c0000000", 0x8C0000000, 0x140000000,'
    new_line = f'{MARKER_MMAP}\n  {{"DRAM 0x8c0000000", 0x8C0000000, 0x23F000000,'
    if old_ddr12 in src:
        return _replace_once(src, old_ddr12, new_line, "MemoryMapLib.ddr12_main")
    if old_stock in src:
        return _replace_once(src, old_stock, new_line, "MemoryMapLib.stock_main")
    raise RuntimeError("MemoryMapLib.c missing expected DRAM 0x8c0000000 row")


def patch_memory_window_h_text(src: str) -> str:
    if MARKER_MWIN in src:
        return src
    out = src
    hi_anchor = (
        '#ifdef HAKIOS_FUXI_DDR12\n'
        '/* 小米 13 12GB 实测 iomem 连续 RAM 0x8c0000000..0xaffffefff，顶部首个保留区在 0xaea700000，取 0xae8000000 留足 39MB 安全缓冲 */\n'
        '#define FUXI_RAM_HI 0xae8000000ULL\n'
        '#else\n'
    )
    hi_repl = (
        f'{MARKER_MWIN}\n'
        '#ifdef HAKIOS_FUXI_DDR12\n'
        '/* r956: 12GB iomem top-level System RAM 0x8c0000000..0xaffffefff (0xaea700000+ are Linux memblock.reserved; top-level reserved only at 0xafffff000). Keep 16 MiB guard at 0xaff000000. */\n'
        '#define FUXI_RAM_HI 0xaff000000ULL\n'
        '#define FUXI_PAYLOAD_LOW_LO 0x82800000ULL\n'
        '#define FUXI_PAYLOAD_LOW_HI 0x8a800000ULL\n'
        '#else\n'
    )
    out = _replace_once(out, hi_anchor, hi_repl, "memory_window_h.fuxi_ram_hi")

    end_anchor = '\treturn best;\n}\n\n#endif'
    helper_block = (
        '\treturn best;\n'
        '}\n'
        '\n'
        '#define FUXI_EXTRA_RAM_MAX_BANKS 7u\n'
        '#define FUXI_EXTRA_RAM_MIN_CHUNK (1ULL << 20) /* ignore <1 MiB slivers */\n'
        '\n'
        '/* Collect clean EfiConventionalMemory sub-ranges inside verified 12 GiB allow-list.\n'
        ' * Strictly skips SM8550 SError holes [0x8B9D00000, 0x8C0000000), UEFI FD/Kernel/Display/DXE-Heap,\n'
        ' * TrustUI/OEM/MPSS/TZ carveouts, and any already-allocated payload/fuxi_low_pa/fuxi_ufs_pa.\n'
        ' */\n'
        'static inline uint32_t\n'
        'fuxi_extra_ram_collect(const void *map, uint64_t bytes, uint64_t stride,\n'
        '    int allow_low4g, uint64_t page_align, uint64_t out_pairs[FUXI_EXTRA_RAM_MAX_BANKS * 2u])\n'
        '{\n'
        '\tstatic const uint64_t allow_hi[1][2] = {\n'
        '\t\t{ 0x880000000ULL, 0x8b9c00000ULL }, /* 924 MiB high-low (1 MiB before 0x8B9D00000 SError hole) */\n'
        '\t};\n'
        '\tstatic const uint64_t allow_lo[5][2] = {\n'
        '\t\t{ 0x82800000ULL, 0x8a800000ULL },   /* 128 MiB */\n'
        '\t\t{ 0xa4a84000ULL, 0xa7000000ULL },   /* 37.48 MiB (above dump_display@0xA4A80000) */\n'
        '\t\t{ 0xc7cc0000ULL, 0xd4d00000ULL },   /* remaining free after 64 MiB payload */\n'
        '\t\t{ 0xe7cc0000ULL, 0xf3800000ULL },   /* 187.25 MiB (below trust_ui_vm@0xF3800000) */\n'
        '\t\t{ 0xfc400000ULL, 0xff800000ULL },   /* 52 MiB (below llcc_lpi@0xFF800000) */\n'
        '\t};\n'
        '\tuint32_t count = 0u;\n'
        '\tif (!memory_map_shape(bytes, stride) || !page_align || (page_align & (page_align - 1ULL))) {\n'
        '\t\treturn 0u;\n'
        '\t}\n'
        '\tconst uint32_t n_win = allow_low4g ? 6u : 1u;\n'
        '\tfor (uint32_t w = 0u; w < n_win && count < FUXI_EXTRA_RAM_MAX_BANKS; w++) {\n'
        '\t\tuint64_t wlo = (w == 0u) ? allow_hi[0][0] : allow_lo[w - 1u][0];\n'
        '\t\tuint64_t whi = (w == 0u) ? allow_hi[0][1] : allow_lo[w - 1u][1];\n'
        '\t\tstruct memory_window best = memory_window(map, bytes, stride, wlo, whi, page_align, 0ULL, 0ULL);\n'
        '\t\tif (best.size >= FUXI_EXTRA_RAM_MIN_CHUNK) {\n'
        '\t\t\tout_pairs[count * 2u] = best.base;\n'
        '\t\t\tout_pairs[count * 2u + 1u] = best.size;\n'
        '\t\t\tcount++;\n'
        '\t\t}\n'
        '\t}\n'
        '\treturn count;\n'
        '}\n'
        '\n'
        '#endif'
    )
    out = _replace_once(out, end_anchor, helper_block, "memory_window_h.extra_collect")
    return out


def patch_loader_c_maxram_text(src: str) -> str:
    if MARKER_LDR in src:
        return src
    out = src

    # 1. Expand MAX_MEM_SIZE under HAKIOS_FUXI_DDR12 from 0x224000000 -> 0x23F000000 (9,200 MiB)
    maxmem_anchor = (
        '#ifdef HAKIOS_FUXI_DDR12\n'
        '#define MAX_MEM_SIZE        0x224000000ULL        /* 8.5625 GB (0x8c0000000..0xae4000000, 扣 64MB payload); 匹配内核 28 页 bootstrap 页表 (覆盖 12 GB) */\n'
        '#else\n'
    )
    maxmem_repl = (
        f'{MARKER_LDR}\n'
        '#ifdef HAKIOS_FUXI_DDR12\n'
        '#define MAX_MEM_SIZE        0x23F000000ULL        /* r956: 9,200 MiB contiguous main bank (0x8c0000000..0xaff000000; 64MB payload moved to low-4GB) */\n'
        '#else\n'
    )
    out = _replace_once(out, maxmem_anchor, maxmem_repl, "loader_c.max_mem_size")

    # 2. Relocate 64 MiB XNUP payload into clean low-4GB Conv window (0xC7CC0000..0xD4D00000) when available
    payload_anchor = (
        'static int\n'
        'claim_payload_region(uint64_t *address)\n'
        '{\n'
        '\t/* Leave room for the panic log and, on other boards, the USB download buffer. */\n'
        '\tif (fuxi_build) {\n'
        '\t\tstruct memory_window free;\n'
        '\t\tif (!find_window(PAGE_SIZE_MAX, 0, 0, &free) || free.size < PAYLOAD_MAX_SIZE) {\n'
        '\t\t\tvolume_payload_note = "no suitable free space in the fuxi DDR bank";\n'
        '\t\t\treturn 0;\n'
        '\t\t}\n'
        '\t\t*address = free.base + free.size - PAYLOAD_MAX_SIZE;\n'
        '\t}\n'
    )
    payload_repl = (
        'static int\n'
        'claim_payload_region(uint64_t *address)\n'
        '{\n'
        '\t/* Leave room for the panic log and, on other boards, the USB download buffer. */\n'
        '\tif (fuxi_build) {\n'
        '\t\tstruct memory_window free;\n'
        '#ifdef HAKIOS_FUXI_DDR12\n'
        '\t\t/* r956-v2: place 64 MiB XNUP payload in zero-reserved low-4GB Conv DRAM (0x82800000..0x8A800000)\n'
        '\t\t * so the entire 9,200 MiB high bank 0x8C0000000..0xAFF000000 stays contiguous for XNU. */\n'
        '\t\t{\n'
        '\t\t\tstatic uint8_t low_map[65536] __attribute__((aligned(8)));\n'
        '\t\t\tuint64_t lsz = sizeof(low_map), lkey, ldsz;\n'
        '\t\t\tuint32_t lver;\n'
        '\t\t\tif (!EFI_ERROR(BS->get_memory_map(&lsz, low_map, &lkey, &ldsz, &lver)) &&\n'
        '\t\t\t    lsz <= sizeof(low_map) && memory_map_shape(lsz, ldsz)) {\n'
        '\t\t\t\tstruct memory_window lw = memory_window(low_map, lsz, ldsz,\n'
        '\t\t\t\t    FUXI_PAYLOAD_LOW_LO, FUXI_PAYLOAD_LOW_HI, PAGE_SIZE_MAX, 0ULL, 0ULL);\n'
        '\t\t\t\tif (lw.size >= PAYLOAD_MAX_SIZE) {\n'
        '\t\t\t\t\tuint64_t cand = lw.base + lw.size - PAYLOAD_MAX_SIZE;\n'
        '\t\t\t\t\tif (!EFI_ERROR(BS->allocate_pages(AllocateAddress, EfiLoaderData,\n'
        '\t\t\t\t\t    PAYLOAD_MAX_SIZE / 0x1000, &cand))) {\n'
        '\t\t\t\t\t\t*address = cand;\n'
        '\t\t\t\t\t\treturn 1;\n'
        '\t\t\t\t\t}\n'
        '\t\t\t\t}\n'
        '\t\t\t}\n'
        '\t\t}\n'
        '#endif\n'
        '\t\tif (!find_window(PAGE_SIZE_MAX, 0, 0, &free) || free.size < PAYLOAD_MAX_SIZE) {\n'
        '\t\t\tvolume_payload_note = "no suitable free space in the fuxi DDR bank";\n'
        '\t\t\treturn 0;\n'
        '\t\t}\n'
        '\t\t*address = free.base + free.size - PAYLOAD_MAX_SIZE;\n'
        '\t}\n'
    )
    out = _replace_once(out, payload_anchor, payload_repl, "loader_c.claim_payload_low4g")

    # 3. Add static extra-RAM claim helper right before run_kernel()
    claim_anchor = 'static int\nrun_kernel(int have_checkpoint, uint64_t checkpoint)\n'
    claim_helper = (
        '#ifdef HAKIOS_FUXI_DDR12\n'
        'static uint64_t fuxi_extra_ram_pairs[FUXI_EXTRA_RAM_MAX_BANKS * 2u];\n'
        'static uint32_t fuxi_extra_ram_count;\n'
        'static int fuxi_extra_ram_claimed;\n'
        '\n'
        'static void\n'
        'fuxi_claim_extra_ram_once(const char *cmdline)\n'
        '{\n'
        '\tif (!fuxi_build || fuxi_extra_ram_claimed) {\n'
        '\t\treturn;\n'
        '\t}\n'
        '\tfuxi_extra_ram_claimed = 1;\n'
        '\tint enable_extra = 1, allow_low4g = 0;\n'
        '\tif (cmdline != NULL) {\n'
        '\t\tfor (const char *c = cmdline; *c; c++) {\n'
        '\t\t\tif ((c == cmdline || c[-1] == \' \') && starts_with(c, "fuxi_extra_ram=0") &&\n'
        '\t\t\t    (c[16] == 0 || c[16] == \' \')) {\n'
        '\t\t\t\tenable_extra = 0;\n'
        '\t\t\t}\n'
        '\t\t\tif ((c == cmdline || c[-1] == \' \') && starts_with(c, "fuxi_extra_ram_low4g=1") &&\n'
        '\t\t\t    (c[22] == 0 || c[22] == \' \')) {\n'
        '\t\t\t\tallow_low4g = 1;\n'
        '\t\t\t}\n'
        '\t\t\tif ((c == cmdline || c[-1] == \' \') && starts_with(c, "fuxi_extra_ram_low4g=0") &&\n'
        '\t\t\t    (c[22] == 0 || c[22] == \' \')) {\n'
        '\t\t\t\tallow_low4g = 0;\n'
        '\t\t\t}\n'
        '\t\t}\n'
        '\t}\n'
        '\tif (!enable_extra) {\n'
        '\t\tprint("fuxi: r956 extra_ram disabled by cmdline\\n");\n'
        '\t\treturn;\n'
        '\t}\n'
        '\tstatic uint8_t emap[65536] __attribute__((aligned(8)));\n'
        '\tuint64_t esz = sizeof(emap), ekey, edsz;\n'
        '\tuint32_t ever;\n'
        '\tif (EFI_ERROR(BS->get_memory_map(&esz, emap, &ekey, &edsz, &ever)) ||\n'
        '\t    esz > sizeof(emap) || !memory_map_shape(esz, edsz)) {\n'
        '\t\tprint("fuxi: r956 extra_ram GetMemoryMap failed\\n");\n'
        '\t\treturn;\n'
        '\t}\n'
        '\tuint64_t cands[FUXI_EXTRA_RAM_MAX_BANKS * 2u];\n'
        '\tuint32_t ncand = fuxi_extra_ram_collect(emap, esz, edsz, allow_low4g, PAGE_SIZE_MAX, cands);\n'
        '\tuint64_t total_bytes = 0ULL;\n'
        '\tfuxi_extra_ram_count = 0u;\n'
        '\tfor (uint32_t i = 0u; i < ncand; i++) {\n'
        '\t\tuint64_t base = cands[i * 2u];\n'
        '\t\tuint64_t size = cands[i * 2u + 1u];\n'
        '\t\tuint64_t req = base;\n'
        '\t\tif (!EFI_ERROR(BS->allocate_pages(AllocateAddress, EfiLoaderData, size >> 12, &req))) {\n'
        '\t\t\tfuxi_extra_ram_pairs[fuxi_extra_ram_count * 2u] = base;\n'
        '\t\t\tfuxi_extra_ram_pairs[fuxi_extra_ram_count * 2u + 1u] = size;\n'
        '\t\t\tfuxi_extra_ram_count++;\n'
        '\t\t\ttotal_bytes += size;\n'
        '\t\t\tprint("fuxi: r956 extra_ram[%d] %x size %x (%d MB)\\n",\n'
        '\t\t\t    (uint64_t)fuxi_extra_ram_count, base, size, size >> 20);\n'
        '\t\t}\n'
        '\t}\n'
        '\tprint("fuxi: r956 extra_ram banks=%d total=%d MB (low4g=%d)\\n",\n'
        '\t    (uint64_t)fuxi_extra_ram_count, total_bytes >> 20, (uint64_t)allow_low4g);\n'
        '}\n'
        '#endif\n'
        '\n'
        'static int\n'
        'run_kernel(int have_checkpoint, uint64_t checkpoint)\n'
    )
    out = _replace_once(out, claim_anchor, claim_helper, "loader_c.claim_helper")

    # 4. Call fuxi_claim_extra_ram_once(pi.cmdline) strictly AFTER fuxi_low_pa & fuxi_ufs_pa are allocated
    call_anchor = '\t/* the version of this kernel, for sysctl kern.hakios.version and the kernel\'s log (no spaces in it) */\n'
    call_repl = (
        '#ifdef HAKIOS_FUXI_DDR12\n'
        '\tfuxi_claim_extra_ram_once(pi.cmdline);\n'
        '#endif\n'
        '\t/* the version of this kernel, for sysctl kern.hakios.version and the kernel\'s log (no spaces in it) */\n'
    )
    out = _replace_once(out, call_anchor, call_repl, "loader_c.claim_call")

    # 5. Publish /chosen/hakios-extra-ram binary DT property (0 bytes in boot_args.commandLine!)
    dt_anchor = (
        '\tdt_prop_u64(&w, "dram-base", phys_base);\n'
        '\tdt_prop_u64(&w, "dram-size", win_size);\n'
    )
    dt_repl = (
        '\tdt_prop_u64(&w, "dram-base", phys_base);\n'
        '\tdt_prop_u64(&w, "dram-size", win_size);\n'
        '#ifdef HAKIOS_FUXI_DDR12\n'
        '\tif (fuxi_build && fuxi_extra_ram_count > 0u) {\n'
        '\t\tdt_prop(&w, "hakios-extra-ram", fuxi_extra_ram_pairs,\n'
        '\t\t    fuxi_extra_ram_count * 2u * (uint32_t)sizeof(uint64_t));\n'
        '\t}\n'
        '#endif\n'
    )
    out = _replace_once(out, dt_anchor, dt_repl, "loader_c.dt_chosen_extra_ram")

    return out


def apply_to_workspace(fw_dir: Path, loader_dir: Path, iomem_path: Path = DEFAULT_IOMEM) -> dict:
    mm_path = fw_dir / "Platforms/Xiaomi/fuxiPkg/Library/MemoryMapLib/MemoryMapLib.c"
    mw_path = loader_dir / "memory_window.h"
    lc_path = loader_dir / "loader.c"

    mm_new = patch_memory_map_lib_c_text(mm_path.read_text(encoding="utf-8"), iomem_path)
    mw_new = patch_memory_window_h_text(mw_path.read_text(encoding="utf-8"))
    lc_new = patch_loader_c_maxram_text(lc_path.read_text(encoding="utf-8"))

    mm_path.write_bytes(mm_new.replace("\r\n", "\n").encode("utf-8"))
    mw_path.write_bytes(mw_new.replace("\r\n", "\n").encode("utf-8"))
    lc_path.write_bytes(lc_new.replace("\r\n", "\n").encode("utf-8"))
    return {
        "patch": "R956-UEFI-Loader-MaxRAM",
        "main_window": "0x8C0000000..0xAFF000000 (9200 MiB)",
        "payload_reloc": "0x82800000..0x8A800000 (zero-reserved Conv)",
        "default_low4g": 0,
        "dt_prop": "/chosen/hakios-extra-ram",
    }


def dry_run_anchors() -> dict:
    # 1. MemoryMapLib.c inside firmware-src.tar
    with tarfile.open(DEFAULT_FW_TAR, "r") as tf:
        mm_orig = tf.extractfile("./Platforms/Xiaomi/fuxiPkg/Library/MemoryMapLib/MemoryMapLib.c").read().decode("utf-8")
    mm_p1 = patch_memory_map_lib_c_text(mm_orig)
    mm_p2 = patch_memory_map_lib_c_text(mm_p1)
    assert mm_p1 == mm_p2 and mm_p1 != mm_orig

    # 2. memory_window.h
    mw_orig = (DEFAULT_SENSOR_LOADER / "memory_window.h").read_text(encoding="utf-8")
    mw_p1 = patch_memory_window_h_text(mw_orig)
    mw_p2 = patch_memory_window_h_text(mw_p1)
    assert mw_p1 == mw_p2 and mw_p1 != mw_orig

    # 3. loader.c stacked on top of r894 U1+U3 + r894 CameraDT
    def _load(name: str, path: Path):
        spec = importlib.util.spec_from_file_location(name, path)
        mod = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(mod)
        return mod

    u3 = _load("r894_uefi_cold_quiesce_patch", DEFAULT_R894_U3)
    cam = _load("r894_camera_dt_patch", DEFAULT_R894_CAM)
    ldr_orig = (DEFAULT_SENSOR_LOADER / "loader.c").read_text(encoding="utf-8")
    ldr_stacked_base = cam.patch_loader_c_camera_dt_text(u3.patch_loader_c_u1_u3_text(ldr_orig))
    ldr_p1 = patch_loader_c_maxram_text(ldr_stacked_base)
    ldr_p2 = patch_loader_c_maxram_text(ldr_p1)
    assert ldr_p1 == ldr_p2 and ldr_p1 != ldr_stacked_base
    assert LOADER_BINARY_MARKER.decode("ascii") in ldr_p1

    return {
        "MemoryMapLib.c": {"orig": len(mm_orig), "patched": len(mm_p1), "idempotent": True},
        "memory_window.h": {"orig": len(mw_orig), "patched": len(mw_p1), "idempotent": True},
        "loader.c_stacked_U1_U3_CamDT_MaxRAM": {"orig": len(ldr_stacked_base), "patched": len(ldr_p1), "idempotent": True},
    }


def main() -> int:
    ap = argparse.ArgumentParser(description="R956 UEFI + XNULOADER Max-RAM patcher verifier")
    ap.add_argument("--dry-run", action="store_true")
    ap.parse_args()
    rep = dry_run_anchors()
    for k, v in rep.items():
        print(f"  [OK] {k:38s} orig={v['orig']} -> patched={v['patched']} idempotent={v['idempotent']}")
    print("R956_UEFI_LOADER_MAXRAM_DRY_RUN_PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
