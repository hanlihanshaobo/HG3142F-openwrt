#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Exercise native profile discovery and board defaults without touching .config.
set -euo pipefail
cd "$(dirname "$0")/.."
b=target/linux/bcmbca
t=$(mktemp -d)
trap 'rm -rf "$t"' EXIT
cp -R "$b/image" "$t/"
mkdir "$t/dts" "$t/chosen"

profiles() {
	make -s -r -C "$t/image" TOPDIR="$PWD" BOARD=bcmbca SUBTARGET="$1" DUMP=1
}
for soc in 6856 6858; do
	cat >"$t/dts/bcm$soc-example-gateway-$soc.dts" <<EOF
/dts-v1/;
/ {
	compatible = "example,gateway-$soc", "brcm,bcm$soc";
	chosen {
		openwrt,lan-ports = "eth0", "eth1";
		openwrt,wan-port = "eth2";
	};
};
EOF
done
profiles armv7 >"$t/arm"
profiles generic >"$t/arm64"
grep -Fxq 'Target-Profile: DEVICE_fiberhome_hg3142f' "$t/arm"
[[ $(grep -c '^Target-Profile:' "$t/arm") == 1 ]]
for name in tianyi_tewa_1108v fiberhome_hg5382a3 sony_nsd_g3000t; do
	grep -Fxq "Target-Profile: DEVICE_$name" "$t/arm64"
done
for soc in 6856 6858; do
	grep -Fxq "Target-Profile: DEVICE_example_gateway_$soc" "$t/arm64"
	grep -Fxq "Target-Profile-SupportedDevices: example,gateway-$soc" "$t/arm64"
done
cp "$t/dts/bcm6856-example-gateway-6856.dts" "$t/dts/bcm6858-example-gateway-6856.dts"
if profiles generic >"$t/duplicate" 2>&1; then
	echo "Accepted duplicate profile" >&2
	exit 1
fi
grep -q 'Duplicate BCMBCA profile' "$t/duplicate"

# Substitute a fake /chosen tree and log the UCI calls, without touching Flash.
printf 'eth0\0eth1\0' >"$t/chosen/openwrt,lan-ports"
printf 'eth2\0' >"$t/chosen/openwrt,wan-port"
board_name() { echo example,gateway-6856; }
board_config_update() { :; }
board_config_flush() { :; }
ucidef_set_interface_lan() { echo "lan:$1"; }
ucidef_set_interface_wan() { echo "wan:$1"; }
sed -e '/^\. \/lib\//d' -e "s|/proc/device-tree/chosen|$t/chosen|g" \
	"$b/generic/base-files/etc/board.d/02_network" >"$t/network"
[[ $(. "$t/network") == $'lan:eth0 eth1\nwan:eth2' ]]
rm "$t/chosen/openwrt,wan-port"
[[ $(. "$t/network") == 'lan:eth0 eth1' ]]

sed "s|/proc/device-tree/chosen|$t/chosen|g" \
	"$b/generic/base-files/lib/upgrade/platform.sh" >"$t/upgrade"
. "$t/upgrade"
export_fitblk_bootdev() { CI_METHOD=ubi; CI_KERNPART=$volume; CI_UBIPART=image; }
nand_find_ubi() { echo ubi0; }
nand_find_volume() { echo ubi0_25; }
volume=owrt
if bcmbca_fit_layout; then exit 1; fi
printf 'owrt\0' >"$t/chosen/openwrt,ubi-fit-volume"
bcmbca_fit_layout
volume=bootfs1
if bcmbca_fit_layout; then exit 1; fi
volume=owrt
nand_find_volume() { :; }
if bcmbca_fit_layout; then exit 1; fi
. "$b/armv7/base-files/lib/upgrade/platform.sh"
if platform_do_upgrade dummy; then exit 1; fi
echo 'BCMBCA profiles, LAN/WAN defaults and upgrade guards: OK'
