#!/usr/bin/env python3
import pathlib
import sys

mesa = pathlib.Path(sys.argv[1])

# 1. src/compiler/meson.build: add subdir('air') right after subdir('spirv')
p = mesa / "src/compiler/meson.build"
s = p.read_text()
if "subdir('air')" not in s:
    assert "subdir('spirv')" in s
    s = s.replace("subdir('spirv')", "subdir('spirv')\nsubdir('air')", 1)
    p.write_text(s)

# 2. src/meson.build: always enter subdir('freedreno') even with zero vulkan/gallium drivers
p = mesa / "src/meson.build"
s = p.read_text()
old = "if with_gallium_freedreno or with_freedreno_vk or with_tools.contains('freedreno')"
if old in s:
    s = s.replace(old, "if true # AdrenoZero-Metal pure IR3 compiler", 1)
    p.write_text(s)

# 3. src/freedreno/meson.build: pure compiler subdirs only (no drm, no vulkan, no computerator, no ds)
p = mesa / "src/freedreno/meson.build"
p.write_text("""# AdrenoZero-Metal pure freedreno/ir3 compiler-only build (0 Vulkan / 0 Turnip / 0 DRM)
inc_freedreno = include_directories(['.', './registers', './registers/adreno', './common'])
inc_freedreno_rnn = include_directories('rnn')
rnn_src_path = dir_source_root + '/src/freedreno/registers'
rnn_install_path = get_option('datadir') + '/freedreno/registers'
rnn_path = rnn_src_path + ':' + get_option('prefix') + '/' + rnn_install_path
install_fd_decode_tools = false
subdir('registers')
subdir('common')
subdir('isa')
subdir('ir3')
subdir('fdl')
""")

# 4. src/compiler/nir/meson.build: force full libnir (never nir_stub.c)
p = mesa / "src/compiler/nir/meson.build"
s = p.read_text()
if "if false # AdrenoZero-Metal full NIR" in s:
    s = s.replace("if false # AdrenoZero-Metal full NIR", "if with_nir_headers_only", 1)
if "with_nir_headers_only = false # AdrenoZero-Metal" not in s:
    assert "with_nir_headers_only = not with_gfx_compute or (" in s
    s = s.replace(
        "files_libnir = []",
        "with_nir_headers_only = false # AdrenoZero-Metal\nfiles_libnir = []",
        1,
    )
    p.write_text(s)

print("prep_mesa26: OK")
