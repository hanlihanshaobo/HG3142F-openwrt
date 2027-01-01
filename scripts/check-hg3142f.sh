#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Validate the actual native build outputs, including files embedded in zImage.
set -euo pipefail
out=bin/targets/bcmbca/armv7
fits=("$out"/*-fiberhome_hg3142f-initramfs-recovery.itb)
dirs=(build_dir/target-arm*/linux-bcmbca_armv7)
[[ ${#fits[@]} == 1 && -s ${fits[0]} && ${#dirs[@]} == 1 ]]
fit=${fits[0]}
k=${dirs[0]}
linux=("$k"/linux-6.18.*)
[[ ${#linux[@]} == 1 && -d ${linux[0]} ]]
version=${linux[0]##*/linux-}
[[ $(stat -c%s "$fit") -lt 15728640 ]]
! compgen -G "$out/*sysupgrade*" >/dev/null || exit 1
[[ $(fdtget "$fit" /configurations default) == conf@1 ]]
[[ $(fdtget "$fit" /configurations/conf@1 kernel) == kernel@1 ]]
[[ $(fdtget "$fit" /configurations/conf@1 fdt) == fdt@1 ]]
for attr in load entry; do
	[[ $(fdtget -tx "$fit" /images/kernel@1 "$attr") == 1000000 ]]
done
[[ $(fdtget "$fit" /images/kernel@1 arch) == arm ]]
[[ $(fdtget "$fit" /images/kernel@1 compression) == none ]]
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
dumpimage -T flat_dt -p 0 -o "$tmp/zImage" "$fit"
dumpimage -T flat_dt -p 1 -o "$tmp/board.dtb" "$fit"
cmp "$tmp/zImage" "$k/zImage-initramfs"
cmp "$tmp/board.dtb" "$k/image-bcm6855-fiberhome-hg3142f.dtb"
[[ $(fdtget "$tmp/board.dtb" /bus@ff800000/nand-controller@1800 status) == disabled ]]
[[ $(fdtget "$tmp/board.dtb" /ethernet@82000000 compatible) == brcm,bcm6855-cfe2 ]]
cp "${linux[0]}/.config" "$out/kernel.config"
for setting in BCM6855_CFE2=m BCM7038_WDT=y SERIAL_AMBA_PL011_CONSOLE=y HIGH_RES_TIMERS=y; do
	grep -Fxq "CONFIG_$setting" "$out/kernel.config"
done
if grep -Eq '^CONFIG_(BCM685[68]_XRDP|MTD_NAND_BRCMNAND|MTD_UBI)=[ym]' "$out/kernel.config"; then
	echo "Unexpected Flash or XRDP driver" >&2
	exit 1
fi
cpio --quiet -it <"${linux[0]}/usr/initramfs_data.cpio" | sed 's|^\./||' >"$out/initramfs.manifest"
for file in init sbin/init sbin/procd sbin/netifd www/cgi-bin/luci usr/sbin/dnsmasq \
	usr/sbin/dropbear usr/sbin/uhttpd etc/init.d/cfe2 etc/rc.d/S17cfe2 \
	etc/config/network lib/modules/"$version"/{bcm6855_cfe2,bcm6855_cfe2_probe,bcm_reboot}.ko; do
	grep -Fxq "$file" "$out/initramfs.manifest" || { echo "Missing $file" >&2; exit 1; }
done
sha256sum "$fit"
