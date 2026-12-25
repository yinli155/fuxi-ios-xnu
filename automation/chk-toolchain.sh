#!/bin/bash
ls -la /mnt/x/linux/deps/theos/toolchain/linux/iphone/bin/ld 2>&1
ls -la /mnt/e/ios2/scratch/native 2>&1 | head -n 5
grep -rn -a -E 'scratch/native' /mnt/e/ios2/HANDOFF_FUXI.md /mnt/e/ios2/PORT_PROGRESS.md 2>/dev/null | tail -n 5 | cut -c1-220
