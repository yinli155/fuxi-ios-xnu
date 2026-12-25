import pathlib, plistlib, struct, importlib.util, importlib.machinery

cs_path = pathlib.Path("/usr/local/bin/codesign")
spec = importlib.util.spec_from_loader("codesign_mod", importlib.machinery.SourceFileLoader("codesign_mod", str(cs_path)))
mod = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mod)

for sample in [
    "/root/clean_build/rootfs_orig/usr/libexec/captiveagent",
    "/root/clean_build/rootfs_orig/usr/libexec/securityd",
    "/root/clean_build/rootfs_orig/System/Library/CoreServices/CacheDeleteAppContainerCaches",
]:
    d = pathlib.Path(sample).read_bytes()
    at = 32
    ncmds = struct.unpack_from("<I", d, 16)[0]
    so = ss = 0
    for _ in range(ncmds):
        c, sz = struct.unpack_from("<II", d, at)
        if c == 0x1D:
            so, ss = struct.unpack_from("<II", d, at+8)
        at += sz
    sb = d[so:so+ss]
    cnt = struct.unpack_from(">I", sb, 8)[0]
    blobs = {}
    for idx in range(cnt):
        bt, bo = struct.unpack_from(">II", sb, 12+idx*8)
        bm, bl = struct.unpack_from(">II", sb, bo)
        blobs[bt] = sb[bo+8:bo+bl]
    pl = plistlib.loads(blobs[5])
    reenc = mod.encode_der_entitlements(pl)
    orig = blobs[7]
    print(f"PARITY {pathlib.Path(sample).name}: match={reenc == orig} reenc_len={len(reenc)} orig_len={len(orig)}")
    if reenc != orig:
        for idx, (a, b) in enumerate(zip(reenc, orig)):
            if a != b:
                print(f"  first diff at {idx}: reenc={reenc[max(0,idx-8):idx+16].hex()} orig={orig[max(0,idx-8):idx+16].hex()}")
                break
