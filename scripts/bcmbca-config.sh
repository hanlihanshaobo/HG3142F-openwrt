#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Select one board using the DTS basename. Run from the build root.
set -euo pipefail
stem=${1%.dts}
[[ $stem =~ ^bcm685[568]-[a-z0-9]+-[a-z0-9]+(-[a-z0-9]+)*$ &&
   -f target/linux/bcmbca/dts/$stem.dts ]] || {
	echo "Unknown BCMBCA DTS: $stem" >&2
	exit 1
}
sub=generic
id=${stem#*-}
profile=${id//-/_}
case "$stem" in
	bcm6855-fiberhome-hg3142f) sub=armv7; preset=fiberhome-hg3142f ;;
	bcm6856-tianyi-tewa-1108v) preset=bcm685xx ;;
	bcm6856-fiberhome-hg5382a3) preset=fiberhome-hg5382a3 ;;
	bcm6858-sony-g3000t) preset=sony-g3000t; profile=sony_nsd_g3000t ;;
	bcm6856-*|bcm6858-*) preset= ;;
	*) echo "No ARMv7 board definition for $stem" >&2; exit 1 ;;
esac
device="CONFIG_TARGET_bcmbca_${sub}_DEVICE_${profile}"
if [[ -n $preset ]]; then
	cp "configs/$preset.config" .config
else
	cat >.config <<EOF
CONFIG_TARGET_bcmbca=y
CONFIG_TARGET_bcmbca_generic=y
$device=y
CONFIG_TARGET_ROOTFS_INITRAMFS=y
CONFIG_TARGET_INITRAMFS_COMPRESSION_ZSTD=y
CONFIG_TARGET_ROOTFS_SQUASHFS=y
CONFIG_PACKAGE_luci=y
CONFIG_PACKAGE_dropbear=y
EOF
fi
make defconfig
grep -Fxq "$device=y" .config
grep -Fxq CONFIG_TARGET_ROOTFS_INITRAMFS=y .config
if [[ $sub == armv7 ]]; then
	grep -Fxq 'CONFIG_ARCH="arm"' .config
	for pkg in kmod-bcm6855-cfe2 kmod-bcm6855-reboot dnsmasq dropbear firewall4; do
		grep -Fxq "CONFIG_PACKAGE_$pkg=y" .config
	done
else
	grep -Fxq 'CONFIG_ARCH="aarch64"' .config
	grep -Fxq CONFIG_PACKAGE_fitblk=y .config
fi
echo "bcmbca/$sub: $stem -> $profile"
