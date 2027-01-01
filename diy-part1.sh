#!/bin/bash
#
# 基于 P3TERX/Actions-OpenWrt 模板改造
# File name: diy-part1.sh
# Description: RTL9617C OpenWrt DIY script part 1（在 feeds update 之前运行，cwd = openwrt 根目录）
#
# 本仓库（Actions-OpenWrt-RTL9617C）用途：
#   把 crysister/rtl9617c-immortalwrt（默认 master 分支，也兼容 lyq1996/rtl9617c-openwrt refactor）编成固件，内置常用插件组合：
#     - RTL9617C 全套原生 PON / PE / QoS-v2 / FXS / WFO（来自 feeds/rtl9617c）
#     - luci-app-frpc + frpc（官方 luci / packages feed）
#     - luci-app-zerotier（官方 OpenWrt luci 缺此包，从 immortalwrt/luci 稀疏拉取）+ zerotier（官方 packages feed）
#

set -o pipefail

# 是否注入 FTTR 组件（workflow_dispatch 的 rtl9617c_fttr 开关，默认开）
ADD_FTTR="${ADD_FTTR:-true}"
# 是否注入 FXS 电话组件（workflow_dispatch 的 rtl9617c_fxs 开关，默认开）
ADD_FXS="${ADD_FXS:-true}"

echo "=========================================="
echo "拉取可选插件 (diy-part1.sh - RTL9617C)"
echo "=========================================="

# 修复 crysister/rtl9617c-immortalwrt 上游 image/Makefile 中的包名拼写错误：
# net/conntrack-tools 只产出 conntrack / conntrackd，没有名为 conntrack-tools 的包，
# 在 PER_DEVICE_ROOTFS=y 下会导致最后 apk 组装 rootfs 报 "conntrack-tools (no such package)"。
IMG_MK="target/linux/taurus/image/Makefile"
[ -f "$IMG_MK" ] || IMG_MK="target/linux/rtl9617c/image/Makefile"
if [ -f "$IMG_MK" ] && grep -qw 'conntrack-tools' "$IMG_MK"; then
  sed -i 's/\bconntrack-tools\b/conntrack/g' "$IMG_MK"
  echo "✅ 已修正 $IMG_MK 中的 conntrack-tools -> conntrack"
fi

# ---------------------------------------------------------
# 按机型硬件能力注入功能包（无 WiFi / 无电话 / 无 FTTR 的机型不带对应包）
#
# 上游 image/Makefile 已用 DEVICE_PACKAGES 把 WiFi 限定在带无线的机型；
# 这里把同样按硬件裁剪的 FXS 扩展包和 FTTR 包补进对应机型的 DEVICE_PACKAGES：
#   - FXS：仅带电话口的机型，补 kmod-sound-core / H.248 / LuCI / 中文
#   - FTTR：仅天邑 TYFZA1 四款（2.5G/4GE × FPGA/ASIC），补 openwrt-fttr + LuCI + 驱动
# 无 WiFi / 无电话 / 无 FTTR 的机型不会从全局配置继承这些包。
# 旧 fork（如 jsntit）没有汇总变量时跳过并发出 warning。
# ---------------------------------------------------------
if [ -f "$IMG_MK" ]; then
  PYTHONIOENCODING=utf-8 python3 - "$IMG_MK" <<'PY'
import re
import os
import sys

path = sys.argv[1]
s = open(path, encoding="utf-8").read()
add_fttr = os.environ.get("ADD_FTTR", "true").strip().lower() == "true"
add_fxs = os.environ.get("ADD_FXS", "true").strip().lower() == "true"

if "RTL9617C_FXS_PACKAGES :=" not in s:
    print("::warning::源码 image/Makefile 没有 RTL9617C_FXS_PACKAGES，跳过按机型功能包注入")
    sys.exit(2)

FTTR_VAR = "RTL9617C_TYFZA1_FTTR_PACKAGES"

if FTTR_VAR not in s:
    m = re.search(
        r"(?m)^RTL9617C_FXS_PACKAGES[ \t]*:=[ \t]*\\\n"
        r"[ \t]*audio-support kmod-rtl9617c-fxs rtl9617c-fxs-tools[ \t]*$",
        s,
    )
    if m:
        if add_fxs:
            replacement = (
                "RTL9617C_FXS_PACKAGES := \\\n"
                "\taudio-support kmod-sound-core kmod-rtl9617c-fxs rtl9617c-fxs-tools \\\n"
                "\trtl9617c-fxs-h248 luci-app-rtl9617c-fxs luci-i18n-rtl9617c-fxs-zh-cn\n"
            )
        else:
            replacement = "RTL9617C_FXS_PACKAGES :=\n"
        if add_fttr:
            replacement += (
                "\nRTL9617C_TYFZA1_FTTR_PACKAGES := \\\n"
                "\topenwrt-fttr luci-app-fttr kmod-tyfza1-cane-fpga\n"
            )
        s = s[:m.start()] + replacement + s[m.end():]
    elif "kmod-sound-core" not in s or "luci-app-rtl9617c-fxs" not in s:
        print("::error::RTL9617C_FXS_PACKAGES 定义与预期不符，无法注入机型功能包")
        sys.exit(1)

FTTR_DEVICES = [
    "tianyi_tyfza1_2p5g",
    "tianyi_tyfza1_4ge",
    "tianyi_tyfza1_2p5g_asic",
    "tianyi_tyfza1_4ge_asic",
]

for dev in (FTTR_DEVICES if add_fttr else []):
    start = s.find(f"define Device/{dev}\n")
    if start < 0:
        print(f"::error::image/Makefile 缺少 Device/{dev} 定义")
        sys.exit(1)
    end = s.find("\nendef", start)
    if end < 0:
        print(f"::error::image/Makefile Device/{dev} 缺少 endef")
        sys.exit(1)
    block = s[start:end]
    if FTTR_VAR in block:
        continue
    m = re.search(r"(?m)^[ \t]*DEVICE_PACKAGES[ \t]*:=[^\n]*", block)
    if not m:
        print(f"::error::image/Makefile Device/{dev} 缺少 DEVICE_PACKAGES")
        sys.exit(1)
    line = m.group(0).rstrip()
    if line.endswith("\\"):
        line = line[:-1].rstrip() + f" $({FTTR_VAR}) \\"
    else:
        line += f" $({FTTR_VAR})"
    block = block[:m.start()] + line + block[m.end():]
    s = s[:start] + block + s[end:]

# 自检：功能包分组与机型硬件能力必须一一对应，防止上游改动机型表后悄悄串台
CAPS = {
    "FXS": (
        "RTL9617C_FXS_PACKAGES",
        {
            "youhua_pt1500_h10_2p5g",
            "youhua_pt1570_h10_cu_2p5g",
            "youhua_pt1570_h10_ct_2p5g",
            "tianyi_tyfza1_2p5g",
            "tianyi_tyfza1_4ge",
            "tianyi_tyfza1_2p5g_asic",
            "tianyi_tyfza1_4ge_asic",
        },
    ),
    "WIFI": (
        "RTL9617C_WIFI_PACKAGES",
        {
            "youhua_pt1570_h10_cu_2p5g",
            "youhua_pt1570_h10_ct_2p5g",
            "tianyi_tyfza1_2p5g",
            "tianyi_tyfza1_4ge",
            "tianyi_tyfza1_2p5g_asic",
            "tianyi_tyfza1_4ge_asic",
            "tianyi_tyfca1_2p5g",
            "youhua_pt1570_r10_4ge",
        },
    ),
    "FTTR": (
        FTTR_VAR,
        set(FTTR_DEVICES) if add_fttr else set(),
    ),
}

blocks = {}
for m in re.finditer(r"(?ms)^define Device/([A-Za-z0-9_]+)\n(.*?)^endef", s):
    blocks[m.group(1)] = m.group(2)
if not blocks:
    print("::error::image/Makefile 中没有解析到任何 Device 定义")
    sys.exit(1)

for label, (var, expected) in CAPS.items():
    actual = {dev for dev, blk in blocks.items() if var in blk}
    missing = expected - actual
    extra = actual - expected
    if missing or extra:
        print(f"::error::image/Makefile {label} 机型分组与预期不符")
        if missing:
            print("::error::  缺少:", " ".join(sorted(missing)))
        if extra:
            print("::error::  多出:", " ".join(sorted(extra)))
        sys.exit(1)

open(path, "w", encoding="utf-8", newline="\n").write(s)
print(
    f"✅ 机型功能包注入完成（FXS={'on' if add_fxs else 'off'}, "
    f"FTTR={'on' if add_fttr else 'off'}），完成 WiFi/FXS/FTTR 机型分组自检"
)
PY
  rc=$?
  if [ "$rc" -eq 2 ]; then
    echo "⚠️  跳过按机型功能包注入（源码结构不同）"
  elif [ "$rc" -ne 0 ]; then
    exit 1
  fi
fi

PKG_DIR="package/custom"
mkdir -p "$PKG_DIR"

clone() {  # clone <url> <dir> [branch]
  local url="$1" dir="$2" br="$3"
  [ -d "$dir" ] && { echo "已存在，跳过: $dir"; return 0; }
  echo "--- git clone $url -> $dir ---"
  if [ -n "$br" ]; then
    git clone --depth 1 -b "$br" "$url" "$dir" 2>&1 | tail -3
  else
    git clone --depth 1 "$url" "$dir" 2>&1 | tail -3
  fi
  if [ -d "$dir" ]; then
    echo "✅ 克隆成功: $dir"
    return 0
  fi
  echo "::error::克隆失败: $url"
  return 1
}

# ---------------------------------------------------------
# FTTR feeds（设备：天邑 TYFZA1 / RTL9617C）
#
# 1) fengUi/PonWRT-TYFZA1-FTTR：只保留 tyfza1-fttr-olt（当前默认关闭，
#    留着方便切换）。它与下面两个包都会装 luci-app-fttr.json，不能同时开；
#    其余 4 个目录要么不是独立 OpenWrt 包，要么与新 feed 同名，全部清掉。
# 2) LazuliKao/openwrt-fttr @ feat/tianyi-tyfza1：Rust 后端 + TYFZA1 FPGA 驱动
# 3) crysister/luci-app-rtl9617c-fttr @ package：配套 LuCI 控制中心
# 这两个分支正是 crysister/rtl9617c-packages 里的子模块指向版本。
# ---------------------------------------------------------
FTTR_FEED="${GITHUB_WORKSPACE:-$PWD}/fttr-feed"
if [ ! -d "$FTTR_FEED" ]; then
  if ! clone https://github.com/fengUi/PonWRT-TYFZA1-FTTR.git "$FTTR_FEED" main; then
    echo "::error::FTTR feed 源码拉取失败"
    exit 1
  fi
fi
if [ -d "$FTTR_FEED/fttr" ]; then
  rm -rf "$FTTR_FEED/fttr/luci-app-fttr-src" \
         "$FTTR_FEED/fttr/tyfza1-fttr-ni" \
         "$FTTR_FEED/fttr/luci-app-fttr" \
         "$FTTR_FEED/fttr/openwrt-fttr"
  if ! grep -q 'src-link fttr ' feeds.conf.default; then
    echo "src-link fttr $FTTR_FEED/fttr" >> feeds.conf.default
    echo "✅ 已追加 FTTR feed: $FTTR_FEED/fttr"
  fi
  echo "   FTTR 可用包: $(find "$FTTR_FEED/fttr" -mindepth 1 -maxdepth 1 -type d -printf '%f ' 2>/dev/null)"
else
  echo "::error::$FTTR_FEED/fttr 不存在，FTTR feed 未添加"
  exit 1
fi

FTTR_CORE_FEED="${GITHUB_WORKSPACE:-$PWD}/fttr_core-feed"
# 优先使用 crysister/openwrt-fttr（已补充 TARGET_taurus || TARGET_rtl9617c 双目标支持）
if ! clone https://github.com/crysister/openwrt-fttr.git "$FTTR_CORE_FEED" main; then
  echo "::warning::crysister/openwrt-fttr 拉取失败，回退上游 LazuliKao/openwrt-fttr 并自动补齐 TARGET_taurus 兼容"
  if ! clone https://github.com/LazuliKao/openwrt-fttr.git "$FTTR_CORE_FEED" main; then
    echo "::error::openwrt-fttr (main) 拉取失败"
    exit 1
  fi
  sed -i 's/\bTARGET_rtl9617c\b/TARGET_taurus || TARGET_rtl9617c/g' "$FTTR_CORE_FEED/fttr/Makefile"
  sed -i 's/@TARGET_rtl9617c/@(TARGET_taurus||TARGET_rtl9617c)/g' "$FTTR_CORE_FEED/tyfza1-cane-fpga/Makefile"
fi
if [ -f "$FTTR_CORE_FEED/fttr/Makefile" ] && [ -f "$FTTR_CORE_FEED/tyfza1-cane-fpga/Makefile" ]; then
  if ! grep -q 'src-link fttr_core ' feeds.conf.default; then
    echo "src-link fttr_core $FTTR_CORE_FEED" >> feeds.conf.default
    echo "✅ 已追加 FTTR core feed: $FTTR_CORE_FEED"
  fi
else
  echo "::error::openwrt-fttr 缺少 fttr/Makefile 或 tyfza1-cane-fpga/Makefile"
  exit 1
fi

FTTR_LUCI_FEED="${GITHUB_WORKSPACE:-$PWD}/fttr_luci-feed"
if ! clone https://github.com/crysister/luci-app-rtl9617c-fttr.git "$FTTR_LUCI_FEED" package; then
  echo "::error::luci-app-rtl9617c-fttr (package) 拉取失败"
  exit 1
fi
if [ -f "$FTTR_LUCI_FEED/Makefile" ]; then
  if ! grep -q 'src-link fttr_luci ' feeds.conf.default; then
    echo "src-link fttr_luci $FTTR_LUCI_FEED" >> feeds.conf.default
    echo "✅ 已追加 FTTR LuCI feed: $FTTR_LUCI_FEED"
  fi
else
  echo "::error::$FTTR_LUCI_FEED/Makefile 不存在"
  exit 1
fi

# ---------------------------------------------------------
# 插件开关
# 默认值可被环境变量覆盖（workflow_dispatch 的可选插件开关）
# ---------------------------------------------------------
ADD_ZEROTIER_LUCI="${ADD_ZEROTIER_LUCI:-true}"  # luci-app-zerotier（若上游 feeds 已用 immortalwrt/luci 则自动跳过防撞车）

ADD_PASSWALL2="${ADD_PASSWALL2:-false}"   # luci-app-passwall2
ADD_OPENCLASH="${ADD_OPENCLASH:-false}"   # luci-app-openclash ⚠ 依赖 Ruby/Rust，编译极慢
ADD_MOSDNS="${ADD_MOSDNS:-false}"         # luci-app-mosdns
ADD_LUCKY="${ADD_LUCKY:-false}"           # luci-app-lucky（DDNS + 反向代理）

USES_IMMORTAL_LUCI=false
if [ -f feeds.conf.default ] && grep -qi 'immortalwrt/luci' feeds.conf.default; then
  USES_IMMORTAL_LUCI=true
  echo "ℹ️ 检测到上游 feeds 使用 immortalwrt/luci（自带 luci-app-zerotier）"
fi

# ---------------------------------------------------------
# luci-app-zerotier（官方 OpenWrt luci 无此包，从 immortalwrt/luci 稀疏拉取）
# ⚠ 必须将 Makefile 里的 `include ../../luci.mk` 改为 `include $(TOPDIR)/feeds/luci/luci.mk`
# ---------------------------------------------------------
if [ "$ADD_ZEROTIER_LUCI" = "true" ]; then
  if [ "$USES_IMMORTAL_LUCI" = "true" ]; then
    echo "⏭️ 跳过 clone luci-app-zerotier（immortalwrt/luci feed 已自带，避免重名包冲突）"
  else
    ZT_TMP="$(mktemp -d)/immortal-luci"
    echo "--- sparse clone immortalwrt/luci applications/luci-app-zerotier ---"
    if git clone --depth 1 --filter=blob:none --sparse -b master https://github.com/immortalwrt/luci "$ZT_TMP" 2>&1 | tail -3 \
       && git -C "$ZT_TMP" sparse-checkout set applications/luci-app-zerotier \
       && [ -f "$ZT_TMP/applications/luci-app-zerotier/Makefile" ]; then
      rm -rf "$PKG_DIR/luci-app-zerotier"
      cp -r "$ZT_TMP/applications/luci-app-zerotier" "$PKG_DIR/luci-app-zerotier"
      sed -i 's|include \.\./\.\./luci\.mk|include $(TOPDIR)/feeds/luci/luci.mk|' "$PKG_DIR/luci-app-zerotier/Makefile"
      if grep -q '\.\./\.\./luci\.mk' "$PKG_DIR/luci-app-zerotier/Makefile"; then
        echo "::error::luci-app-zerotier Makefile 里的 ../../luci.mk 替换失败"
        exit 1
      fi
      echo "✅ 已就绪: luci-app-zerotier（luci.mk 路径已修正）"
    else
      echo "::error::luci-app-zerotier 拉取失败"
      rm -rf "$ZT_TMP"
      exit 1
    fi
    rm -rf "$ZT_TMP"
  fi
fi

# ---------------------------------------------------------
# passwall2
# ---------------------------------------------------------
if [ "$ADD_PASSWALL2" = "true" ]; then
  if ! clone https://github.com/Openwrt-Passwall/openwrt-passwall2 "$PKG_DIR/openwrt-passwall2" main; then
    echo "::error::openwrt-passwall2 拉取失败"
    exit 1
  fi
  if ! clone https://github.com/xiaorouji/openwrt-passwall-packages "$PKG_DIR/openwrt-passwall-packages" main; then
    echo "::error::openwrt-passwall-packages 拉取失败"
    exit 1
  fi
fi

# ---------------------------------------------------------
# openclash
# ---------------------------------------------------------
if [ "$ADD_OPENCLASH" = "true" ]; then
  echo "::warning::OpenClash 会触发 Ruby/Rust 编译，耗时极长"
  if ! clone https://github.com/vernesong/OpenClash "$PKG_DIR/OpenClash" master; then
    echo "::error::OpenClash 拉取失败"
    exit 1
  fi
  mv "$PKG_DIR/OpenClash/luci-app-openclash" "$PKG_DIR/luci-app-openclash" 2>/dev/null || true
  rm -rf "$PKG_DIR/OpenClash"
  if [ ! -f "$PKG_DIR/luci-app-openclash/Makefile" ]; then
    echo "::error::luci-app-openclash Makefile 不存在（OpenClash 仓库结构可能变化）"
    exit 1
  fi
fi

# ---------------------------------------------------------
# mosdns
# ---------------------------------------------------------
if [ "$ADD_MOSDNS" = "true" ]; then
  MD_TMP="$(mktemp -d)/mosdns"
  if clone https://github.com/sbwml/luci-app-mosdns "$MD_TMP" v5 \
     && [ -f "$MD_TMP/luci-app-mosdns/Makefile" ]; then
    rm -rf "$PKG_DIR/luci-app-mosdns" "$PKG_DIR/geo2txt"
    cp -r "$MD_TMP/luci-app-mosdns" "$PKG_DIR/"
    if [ -f "$MD_TMP/geo2txt/Makefile" ]; then
      cp -r "$MD_TMP/geo2txt" "$PKG_DIR/"
      echo "✅ 已拷贝: geo2txt（luci-app-mosdns 依赖）"
    fi
    echo "✅ 已拷贝: luci-app-mosdns（本体用 feeds）"
  else
    echo "::error::luci-app-mosdns 拉取失败或结构变化"
    exit 1
  fi
  rm -rf "$MD_TMP"
fi

# --- lucky ---
if [ "$ADD_LUCKY" = "true" ]; then
  if ! clone https://github.com/sirpdboy/luci-app-lucky "$PKG_DIR/luci-app-lucky" main; then
    echo "::error::luci-app-lucky 拉取失败"
    exit 1
  fi
  if [ ! -f "$PKG_DIR/luci-app-lucky/luci-app-lucky/Makefile" ] && [ ! -f "$PKG_DIR/luci-app-lucky/Makefile" ]; then
    echo "::error::luci-app-lucky 目录结构不符（缺少 luci-app-lucky/Makefile）"
    exit 1
  fi
fi

# ---------------------------------------------------------
# 校验：默认开启的插件必须拉到，否则 defconfig 会静默剔除
# ---------------------------------------------------------
if [ "$USES_IMMORTAL_LUCI" != "true" ]; then
  if [ "$ADD_ZEROTIER_LUCI" = "true" ] && [ ! -f "$PKG_DIR/luci-app-zerotier/Makefile" ]; then
    echo "::error::luci-app-zerotier 未拉到"
    exit 1
  fi
fi

echo "=========================================="
echo "diy-part1.sh 完成"
echo "=========================================="
