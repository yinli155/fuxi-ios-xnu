"""Replay the Fuxi kernel link with the entire Adreno archive in a separate output."""
from pathlib import Path
import shlex
import subprocess

root = Path('/mnt/e/ios2')
obj = root / ('scratch/native/linux/build-core/xnu-src/xnu-8796.121.2/BUILD/obj/'
              'DEVELOPMENT_ARM64_BCM2837')
archive = root / 'scratch/fuxi-adreno-host/xnu/Adreno740/libAdreno740-fuxi.a'
out = root / 'scratch/fuxi-adreno-host/xnu/mach.fuxi-adreno-link'
recipe = root / 'evidence/fuxi-gpu-compile-recipe.log'
line, = [line for line in recipe.read_text().splitlines()
         if line.startswith('xnu-clang++ ') and ' -filelist link.filelist ' in line
         and 'mach.development.bcm2837.unstripped ' in line]
command = shlex.split(line)
command[command.index('-o') + 1] = str(out)
command.append(f'-Wl,-force_load,{archive}')
subprocess.run(command, cwd=obj, check=True)
print(out)
