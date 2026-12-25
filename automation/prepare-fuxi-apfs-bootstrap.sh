#!/bin/bash
set -euo pipefail

root=/mnt/e/ios2
disk=$root/scratch/native
repo=$root/hakios-xnu-kernel
art=$root/artifacts
rev=${1:?pass a new image revision}
[[ "$rev" =~ ^r[1-9][0-9]$ ]]
if [ "$(findmnt -n -o SOURCE -T "$disk")" != X: ]; then
    mount -t drvfs X: "$disk" -o metadata,case=dir || test "$(findmnt -n -o SOURCE -T "$disk")" = X:
fi
native=$disk/linux
work=$native/build-core
out=$native/fuxi-bootstrap-$rev
bootstrap=$art/fuxi-bootstrap-$rev.apfs
resident=$art/fuxi-resident-$rev.apfs
test ! -e "$bootstrap"
test ! -e "$resident"
mkdir -p "$out/root/sbin" "$out/root/dev"
export PYTHONDONTWRITEBYTECODE=1 TMPDIR=$native/tmp
cp -- "$repo/Makefile" "$work/Makefile"
cp -- "$repo/userland/src/hello.c" "$repo/userland/src/hello-entry.S" "$work/userland/src/"
make -C "$work" SHELL=/bin/bash hello
bash "$root/scratch/test-fuxi-hello-entry.sh" "$work/userland/hello"
install -m 755 "$work/userland/hello" "$out/root/sbin/init"
python3 "$repo/tools/apfs/mkapfs.py" -o "$bootstrap" "FuxiRamFixture=$out/root"
python3 "$repo/tools/apfs/apfs.py" cat "$bootstrap" /sbin/init | cmp - "$out/root/sbin/init"
cp -- "$art/fuxi-resident-r13.apfs" "$resident"
sha256sum "$out/root/sbin/init" "$bootstrap" "$resident"
