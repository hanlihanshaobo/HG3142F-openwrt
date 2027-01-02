<!-- SPDX-License-Identifier: GPL-2.0-or-later -->
> 🌐 Language: **English** | [简体中文](README.bcm685xx.zh-CN.md)

# bcm685xx-immortalwrt — Broadcom BCM685xx Mainline Linux 6.18 ImmortalWrt Tree

> [烽火 HG3142F（BCM68552）](target/linux/bcmbca/README.hg3142f.md) 使用 `configs/fiberhome-hg3142f.config`，
> 输出到 `bin/targets/bcmbca/armv7/`，只支持独立 `initramfs-recovery.itb`。以下 ARM64 的存储及升级说明不适用。

Pure-source ImmortalWrt buildroot tree targeting **Broadcom BCM685xx**
(`target/linux/bcmbca`, ARM64 Brahma-B53, Linux 6.18+):
- **Tianyi TEWA-1108V (2.5G)** — `BCM68560_B1` (2× Brahma-B53, 8-core Runner, 2.5G YT8821C/RTL8221B + 3×1G QEGPHY, GN28L97B PON, Si32192 FXS)
- **FiberHome HG5382A3 (2.5G)** — `BCM68560_B1` / `968560REF` (2× Brahma-B53, 8-core Runner, 2.5G RTL8221B + 3×1G QEGPHY, BCA parallel LEDs, USB 3.0/2.0, unified 253 MiB `image` UBI)
- **Sony NSD-G3000T (10G)** — `BCM68580_B0` / `MARINER` (4× Brahma-B53, 16-core Runner, 3×1G QEGPHY + 10G BCM84891L B0 / Merlin XFI, fixed SFF-8472 10G optical module, USB 3.0/2.0, PCIe Gen2 Rev 3.20, external GPIO 2 HW watchdog)

## What This Tree Adds

- `target/linux/bcmbca/`: Broadcom BCMBCA target support (shared Linux 6.18 kernel
  config, FIT sysupgrade & initramfs recovery image builders, board LED/network
  defaults, `bcm6856-tianyi-tewa-1108v.dts`, `bcm6856-fiberhome-hg5382a3.dts`,
  and `bcm6858-sony-g3000t.dts`).
- `target/linux/bcmbca/files-6.18/drivers/net/ethernet/broadcom/bcm685xx_xrdp_core.c`:
  Shared multi-SoC XRDP offload, PON WAN, and PMC dispatch core
  (`<linux/bcm6856_xrdp_offload.h>`), allowing `CONFIG_BCM6856_XRDP=y` and
  `CONFIG_BCM6858_XRDP=y` to coexist in a single kernel image with zero
  duplicate symbols.
- `target/linux/bcmbca/files-6.18/drivers/net/ethernet/broadcom/bcm6856_xrdp/`:
  Pure-source BCM68560 XRDP / SBPM / FPM / UNIMAC / SGMII+ / MDIO5 Ethernet driver
  with Core 3/7 dual-CPU RSS RX DMA (`GIC_SPI 128/129`) and Core 0 Hardware TCAM.
- `target/linux/bcmbca/files-6.18/drivers/net/ethernet/broadcom/bcm6858_xrdp/`:
  Pure-source BCM68580 XRDP / LPORT / 64-bit XLMAC / QEGPHY / Merlin Dual SerDes /
  clean-room BCM84891L B0 C45 firmware loader (`request_firmware()`, zero blobs) /
  PMC v2 DQM & UBUS4 driver (`EMAC_0 <-> EMAC_4` BBH swap, 4092 SBPM BNs, 64 MiB FPM).
- `target/linux/bcmbca/patches-6.18/`:
  - `700-net-ethernet-broadcom-add-bcm6856-xrdp.patch`
  - `701-spi-bcm63xx-hsspi-support-no-clk-gate.patch`
  - `702-net-phy-motorcomm-yt8821-config-aneg-2500m.patch`
  - `703-net-phy-realtek-fix-rtl8221b-null-priv-deref.patch`
  - `704-net-ethernet-broadcom-add-bcm6858-xrdp.patch`
  - `705-pci-brcmstb-add-bcm6858-support.patch` (Rev 3.20 PERST# & UBUS4 BAR1/BAR2 remap)
  - `711-crypto-bcm-spu-enable-bcmbca.patch` (iProc PDC mailbox + SPU-M hardware crypto offload)
  - `800-77-brcmfmac-bca-wfo-ops.patch` & `800-78-brcmfmac-bca-wfo-tc-offload.patch` (BCM43684 BCA-IPC Wi-Fi 6 WFO & TC flowtable hooks)
- `configs/bcm685xx.config`: Tianyi TEWA-1108V (`BCM68560_B1`) baseline config.
- `configs/fiberhome-hg5382a3.config`: FiberHome HG5382A3 (`BCM68560_B1`) baseline config (USB 3.0/2.0 + Runner + PON + Sys + LuCI; excludes FXS).
- `configs/sony-g3000t.config`: Sony NSD-G3000T (`BCM68580_B0`) baseline config
  (LuCI + Runner + PON + Sys + OC + USB3 + ethtool + i2c-tools; excludes TEWA-only FXS).

## Quick Build

```sh
# 1. Configure feeds (use local checkout or published GitHub repo)
cp feeds.conf.default feeds.conf
# For local development:
# sed -i 's|^src-git bcm685xx .*|src-link bcm685xx /path/to/bcm685xx-packages|' feeds.conf

./scripts/feeds update -a
./scripts/feeds install -a

# 2a. Build Tianyi TEWA-1108V (BCM68560_B1)
cp configs/bcm685xx.config .config
make defconfig
make -j$(nproc)

# 2b. Build FiberHome HG5382A3 (BCM68560_B1)
cp configs/fiberhome-hg5382a3.config .config
make defconfig
make -j$(nproc)

# 2c. Build Sony NSD-G3000T (BCM68580_B0)
cp configs/sony-g3000t.config .config
make defconfig
make -j$(nproc)
```

Outputs are generated under `bin/targets/bcmbca/generic/` (`*-squashfs-sysupgrade.itb`
and `*-initramfs-recovery.itb`) and `bin/packages/aarch64_cortex-a53/bcm685xx/`.

## Runtime Firmware Notes (Zero-Blob Policy)

Zero proprietary binary blobs are committed to this repository. On Sony NSD-G3000T:
- `eth0..eth2` (1G internal QEGPHY) operate 100% zero-blob out of the box.
- `eth3` (10G external BCM84891L B0 + Merlin XFI SerDes) optionally loads user-extracted
  `brcm/bcm84891l_b0.bin` and `brcm/bcm6858_merlin.bin` from `/lib/firmware/brcm/` via
  standard Linux `request_firmware()`, degrading gracefully if absent.

## License

BCM685xx additions are licensed under the **GNU General Public License v2.0 or later** (`GPL-2.0-or-later`). See [LICENSE](LICENSE) and [COPYING](COPYING) for base ImmortalWrt licensing.
