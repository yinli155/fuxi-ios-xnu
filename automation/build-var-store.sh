#!/bin/bash
# Build userland/src/var_store.c for the phone with the installed clang + ld64.lld (no cctools ld64 here).
set -euo pipefail
cd /mnt/e/ios2/hakios-xnu-kernel/userland
O=/tmp/vs
rm -rf $O; mkdir -p $O
H=../xnu-deps/hostinc/xnu_clang_compat.h
test -f $H || H=$(find .. -maxdepth 4 -name xnu_clang_compat.h | head -1)
echo "compat header: $H"
F="-target arm64-apple-ios16.5 -Os -static -nostdlib -ffreestanding -fno-stack-protector -fno-builtin -w"
clang $F -include "$H" -Ilibmini -c libmini/mini.c -o $O/mini.o
clang $F -c libmini/start.S -o $O/start.o
clang $F -include "$H" -Ilibmini -c src/var_store.c -o $O/var_store.o
clang $F --ld-path=/opt/unixnu-linux/CommandLineTools/usr/bin/ld -Wl,-e,_start -Wl,-pagezero_size,0x100000000 \
    -o $O/var_store $O/var_store.o $O/mini.o $O/start.o
ls -l $O
file $O/var_store ../prebuilt/userland/init 2>/dev/null || true
