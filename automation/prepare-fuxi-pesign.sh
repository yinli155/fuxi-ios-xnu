#!/bin/bash
set -euo pipefail

root=/mnt/e/ios2
disk=$root/scratch/native
if [ "$(findmnt -n -o SOURCE -T "$disk")" != X: ]; then
    mount -t drvfs X: "$disk" -o metadata,case=dir || test "$(findmnt -n -o SOURCE -T "$disk")" = X:
fi
tool=$disk/linux/pesign
mkdir -p "$tool"
cd "$root/reference"
sha256sum -c <<'SUMS'
362a0ca2da9de40f86159568d59cccbbea638e18cc8e4f1b0018d38d7e19d011  pesign_116-7_amd64.deb
e0e9f13e133de21b52fc2231e09102f01ed54f3530c8813a52bc9ce66744bc50  libefivar1t64_38-3.1build1_amd64.deb
e579e72d091f6c7a13f5a756c31065b15aae5b81840d61b069355aa2283c07b4  libnspr4_4.35-1.1build1_amd64.deb
e11fdf8c09a068d0f0c3fd90ed971253dfed7227cc20d3d487fd615d4771f1bb  libnss3_3.98-1ubuntu0.3_amd64.deb
SUMS
for package in pesign_116-7_amd64.deb libefivar1t64_38-3.1build1_amd64.deb \
        libnspr4_4.35-1.1build1_amd64.deb libnss3_3.98-1ubuntu0.3_amd64.deb; do
    dpkg-deb -x "$package" "$tool"
done
export LD_LIBRARY_PATH="$tool/usr/lib/x86_64-linux-gnu${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
"$tool/usr/bin/pesign" --hash --digest_type=sha256 --in "$root/artifacts/loader-fuxi-r04.efi"
