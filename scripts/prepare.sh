#!/bin/sh
# prepare.sh — 拉取上游 OpenWrt 源码，叠加本仓库的 files/ 与 package/
#
# 用法：sh scripts/prepare.sh [目标目录，默认 sources/openwrt]
# 环境：OPENWRT_REF（默认 v21.02.7）、OPENWRT_URL
set -eu

REPO_ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
DEST="${1:-$REPO_ROOT/sources/openwrt}"
REF="${OPENWRT_REF:-v21.02.7}"
URL="${OPENWRT_URL:-https://github.com/openwrt/openwrt.git}"

echo "==> OpenWrt: $URL @ $REF"
echo "==> 目标目录: $DEST"

if [ -d "$DEST/.git" ]; then
	git -C "$DEST" fetch --depth 1 origin "$REF"
	git -C "$DEST" checkout -q --detach FETCH_HEAD
else
	rm -rf "$DEST"
	mkdir -p "$DEST"
	git -C "$DEST" init -q
	git -C "$DEST" remote add origin "$URL"
	git -C "$DEST" fetch --depth 1 origin "$REF"
	git -C "$DEST" checkout -q -b hg3142f FETCH_HEAD
fi

echo "==> 叠加 package/"
for p in "$REPO_ROOT"/package/*/; do
	[ -f "$p/Makefile" ] || continue
	name=$(basename "$p")
	rm -rf "$DEST/package/$name"
	cp -a "$p" "$DEST/package/$name"
	echo "    + package/$name"
done

echo "==> 叠加 files/（OpenWrt 自定义文件目录，构建时合并进 rootfs）"
rm -rf "$DEST/files"
cp -a "$REPO_ROOT/files" "$DEST/files"
# git 在 Windows 上可能丢执行位，这里统一修正
find "$DEST/files" -type f \( -path '*/init.d/*' -o -path '*/uci-defaults/*' \) -exec chmod 755 {} +

echo "==> feeds"
cd "$DEST"
./scripts/feeds update -a
./scripts/feeds install -a

echo "==> 完成"
