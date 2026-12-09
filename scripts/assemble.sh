#!/bin/sh
# assemble.sh — 把厂商 4.19 用户态合并进 OpenWrt rootfs，产出可刷镜像
#
# 用法：sh scripts/assemble.sh <root-bcm53xx 目录>
# 输入：vendor/rootfs-vendor.squashfs、vendor/pon/、vendor/bootfs1-vendor.fit
# 产物：out/rootfs1-419.squashfs、out/hg3142f-slot1-full.pkg、out/SHA256SUMS
set -eu

REPO_ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
SRC_DIR="${1:?用法: assemble.sh <root-bcm53xx>}"
OUT="$REPO_ROOT/out"
WORK="$REPO_ROOT/build/assemble"

echo "==> 准备目录"
rm -rf "$WORK" "$REPO_ROOT/build/vendor"
mkdir -p "$WORK" "$OUT"
cp -a "$SRC_DIR/." "$WORK/"
R="$WORK"

echo "==> 解包厂商 rootfs"
unsquashfs -no-exit-code -d "$REPO_ROOT/build/vendor" \
	"$REPO_ROOT/vendor/rootfs-vendor.squashfs" >/dev/null 2>&1 || true
V="$REPO_ROOT/build/vendor"
[ -d "$V" ] || { echo "错误: 厂商 rootfs 解包失败"; exit 1; }

echo "==> 合并厂商独有文件"
find "$V" -type f | sed "s|^$V/||" > "$REPO_ROOT/build/vendor-files.txt"
: > "$REPO_ROOT/build/vendor-only.txt"
while read -r p; do
	[ -e "$R/$p" ] || echo "$p" >> "$REPO_ROOT/build/vendor-only.txt"
done < "$REPO_ROOT/build/vendor-files.txt"
echo "    vendor $(wc -l < "$REPO_ROOT/build/vendor-files.txt") 个文件，缺失 $(wc -l < "$REPO_ROOT/build/vendor-only.txt") 个"
while read -r p; do
	mkdir -p "$R/$(dirname "$p")"
	cp -a "$V/$p" "$R/$p"
done < "$REPO_ROOT/build/vendor-only.txt"

echo "==> 厂商版关键文件覆盖"
# 注意：lib/libfstools.so 与 sbin/mount_root 必须用 OpenWrt 自己编译的版本
for p in etc/init.d/bcm-vendor etc/init.d/fastnetwork etc/init.d/gpio_switch \
         etc/init.d/clear_partialboot etc/init.d/led; do
	[ -e "$V/$p" ] && cp -a "$V/$p" "$R/$p"
done

echo "==> 厂商 rc.d 符号链接"
mkdir -p "$R/etc/rc.d"
for l in "$V"/etc/rc.d/*; do
	[ -e "$l" ] || continue
	b=$(basename "$l")
	tgt=$(readlink "$l" 2>/dev/null || true)
	if [ -n "$tgt" ]; then
		ln -sf "$tgt" "$R/etc/rc.d/$b"
	else
		cp -a "$l" "$R/etc/rc.d/$b"
	fi
done
[ -e "$R/etc/rc.d/S19bcm-vendor" ] || ln -sf ../init.d/bcm-vendor "$R/etc/rc.d/S19bcm-vendor"
ln -sf ../init.d/pon "$R/etc/rc.d/S99pon"
ln -sf ../init.d/hg3142f-model "$R/etc/rc.d/S99hg3142f-model"

echo "==> PON 运行文件"
mkdir -p "$R/root/pon"
cp -a "$REPO_ROOT"/vendor/pon/. "$R/root/pon/"

echo "==> uhttpd 走纯 CGI，移除 Lua 插件（避免 lua_prefix 噪音）"
rm -f "$R/usr/lib/uhttpd_lua.so"

echo "==> 补齐 i18n 的 opkg 状态条目"
for c in "$R"/usr/lib/opkg/info/luci-i18n-*.control; do
	[ -e "$c" ] || continue
	p=$(awk -F': ' '/^Package:/{print $2; exit}' "$c")
	[ -n "$p" ] || continue
	if ! grep -q "^Package: $p$" "$R/usr/lib/opkg/status"; then
		{ cat "$c"; echo "Status: install user installed"; echo "Installed-Time: 0"; echo; } >> "$R/usr/lib/opkg/status"
		echo "    + $p"
	fi
done

echo "==> 完整性检查"
echo "    rootfs 文件数: $(find "$R" -type f | wc -l)"
for f in www/cgi-bin/luci usr/lib/lua/luci/dispatcher.lua usr/lib/lua/luci/sgi/cgi.lua \
         usr/sbin/uhttpd sbin/rpcd lib/modules/4.19.235 etc/init.d/bcm-vendor \
         etc/rc.d/S19bcm-vendor etc/init.d/pon etc/rc.d/S99pon \
         etc/init.d/hg3142f-model etc/rc.d/S99hg3142f-model \
         etc/config/pon etc/config/network etc/config/uhttpd \
         etc/uci-defaults/89-hg3142f-factory-mac etc/uci-defaults/90-hg3142f-pon-wan \
         usr/sbin/hg3142f-cfgstore usr/sbin/hg3142f-pon-status \
         www/luci-static/resources/view/network/pon.js \
         usr/share/luci/menu.d/luci-app-hg3142f-pon.json \
         usr/share/rpcd/acl.d/luci-app-hg3142f-pon.json \
         root/pon/pon50-up.sh root/pon/fhdrv_gpon_drv.ko; do
	[ -e "$R/$f" ] || { echo "错误: 缺少 $f"; exit 1; }
done
grep -q "gpondef" "$R/etc/uci-defaults/90-hg3142f-pon-wan" || { echo "错误: WAN 绑定脚本异常"; exit 1; }
grep -q "option lang" "$R/etc/config/luci" 2>/dev/null && echo "    luci lang: $(grep 'option lang' "$R/etc/config/luci")"

echo "==> 打包 squashfs"
rm -f "$OUT/rootfs1-419.squashfs"
mksquashfs "$R" "$OUT/rootfs1-419.squashfs" \
	-noappend -comp xz -b 128K -Xdict-size 128K -no-xattrs -all-root >/dev/null
ls -l "$OUT/rootfs1-419.squashfs"

echo "==> 生成完整固件包（slot 1 = bootfs1 + rootfs1）"
python3 "$REPO_ROOT/scripts/make_update_pkg.py" \
	--slot 1 \
	--bootfs "$REPO_ROOT/vendor/bootfs1-vendor.fit" \
	--rootfs "$OUT/rootfs1-419.squashfs" \
	-o "$OUT/hg3142f-slot1-full.pkg"

echo "==> 生成仅 rootfs 包（日常升级）"
python3 "$REPO_ROOT/scripts/make_update_pkg.py" \
	--slot 1 \
	--rootfs "$OUT/rootfs1-419.squashfs" \
	-o "$OUT/hg3142f-rootfs.pkg"

echo "==> 校验和"
cd "$OUT"
sha256sum rootfs1-419.squashfs hg3142f-slot1-full.pkg hg3142f-rootfs.pkg > SHA256SUMS
cat SHA256SUMS

echo "==> 完成: $OUT"
