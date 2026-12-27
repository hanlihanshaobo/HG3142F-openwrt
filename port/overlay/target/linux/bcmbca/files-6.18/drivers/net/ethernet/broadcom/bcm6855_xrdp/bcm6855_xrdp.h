/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Broadcom BCM6855 (BCM96855 / BCM68552) XRDP / Runner definitions.
 *
 * Pure open-source Linux 6.18 driver for the FiberHome HG3142F.
 * Register addresses are taken from the Broadcom GPL SDK headers and
 * on-device probes:
 *   - port/sdk-bcm96855/sdk/shared/opensource/include/bcm963xx/6855_map_part.h
 *   - port/sdk-bcm96855/compat/rdp_probe.c
 *   - docs/evidence/2026-11-13-ring-descriptor-format.md
 */

#ifndef __BCM6855_XRDP_H__
#define __BCM6855_XRDP_H__

#include <linux/bits.h>
#include <linux/io.h>
#include <linux/types.h>

#define BCM6855_XRDP_DRV_NAME		"bcm6855_xrdp"
#define BCM6855_XRDP_DRV_VERSION	"0.1"

/* XRDP / Runner complex window (6855_map_part.h: XRDP_PHYS_BASE) */
#define BCM6855_XRDP_PHYS_BASE		0x82000000UL
#define BCM6855_XRDP_SIZE		0x01000000UL

/* Runner cores: 6 instances, 0x20000 bytes apart */
#define BCM6855_RNR_MEM_BASE		0x82700000UL
#define BCM6855_RNR_CORES		6U
#define BCM6855_RNR_CORE_STRIDE		0x00020000UL
#define BCM6855_RNR_INST_OFF		0x00010000UL	/* 32 KiB microcode RAM */
#define BCM6855_RNR_CNTXT_OFF		0x00018000UL	/* 32 KiB context RAM */
#define BCM6855_RNR_REGS_BASE		0x82800000UL
#define BCM6855_RNR_REGS_STRIDE		0x00001000UL

/* RNR per-core register offsets (from BCM6855 SDK / rtrace evidence) */
#define BCM6855_RNR_GLOBAL_CTRL		0x00U
#define BCM6855_RNR_INT_CTRL		0x08U
#define BCM6855_RNR_GEN_CFG		0x30U
#define BCM6855_RNR_DDR_CFG		0x40U
#define BCM6855_RNR_PSRAM_CFG		0x44U
#define BCM6855_RNR_PC_STS		0x5cU

/* CPU ring descriptors (16 entries x 16 B, see evidence doc) */
#define BCM6855_CPU_RING_BASE		0x82703000UL
#define BCM6855_CPU_RING_MAX		16U
#define BCM6855_CPU_RING_DESC_SIZE	16U

/* Routing / queue blocks */
#define BCM6855_DSPTCHR_BASE		0x82880000UL
#define BCM6855_BBH_TX_BASE		0x82890000UL	/* 3 instances, stride 0x2000 */
#define BCM6855_BBH_TX_STRIDE		0x00002000UL
#define BCM6855_BBH_TX_INSTANCES	3U

#define BCM6855_BBH_RX_BASE		0x82898000UL	/* ports, stride 0x400 */
#define BCM6855_BBH_RX_STRIDE		0x00000400UL
#define BCM6855_BBH_RX_PORTS		7U

/* Port / buffer / table blocks */
#define BCM6855_UBUS_MSTR_BASE		0x8289c000UL
#define BCM6855_UBUS_SLV_BASE		0x828a0000UL
#define BCM6855_SBPM_BASE		0x828a1000UL
#define BCM6855_DMA_BASE		0x828a1800UL
#define BCM6855_PSRAM_BASE		0x828a2800UL
#define BCM6855_UNIMAC_BASE		0x828a8000UL
#define BCM6855_UNIMAC_CONF_STRIDE	0x00001000UL
#define BCM6855_UNIMAC_MIB_STRIDE	0x00000400UL
#define BCM6855_UNIMAC_TOP_STRIDE	0x00000400UL

#define BCM6855_EGPHY_BASE		0x828ba204UL
#define BCM6855_SGMII_BASE		0x828ba280UL
#define BCM6855_WAN_BASE		0x828ba000UL

#define BCM6855_TCAM_BASE		0x82900000UL
#define BCM6855_HASH_BASE		0x82920000UL
#define BCM6855_BAC_IF_BASE		0x82940000UL
#define BCM6855_NATC_BASE		0x82950000UL
#define BCM6855_FPM_BASE		0x82a00000UL
#define BCM6855_QM_BASE			0x82c00000UL
#define BCM6855_DQM_BASE		0x82c80000UL

/* XRDP top-level registers (RCQ general config at +0x8500) */
#define BCM6855_XRDP_REGS_BASE		0x82d00000UL
#define BCM6855_XRDP_RCQ_GEN_CFG	0x82d08500UL

/* QEGPHY control (PLL / reset / bias), vendor SDK qegphy_ctrl_init */
#define BCM6855_QEGPHY_CTRL_BASE	0x828ba20cUL
#define BCM6855_QEGPHY_CTRL_SIZE	0x4UL

/* MDIO (in PERF block, 6855_map_part.h) */
#define BCM6855_MDIO_BASE		0xff802060UL
#define BCM6855_MDIO_SIZE		0x00000010UL
#define BCM6855_MDIO_CMD		0x00U
#define BCM6855_MDIO_CFG		0x04U
#define BCM6855_MDIO_CMD_BUSY		BIT(29)
#define BCM6855_MDIO_CMD_FAIL		BIT(28)
#define BCM6855_MDIO_CMD_OP_R22		(2U << 26)
#define BCM6855_MDIO_CMD_OP_W22		(1U << 26)
#define BCM6855_MDIO_CFG_C22		BIT(0)
#define BCM6855_MDIO_CFG_FREERUN	BIT(13)

/* GPIO / pinmux */
#define BCM6855_GPIO_BASE		0xff800500UL
#define BCM6855_GPIO_SIZE		0x00000060UL

/* Read-only block inventory for probe diagnostics */
struct bcm6855_xrdp_block {
	const char *name;
	u32 base;
};

#endif /* __BCM6855_XRDP_H__ */
