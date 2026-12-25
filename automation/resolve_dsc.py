#!/usr/bin/env python3
import pathlib, struct, bisect

DSC_DIR = pathlib.Path("/root/clean_build/cryptex-os/System/Library/Caches/com.apple.dyld")
MAIN = DSC_DIR / "dyld_shared_cache_arm64"

data = MAIN.read_bytes()
magic = data[:16].split(b'\0')[0]
mappingOff, mappingCnt, imagesOffOld, imagesCntOld = struct.unpack_from("<4I", data, 16)
imagesOff, imagesCnt = struct.unpack_from("<2I", data, 0x1c0)
subOff, subCnt = struct.unpack_from("<2I", data, 0x1c8)
print(f"magic={magic} mapping={hex(mappingOff)}x{mappingCnt} images={hex(imagesOff)}x{imagesCnt} subCaches={hex(subOff)}x{subCnt}")
# Check mappingWithSlideInfo or subCache entry size (usually 24 or 32 bytes in newer dyld4: uuid[16], vmOffset[8], suffix[32]?)
for off in range(0x1b0, 0x200, 8):
    print(f"  hdr+0x{off:03x}: {struct.unpack_from('<II', data, off)}")

# Load all subcache files and read their headers (mappingOffset, mappingCount)
# SubCache suffix guessing if needed, or inspect subOff bytes:
print("First 64 bytes at subOff:", data[subOff:subOff+64].hex())

# Build list of DSC files
files = [MAIN]
for i in range(1, 50):
    p = DSC_DIR / f"dyld_shared_cache_arm64.{i:02d}"
    if p.exists():
        files.append(p)
symf = DSC_DIR / "dyld_shared_cache_arm64.symbols"
if symf.exists():
    print("Found symbols subcache:", symf)

# Standard dyld_cache_image_info: address(Q), modTime(Q), inode(Q), pathFileOffset(I), pad(I) -> 32 bytes
imgs = []
offs = imagesOff if imagesCnt else imagesOffOld
cnt = imagesCnt if imagesCnt else imagesCntOld
for i in range(cnt):
    addr, mtime, inode, poff, pad = struct.unpack_from("<QQQII", data, offs + i * 32)
    end = data.find(b'\0', poff)
    path = data[poff:end].decode('utf-8', 'replace')
    imgs.append((addr, path))

imgs.sort()
for addr, path in imgs:
    if any(k in path for k in ("libsystem_kernel", "libdispatch", "ExternalAccessory", "CoreLocation", "CoreFoundation", "libobjc", "libsystem_c")):
        print(f"  IMG 0x{addr:x} {path}")

# Also map all file mappings from main + subcaches using dyld_cache_mapping_and_slide_info or dyld_cache_mapping_info
# Print first mapping entries in main
for i in range(mappingCnt):
    vm, sz, foff, maxp, initp = struct.unpack_from("<QQQII", data, mappingOff + i * 32)
    print(f"  MAIN map[{i}]: vm=0x{vm:x}..0x{vm+sz:x} foff=0x{foff:x}")
