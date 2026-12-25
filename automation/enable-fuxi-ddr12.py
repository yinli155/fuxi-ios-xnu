from pathlib import Path
root = Path('/mnt/e/ios2')
def edit(path, needle, replacement):
    p = root / path
    text = p.read_text()
    if text.count(needle) != 1:
        raise SystemExit(f'Unexpected source: {p}')
    p.write_text(text.replace(needle, replacement))
edit('hakios-xnu-kernel/xnuloader/memory_window.h', '#define FUXI_RAM_HI 0xa00000000ULL', '''#ifdef HAKIOS_FUXI_DDR12
#define FUXI_RAM_HI 0xa80000000ULL
#else
#define FUXI_RAM_HI 0xa00000000ULL
#endif''')
edit('hakios-xnu-kernel/xnuloader/build.sh', '  flags+=(-DHAKIOS_PLATFORM_FUXI)', '''  flags+=(-DHAKIOS_PLATFORM_FUXI)
  if [ "${FUXI_DDR12:-0}" = 1 ]; then flags+=(-DHAKIOS_FUXI_DDR12); fi''')
edit('scratch/build-fuxi-firmware.sh', 'fetch_tree Mu_Basecore "$edk2"', '''# The 12 GiB map is restricted to the captured Fuxi unit and stops before its upper reservations.
map_path=Platforms/Xiaomi/fuxiPkg/Library/MemoryMapLib/MemoryMapLib.c
map_source=$ref/uefi-fuxi/$map_path
map_output=$uefi/$map_path
if [ "${FUXI_DDR12:-0}" = 1 ]; then
    python3 "$root/scratch/stage-fuxi-ddr12-map.py" "$map_source" "$map_output"
else
    cmp -s "$map_source" "$map_output" || cp -- "$map_source" "$map_output"
fi
fetch_tree Mu_Basecore "$edk2"''')
edit('hakios-xnu-kernel/devices/fuxi/pack.py', '    if args.all_cores:\n        report["smp_cores"] = 8', '''    if args.all_cores:
        report["smp_cores"] = 8
    if args.ddr12:
        report["fuxi_ddr12"] = True''')
edit('hakios-xnu-kernel/devices/fuxi/pack.py', '    parser.add_argument("--all-cores"', '''    parser.add_argument("--ddr12", action="store_true", help="build for the verified 12 GiB Fuxi unit")
    parser.add_argument("--all-cores"''')
edit('hakios-xnu-kernel/devices/fuxi/pack.py', '    if args.all_cores and not (', '''    if args.ddr12 and not args.all_cores:
        parser.error("--ddr12 requires --all-cores")
    if args.all_cores and not (''')
edit('scratch/pack-fuxi-embedded-image.sh', 'case "${FUXI_GPU_PROBE:-0}" in', '''if [ "${FUXI_DDR12:-0}" = 1 ]; then bootstrap+=(--ddr12); fi
case "${FUXI_GPU_PROBE:-0}" in''')
edit('scratch/fuxi-r09-probe.ps1', '    $bootId = Read-FuxiAndroid $serial', '''    if ($manifest['fuxi_ddr12']) {
        $memory = Read-FuxiAndroid $serial 'head -n 1 /proc/meminfo'
        if ($memory -notmatch '^MemTotal:\\s+([0-9]+) kB' -or [int64]$Matches[1] -lt 11000000) {
            throw 'The 12 GiB Fuxi image requires this unit to report the verified RAM capacity.'
        }
    }
    $bootId = Read-FuxiAndroid $serial''')
edit('scratch/read-fuxi-usb-log.py', '''            if window and requested and window.groups() == requested.groups():
                result["efi_max_contiguous_bytes"] = int(window[2], 16)''', '''            if window and requested and window[1] == requested[1]:
                limit = 6 << 30
                claimed = int(window[2], 16)
                if claimed == min(int(requested[2], 16), limit):
                    result["efi_max_contiguous_bytes"] = claimed''')
