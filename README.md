# HG3142F-openwrt

烽火 **HG3142F**（Broadcom **BCM6855x / bcm96855** ONU 光猫）的 OpenWrt 固件仓库。

**主线（main）= 厂商 4.19.235 内核 + OpenWrt 21.02.7 用户态**，一条命令构建出可刷的完整固件。

> 早期基于 6.18 主线内核 + 自建 `bcmbca` target 的尝试已归档到
> [`legacy/bcmbca-6.18/`](legacy/bcmbca-6.18/)，对应分支 `6.18`。主线不再使用它。

---

## 快速开始

```sh
# 依赖：Ubuntu 22.04，build-essential/clang/flex/bison/.../squashfs-tools
sh scripts/build.sh
```

产物在 `out/`：

| 文件 | 说明 |
| --- | --- |
| `rootfs1-419.squashfs` | 槽 1 rootfs（squashfs/xz，5.8 MB 左右） |
| `hg3142f-slot1-full.pkg` | **完整固件包**（HGUP：bootfs1 + rootfs1，新机/整槽恢复） |
| `hg3142f-rootfs.pkg` | **日常升级包**（HGUP：仅 rootfs1） |
| `SHA256SUMS` | 校验和 |

`scripts/build.sh` 会：

1. `scripts/prepare.sh` 拉取 **OpenWrt v21.02.7**（可 `OPENWRT_REF` 覆盖），叠加本仓库的
   `files/`（板级文件）和 `package/`（自建包），安装 feeds；
2. 用 `configs/hg3142f-419.config` 生成 `.config` 并编译；
3. `scripts/assemble.sh` 把仓库内 `vendor/` 的厂商 4.19 用户态合并进 rootfs，
   打出 squashfs 和完整固件包。

**自包含**：设备相关的东西（厂商内核 FIT、厂商 rootfs、PON 运行文件、自建包、配置）
全在本仓库里；构建时唯一需要联网获取的是上游 OpenWrt 源码（按 tag 固定）。

---

## 仓库结构（OpenWrt 规范）

```
.github/workflows/build.yml     # CI：直接跑 scripts/build.sh
configs/hg3142f-419.config      # 构建种子配置（target + 包集合）
files/                          # OpenWrt 自定义文件目录，构建时合并进 rootfs
  etc/config/{pon,network,system,uhttpd}
  etc/init.d/{pon,hg3142f-model}
  etc/uci-defaults/{89-factory-mac,90-pon-wan}
package/                        # 自建包（会被 prepare.sh 复制进源码树）
  hg3142f-cfgstore/             # factory cfgstore 出厂身份解析（C，静态）
  luci-app-hg3142f-pon/         # LuCI「网络 → PON」页面
scripts/
  prepare.sh                    # 拉源码 + 叠 files/package/ + feeds
  build.sh                      # 一条命令构建
  assemble.sh                   # 合并厂商用户态 + 打包
  make_update_pkg.py            # HGUP 升级包格式
vendor/                         # 厂商二进制（随仓库分发，SHA256SUMS 校验）
  bootfs1-vendor.fit            # 厂商 4.19 内核 FIT（bootfs1）
  rootfs-vendor.squashfs        # 厂商 rootfs（取驱动模块/板级脚本）
  pon/{pon50-up.sh,fhdrv_gpon_drv.ko}
legacy/bcmbca-6.18/             # 已归档的 6.18 target 尝试
```

## 启动链路

```
U-Boot（env：bootcmd=...run once;sdk boot_img）
  └─ bootfs1 = 厂商 4.19.235 内核 + DTB（vendor/bootfs1-vendor.fit）
       └─ rootfs1 = 本仓库构建的 squashfs（OpenWrt 21.02.7）
            ├─ overlay: ubi0_0（ubifs，46 MB）
            ├─ bcm-vendor（S19）：加载厂商驱动模块
            └─ pon（S99，默认 disabled）：/root/pon/pon50-up.sh 拉起 PON 栈
```

`/etc/config/pon` 控制 PON 自启，默认 `enabled=0`（见「已知问题」）。

## 设备默认值

| 项 | 值 | 来源 |
| --- | --- | --- |
| 主机名 | `OpenWrt` | 上游默认 |
| 型号（LuCI 显示） | `HG3142F` | `hg3142f-model` 写 `/tmp/sysinfo/model` |
| LAN | `br-lan` = lan0..lan3，192.168.1.1/24 | `files/etc/config/network` |
| WAN / WAN6 | `gpondef`（PON 口） | `90-hg3142f-pon-wan` 首启绑定 |
| br-lan MAC | 出厂 MAC | `89-hg3142f-factory-mac`（cfgstore） |
| root 密码 | 空 | 上游默认；首次登录后自行设置 |
| LuCI 语言 | 跟随浏览器 | `luci.main.lang=auto` |

## 刷写

完整固件包 `hg3142f-slot1-full.pkg` 是 HGUP 格式（`bootfs1` + `rootfs1` 两段），
在设备自带的**恢复系统**里刷写：

1. 串口/终端执行：`echo 'once=run rz_rec' > /proc/nvram/set; sync; reboot`
   （或按住复位键冷启动）；
2. 浏览器打开 `http://192.168.1.1/`（恢复系统）；
3. 上传 `.pkg`，或 `POST /cgi-bin/upload?name=pkg` 后 `GET /cgi-bin/flashpkg`；
4. 刷完自动设置 `once=run rz_img1`，重启回槽 1。

- **日常升级**用 `hg3142f-rootfs.pkg`（只写 rootfs1，不动内核）。
- **整槽恢复/新机**用 `hg3142f-slot1-full.pkg`（会同时写 bootfs1，写入的是同一份厂商
  内核 FIT；注意 bootfs1 是静态卷，卷大小需与 FIT 一致，必要时先用
  `ubirmvol/ubimkvol` 重建）。

## 出厂身份

`vendor/` 的厂商 rootfs 里带 FiberHome cfgstore 解析所需的全部信息；设备侧用
`/usr/sbin/hg3142f-cfgstore` 读取 factory（mtd4）分区：

```
# hg3142f-cfgstore --json
{"status":"ok","source":"/dev/mtd4","sn":"<DEVICE_SN>",
 "mac":"<BASE_MAC>","gpon_sn":"<GPON_SN>",
 "gpon_password":"<GPON_PASSWORD>","pon_flag":"GPON","pon_mode":"4", ...}
```

LuCI「网络 → PON」页会展示这些字段（只读），并提供 PON 启停/模式配置。

## 已知问题

- **厂商 PON 栈拉起会导致设备复位**（`pon50-up.sh` 加载 `fhdrv`/`bcm_pondrv` 链路时）。
  因此 `/etc/config/pon` 默认 `enabled=0`，`gpondef` 不会出现，WAN 显示 not present。
  待定位第二个崩溃点后再开启。
- U-Boot 主 env CRC 损坏（启动时回落备份 env，功能不受影响）；修复需在 U-Boot 里
  `nand read/erase/write`，不要在 Linux 侧写 `/dev/mtd1`。

## 许可

GPL-2.0（与 OpenWrt 一致）。`vendor/` 内的厂商二进制仅用于自有设备的备份与互操作。
