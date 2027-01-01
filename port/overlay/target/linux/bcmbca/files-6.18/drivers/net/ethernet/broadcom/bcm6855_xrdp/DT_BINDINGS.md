<!-- SPDX-License-Identifier: GPL-2.0-or-later -->
# BCM6855 XRDP Device Tree Bindings

## Top-level node

```dts
xrdp@82000000 {
	compatible = "brcm,bcm6855-xrdp";
	reg = <0x82000000 0x01000000>;
	status = "okay";
};
```

Required properties:

| Property | Description |
|---|---|
| `compatible` | `"brcm,bcm6855-xrdp"` |
| `reg` | XRDP / Runner window: `0x82000000`, size 16 MiB (`6855_map_part.h`: `XRDP_PHYS_BASE` / `XRDP_SIZE`) |

Notes:

- The window covers Runner SRAM/register files (`0x82700000` RNR_MEM,
  `0x82800000` RNR_REGS), DSPTCHR (`0x82880000`), BBH_TX (`0x82890000`),
  BBH_RX (`0x82898000`), UBUS/SBPM (`0x828a0000`..), UNIMAC (`0x828a8000`),
  EGPHY/SGMII (`0x828ba204`/`0x828ba280`), FPM (`0x82a00000`),
  QM/DQM (`0x82c00000`/`0x82c80000`) and the XRDP top registers
  (`0x82d00000`, RCQ general config at `0x82d08500`).
- MDIO (`0xff802060`) and GPIO/pinmux (`0xff800500`) live outside the
  window and are described separately once the PHY layer is added.
- Port child nodes (`ports { port@N { ... } }`) will follow the
  `bcm6856_xrdp` layout in a later stage; M0 only probes the block map.
