<!-- SPDX-License-Identifier: GPL-2.0-or-later -->
> 🌐 语言切换：**简体中文** | [English](README.bcm685xx.md)

# bcm685xx-immortalwrt — Broadcom BCM685xx 主线 Linux 6.18 ImmortalWrt 源码树

基于 [crysister/bcm685xx-immortalwrt](https://github.com/crysister/bcm685xx-immortalwrt) 的 ImmortalWrt 构建树，面向 **Broadcom BCM685xx** 光网关平台（`target/linux/bcmbca`，主线 **Linux 6.18+**）：

- **[烽火 HG3142F](target/linux/bcmbca/README.hg3142f.md)** — `BCM68552`（ARMv7 Cortex-A7，原厂 U-Boot 交接 CFE2，单千兆 LAN，仅支持独立内存启动 FIT）
- **天翼 TEWA-1108V（2.5G）** — `BCM68560_B1`（双核 Brahma-B53、8 核 Runner、2.5G `YT8821C`/`RTL8221B` + 3×1G QEGPHY、Semtech `GN28L97B` 10G BOSA、Si32192 FXS 电话口）
- **烽火 HG5382A3（2.5G）** — `BCM68560_B1` / `968560REF`（双核 Brahma-B53、8 核 Runner、2.5G `RTL8221B` + 3×1G QEGPHY、UX3361 / BOSA 光模块、BCA 并行 LED、USB 3.0/2.0、统一 253 MiB `image` UBI 大分区）
- **索尼 NSD-G3000T（10G）** — `BCM68580_B0` / `MARINER`（四核 Brahma-B53、16 核 Runner、3×1G QEGPHY + 10G `BCM84891L B0` / Merlin XFI、固定 SFF-8472 10G 光模块、双频 BCM43684 Wi-Fi 6 + WFO 硬件卸载、SPU-M 加解密引擎、USB 3.0/2.0、PCIe Gen2 Rev 3.20、外置 GPIO 2 硬件看门狗）

---

## 本仓库包含的核心改动

- **`target/linux/bcmbca/`**：`generic`（ARM64）与 `armv7` 分别维护内核配置，共用 `dts/`、`image/Makefile` 中的显式机型定义和 `base-files/etc/board.d/`。仅 ARM64 机型支持下文的 `owrt` 卷与 `sysupgrade` 操作。
- **`target/linux/bcmbca/files-6.18/drivers/net/ethernet/broadcom/bcm6855_cfe2/`**：BCM68552 平台驱动，从原厂 U-Boot 接手单个 GPHY，提供 `eth0`、链路监测与 `ethtool` 统计，不装载 BCM6856/6858 微码。
- **`target/linux/bcmbca/files-6.18/drivers/net/ethernet/broadcom/bcm685xx_xrdp_core.c`**：
  多 SoC 共享的 XRDP 硬件卸载、PON WAN、Wi-Fi WFO 注册中枢与 PMC 调度核心（`<linux/bcm6856_xrdp_offload.h>`），支持 `CONFIG_BCM6856_XRDP=y` 与 `CONFIG_BCM6858_XRDP=y` 在同一内核镜像中共存且零符号冲突。
- **`target/linux/bcmbca/files-6.18/drivers/net/ethernet/broadcom/bcm6856_xrdp/`**：
  纯源码 BCM68560 XRDP / SBPM / FPM / UNIMAC / SGMII+ / MDIO5 以太网驱动，支持 Runner Core 3/7 双 CPU RSS RX DMA（`GIC_SPI 128/129`）与 Core 0 硬件 TCAM。
- **`target/linux/bcmbca/files-6.18/drivers/net/ethernet/broadcom/bcm6858_xrdp/`**：
  纯源码 BCM68580 XRDP / LPORT / 64 位 XLMAC / QEGPHY / Merlin 双 SerDes / 净室 `BCM84891L B0` C45 固件加载器（通过标准 Linux `request_firmware()` 加载，仓库零闭源固件）/ PMC v2 DQM 与 UBUS4 驱动（`EMAC_0 <-> EMAC_4` BBH 映射、4092 SBPM BN、64 MiB FPM）。
- **`target/linux/bcmbca/patches-6.18/`**：
  - `700-net-ethernet-broadcom-add-bcm6856-xrdp.patch` — 接入 BCM6856 XRDP 以太网驱动
  - `701-spi-bcm63xx-hsspi-support-no-clk-gate.patch` — HSSPI 无时钟门控支持（用于 FXS SLIC 等外设）
  - `702-net-phy-motorcomm-yt8821-config-aneg-2500m.patch` — 裕太微 YT8821C 2.5G 多速率自协商修复
  - `703-net-phy-realtek-fix-rtl8221b-null-priv-deref.patch` — Realtek RTL8221B 空指针解引用修复
  - `704-net-ethernet-broadcom-add-bcm6858-xrdp.patch` — 接入 BCM6858 XRDP 以太网驱动
  - `705-pci-brcmstb-add-bcm6858-support.patch` — BCM6858 PCIe Rev 3.20 PERST# 与 UBUS4 BAR1/BAR2 重映射
  - `711-crypto-bcm-spu-enable-bcmbca.patch` — 为 `ARCH_BCMBCA` 启用 iProc PDC 邮箱与 SPU-M 硬件加解密引擎
  - `800-77-brcmfmac-bca-wfo-ops.patch` / `800-78-brcmfmac-bca-wfo-tc-offload.patch` — BCM43684 BCA-IPC Wi-Fi 6 射频与 Runner WFO 硬件卸载/Flowtable 钩子
- **预置板级配置（`configs/`）**：
  - `configs/fiberhome-hg3142f.config` — 烽火 HG3142F（含中文 LuCI、Argon、客户端流量统计、网络诊断工具）
  - `configs/bcm685xx.config` — 天翼 TEWA-1108V（`BCM68560_B1`）完整基线配置
  - `configs/fiberhome-hg5382a3.config` — 烽火 HG5382A3（`BCM68560_B1`）基线配置（含 USB 3.0/2.0、Runner、10G PON、Sys/超频与中文 LuCI，不含 FXS）
  - `configs/sony-g3000t.config` — 索尼 NSD-G3000T（`BCM68580_B0`）基线配置（含 LuCI、16 核 Runner、PON、Sys/超频、SmartHub、USB3、蓝牙/Z-Wave 与诊断工具，不含 TEWA 专属 FXS）

---

## 快速编译指南

> 建议在 Ubuntu 22.04 / 24.04 或 Debian 12 x86_64 环境下编译，并确保已安装 OpenWrt / ImmortalWrt 标准编译依赖。若需编译 Rust 组件（如 `bcm6858-smarthub`），请提前安装 `rustup` 及 `aarch64-unknown-linux-musl` target。

```sh
# 1. 配置 feeds（使用 GitHub 远端仓库或指向本地检出目录）
cp feeds.conf.default feeds.conf
# 如使用本地 bcm685xx-packages 开发目录，可执行：
# sed -i 's|^src-git bcm685xx .*|src-link bcm685xx /绝对路径/bcm685xx-packages|' feeds.conf

./scripts/feeds update -a
./scripts/feeds install -a

# 2a. 编译 天翼 TEWA-1108V (BCM68560_B1)
cp configs/bcm685xx.config .config
make defconfig
make -j$(nproc)

# 2b. 编译 烽火 HG5382A3 (BCM68560_B1)
cp configs/fiberhome-hg5382a3.config .config
make defconfig
make -j$(nproc)

# 2c. 编译 索尼 NSD-G3000T (BCM68580_B0)
cp configs/sony-g3000t.config .config
make defconfig
make -j$(nproc)

# 2d. 编译 烽火 HG3142F (BCM68552)
cp configs/fiberhome-hg3142f.config .config
make defconfig
make -j$(nproc)
```

### 编译产物位置

- HG3142F：`bin/targets/bcmbca/armv7/*-fiberhome_hg3142f-initramfs-recovery.itb`。仅供 U-Boot 加载到内存，禁止写入原厂启动卷。
- ARM64 三款机型的刷机与恢复固件：`bin/targets/bcmbca/generic/`
  - `*-squashfs-sysupgrade.itb`：正式系统镜像（可通过 U-Boot Web Recovery 或 OpenWrt 后台「备份与升级」刷入）
  - `*-initramfs-recovery.itb`：内存启动恢复镜像
- 独立软件源包：`bin/packages/aarch64_cortex-a53/bcm685xx/`

---

## 运行时固件说明（零闭源策略）

本仓库**不包含任何闭源二进制文件（Zero-Blob Policy）**。在索尼 NSD-G3000T 上：
- `eth0..eth2`（内置 1G QEGPHY 网口）开箱即用，100% 无需外部固件；
- `eth3`（外置 10G `BCM84891L B0` PHY + Merlin XFI SerDes）支持通过标准 Linux `request_firmware()` 从 `/lib/firmware/brcm/` 加载由用户自行从原厂备份提取的 `bcm84891l_b0.bin` 与 `bcm6858_merlin.bin`（提取方法见 `bcm685xx-factory` 中文教程）；若缺失则自动优雅降级，不影响系统启动与其余网口。

---

## 配套项目中文教程

完整的免拆机刷机、原厂板级数据生成、U-Boot 编译与驱动包说明，请配合阅读以下配套仓库的中文文档：

1. **免拆机刷机与救砖教程**：`bcm685xx-migration-tools/README.zh-CN.md`
2. **原厂板级校准数据（`factory.bin`）提取与构建**：`bcm685xx-factory/README.zh-CN.md`
3. **U-Boot 2026.07 与 Web Recovery / 回原厂**：`bcm685xx-uboot/README.bcm685xx.zh-CN.md`
4. **BCM685xx 驱动与 LuCI 软件包套件**：`bcm685xx-packages/README.zh-CN.md`

---

## 开源协议

本仓库中所有 BCM685xx 新增代码均遵循 **GNU General Public License v2.0 or later**（`GPL-2.0-or-later`）。基础 ImmortalWrt 许可请参见 [LICENSE](LICENSE) 与 [COPYING](COPYING)。
