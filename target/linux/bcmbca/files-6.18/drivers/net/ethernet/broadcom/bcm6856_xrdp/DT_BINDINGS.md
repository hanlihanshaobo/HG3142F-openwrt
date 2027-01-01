# BCM6856 XRDP Multi-Port Ethernet Driver — Integration & DT Bindings

Drop this directory directly into:

```text
target/linux/bcmbca/files-6.18/drivers/net/ethernet/broadcom/bcm6856_xrdp/
```

## 1. Kernel Kconfig & Makefile Wiring

In `drivers/net/ethernet/broadcom/Kconfig`:

```kconfig
source "drivers/net/ethernet/broadcom/bcm6856_xrdp/Kconfig"
```

In `drivers/net/ethernet/broadcom/Makefile`:

```makefile
obj-$(CONFIG_BCM6856_XRDP) += bcm6856_xrdp/
```

Recommended kernel config symbols for TEWA-1108V:

```text
CONFIG_BCM6856_XRDP=y
CONFIG_MOTORCOMM_PHY=y
CONFIG_PHYLIB=y
CONFIG_OF_MDIO=y
CONFIG_NVMEM=y
CONFIG_NVMEM_LAYOUT_FIXED=y
CONFIG_DEBUG_FS=y
```

## 2. Device Tree Binding (`brcm,bcm6856-xrdp-enet`)

Matches `"brcm,bcm6856-xrdp-enet"` (preferred), `"brcm,bcm6856-xrdp"`, or `"tianyi,tewa-1108v-xrdp"`.
Supports either a single `mdio` child node (`compatible = "brcm,bcm6856-mdio5"`) routing internal (1..3, 6) vs external (7) via `brcm,external-phy-mask`, OR dual `mdio-int` (master 0) / `mdio-ext` (master 1) child nodes sharing the MDIO5 mutex.

```dts
xrdp_eth: ethernet@82d00000 {
	compatible = "brcm,bcm6856-xrdp-enet";
	reg = <0x0 0x82d00000 0x0 0x100000>,  /* xrdp: RNR/BBH_RX/SBPM/UNIMAC/QEGPHY/SGMII */
	      <0x0 0x82c00000 0x0 0x080000>,  /* bbh: host TX header & RX ring */
	      <0x0 0x82600000 0x0 0x200000>,  /* sbpm-buf: 2 MiB PSRAM (mapped Normal-NC/WC) */
	      <0x0 0xffb20100 0x0 0x000020>,  /* bpcm: PMC/BPCM master */
	      <0x0 0xff800500 0x0 0x000060>,  /* gpio: GPIO/pinmux controller */
	      <0x0 0xff802060 0x0 0x000010>,  /* mdio5: CMD/CFG */
	      <0x0 0xff85a068 0x0 0x000004>;  /* mdio5-aux: MdioMasterSelect */
	reg-names = "xrdp", "bbh", "sbpm-buf", "bpcm", "gpio",
		    "mdio5", "mdio5-aux";
	memory-region = <&rdp_fpm>;
	interrupts = <GIC_SPI 128 IRQ_TYPE_LEVEL_HIGH>,
		     <GIC_SPI 129 IRQ_TYPE_LEVEL_HIGH>;

	mdio {
		compatible = "brcm,bcm6856-mdio5";
		#address-cells = <1>;
		#size-cells = <0>;
		/* Master 0 serves EGPHY 1..3, SGMII 6, and YT8821C 7 on TEWA-1108V */
		brcm,external-phy-mask = <0x00>;

		phy_egphy1: ethernet-phy@1 {
			reg = <1>;
		};

		phy_egphy2: ethernet-phy@2 {
			reg = <2>;
		};

		phy_egphy3: ethernet-phy@3 {
			reg = <3>;
		};

		/* addr 6 is reserved internally for SGMIIPLUS2 SerDes */

		phy_yt8821: ethernet-phy@7 {
			reg = <7>;
			/* Optional: if omitted, driver pulses GPIO 23 directly via MMIO */
			reset-gpios = <&gpio0 23 GPIO_ACTIVE_LOW>;
			reset-assert-us = <100000>;
			reset-deassert-us = <50000>;
		};
	};

	ports {
		#address-cells = <1>;
		#size-cells = <0>;

		port@5 {
			reg = <5>;
			label = "eth0";
			phy-handle = <&phy_yt8821>;
			phy-mode = "2500base-x";
			nvmem-cells = <&base_mac 0>;
			nvmem-cell-names = "mac-address";
		};

		port@2 {
			reg = <2>;
			label = "eth1";
			phy-handle = <&phy_egphy3>;
			phy-mode = "gmii";
			nvmem-cells = <&base_mac 1>;
			nvmem-cell-names = "mac-address";
		};

		port@1 {
			reg = <1>;
			label = "eth2";
			phy-handle = <&phy_egphy2>;
			phy-mode = "gmii";
			nvmem-cells = <&base_mac 2>;
			nvmem-cell-names = "mac-address";
		};

		port@0 {
			reg = <0>;
			label = "eth3";
			phy-handle = <&phy_egphy1>;
			phy-mode = "gmii";
			nvmem-cells = <&base_mac 3>;
			nvmem-cell-names = "mac-address";
		};
	};
};
```

> Note on `base_mac` nvmem cell: `probe()` checks `of_get_mac_address()` before touching hardware and returns `-EPROBE_DEFER` if `ubi-volume-factory` has not yet registered the `mac-base` cell provider. If a port omits `nvmem-cells`, it falls back to parent `base_mac + brcm,mac-increment` or `eth_hw_addr_random()`.

> Note on `ethernet-phy@7` & `phy-mode`: mainline Linux 6.18.64 `drivers/net/phy/motorcomm.c` (`yt8821_config_init()`, lines 3926-3948) **does** call `phy_device_reset(phydev, 1)` then `phy_device_reset(phydev, 0)` (after `phy_scan_fixups()`!) and writes `YT8821_CHIP_MODE_FORCE_BX2500` when `phydev->interface == PHY_INTERFACE_MODE_2500BASEX` (vs `AUTO_BX2500_SGMII` for `"sgmii"`), plus overwrites `0x34e/0x372/0x336/0x340`. Therefore this driver applies the TEWA-1108V YT8821C UTP AFE tuning + `AUTO_BX2500_SGMII` (`0xa001=0x0000`, `rate_matching = RATE_MATCH_NONE`) directly after `of_phy_connect()` inside `ndo_open()` (and keeps the UID fixup as a fallback for `genphy`). Both `"2500base-x"` and `"sgmii"` work in DT.

> Note on pinmux (applied automatically in `probe()`):
> - I2C0 (func 1): SDA = GPIO 19 (`0x13`), SCL = GPIO 20 (`0x14`)
> - MDIO5 (func 3): MDC = GPIO 60 (`0x3c`), MDIO = GPIO 61 (`0x3d`)
> - GPIO (func 4): LEDs `2, 13, 14, 15, 16, 17`, YT8821C reset `23` (`0x17`), reset button `82`

## 3. Introspection Endpoints

- `/sys/kernel/debug/xrdp/sbpm_status` — `GL_BAC`, `ALLOC_RPLY`, `LINK_RPLY`, `NEXT_RPLY`, `FREE_RPLY`, `ISR`, software SBPM counters
- `/sys/kernel/debug/xrdp/ports_status` — per-port link/speed/UNIMAC/TX sequence/SW+MIB stats + raw 6-bit `src_port` histogram (`(w1 >> 25) & 0x3f`)
- `/sys/kernel/debug/xrdp/serdes_yt8821` — live SGMIIPLUS2 (`0x82db2284/88`, decoded `0x8122`, `0x8000`, `0x8300`, `0x8340`, `0x8470`) + YT8821C (`BMCR/BMSR/PHYSID/PHYSR/0xa000/0xa001/0x0027`)
- `/sys/kernel/debug/xrdp/runner_status` — Runner Cores 0..7 `CFG_GLOBAL_CTRL`/`CFG_PC_STS`, `UBUS_SLV_ISR`, `BBH_RX5`, `QM`, `FPM`, `CNPL`, `NATC`
- `/sys/kernel/bcm6856_xrdp/{attached_running,fw_loaded,fw_source,offload_enabled,fastpath_stats,fp_policy,poll_interval_ns,core0_ctrl,core0_pc}`

## 4. Runner Firmware & Offload Integration

1. `bcm6856_xrdp_main.c`: `bcm6856_xrdp_load_rnr_fw_name()` loads pure-source assembled `bcm6856/rnr_host_bridge.bin` or `bcm6856/rnr_natc_fastpath.bin` onto Runner Core 0 via `request_firmware()`.
2. `bcm6856_xrdp_main.c`: `ndo_setup_tc(TC_SETUP_FT / TC_SETUP_CLSFLOWER)` binds dynamically to the loadable `bcm6856_natc` flow-offload module via `bcm6856_xrdp_register_offload()`.
