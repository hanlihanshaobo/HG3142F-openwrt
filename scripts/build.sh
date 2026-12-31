#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
set -eu
cd "$(dirname "$0")/.."

jobs=${JOBS:-$(nproc)}
case "$jobs" in ''|0*|*[!0-9]*) echo "Invalid JOBS: $jobs" >&2; exit 1;; esac

(cd vendor && sha256sum -c SHA256SUMS)
python3 scripts/test-hg3142f-cfgstore.py
cp configs/fiberhome-hg3142f.config .config
make defconfig
for symbol in TARGET_bcmbca_generic_DEVICE_fiberhome_hg3142f LINUX_4_19 \
	PACKAGE_hg3142f-vendor PACKAGE_hg3142f-cfgstore PACKAGE_luci-app-hg3142f-pon \
	PACKAGE_luci-i18n-base-zh-cn PACKAGE_firewall PACKAGE_uhttpd-mod-ubus; do
	grep -qx "CONFIG_$symbol=y" .config || { echo "Missing CONFIG_$symbol" >&2; exit 1; }
done
if grep -E '^CONFIG_PACKAGE_kmod-.*=[ym]$' .config; then
	echo 'Upstream kmods are incompatible with the FiberHome kernel' >&2
	exit 1
fi

prefix=bin/targets/bcmbca/generic/openwrt-bcmbca-generic-fiberhome_hg3142f-squashfs
rm -f "$prefix"-rootfs.bin "$prefix"-rootfs.pkg "$prefix"-slot1-full.pkg
# Preserve make's exit status even when streaming logs in Actions.
bash -o pipefail -c 'make -j"$1" 2>&1 | tee build.log' build "$jobs"

stage=$(mktemp -d ./out.tmp.XXXXXX)
trap 'rm -rf "$stage"' EXIT
cp "$prefix-rootfs.bin" "$stage/rootfs1-419.squashfs"
cp "$prefix-slot1-full.pkg" "$stage/hg3142f-slot1-full.pkg"
cp "$prefix-rootfs.pkg" "$stage/hg3142f-rootfs.pkg"
python3 scripts/verify-hg3142f.py "$stage"
(
	cd "$stage"
	sha256sum rootfs1-419.squashfs hg3142f-slot1-full.pkg hg3142f-rootfs.pkg > SHA256SUMS
)
mkdir -p out
mv "$stage"/* out/
