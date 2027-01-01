#!/bin/bash
# Use the OpenWrt-built zImage with its embedded initramfs, before uImage wrapping.
set -euo pipefail
dirs=(sources/openwrt/build_dir/target-arm*/linux-bcmbca_generic)
test "${#dirs[@]}" = 1
k="${dirs[0]}"
z="$k/zImage-initramfs"
dtb="$k/image-bcm96855-mb4784w.dtb"
test -s "$z"
test -s "$dtb"
test "$(fdtget "$dtb" /bus@ff800000/nand-controller@1800 status)" = disabled
test "$(stat -c%s "$z")" -lt 15728640
test "$(stat -c%s "$z")" -gt 4500000
mkdir -p out
cp "$k/linux-6.18.60/.config" out/kernel.config
cp "$z" out/zImage-initramfs
cp "$dtb" out/hg3142f.dtb
python3 tools/fit_build.py "$z" "$dtb" out/hg3142f-cfe2-full.itb
fdtget out/hg3142f-cfe2-full.itb /configurations/conf@1 kernel
cpio --quiet -it <"$k/linux-6.18.60/usr/initramfs_data.cpio" | sed 's|^\./||' >out/initramfs.manifest
grep -Fxq init out/initramfs.manifest
unsquashfs -l "$k/root.squashfs" >out/root.manifest
for path in sbin/init sbin/procd sbin/netifd www/cgi-bin/luci usr/sbin/dnsmasq \
            usr/sbin/dropbear usr/sbin/uhttpd etc/init.d/cfe2 etc/rc.d/S17cfe2 \
            lib/modules/6.18.60/{hg_cfe2_net,hg_cfe2_probe,bcm_reboot}.ko; do
    grep -Fxq "$path" out/initramfs.manifest || { echo "Missing $path"; exit 1; }
done
unsquashfs -cat "$k/root.squashfs" etc/config/network | grep -F "list ports 'cfe0'"
git rev-parse HEAD >out/firmware.commit
git -C sources/openwrt rev-parse HEAD >out/openwrt.commit
sha256sum out/hg3142f-cfe2-full.itb
