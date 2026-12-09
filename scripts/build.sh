#!/bin/sh
# build.sh — 一条命令构建完整固件
#
#   sh scripts/build.sh
#
# 产物（out/）：
#   rootfs1-419.squashfs        槽 1 rootfs（squashfs/xz）
#   hg3142f-slot1-full.pkg      HGUP 完整固件包（bootfs1 + rootfs1，新机/整槽恢复）
#   hg3142f-rootfs.pkg          HGUP 仅 rootfs 包（日常升级）
#   SHA256SUMS
set -eu

REPO_ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
SRC="$REPO_ROOT/sources/openwrt"
JOBS="${JOBS:-$(nproc 2>/dev/null || echo 4)}"

sh "$REPO_ROOT/scripts/prepare.sh" "$SRC"

echo "==> 应用 defconfig"
cd "$SRC"
cp "$REPO_ROOT/configs/hg3142f-419.config" .config
make defconfig

# defconfig 可能丢掉 feeds 里的包，强制再补一次
for p in luci luci-base luci-mod-admin-full luci-mod-network luci-mod-status \
         luci-mod-system luci-app-firewall luci-app-opkg \
         luci-i18n-base-zh-cn luci-i18n-firewall-zh-cn luci-i18n-opkg-zh-cn \
         luci-theme-bootstrap luci-lib-base luci-lib-jsonc luci-lib-nixio \
         rpcd rpcd-mod-luci hg3142f-cfgstore luci-app-hg3142f-pon; do
	grep -q "^CONFIG_PACKAGE_$p=y" .config || echo "CONFIG_PACKAGE_$p=y" >> .config
done
yes "" | make defconfig

echo "==> 关键包检查"
for p in luci-base uhttpd rpcd hg3142f-cfgstore luci-app-hg3142f-pon; do
	grep -q "^CONFIG_PACKAGE_$p=y" .config || { echo "错误: $p 未选中"; exit 1; }
done
grep -qx 'CONFIG_TARGET_bcm53xx=y' .config || { echo "错误: target 未选中"; exit 1; }
grep -qx 'CONFIG_TARGET_bcm53xx_generic=y' .config || { echo "错误: subtarget 未选中"; exit 1; }

echo "==> 编译（-j$JOBS）"
# 部分设备镜像受 2M 分区限制会在 image 阶段报错，不影响 rootfs；这里只要求 root-bcm53xx
make -j"$JOBS" 2>&1 | tee "$REPO_ROOT/build.log" | tail -60 || true

T=$(find "$SRC/build_dir" -maxdepth 3 -type d -name 'root-bcm53xx' 2>/dev/null | head -1)
[ -n "$T" ] && [ -d "$T" ] || { echo "错误: 没生成 root-bcm53xx（见 build.log）"; exit 1; }

echo "==> 组装镜像"
sh "$REPO_ROOT/scripts/assemble.sh" "$T"
