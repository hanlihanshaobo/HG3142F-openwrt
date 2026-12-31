# 不想搞了，有没有想接手的大佬，纯AI跑的，初步能跑了

![示例图片](https://github.com/hanlihanshaobo/HG3142F-openwrt/blob/main/%E4%B8%BB%E9%A1%B5.png)

# HG3142F-openwrt

[![build](https://github.com/hanlihanshaobo/HG3142F-openwrt/actions/workflows/build.yml/badge.svg?branch=main)](https://github.com/hanlihanshaobo/HG3142F-openwrt/actions/workflows/build.yml)

烽火 HG3142F 的 OpenWrt 21.02.7 构建树。`main` 使用 **厂商 Linux 4.19.235 FIT**，
保留原有内核和设备树，编译 ARMv7 用户态、LuCI 和设备工具。
目标目录和设备命名参考 [crysister/bcm685xx-immortalwrt](https://github.com/crysister/bcm685xx-immortalwrt)。

> **适配中。** 独立 target 已在 HG3142F 实机启动，验证了 UBIFS overlay、LAN2 千兆链路、DHCP、LuCI 和出厂 MAC。
> GPON 默认关闭。实机已创建 `gpondef`，WAN 尚未获得租约，未验证 OLT 注册、OMCI 业务下发或光口上网。

## 硬件和分支

| 项目 | 配置 |
| --- | --- |
| SoC | Broadcom BCM6855x，3 × Cortex-A7，ARMv7 |
| 内存 / 闪存 | 512 MiB DDR / 256 MiB NAND |
| 目标 / 设备 | `bcmbca/generic` / `fiberhome_hg3142f` |
| LAN | `lan0`–`lan3` 组成 `br-lan`，默认 `192.168.1.1/24` |
| 2.5G | RTL8125，`eth0` 单独保留 |
| WAN / WAN6 | DHCP 绑定 `gpondef`，DHCPv6 跟随 `@wan` |
| 串口 | 115200 8N1 |

[`6.18`](https://github.com/hanlihanshaobo/HG3142F-openwrt/tree/6.18) 分支单独维护主线内核实验。
[`legacy/bcmbca-6.18`](legacy/bcmbca-6.18/) 为历史资料，不参加 `main` 构建。
不同内核的 FIT、设备树、驱动和网络接口定义不能混用。

## 构建

建议使用 Ubuntu 22.04，在 Linux 文件系统中以普通用户编译。先安装构建依赖：

```sh
sudo apt-get update
sudo apt-get install -y build-essential clang flex bison g++ gawk \
  gcc-multilib g++-multilib gettext git libncurses5-dev libssl-dev \
  python3-distutils rsync unzip zlib1g-dev file wget squashfs-tools
```

在仓库根目录执行：

```sh
sh scripts/build.sh
```

脚本会用设备配置覆盖 `.config`，默认并行度为 `nproc`，可通过 `JOBS=4 sh scripts/build.sh` 调整。
同一入口用于 GitHub Actions 的 **build → Run workflow**，产物名为 `hg3142f-firmware`。

自定义配置时，直接使用 OpenWrt 构建命令：

```sh
cp configs/fiberhome-hg3142f.config .config
make defconfig
make menuconfig
make -j"$(nproc)"
```

OpenWrt 构建系统、板级文件、所需 LuCI 和 packages 配方均已入树，默认配置无需运行 `scripts/feeds`。
首次构建仍需联网下载工具链、Linux UAPI 头文件源码及各软件包的源文件，可用 `make download` 预取到 `dl/`。
内核构建阶段直接校验并复制厂商 FIT。`config-4.19` 只描述用户态构建需要的能力，不能用于重编厂商内核或生成兼容的 `kmod-*`。

## 镜像和校验

`make` 输出至 `bin/targets/bcmbca/generic/`。`scripts/build.sh` 校验镜像后另存至 `out/`：

| 文件 | 用途 |
| --- | --- |
| `hg3142f-slot1-full.pkg` | HGUP 双段包：`bootfs1`（卷 3）和 `rootfs1`（卷 4） |
| `hg3142f-rootfs.pkg` | HGUP 单段包：只写 `rootfs1`，要求槽 1 已有匹配的厂商 FIT |
| `rootfs1-419.squashfs` | 原始根文件系统，SquashFS/XZ，128 KiB 块 |
| `SHA256SUMS` | 三个产物的 SHA-256 |

```sh
(cd out && sha256sum -c SHA256SUMS)
python3 scripts/verify-hg3142f.py out
```

验证脚本检查卷号、偏移、长度、填充、段摘要、FIT 原始字节、根文件系统、驱动及关键启动文件。
任一构建阶段失败都应先排查 `build.log`，可用 `make -j1 V=s` 重现错误。

## 刷写与回退

1. 确认设备是 HG3142F，已装支持 **HGUP** 的恢复系统且串口可用。备份并校验原有启动卷、根文件系统、配置和出厂分区，备份保存在设备之外。
2. 用 `ubinfo -a` 核对卷名、编号和容量。容量按预留擦除块数 × 每块可用字节数计算。若分区布局不符或回退路径未经验证，请停止刷写。
3. 从 6.18 切换时选完整包。只有确认 `bootfs1` 与本仓库的厂商 FIT 一致时才选单段包。跨版本升级前应单独备份 overlay，旧配置可能覆盖新默认值。
4. 进入恢复系统，确认 `http://192.168.1.1/` 显示的是 HGUP 恢复界面，再上传 `.pkg`。刷写完成后核对卷内容，通过串口观察启动。失败时回到恢复系统，用已校验的备份恢复原卷。

这两种包均用于槽 1，不包含引导器、`factory`、槽 2 或恢复系统。不要通过 LuCI 的通用 `sysupgrade` 页面安装 HGUP。
若串口提示 U-Boot 环境 CRC 异常，先保留完整引导区备份；切勿根据固定 MTD 编号擦写。

## 首次启动

通过 LAN 访问 `http://192.168.1.1/cgi-bin/luci`。主机名 `OpenWrt`，型号 `HG3142F`，LuCI 自动选择语言，内置简体中文。
`root` 初始无密码，请先在隔离网络中设置密码。OpenWrt 21.02 已停止维护，避免将管理界面暴露到公网。

`hg3142f-cfgstore` 从 `/proc/mtd` 按名称查找 `factory`，只读解析 FiberHome cfgstore。
工具按对象名筛选 `factory_conf`，优先使用字段完整的版本，完整度相同时优先使用新版本，缺失字段由其他版本补齐。
可用 `python3 scripts/test-hg3142f-cfgstore.py` 在编译机上运行合成样本测试。
首次启动使用出厂基座 MAC 配置 `br-lan`，保留已有 MAC 和手动指定的 WAN 设备。
## ONU 管理

LuCI 顶层 **ONU** 菜单提供以下页面，旧地址 `/cgi-bin/luci/admin/network/pon` 仍可进入设置。

| 页面 | 内容 |
| --- | --- |
| 光口状态 | 每 10 秒更新 `gpondef`、收发统计和 netifd 的 WAN 状态，OLT 注册状态单独显示为未知 |
| 硬件与出厂信息 | FPGA 位流、模块数量、SN、GPON SN、MAC；认证密码仅显示有无配置 |
| PON 设置 | 控制 GPON 开机自启。关闭自启不会卸载已加载的驱动 |
| 诊断 | 检查槽 2 依赖、查看启动阶段、尝试次数和持久化状态，手动启动一次 |

GPON 运行时依赖槽 2 原厂 `rootfs2`。先在诊断页检查环境，或执行 `/root/pon/pon50-up.sh --check`。
该检查只读挂载槽 2 并核对文件，不加载驱动。启动前请接好串口并保存工作。

1. 在诊断页点击“立即启动 PON”，或运行 `/etc/init.d/pon start`。服务要求可写 UBIFS overlay。
2. 实测首次调用 `fhdrv_xpon_init` 时，串口在 `serdes initialization: Done` 后出现 `start reboot system`，系统重启并保留 `/data/scratchpad`。若为手动启动，先检查文件、串口记录和尝试次数；确认无内核异常后再启动一次。
3. 实测第二次启动加载 `pango_50h`，约 4 秒后 `gpondef` 为 `up`，IPv4 和 IPv6 防火墙均将其划入 WAN 区。`ifstatus wan` 仍显示 `pending`，数据口状态不能证明注册成功。

连续两次启动未完成后服务停止尝试。先查看 `/root/pon-up.log` 和串口记录，确认故障已排除后再手动清除 `/etc/pon-autostart.count`。
厂商 `gponctl getState` 在实机调试中曾伴随设备复位，原因未确认。管理页不调用它，也不创建 PLOAM 设备节点。

## 代码入口

| 路径 | 用途 |
| --- | --- |
| [`configs/fiberhome-hg3142f.config`](configs/fiberhome-hg3142f.config) | 默认设备和软件包 |
| [`target/linux/bcmbca/`](target/linux/bcmbca/) | ARMv7 target、`generic` 子目标、厂商 FIT 接入 |
| [`target/linux/bcmbca/image/Makefile`](target/linux/bcmbca/image/Makefile) | `Device/fiberhome_hg3142f` 及 HGUP 生成规则 |
| [`target/linux/bcmbca/base-files/`](target/linux/bcmbca/base-files/) | 板型识别、网口拓扑、驱动启动和首启配置 |
| [`package/firmware/hg3142f-vendor/`](package/firmware/hg3142f-vendor/) | 从 `vendor/rootfs-vendor.squashfs` 提取指定版本的 `extra`、`netfilter` 模块 |
| [`package/hg3142f-cfgstore/`](package/hg3142f-cfgstore/) | 出厂身份读取 |
| [`package/luci-app-hg3142f-pon/`](package/luci-app-hg3142f-pon/) | PON 页面和状态接口 |
| [`files/etc/config/uhttpd`](files/etc/config/uhttpd) | uhttpd CGI 默认配置 |
| [`vendor/`](vendor/) | 预编译 FIT、驱动来源、实验性 GPON 运行文件和校验清单 |

## 来源与许可

- [OpenWrt v21.02.7](https://github.com/openwrt/openwrt/tree/57a6d97ddf8f6541a52e0f8fad8c6f47685a1bc3) 构建系统，见 [COPYING](COPYING) 和 [LICENSES](LICENSES/)。
- [LuCI](https://github.com/openwrt/luci/tree/e98243ef9eb838cca80cdd6d1bd0cf69a509d103) 采用该版本所需组件；[packages](https://github.com/openwrt/packages/tree/48242ee7a190db7740f7b9b3ef1debfa4d5857f6) 提供 `cgi-io` 和 `luasrcdiet`。
- 各组件按其自身许可使用。厂商二进制的使用和再分发受原权利人许可约束。
