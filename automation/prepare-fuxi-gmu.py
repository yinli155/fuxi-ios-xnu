#!/usr/bin/env python3
"""Adapt the pinned source generator to board-verified Fuxi windows and firmware."""
import hashlib
import json
from pathlib import Path
import shutil


root = Path('/mnt/e/ios2')
refs = root / 'reference'
source = next(refs.glob('UniXNU-sheng-5529962632cc44ec0eb28b954965d2041cd7ec60'))
upstream = next(refs.glob('UniXNU-6ae4c252937ae1920ab68eaded10fc78447e0194'))
stage = root / 'scratch/fuxi-adreno-host/compat'
output = stage / 'include'
board = json.loads((root / 'evidence/fuxi-adreno740-board.json').read_text())
firmware = refs / 'fuxi-stock-adreno/gmu_gen70200.bin'
dtb = root / 'evidence/fuxi-android-live.dtb'
if hashlib.sha256(dtb.read_bytes()).hexdigest() != board['dtb_sha256']:
    raise SystemExit('Fuxi board data does not match the device tree')

pins = json.loads((upstream / 'scripts/data/adreno-inputs.json').read_text())
fw = pins['firmware']['files']['qcom/gmu_gen70200.bin']
if fw['sha256'] != hashlib.sha256(firmware.read_bytes()).hexdigest() or fw['bytes'] != firmware.stat().st_size:
    raise SystemExit('Fuxi GMU and reference firmware differ')
(stage / 'scripts/data').mkdir(parents=True, exist_ok=True)
(stage / 'scripts/data/adreno-inputs.json').write_text(json.dumps(pins))
(stage / 'build').mkdir(exist_ok=True)

generator = (source / 'scripts/prepare-sheng-gmu.py').read_text()
start = generator.index(' subprocess.run([sys.executable')
end = generator.index(' # cx_mem is the CX', start)
board_binding = ''' dtb=FUXI_DTB
 ordered=['gmu','rscc','gmu_pdc','kgsl_3d0_reg_memory','cx_mem']
 windows=[dict(base=int(w['base'],16),bytes=int(w['size'],16)) for w in FUXI_WINDOWS]
'''
generator = generator[:start] + board_binding + generator[end:]
resources = board['native_adreno_windows']
namespace = {'__file__': str(stage / 'scripts/prepare-fuxi-gmu-stage.py'),
             '__name__': 'fuxi_gmu', 'FUXI_DTB': dtb,
             'FUXI_WINDOWS': resources['gmu'] + resources['gpu']}
exec(compile(generator, str(source / 'scripts/prepare-sheng-gmu.py'), 'exec'), namespace)
folder, report = namespace['prepare']()
shutil.copyfile(folder / 'ShengGmuSource.h', output / 'ShengGmuSource.h')
(root / 'evidence/fuxi-adreno740-gmu-source.json').write_text(json.dumps(report, indent=2) + '\n')
