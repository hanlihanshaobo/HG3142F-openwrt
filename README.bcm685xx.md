<!-- SPDX-License-Identifier: GPL-2.0-or-later -->
# bcm685xx-immortalwrt — Broadcom BCM685xx Mainline Linux 6.18 ImmortalWrt Tree

Pure-source ImmortalWrt buildroot tree targeting **Broadcom BCM685xx**
(`target/linux/bcmbca`, ARM64 Brahma-B53, Linux 6.18+).

## What This Tree Adds

- `target/linux/bcmbca/`: Broadcom BCMBCA target support (Linux 6.18 kernel config,
  FIT sysupgrade & initramfs recovery image builders, board LED/network defaults,
  and board DTS files such as `bcm6856-tianyi-tewa-1108v.dts`).
- `target/linux/bcmbca/files-6.18/drivers/net/ethernet/broadcom/bcm6856_xrdp/`:
  Pure-source BCM6856 XRDP / SBPM / FPM / UNIMAC / SGMII+ / MDIO5 Ethernet driver
  and exported offload hooks (`<linux/bcm6856_xrdp_offload.h>`).
- `target/linux/bcmbca/patches-6.18/`:
  - `700-net-ethernet-broadcom-add-bcm6856-xrdp.patch`
  - `701-spi-bcm63xx-hsspi-support-no-clk-gate.patch` (enables `brcm,no-clk-gate`
    for HSSPI CS7 ISI voice devices)
- `configs/bcm685xx.config`: Baseline BCM685xx ImmortalWrt configuration.
- Companion out-of-tree feed: `bcm685xx-packages` (Runner 8-core offload, PMC/BPCM/PVT
  system driver, 10G PON + OMCI/OAM, zero-blob Si32192 FXS + SIP/H.248, and LuCI UI).

## Quick Build

```sh
# 1. Configure feeds (use local checkout or published GitHub repo)
cp feeds.conf.default feeds.conf
# For local development:
# sed -i 's|^src-git bcm685xx .*|src-link bcm685xx /path/to/bcm685xx-packages|' feeds.conf

./scripts/feeds update -a
./scripts/feeds install -a

# 2. Load BCM685xx baseline config and build
cp configs/bcm685xx.config .config
make defconfig
make -j$(nproc)
```

Outputs are generated under `bin/targets/bcmbca/generic/` (`*-squashfs-sysupgrade.itb`
and `*-initramfs-recovery.itb`) and `bin/packages/aarch64_cortex-a53/bcm685xx/`.

## License

BCM685xx additions are licensed under the **GNU General Public License v2.0 or later** (`GPL-2.0-or-later`). See [LICENSE](LICENSE) and [COPYING](COPYING) for base ImmortalWrt licensing.
