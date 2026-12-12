# 不想搞了，有没有想接手的大佬，纯AI跑的，初步能跑了

![示例图片](https://github.com/hanlihanshaobo/HG3142F-openwrt/blob/main/%E4%B8%BB%E9%A1%B5.png)

# HG3142F-openwrt

![build](https://github.com/hanlihanshaobo/HG3142F-openwrt/actions/workflows/build.yml/badge.svg)

烽火 **HG3142F**（Broadcom **BCM6855x / bcm96855** ONU 光猫）的 OpenWrt 固件仓库。

主线（`main`）= **厂商 4.19.235 内核 + OpenWrt 21.02.7 用户态**。
`sh scripts/build.sh` 一条命令产出可刷的完整固件；设备相关的内核镜像、厂商用户态、
自建包、板级配置全部在本仓库内。

> 早期基于 6.18 主线内核、自建 `bcmbca` target 的尝试已归档到
> [`legacy/bcmbca-6.18/`](legacy/bcmbca-6.18/)（对应分支 `6.18`），主线不再使用。

---

## 目录

- [硬件](#硬件)
- [构建](#构建)
- [刷写](#刷写)
- [设备默认值](#设备默认值)
- [仓库结构](#仓库结构)
- [工作原理](#工作原理)
- [出厂身份](#出厂身份)
- [PON 管理](#pon-管理)
- [已知问题](#已知问题)
- [排障](#排障)
- [许可](#许可)

---

## 硬件

| 项目 | 值 |
| --- | --- |
| SoC | Broadcom BCM6855x（`brcm,bcm96855`，BCMCA，3×Cortex-A7） |
| 内存 / 闪存 | 512 MiB DDR / 256 MiB NAND（128 KiB 擦除块） |
| 引导 | U-Boot 2019.07（Broadcom 定制，SPL+TPL+DDR+FIT） |
| 原厂内核 | Linux 4.19.235（Buildroot 2021.02.4 用户态） |
| 分区 | `loader` 2M / `image` 164M（UBI 双槽）/ `ipg` 87M / `factory` 2M |
| 槽位 | 槽 1 = `bootfs1`(vol3) + `rootfs1`(vol4)；恢复系统在 vol7 |

网口：`lan0`–`lan3`（BCM 交换）组成 `br-lan`；PON 数据口为 `gpondef`（厂商栈创建）；
另有 RTL8125 2.5G（`eth0`）。

## 构建

### 依赖

Ubuntu 22.04：

```sh
sudo apt-get install -y build-essential clang flex bison g++ gawk \
  gcc-multilib g++-multilib gettext git libncurses5-dev libssl-dev \
  python3-distutils rsync unzip zlib1g-dev file wget squashfs-tools
```

### 一键构建

```sh
sh scripts/build.sh
```

| 环境变量 | 默认 | 说明 |
| --- | --- | --- |
| `OPENWRT_REF` | `v21.02.7` | 上游 OpenWrt tag |
| `OPENWRT_URL` | 官方仓库 | 上游源码地址 |
| `JOBS` | `nproc` | 并行度 |

构建流程：

1. `scripts/prepare.sh`：拉取上游源码 → 叠加 `files/`（板级文件）与 `package/`（自建包）→ 安装 feeds
2. `configs/hg3142f-419.config` 生成 `.config` → `make`（并对 feeds 包做二次补选）
3. `scripts/assemble.sh`：把 `vendor/` 的厂商 4.19 用户态合并进 rootfs → 打 squashfs + 升级包

### 产物

```
out/
├── rootfs1-419.squashfs        # 槽 1 rootfs（squashfs/xz）
├── hg3142f-slot1-full.pkg      # 完整固件：bootfs1 + rootfs1（新机/整槽恢复）
├── hg3142f-rootfs.pkg          # 日常升级：仅 rootfs1
└── SHA256SUMS
```

> 日志中若出现 `ERROR: target/linux failed to build`，属于**预期**：那是 OpenWrt 自带
> 内核/设备镜像阶段（本机不用它）。脚本只要求 `build_dir/.../root-bcm53xx` 完整，
> 并在组装阶段逐项校验关键文件。

**外部依赖**：只有上游 OpenWrt 源码与 feeds（按 tag 固定）。内核镜像、厂商用户态、
自建包、板级配置都在本仓库内，不需要其它项目仓库或预先生成的 CI 产物。

### 校验

```sh
cd out && sha256sum -c SHA256SUMS
unsquashfs -l rootfs1-419.squashfs | wc -l        # 约 1077 个文件
```

## 刷写

固件包是 HGUP 格式（段表 + sha256），在设备自带的**恢复系统**里刷写。

1. 进入恢复系统：

   ```sh
   echo 'once=run rz_rec' > /proc/nvram/set; sync; reboot
   ```

   （或按住复位键冷启动）
2. 浏览器打开 `http://192.168.1.1/`，上传 `.pkg` 并刷写；等价命令行：

   ```sh
   curl --data-binary @hg3142f-rootfs.pkg 'http://192.168.1.1/cgi-bin/upload?name=pkg'
   curl 'http://192.168.1.1/cgi-bin/flashpkg'
   ```
3. 刷完自动设置 `once=run rz_img1`，重启回槽 1。

选择哪个包：

| 场景 | 用哪个 |
| --- | --- |
| 日常升级（保留内核/数据） | `hg3142f-rootfs.pkg`（只写 vol4） |
| 新机 / 整槽恢复 | `hg3142f-slot1-full.pkg`（写 vol3 + vol4） |

> `bootfs1` 是**静态卷**，写入的 FIT 大小必须与卷大小一致；不确定时先用
> `ubinfo -a` 查看，必要时 `ubirmvol` + `ubimkvol` 重建后再写。

## 设备默认值

| 项 | 值 | 来源 |
| --- | --- | --- |
| 主机名 | `OpenWrt` | 上游默认（不改） |
| 型号（LuCI「型号」） | `HG3142F` | `hg3142f-model` 写 `/tmp/sysinfo/model` |
| LAN | `br-lan` = lan0..lan3，`192.168.1.1/24` | `files/etc/config/network` |
| WAN / WAN6 | `gpondef`，dhcp / dhcpv6 | `90-hg3142f-pon-wan` 首启绑定 |
| br-lan MAC | 出厂 MAC | `89-hg3142f-factory-mac`（读 cfgstore） |
| root 密码 | 空 | 上游默认，首次登录后自行设置 |
| LuCI 语言 | 跟随浏览器 | `luci.main.lang=auto` |
| Web 服务 | uhttpd 纯 CGI（`/cgi-bin/luci`） | `files/etc/config/uhttpd` |
| 时区 | `CST-8` / `Asia/Shanghai` | `files/etc/config/system` |

## 仓库结构

```
.github/workflows/build.yml      CI：直接调用 scripts/build.sh，上传 out/
configs/hg3142f-419.config       构建种子（target bcm53xx/generic + 包集合）
files/                           OpenWrt 自定义文件目录，构建时合并进 rootfs
  etc/config/{pon,network,system,uhttpd}
  etc/init.d/pon                  PON 栈启动（受 /etc/config/pon 控制）
  etc/init.d/hg3142f-model        写 /tmp/sysinfo/model = HG3142F
  etc/uci-defaults/89-hg3142f-factory-mac   首启用出厂 MAC 设 br-lan
  etc/uci-defaults/90-hg3142f-pon-wan       首启把 WAN 绑到 gpondef
package/
  hg3142f-cfgstore/               factory cfgstore 解析（C，无依赖 inflate）
  luci-app-hg3142f-pon/           LuCI「网络 → PON」页面
scripts/
  prepare.sh                      拉源码 + 叠 files/package/ + feeds
  build.sh                        一条命令构建
  assemble.sh                     合并厂商用户态 + 打 squashfs/升级包
  make_update_pkg.py              HGUP 升级包格式
vendor/                           厂商二进制（入库，SHA256SUMS 校验）
  bootfs1-vendor.fit              厂商 4.19.235 内核 + DTB
  rootfs-vendor.squashfs          厂商 rootfs（取驱动模块与板级脚本）
  pon/{pon50-up.sh, fhdrv_gpon_drv.ko}
legacy/bcmbca-6.18/               已归档的 6.18 target 尝试
```

## 工作原理

启动链路：

```
U-Boot
 └─ bootfs1：厂商 4.19.235 内核 + DTB（vendor/bootfs1-vendor.fit）
     └─ rootfs1：本仓库构建的 OpenWrt 21.02.7（squashfs）
         ├─ /overlay：ubi0_0（ubifs，46 MiB 可写层）
         ├─ /etc/init.d/bcm-vendor（S19）：加载厂商驱动模块
         └─ /etc/init.d/pon（S99）：按 /etc/config/pon 拉起 PON 栈
```

为什么是"厂商内核 + OpenWrt 用户态"：

- 厂商只提供二进制内核/驱动（no source），主线内核在 BCM6855x 上缺网络/PON 驱动；
- OpenWrt 21.02 的 `procd` 不依赖 `pidfd_open`，能在 4.19 上正常跑（6.18/main 不行，见 `legacy/`）；
- 因此取厂商 FIT 作为 `bootfs1`，用 OpenWrt 21.02 重做 `rootfs1`，两者通过 UBI 双槽并存。

合并规则（`scripts/assemble.sh`）：

1. 复制厂商 rootfs 中 **OpenWrt 侧不存在**的文件（驱动模块、`bcm-vendor` 等板级脚本）
2. 强制使用厂商版：`bcm-vendor`、`fastnetwork`、`gpio_switch`、`clear_partialboot`、`led`
3. `libfstools.so` / `mount_root` **必须用 OpenWrt 自己编译的版本**（厂商版挂不上 overlay）
4. 移除 `uhttpd_lua.so`，Web 走纯 CGI
5. 补齐 i18n 包的 opkg 状态条目，打 squashfs，再生成 HGUP 包

## 出厂身份

factory 分区（mtd4）是 FiberHome 的 **cfgstore**：记录头 `85 19 <type> E0`，
数据记录 payload 在 `+0x44`，zlib 压缩，解压后是 UCI 文本。

设备侧工具：

```sh
/usr/sbin/hg3142f-cfgstore            # 人类可读
/usr/sbin/hg3142f-cfgstore --json     # 机器可读
```

输出字段：`sn`（设备 SN）、`mac`（基座 MAC）、`gpon_sn`（GPON SN 文本与 16 位 hex）、
`gpon_password`（PLOAM 认证密码）、`pon_flag` / `pon_mode`（出厂线路制式）、
`oui`、`apei`（运营商资产码）。

**`/proc/nvram/BaseMacAddr` 在这批板子上是 Broadcom 默认值（不是出厂 MAC）**，
出厂 MAC 只在 cfgstore 里，所以由 `89-hg3142f-factory-mac` 在首启写入 `network.brlan.macaddr`。

## PON 管理

LuCI 菜单：**网络 → PON**

- **状态卡**：光链路（已就绪/未启动/启动失败）、线路协议、驱动模块数、WAN 绑定，
  以及最近一次启动日志和「立即启动 PON」按钮
- **光链路**：开机自启开关、线路协议（GPON / EPON）
- **运营商认证**：SN、GPON SN、PLOAM 密码、基座 MAC、出厂模式/OUI、Apei（只读，
  来自 factory）

底层：`/etc/config/pon`（`enabled`、`mode`）→ `/etc/init.d/pon` → `/root/pon/pon50-up.sh`。

## 已知问题

- **厂商 PON 栈拉起会导致设备复位**（加载 `fhdrv` / `bcm_pondrv` 链路时）。因此
  `/etc/config/pon` 默认 `enabled=0`：`gpondef` 不出现，WAN 显示 not present。
  需要先定位复位点再开启。
- **U-Boot 主 env CRC 损坏**：启动时回落备份 env，功能不受影响。修复要在 U-Boot 里
  用 `nand read/erase/write` 整块 RMW；**不要**在 Linux 侧写 `/dev/mtd1`（物理偏移/
  坏块映射不一致）。
- 2.5G 口（`eth0` / RTL8125）当前未纳入 `br-lan`。

## 排障

| 现象 | 处理 |
| --- | --- |
| 刷完不启动 | 串口看 U-Boot 输出；恢复系统可重刷（`once=run rz_rec`） |
| LuCI 打不开（403） | 403 + `X-LuCI-Login-Required: yes` 是**未登录**的正常响应 |
| 没有 WAN | PON 未启动（`gpondef` 不存在）或运营商未放行 |
| 型号显示不对 | 检查 `/etc/init.d/hg3142f-model` 是否执行（`S99hg3142f-model`） |

串口：`115200 8N1`，`COM`/`/dev/ttyUSB*`。

## 许可

GPL-2.0（与 OpenWrt 一致）。`vendor/` 内的厂商二进制仅用于自有设备的备份与互操作。
