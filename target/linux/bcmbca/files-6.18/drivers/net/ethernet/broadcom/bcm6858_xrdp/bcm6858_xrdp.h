/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Broadcom BCM68580 Rev B0 (Sony NSD-G3000T) XRDP / LPORT / PMC v2 driver.
 *
 * Pure open-source GPL-2.0-or-later driver (ZERO proprietary blobs).
 * Verified hardware topology (968580XREF, port_map=0x17):
 *   - eth0 (LPORT 0, BBH 4 [SWAPPED!], XLIF 0): 1G QEGPHY C22 MDIO 1
 *   - eth1 (LPORT 1, BBH 1,            XLIF 1): 1G QEGPHY C22 MDIO 2
 *   - eth2 (LPORT 2, BBH 2,            XLIF 2): 1G QEGPHY C22 MDIO 3
 *   - eth3 (LPORT 4, BBH 0 [SWAPPED!], XLIF 4): 10G BCM84891L B0 C45 MDIO 0x1e,
 *     Merlin Dual SerDes 0 Lane 1 (XFI), GPIO 55 HIGH (func 5), MDI pair-swap
 *   - pon0 (logical port 6, WAN BBH 8 @ 0x80170000/0x80172000)
 */

#ifndef __BCM6858_XRDP_H__
#define __BCM6858_XRDP_H__

#include <linux/bcm6856_xrdp_offload.h>
#include <linux/etherdevice.h>
#include <linux/hrtimer.h>
#include <linux/io.h>
#include <linux/mdio.h>
#include <linux/mutex.h>
#include <linux/netdevice.h>
#include <linux/phy.h>
#include <linux/spinlock.h>
#include <linux/types.h>
#include <linux/u64_stats_sync.h>
#include <linux/workqueue.h>

#define BCM6858_DRV_NAME		"bcm6858_xrdp"
#define BCM6858_DRV_VERSION		"1.0"

/* Port & Runner topology */
#define BCM6858_MAX_LPORT_PORTS		8U	/* LPORT XLMAC 0..7 */
#define BCM6858_PORT_PON		6U	/* ABI slot 6 = pon0 WAN */
#define BCM6858_MAX_PORTS		7U	/* ABI table size matching bcm6856 */
#define BCM6858_WAN_BBH_ID		8U
#define BCM6858_RNR_NUM_CORES		16
#define BCM6858_RNR_NUM_QUADS		4
#define BCM6858_RX_NUM_QUADS		4U
#define BCM6858_RX_RSS_QUADS		3U	/* Q1=Core 7, Q2=Core 11, Q3=Core 15 */
#define BCM6858_RX_IRQ_MASK_ALL		GENMASK(BCM6858_RX_NUM_QUADS - 1U, 0)
#define BCM6858_PON_MAX_TCONTS		40U
#define BCM6858_PON_MAX_FLOWS		256U
#define BCM6858_PON_MAX_MTU		2000U

/* Sony NSD-G3000T (968580XREF) active port mask & PHYs */
#define BCM6858_G3000T_PORT_MAP		0x17U	/* LPORT 0, 1, 2, 4 */
#define BCM6858_BCM84891L_MDIO_ADDR	0x1eU
#define BCM6858_BCM84891L_ID1		0x3590U
#define BCM6858_BCM84891L_ID2		0x5081U
#define BCM6858_BCM84891L_ID2_MASK	0xfff0U

/* Board control GPIOs (pinmux func 5 on BCM68580 B0) */
#define BCM6858_GPIO_WDT_KICK		2U
#define BCM6858_GPIO_XGPHY_EN		55U
#define BCM6858_PINMUX_FUNC_GPIO	5U

/* Physical MMIO bases */
#define BCM6858_PHYS_LPORT		0x80138000UL
#define BCM6858_SIZE_LPORT		0x00006000UL
#define BCM6858_PHYS_WAN_BBH		0x80170000UL
#define BCM6858_SIZE_WAN_BBH		0x00004000UL
#define BCM6858_PHYS_PMC		0x80200000UL
#define BCM6858_SIZE_PMC		0x00005000UL
#define BCM6858_PHYS_PROCMON		0x80280000UL
#define BCM6858_SIZE_PROCMON		0x00001000UL
#define BCM6858_PHYS_RNR_MEM0		0x82200000UL
#define BCM6858_SIZE_RNR_MEM0		0x00020000UL
#define BCM6858_PHYS_RNR_REGS0		0x82280000UL
#define BCM6858_SIZE_RNR_REGS0		0x00010000UL
#define BCM6858_PHYS_PSRAM		0x82600000UL
#define BCM6858_SIZE_PSRAM		0x00080000UL /* 512 KiB = 4096 BNs */
#define BCM6858_PHYS_FPM		0x82a00000UL
#define BCM6858_SIZE_FPM		0x00001000UL
#define BCM6858_PHYS_XRDP_PERIPH	0x82d00000UL
#define BCM6858_SIZE_XRDP_PERIPH	0x00030000UL
#define BCM6858_PHYS_UBUS4_SYS		0x83000000UL
#define BCM6858_SIZE_UBUS4_SYS		0x00001000UL
#define BCM6858_PHYS_GPIO		0xff800500UL
#define BCM6858_SIZE_GPIO		0x00000060UL
#define BCM6858_PHYS_LED_CTRL		0xff800800UL
#define BCM6858_SIZE_LED_CTRL		0x00000100UL

/* PMC v2 (0x80200000) & PROCMON (0x80280000) */
#define BCM6858_PMC_HOST_MBOX_IN	0x1028U
#define BCM6858_PMC_GP_TMR0_CTL		0x10b4U
#define BCM6858_PMC_GP_TMR0_TIMEOUT	0xa0061a80U
#define BCM6858_PMC_DQM_NOT_EMPTY_STS	0x1820U
#define BCM6858_PMC_DQM_REPLY_BIT	BIT(1)
#define BCM6858_PMC_DQM_Q0_DATA		0x1c00U /* Host -> PMC */
#define BCM6858_PMC_DQM_Q1_DATA		0x1c10U /* PMC -> Host */

#define BCM6858_PMC_CMD_PING		0x05U
#define BCM6858_PMC_CMD_READ_BPCM	0x0bU
#define BCM6858_PMC_CMD_WRITE_BPCM	0x0dU
#define BCM6858_PMC_CMD_GET_PVT		0x15U
#define BCM6858_PMC_CMD_POWER_ON_DEV	0x16U
#define BCM6858_PMC_CMD_POWER_ON_ZONE	0x17U
#define BCM6858_PMC_CMD_GET_REV		0x1cU

#define BCM6858_PMBM_BASE(bus)		(0x00c0U + ((bus) * 0x20U))
#define BCM6858_PMBM_CTRL		0x00U
#define BCM6858_PMBM_WR_DATA		0x04U
#define BCM6858_PMBM_RD_DATA		0x0cU

/* Verified BCM68580 B0 BPCM device addresses */
#define BCM6858_BPCM_DEV_PERIPH		0x0000U
#define BCM6858_BPCM_DEV_SYSPLL		0x0002U
#define BCM6858_BPCM_DEV_RDPPLL		0x0003U
#define BCM6858_BPCM_DEV_UNIPLL		0x0005U
#define BCM6858_BPCM_DEV_BIUPLL		0x001eU
#define BCM6858_BPCM_DEV_BIU		0x001fU
#define BCM6858_BPCM_DEV_SPU		0x0106U
#define BCM6858_BPCM_DEV_LPORT		0x0109U
#define BCM6858_BPCM_DEV_USB30		0x010aU
#define BCM6858_BPCM_DEV_WAN		0x010bU
#define BCM6858_BPCM_DEV_XRDP		0x010cU
#define BCM6858_BPCM_DEV_XRDP_QM	0x010dU
#define BCM6858_BPCM_DEV_XRDP_QUAD0	0x010eU
#define BCM6858_BPCM_DEV_XRDP_QUAD1	0x010fU
#define BCM6858_BPCM_DEV_XRDP_QUAD2	0x0110U
#define BCM6858_BPCM_DEV_XRDP_QUAD3	0x0111U
#define BCM6858_BPCM_DEV_PCIE0		0x0112U
#define BCM6858_BPCM_DEV_PCIE1		0x0113U
#define BCM6858_BPCM_DEV_SATA		0x0114U
#define BCM6858_BPCM_DEV_PCIE2		0x0115U

/* GPIO / Pinmux (0xff800500) */
#define BCM6858_GPIO_DIR(bank)		(0x00U + 4U * (bank))
#define BCM6858_GPIO_DATA(bank)		(0x20U + 4U * (bank))
#define BCM6858_PINMUX_TEST		0x54U
#define BCM6858_PINMUX_DATA		0x58U
#define BCM6858_PINMUX_CTRL		0x5cU
#define BCM6858_PINMUX_LOAD_CMD		0x21U

/* LPORT sub-block offsets (relative to 0x80138000) */
#define BCM6858_LPORT_XLMAC_Q0		0x0000U	/* +0x400 * p (p=0..3) */
#define BCM6858_LPORT_MIB_Q0		0x1000U	/* +0x400 * p (p=0..3) */
#define BCM6858_LPORT_XLMAC_Q1		0x2000U	/* +0x400 * (p-4) (p=4..7) */
#define BCM6858_LPORT_MIB_Q1		0x3000U	/* +0x400 * (p-4) (p=4..7) */
#define BCM6858_LPORT_CTRL		0x4000U
#define BCM6858_LPORT_SRDS		0x400cU
#define BCM6858_LPORT_LED_BASE		0x4074U	/* +0x0c * p (p=0..7) */
#define BCM6858_LPORT_LED_STRIDE	0x0cU
#define BCM6858_LPORT_XLMAC_CONF_Q0	0x5000U
#define BCM6858_LPORT_MIB_CONF_Q0	0x5100U
#define BCM6858_LPORT_XLMAC_CONF_Q1	0x5200U
#define BCM6858_LPORT_MIB_CONF_Q1	0x5300U
#define BCM6858_LPORT_MDIO		0x5400U
#define BCM6858_LPORT_INTR		0x5500U
#define BCM6858_LPORT_MAB_Q0		0x5700U
#define BCM6858_LPORT_MAB_Q1		0x5800U

/* LPORT_CTRL (0x8013c000) registers */
#define BCM6858_LPORT_CTRL_CNTRL	0x00U	/* 0x210 for G3000T (P4_MODE|GPORT_SEL_4) */
#define BCM6858_LPORT_CTRL_G3000T_VAL	0x00000210U
#define BCM6858_QEGPHY_TEST_CNTRL	0x40U
#define BCM6858_QEGPHY_CNTRL		0x44U
#define BCM6858_QEGPHY_STATUS		0x48U
#define BCM6858_LPORT_CTRL_LED_BLINK	0xd4U	/* 0x8013c0d4: [31:16] on, [15:0] off */
#define BCM6858_LPORT_CTRL_LED_SERIAL	0xd8U	/* 0x8013c0d8: [24:23] smode, [15:0] port_en */
#define BCM6858_LPORT_LED_SMODE_SH	23
#define BCM6858_LPORT_LED_SMODE_MSK	GENMASK(24, 23)
#define BCM6858_LPORT_LED_SMODE_PAR	2U
#define BCM6858_LPORT_LED_PORT_EN_MSK	GENMASK(15, 0)

/* Per-port LPORT_LED (0x8013c074 + p * 0x0c) registers */
#define BCM6858_LPORT_LED_CNTRL		0x00U
#define BCM6858_LPORT_LED_SEL		0x04U	/* activity blink select per speed (3b each) */
#define BCM6858_LPORT_LED_ENC		0x08U	/* active-LOW steady LED bitmap per speed */
#define BCM6858_LPORT_LED_RX_ACT_EN	BIT(0)
#define BCM6858_LPORT_LED_TX_ACT_EN	BIT(1)
#define BCM6858_LPORT_LED_ACT_SEL_MSK	GENMASK(4, 2)
#define BCM6858_LPORT_LED_SPD_MASK	GENMASK(17, 0)

/* SoC Parallel/Serial LED Controller (0xff800800, BCM68580 / BCM63138) */
#define BCM6858_LED_GLB_CTRL		0x00U	/* 0x0a: SERIAL_LED_EN_POL | DATA_PPOL */
#define BCM6858_LED_MASK		0x04U	/* HW LED source mask (0xdb for eth0..eth2) */
#define BCM6858_LED_HW_EN		0x08U	/* HW LED enable (0xdb for eth0..eth2) */
#define BCM6858_LED_SER_SHIFT_SEL	0x0cU	/* 0x00: parallel mode */
#define BCM6858_LED_FLASH_RATE(i)	(0x10U + 4U * (i)) /* 4b/ch flash rate for LEDs 0..31 */
#define BCM6858_LED_FLASH_RATE1		0x10U	/* 4b/ch flash rate for LEDs 0..7 */
#define BCM6858_LED_BRIGHT_CTRL(i)	(0x20U + 4U * (i)) /* 0x88888888 = 100% */
#define BCM6858_LED_POWER_CFG		0x30U
#define BCM6858_LED_HW_POLARITY		0xb4U	/* 0xc0000000 on BCM68580 Rev B0 */
#define BCM6858_LED_SW_DATA		0xb8U
#define BCM6858_LED_SW_POLARITY		0xbcU
#define BCM6858_LED_PAR_POLARITY	0xc0U	/* 0 = active-LOW parallel LED output */
#define BCM6858_LED_SER_POLARITY	0xc4U
#define BCM6858_LED_HW_STATUS		0xc8U	/* live HW LED input bitmap */
#define BCM6858_LED_FLASH_STATUS	0xccU
#define BCM6858_LED_FLASH_BRT_CTRL	0xd0U
#define BCM6858_LED_P_OUT_STATUS	0xd4U	/* live parallel LED output pin bitmap */
#define BCM6858_LED_S_OUT_STATUS	0xd8U
#define BCM6858_G3000T_HW_LED_MASK	0x000000dbU /* OPTLED ch 0,1,3,4,6,7 */
#define BCM6858_G3000T_FLASH_CLR_MASK	0x77077077U /* 3b flash fields for ch 0,1,3,4,6,7 */
#define BCM6858_QEGPHY_CNTRL_IDDQ_GLBL	BIT(0)
#define BCM6858_QEGPHY_CNTRL_EXT_PD_SH	1
#define BCM6858_QEGPHY_CNTRL_EXT_PD_MSK	GENMASK(4, 1)
#define BCM6858_QEGPHY_CNTRL_IDDQ_BIAS	BIT(6)
#define BCM6858_QEGPHY_CNTRL_RESET	BIT(8)
#define BCM6858_QEGPHY_CNTRL_PHYAD_SH	12
#define BCM6858_QEGPHY_CNTRL_PHYAD_MSK	GENMASK(16, 12)
#define BCM6858_QEGPHY_STAT_PLL_LOCK	BIT(8)

/* LPORT_SRDS (0x8013c00c) Merlin Dual SerDes 0 registers */
#define BCM6858_SRDS0_CNTRL		0x04U	/* 0x8013c010 */
#define BCM6858_SRDS0_ADDR		0x08U	/* 0x8013c014 */
#define BCM6858_SRDS0_MASK		0x0cU	/* 0x8013c018 (INVERTED MASK!) */
#define BCM6858_SRDS0_DUAL_CNTRL	0x40U	/* 0x8013c04c */
#define BCM6858_SRDS0_DUAL_STATUS	0x44U	/* 0x8013c050 */
#define BCM6858_SRDS_CMD_ERR		BIT(18)
#define BCM6858_SRDS_CMD_START_BUSY	BIT(17)
#define BCM6858_SRDS_CMD_READ		BIT(16)
#define BCM6858_SRDS_DATA_MASK		0xffffU

/* XLMAC_CONF / MIB_CONF indirect 64-bit holding registers */
#define BCM6858_XLMAC_CONF_DIR_WR_HI	0x00U
#define BCM6858_XLMAC_CONF_DIR_RD_HI	0x04U
#define BCM6858_MIB_CONF_RD_HI		0x04U

/* 64-bit XLMAC registers */
#define BCM6858_XLMAC_CTRL		0x00U
#define BCM6858_XLMAC_CTRL_TX_EN	BIT_ULL(0)
#define BCM6858_XLMAC_CTRL_RX_EN	BIT_ULL(1)
#define BCM6858_XLMAC_CTRL_SOFT_RESET	BIT_ULL(6)
#define BCM6858_XLMAC_CTRL_SW_LINK	BIT_ULL(12)
#define BCM6858_XLMAC_CTRL_LINK_SEL	BIT_ULL(13)
#define BCM6858_XLMAC_MODE		0x08U
#define BCM6858_XLMAC_MODE_SPEED_SH	4
#define BCM6858_XLMAC_MODE_SPEED_MASK	GENMASK_ULL(6, 4)
#define BCM6858_XLMAC_SPEED_10M		0ULL
#define BCM6858_XLMAC_SPEED_100M	1ULL
#define BCM6858_XLMAC_SPEED_1G		2ULL
#define BCM6858_XLMAC_SPEED_2P5G	3ULL
#define BCM6858_XLMAC_SPEED_10G		4ULL	/* 5G uses 10G + TX_CTRL throttle */
#define BCM6858_XLMAC_TX_CTRL		0x20U
#define BCM6858_XLMAC_TX_CRC_MODE_MSK	GENMASK_ULL(1, 0)
#define BCM6858_XLMAC_TX_DISCARD	BIT_ULL(2)
#define BCM6858_XLMAC_TX_PAD_EN		BIT_ULL(4)
#define BCM6858_XLMAC_TX_PAD_TH_SH	5
#define BCM6858_XLMAC_TX_PAD_TH_MSK	GENMASK_ULL(11, 5)
#define BCM6858_XLMAC_TX_AVG_IPG_SH	12
#define BCM6858_XLMAC_TX_AVG_IPG_MSK	GENMASK_ULL(18, 12)
#define BCM6858_XLMAC_TX_THROT_NUM_SH	19
#define BCM6858_XLMAC_TX_THROT_NUM_MSK	GENMASK_ULL(24, 19)
#define BCM6858_XLMAC_TX_THROT_DEN_SH	25
#define BCM6858_XLMAC_TX_THROT_DEN_MSK	GENMASK_ULL(32, 25)
#define BCM6858_XLMAC_TX_PREAMBLE_SH	33
#define BCM6858_XLMAC_TX_PREAMBLE_MSK	GENMASK_ULL(36, 33)
#define BCM6858_XLMAC_TX_THRESH_SH	38
#define BCM6858_XLMAC_TX_THRESH_MSK	GENMASK_ULL(41, 38)
#define BCM6858_XLMAC_RX_CTRL		0x30U
#define BCM6858_XLMAC_RX_STRIP_CRC	BIT_ULL(2)
#define BCM6858_XLMAC_RX_RUNT_TH_SH	4
#define BCM6858_XLMAC_RX_RUNT_TH_MSK	GENMASK_ULL(10, 4)
#define BCM6858_XLMAC_RX_MAX_SIZE	0x40U

/* LPORT_MIB per-port offsets (40-bit packets / 48-bit bytes via MIB_CONF +0x04) */
#define BCM6858_MIB_GRXPKT		0x058U
#define BCM6858_MIB_GRXUCA		0x060U
#define BCM6858_MIB_GRXMCA		0x068U
#define BCM6858_MIB_GRXBCA		0x070U
#define BCM6858_MIB_GRXFCS		0x078U
#define BCM6858_MIB_GRXALN		0x0b0U
#define BCM6858_MIB_GRXFLR		0x0b8U
#define BCM6858_MIB_GRXOVR		0x0d0U
#define BCM6858_MIB_GRXJBR		0x0d8U
#define BCM6858_MIB_GRXMTUE		0x0e0U
#define BCM6858_MIB_GRXPOK		0x110U
#define BCM6858_MIB_GRXBYT		0x1a0U
#define BCM6858_MIB_GTXPOK		0x220U
#define BCM6858_MIB_GTXPKT		0x228U
#define BCM6858_MIB_GTXUCA		0x230U
#define BCM6858_MIB_GTXMCA		0x238U
#define BCM6858_MIB_GTXBCA		0x240U
#define BCM6858_MIB_GTXJBR		0x258U
#define BCM6858_MIB_GTXFCS		0x260U
#define BCM6858_MIB_GTXOVR		0x270U
#define BCM6858_MIB_GTXBYT		0x320U
#define BCM6858_MIB_PKT_MASK		0xffffffffffULL
#define BCM6858_MIB_BYT_MASK		0xffffffffffffULL

/* LPORT_MDIO (0x8013d400) */
#define BCM6858_MDIO_CMD		0x00U
#define BCM6858_MDIO_CFG		0x04U
#define BCM6858_MDIO_CMD_START_BUSY	BIT(29)
#define BCM6858_MDIO_CMD_FAIL		BIT(28)
#define BCM6858_MDIO_CMD_OP_SHIFT	26
#define BCM6858_MDIO_OP_C45_ADDR	0U
#define BCM6858_MDIO_OP_WR		1U
#define BCM6858_MDIO_OP_RD_C22		2U
#define BCM6858_MDIO_OP_RD_C45		3U
#define BCM6858_MDIO_CMD_PHY_SHIFT	21
#define BCM6858_MDIO_CMD_REG_SHIFT	16
#define BCM6858_MDIO_CFG_CLK_DIV_SH	4
#define BCM6858_MDIO_CFG_CLK_DIV_VAL	0x0cU
#define BCM6858_MDIO_CFG_C22		BIT(0)

/* LPORT_MAB (0x8013d700 Q0 / 0x8013d800 Q1) */
#define BCM6858_MAB_CNTRL		0x00U
#define BCM6858_MAB_TX_WRR_CTRL		0x04U
#define BCM6858_MAB_LINK_DOWN_RST_EN	BIT(16)
#define BCM6858_MAB_XGMII_TX_RST	BIT(12)
#define BCM6858_MAB_GMII_TX_RST(p)	BIT(8 + ((p) & 3U))
#define BCM6858_MAB_XGMII_RX_RST	BIT(4)
#define BCM6858_MAB_GMII_RX_RST(p)	BIT((p) & 3U)

/* XRDP Periph sub-block offsets (relative to 0x82d00000) */
#define BCM6858_XRDP_BBH_TX(n)		((n) * 0x4000U)
#define BCM6858_XRDP_BBH_RX(n)		(0x2000U + (n) * 0x4000U)
#define BCM6858_XRDP_DSPTCHR		0x20000U
#define BCM6858_XRDP_UBUS_MSTR0		0x28000U
#define BCM6858_XRDP_UBUS_MSTR1		0x29000U
#define BCM6858_XRDP_UBUS_SLV		0x2a000U
#define BCM6858_XRDP_XLIF(p)		(0x2b000U + (p) * 0x200U)
#define BCM6858_XRDP_SBPM		0x2c000U
#define BCM6858_XRDP_DMA(n)		(0x2c800U + (n) * 0x400U) /* 0/1=DMA, 2/3=SDMA */
#define BCM6858_DMA_PTRRST		0x0d0U

/* XLIF per-port registers (0x82d2b000 + 0x200 * p) */
#define BCM6858_XLIF_RX_IF_DIS		0x00U
#define BCM6858_XLIF_TX_IF_ENABLE	0x40U
#define BCM6858_XLIF_SET_CREDITS	0x48U
#define BCM6858_XLIF_SET_CREDITS_FLUSH	BIT(12)
#define BCM6858_XLIF_URUN_PORT_EN	0x50U
#define BCM6858_XLIF_TX_THRESHOLD	0x54U

/* Broadcom Bus IDs (BCM68580 B0 verified) */
#define BCM6858_BB_ID_DISPATCHER	18U
#define BCM6858_BB_ID_DMA0		19U
#define BCM6858_BB_ID_DMA1		20U
#define BCM6858_BB_ID_SDMA0		21U
#define BCM6858_BB_ID_SDMA1		22U
#define BCM6858_BB_ID_FPM		23U
#define BCM6858_BB_ID_RX_PON		45U
#define BCM6858_BB_ID_TX_PON_ETH_PD	46U
#define BCM6858_BB_ID_SBPM		48U

/* UBUS_SLV registers (0x82d2a000) */
#define BCM6858_UBUS_SLV_VPB_BASE	0x04U
#define BCM6858_UBUS_SLV_VPB_MASK	0x08U
#define BCM6858_UBUS_SLV_APB_BASE	0x0cU
#define BCM6858_UBUS_SLV_APB_MASK	0x10U
#define BCM6858_UBUS_SLV_DQM_BASE	0x14U
#define BCM6858_UBUS_SLV_DQM_MASK	0x18U
#define BCM6858_UBUS_SLV_ISR		0x80U
#define BCM6858_UBUS_SLV_ISM		0x84U
#define BCM6858_UBUS_SLV_IER		0x88U
#define BCM6858_UBUS_SLV_ITR		0x8cU

/* UBUS_MSTR registers (0x82d28000 / 0x82d29000) */
#define BCM6858_UBUS_MSTR_EN		0x00U
#define BCM6858_UBUS_MSTR_HYST_CTRL	0x08U

/* SBPM registers (0x82d2c000 — identical offsets to BCM68560, 4092 BNs!) */
#define BCM6858_SBPM_INIT_FREE_LIST	0x000U
#define BCM6858_SBPM_ALLOC		0x004U
#define BCM6858_SBPM_ALLOC_STAT		0x008U
#define BCM6858_SBPM_LINK		0x01cU
#define BCM6858_SBPM_LINK_STAT		0x020U
#define BCM6858_SBPM_NEXT		0x024U
#define BCM6858_SBPM_NEXT_STAT		0x028U
#define BCM6858_SBPM_FREE		0x038U
#define BCM6858_SBPM_FREE_STAT		0x03cU
#define BCM6858_SBPM_GL_TRSH		0x04cU
#define BCM6858_SBPM_UG0_TRSH		0x050U
#define BCM6858_SBPM_UG1_TRSH		0x054U
#define BCM6858_SBPM_UG0_BAC		0x078U
#define BCM6858_SBPM_UG1_BAC		0x07cU
#define BCM6858_SBPM_GL_BAC		0x098U
#define BCM6858_SBPM_UG0_EXCL_HIGH_TRSH	0x09cU
#define BCM6858_SBPM_UG1_EXCL_HIGH_TRSH	0x100U
#define BCM6858_SBPM_UG0_EXCL_LOW_TRSH	0x104U
#define BCM6858_SBPM_UG1_EXCL_LOW_TRSH	0x108U
#define BCM6858_SBPM_UG_STATUS		0x11cU
#define BCM6858_SBPM_UG_MAP_LOW		0x18cU
#define BCM6858_SBPM_UG_MAP_HIGH	0x190U
#define BCM6858_SBPM_UG_BAC_MAX		0x1acU
#define BCM6858_SBPM_ISR		0x200U
#define BCM6858_SBPM_MAX_BNS		4092U	/* 0..4091 (0xffb) in 512 KiB PSRAM */
#define BCM6858_SBPM_BLK_SIZE		128U
#define BCM6858_SBPM_BN_MASK		0x3fffU
#define BCM6858_SBPM_NULL		0x3fffU
#define BCM6858_SBPM_ALLOC_CMD		0x000fc000U
#define BCM6858_SBPM_FREE_CMD		0x800fc000U
#define BCM6858_SBPM_LINK_VALID		0x00004000U
#define BCM6858_SBPM_STAT_RDY		BIT(31)
#define BCM6858_SBPM_STAT_BUSY		BIT(30)
#define BCM6858_SBPM_STAT_ACK		BIT(0)
#define BCM6858_SBPM_NEXT_EOC		BIT(15)

/* DSPTCHR (0x82d20000 — PDRAM shifted to +0x4000 on BCM68580!) */
#define BCM6858_DSPTCHR_REORDR_CFG	0x0000U
#define BCM6858_DSPTCHR_VQ_EN		0x0004U
#define BCM6858_DSPTCHR_Q_LIMITS(q)	(0x0300U + (q) * 4U)
#define BCM6858_DSPTCHR_Q_COHRENCY(q)	(0x0380U + (q) * 4U)
#define BCM6858_DSPTCHR_CRDT_CFG(q)	(0x0400U + (q) * 4U)
#define BCM6858_DSPTCHR_Q_DEST		0x04c0U
#define BCM6858_DSPTCHR_MASK_MSK_Q(rg)	(0x0600U + (rg) * 4U)
#define BCM6858_DSPTCHR_EGRS_DLY_QM_CRDT	0x0630U
#define BCM6858_DSPTCHR_EGRS_NON_DLY_QM_CRDT	0x0634U
#define BCM6858_DSPTCHR_QDES_HEAD(q)	(0x2000U + (q) * 0x20U)
#define BCM6858_DSPTCHR_FLLDES_HEAD	0x2700U
#define BCM6858_DSPTCHR_FLLDES_TAIL	0x270cU
#define BCM6858_DSPTCHR_BDRAM_NEXT(i)	(0x3000U + (i) * 4U)
#define BCM6858_DSPTCHR_PDRAM_BASE	0x4000U
#define BCM6858_DSPTCHR_BDRAM_ENTRIES	1024U

/* FPM (0x82a00000) */
#define BCM6858_FPM_CTL			0x0000U
#define BCM6858_FPM_CTL_INIT_MEM	BIT(4)
#define BCM6858_FPM_CTL_POOL1_EN	BIT(16)
#define BCM6858_FPM_INTR_MSK		0x0010U
#define BCM6858_FPM_INTR_STS		0x0014U
#define BCM6858_FPM_STAT2		0x0054U
#define BCM6858_FPM_XON_XOFF		0x00c0U
#define BCM6858_FPM_ALLOC_POOL2		0x0208U /* 2048B pool */
#define BCM6858_FPM_ALLOC_POOL2_ALT	0x0408U
#define BCM6858_FPM_MIN_POOL_SIZE	(32U * 1024U * 1024U)
#define BCM6858_FPM_CHUNK_SIZE		512U

/* BBH_TX / BBH_RX common register offsets */
#define BCM6858_BBH_TX_MACTYPE		0x000U
#define BCM6858_BBH_TX_BBCFG_1		0x004U
#define BCM6858_BBH_TX_BBCFG_2		0x008U
#define BCM6858_BBH_TX_DDR_CFG		0x00cU
#define BCM6858_BBH_TX_RNRCFG_1(i)	(0x010U + ((i) * 4U))
#define BCM6858_BBH_TX_RNRCFG_2(i)	(0x018U + ((i) * 4U))
#define BCM6858_BBH_TX_DMACFG		0x020U
#define BCM6858_BBH_TX_SDMACFG		0x024U
#define BCM6858_BBH_TX_SBPMCFG		0x028U
#define BCM6858_BBH_TX_DDRTMBASEL0	0x02cU
#define BCM6858_BBH_TX_DDRTMBASEL1	0x030U
#define BCM6858_BBH_TX_DDRTMBASEH0	0x034U
#define BCM6858_BBH_TX_DDRTMBASEH1	0x038U
#define BCM6858_BBH_TX_DFIFOCTRL	0x03cU
#define BCM6858_BBH_TX_ARB_CFG		0x040U
#define BCM6858_BBH_TX_Q2RNR		0x048U
#define BCM6858_BBH_TX_TXRSTCMD		0x0b0U
#define BCM6858_BBH_TX_WAN_PDBASE	0x100U
#define BCM6858_BBH_TX_WAN_PDSIZE	0x150U
#define BCM6858_BBH_TX_WAN_PDWKUPH	0x200U
#define BCM6858_BBH_TX_WAN_PD_BYTE_TH	0x250U
#define BCM6858_BBH_TX_WAN_PD_BYTE_TH_EN 0x300U
#define BCM6858_BBH_TX_WAN_PDEMPTY	0x304U
#define BCM6858_BBH_TX_WAN_STSRNRCFG_1(i) (0x310U + ((i) * 4U))
#define BCM6858_BBH_TX_WAN_STSRNRCFG_2(i) (0x320U + ((i) * 4U))
#define BCM6858_BBH_TX_WAN_MSGRNRCFG_1(i) (0x330U + ((i) * 4U))
#define BCM6858_BBH_TX_WAN_MSGRNRCFG_2(i) (0x340U + ((i) * 4U))
#define BCM6858_BBH_TX_WAN_EPNCFG	0x350U
#define BCM6858_BBH_TX_WAN_FLOW2PORT	0x354U
#define BCM6858_BBH_TX_WAN_TS		0x358U
#define BCM6858_BBH_TX_LAN_PDBASE	0x400U
#define BCM6858_BBH_TX_LAN_PDSIZE	0x450U
#define BCM6858_BBH_TX_LAN_PDEMPTY	0x604U
#define BCM6858_BBH_TX_LAN_TXTHRESH	0x608U
#define BCM6858_BBH_TX_DBG_SRAMPD	0x700U
#define BCM6858_BBH_TX_DBG_DDRPD	0x704U
#define BCM6858_BBH_TX_DBG_PDDROP	0x708U
#define BCM6858_BBH_TX_DBG_STSCNT	0x710U
#define BCM6858_BBH_TX_DBG_STSDROP	0x714U
#define BCM6858_BBH_TX_DBG_MSGCNT	0x718U
#define BCM6858_BBH_TX_DBG_MSGDROP	0x71cU
#define BCM6858_BBH_TX_DBG_GETNEXTNULL	0x720U
#define BCM6858_BBH_TX_DBG_FLUSHPKTS	0x724U
#define BCM6858_BBH_TX_DBG_LENERR	0x728U
#define BCM6858_BBH_TX_DBG_SRAMPKT	0x730U
#define BCM6858_BBH_TX_DBG_DDRPKT	0x734U
#define BCM6858_BBH_TX_DBG_SRAMBYTE	0x738U
#define BCM6858_BBH_TX_DBG_DDRBYTE	0x73cU

#define BCM6858_BBH_RX_BBCFG		0x000U
#define BCM6858_BBH_RX_DISPVIQ		0x004U
#define BCM6858_BBH_RX_SDMAADDR		0x01cU
#define BCM6858_BBH_RX_SDMACFG		0x020U
#define BCM6858_BBH_RX_MINPKT0		0x024U
#define BCM6858_BBH_RX_MAXPKT0		0x028U
#define BCM6858_BBH_RX_MAXPKT1		0x02cU
#define BCM6858_BBH_RX_SOPOFFSET	0x030U
#define BCM6858_BBH_RX_FLOWCTRL		0x034U
#define BCM6858_BBH_RX_CRCOMITDIS	0x038U
#define BCM6858_BBH_RX_ENABLE		0x03cU
#define BCM6858_BBH_RX_MACMODE		0x060U
#define BCM6858_BBH_RX_SBPMCFG		0x064U
#define BCM6858_BBH_RX_RXRSTRST		0x068U
#define BCM6858_BBH_RX_PM_INPKT		0x100U
#define BCM6858_BBH_RX_PM_TOOSHORT	0x10cU
#define BCM6858_BBH_RX_PM_TOOLONG	0x110U
#define BCM6858_BBH_RX_PM_CRCERROR	0x114U
#define BCM6858_BBH_RX_PM_DISPCONG	0x11cU
#define BCM6858_BBH_RX_PM_NOSBPMSBN	0x124U
#define BCM6858_BBH_RX_PM_NOSDMACD	0x12cU

/* Runner Core 0 (RNR_MEM0 = 0x82200000, RNR_REGS0 = 0x82280000) */
#define BCM6858_RNR_INST0_OFF		0x10000U
#define BCM6858_RNR_CNTXT0_OFF		0x18000U
#define BCM6858_RNR_PRED0_OFF		0x1c000U
#define BCM6858_RNR_INST_WORDS		8192U
#define BCM6858_RNR_PRED_WORDS		512U
#define BCM6858_RNR_IDLE_PC		0x005cU	/* word 0x017 vec_idle */
#define BCM6858_RNR_NOP			0xfc000000U
/*
 * BCM68580 (XRDP GEN4 v40) RNR_CNTXT layout (verified from rdpa.ko reg_id
 * and stock CFE): 16 threads x 32 words (0x80 B/thread, 2048 B total),
 * packing 3 registers per 16-byte group with 1 padding word every 3 regs:
 *   r8..r10  -> +0x00,+0x04,+0x08; r11..r13 -> +0x10,+0x14,+0x18;
 *   r14..r16 -> +0x20,+0x24,+0x28; r17..r19 -> +0x30,+0x34,+0x38; ...
 */
#define BCM6858_RNR_CNTXT_THREADS	16U
#define BCM6858_RNR_CNTXT_STRIDE	0x80U
#define BCM6858_RNR_CNTXT_REG_OFF(reg) \
	((((((reg) - 8U) / 3U) * 4U) + (((reg) - 8U) % 3U)) * 4U)
#define BCM6858_RNR_CNTXT_REG(thr, reg) \
	(BCM6858_RNR_CNTXT0_OFF + ((thr) * BCM6858_RNR_CNTXT_STRIDE) + \
	 BCM6858_RNR_CNTXT_REG_OFF(reg))
#define BCM6858_RNR_CFG_GLOBAL_CTRL	0x0000U
#define BCM6858_RNR_CFG_CPU_WAKEUP	0x0004U
#define BCM6858_RNR_CFG_PROFILING_STS	0x0010U
#define BCM6858_RNR_CFG_PSRAM_CFG	0x0044U
#define BCM6858_RNR_CFG_PC_STS		0x005cU
#define BCM6858_RNR_QUAD0_OFF		0x8000U
#define BCM6858_PHYS_RNR_QUAD0		0x82288000UL
#define BCM6858_RNR_QUAD_STRIDE		0x00100000UL

/* Core 0 host-channel SRAM layout (compatible with BCM68560 clean-room ABI) */
#define BCM6858_RNR_MEM0_FLAG		0x0064U
#define BCM6858_BBH_TX_HDR		0x0050U
#define BCM6858_BBH_ENCAP_TBL		0x0080U
#define BCM6858_BBH_ENCAP_SLOTS		16U
#define BCM6858_BBH_TX_EGRESS		0x00dcU
#define BCM6858_BBH_RX_IRQ_ITR_VAL	0x0100U
#define BCM6858_BBH_FP_DISPATCH_MASK	0x0104U
#define BCM6858_BBH_RX_IRQ_ENABLE	0x0108U
#define BCM6858_BBH_TX_RING_MODE	0x010cU
#define BCM6858_BBH_TX_RING_CONS	0x0110U
#define BCM6858_BBH_FP_POLICY_FLAGS	0x0114U
#define BCM6858_BBH_FP_STAT_V6_HITS	0x0118U
#define BCM6858_BBH_FP_STAT_V6_MISS	0x011cU
#define BCM6858_BBH_FP_STAT_FAKEIP	0x0120U
#define BCM6858_BBH_FP_STAT_QUIC_DROP	0x0124U
#define BCM6858_BBH_FP_STAT_VLAN	0x0128U
#define BCM6858_BBH_FP_STAT_PPPOE	0x012cU
#define BCM6858_BBH_TX_SEQ		0x1b00U	/* 8B-strided BBH_TX[bbh] HW seq (+port*8) */
#define BCM6858_BBH_TX_SEQ_QWORD	0x0360U	/* 0x1b00 / 8 for BBH_TX RNRCFG_2 */
#define BCM6858_BBH_TX_RNRCFG1_SCRATCH	0x03690368U /* 0x1b40/0x1b48 scratch */
#define BCM6858_BBH_HOST_TX_CNT		0x0188U
#define BCM6858_BBH_FP_TX_CNT		0x0190U
#define BCM6858_BBH_FP_INIT_DONE	0x0198U
#define BCM6858_BBH_FP_ENABLE		0x019cU
#define BCM6858_BBH_FP_STAT_HITS	0x01a0U
#define BCM6858_BBH_FP_STAT_MISS	0x01a4U
#define BCM6858_BBH_FP_STAT_NONIP	0x01a8U
#define BCM6858_BBH_FP_STAT_TXFULL	0x01acU
#define BCM6858_BBH_FP_FREE_HEAD	0x01b0U
#define BCM6858_BBH_FP_FREE_TAIL	0x01b8U
#define BCM6858_BBH_PORT_SMAC_TBL	0x0240U
#define BCM6858_BBH_SMAC_SLOTS		8U
#define BCM6858_BBH_FP_STAT_FREED	0x0310U
#define BCM6858_BBH_FP_FREE_RING	0x0320U
#define BCM6858_BBH_FP_FREE_SLOTS	8U
#define BCM6858_BBH_RX_FLOW_TABLE	0x0400U
#define BCM6858_BBH_RX_RING		0x0800U
#define BCM6858_BBH_RX_RING_ENTRIES	64U
#define BCM6858_BBH_HOST_TX_RING	0x0c00U
#define BCM6858_BBH_HOST_TX_ENTRIES	64U
#define BCM6858_BBH_TAP_C3_TAIL		0x1084U
#define BCM6858_BBH_TAP_C4_TAIL		0x1088U
#define BCM6858_BBH_TAP_C5_TAIL		0x108cU
#define BCM6858_BBH_TAP_C6_TAIL		0x1090U
#define BCM6858_BBH_TAP_C7_TAIL		0x1140U
#define BCM6858_BBH_RX_IRQ1_ITR_VAL	0x1148U
#define BCM6858_BBH_TAP_C11_TAIL	0x1b60U
#define BCM6858_BBH_TAP_C15_TAIL	0x1b64U
#define BCM6858_BBH_TAP_C10_TAIL	0x1b68U
#define BCM6858_BBH_RX_IRQ2_ITR_VAL	0x1b70U
#define BCM6858_BBH_RX_IRQ3_ITR_VAL	0x1b78U
#define BCM6858_BBH_FP_IPC_DDR_PA	0x1bc0U /* BE32: 48 KiB Coherent DDR IPC Arena PA */
#define BCM6858_BBH_FP_C1_DB_SEQ	0x1bc8U /* BE32: Core 0 -> Core 1 FP TX enqueue seq */
#define BCM6858_BBH_FP_TCAM_VERDICT_W2	0x11e0U
#define BCM6858_BBH_FP_STAT_TCAM_HITS	0x11e8U
#define BCM6858_BBH_FP_STAT_TCAM_DROP	0x11ecU
#define BCM6858_BBH_FP_STAT_TCAM_BYPASS	0x11f0U
#define BCM6858_BBH_FP_STAT_TCAM_DIRECT	0x11f4U
#define BCM6858_BBH_FP_STAT_TCAM_QOS	0x11f8U
#define BCM6858_BBH_FP_TCAM_RULE_HITS	0x1200U
#define BCM6858_TCAM_RULE_HIT_SLOTS	512U
#define BCM6858_BBH_WAN_TX_SEQ		0x1a00U
#define BCM6858_BBH_PON_TX_CFG		0x1a40U
#define BCM6858_BBH_WAN_HOST_TX_CNT	0x1a80U
#define BCM6858_BBH_WAN_FP_TX_CNT	0x1ab0U
#define BCM6858_BBH_RX_HDR_OFF		0x0012U
#define BCM6858_BBH_RX_FIRST_BYTES	0x006eU
#define BCM6858_RX_META_WAN		BIT(31)
#define BCM6858_RX_META_PLOAM		BIT(27)
#define BCM6858_RX_META_FLOW_SHIFT	18
#define BCM6858_RX_META_FLOW_MASK	0xffU
#define BCM6858_RX_META_EXC		BIT(0)
#define BCM6858_TCAM_SKB_PRIO_MAGIC	0x5c000000U
#define BCM6858_TCAM_SKB_PRIO_MASK	0xff000000U
#define BCM6858_MAX_FRAME		0x7ffU
#define BCM6858_RX_DMA_MAX_FRAME	2046U
#define BCM6858_TX_C1_NUM_QUEUES	8U
#define BCM6858_C1_WAN_SEQ		0x0300U
#define BCM6858_C1_WAN_SEQ_QWORD	0x0060U /* 0x0300 / 8 for BBH_TX_WAN RNRCFG_2(1) */
#define BCM6858_C1_PON_CFG		0x0330U
#define BCM6858_C1_WAN_HOST_CNT		0x0340U
#define BCM6858_C1_WAN_FP_CNT		0x0370U
#define BCM6858_C1_LAN_SEQ		0x03b0U /* 64B: 8B-strided BBH_TX[bbh] seq in Core 1 */
#define BCM6858_C1_LAN_SEQ_QWORD	0x0076U /* 0x03b0 / 8 for BBH_TX_LAN RNRCFG_2(1) */
#define BCM6858_C1_RNRCFG1_SCRATCH	0x007f007eU /* Core 1 0x03f0/0x03f8 scratch */
/* Dedicated EPON STS/MSG Runner egress-counter scratch qwords (zero collision) */
#define BCM6858_C0_WAN_STS_PTR_QWORD	0x03c0U /* Core 0 0x1e00..0x1e3f (64B) */
#define BCM6858_C0_WAN_STS_TCONT_QWORD	0x03d0U /* Core 0 0x1e80 */
#define BCM6858_C0_WAN_MSG_TCONT_QWORD	0x03d2U /* Core 0 0x1e90 */
#define BCM6858_C0_WAN_MSG_PTR_QWORD	0x03d4U /* Core 0 0x1ea0 */
#define BCM6858_C1_WAN_STS_PTR_QWORD	0x00a0U /* Core 1 0x0500..0x053f (64B) */
#define BCM6858_C1_WAN_STS_TCONT_QWORD	0x00b0U /* Core 1 0x0580 */
#define BCM6858_C1_WAN_MSG_TCONT_QWORD	0x00b2U /* Core 1 0x0590 */
#define BCM6858_C1_WAN_MSG_PTR_QWORD	0x00b4U /* Core 1 0x05a0 */
#define BCM6858_MAX_RX_BLOCKS		32U

/* Firmware filenames (pure-source Runner + user-extracted optional PHY/Merlin) */
#define BCM6858_RNR_FW_NAME		"bcm6858/rnr_host_bridge.bin"
#define BCM6858_RNR_FW_FASTPATH		"bcm6858/rnr_natc_fastpath.bin"
#define BCM6858_BCM84891L_FW_NAME	"brcm/bcm84891l_b0.bin"
#define BCM6858_MERLIN_FW_NAME		"brcm/bcm6858_merlin.bin"

/* EMAC_0 <-> EMAC_4 hardware BBH swap helpers */
static inline u32 bcm6858_lport_to_bbh(u32 lport)
{
	if (lport == 0U)
		return 4U;
	if (lport == 4U)
		return 0U;
	return lport;
}

static inline u32 bcm6858_bbh_to_lport(u32 bbh)
{
	if (bbh == 0U)
		return 4U;
	if (bbh == 4U)
		return 0U;
	return bbh;
}

static inline u32 bcm6858_be32_read(const void __iomem *addr)
{
	return be32_to_cpu((__force __be32)readl_relaxed(addr));
}

static inline void bcm6858_be32_write(u32 val, void __iomem *addr)
{
	writel_relaxed((__force u32)cpu_to_be32(val), addr);
}

struct bcm6858_xrdp_priv;

struct bcm6858_mdio {
	struct bcm6858_xrdp_priv *parent;
	void __iomem *base;		/* LPORT_MDIO @ 0x8013d400 */
	struct mii_bus *mii_bus;
	struct mutex lock;
};

struct bcm6858_xgphy {
	bool present;
	bool fw_ready;
	bool mdi_pair_swap;
	u8 addr;			/* 0x1e */
	u16 id1;
	u16 id2;
	u16 fw_ver;
	int link;
	int speed;
	int duplex;
	struct mutex mbox_lock;
	struct device *hwmon_dev;
	long cached_temp_mc;
	unsigned long temp_jiffies;
	bool temp_valid;
};

struct bcm6858_mib_shadow {
	u64 rx_packets;
	u64 rx_bytes;
	u64 rx_multicast;
	u64 rx_broadcast;
	u64 rx_unicast;
	u64 rx_fcs_errors;
	u64 rx_align_errors;
	u64 rx_overrun;
	u64 rx_jabber;
	u64 rx_mtu_errors;
	u64 tx_packets;
	u64 tx_bytes;
	u64 tx_multicast;
	u64 tx_broadcast;
	u64 tx_unicast;
	u64 tx_fcs_errors;
	u64 tx_overrun;
	u64 tx_jabber;
};

struct bcm6858_port_stats {
	struct u64_stats_sync syncp;
	u64_stats_t packets;
	u64_stats_t bytes;
	u64_stats_t dropped;
	u64_stats_t errors;
} ____cacheline_aligned;

struct bcm6858_fdb_cache {
	u8 smac[ETH_ALEN];
	u16 vid;
	unsigned long jiffies;
	bool valid;
} ____cacheline_aligned;

struct bcm6858_rx_rss_quad {
	struct bcm6858_xrdp_priv *priv;
	struct net_device *napi_dev;
	struct napi_struct napi;
	void __iomem *core_mem;		/* Core 7/11/15 private 16 KiB SRAM */
	void __iomem *wakeup_reg;	/* Core 7/11/15 CFG_CPU_WAKEUP MMIO */
	struct device *dma_dev;
	void *ddr_va;
	dma_addr_t ddr_pa;
	u32 cons_idx;
	u64 pkts;
	u64 irq_count;
	int irq;
	u8 q_idx;			/* 1=Core 7, 2=Core 11, 3=Core 15 */
	u8 core_id;			/* 7, 11, 15 */
	bool active;
} ____cacheline_aligned;

struct bcm6858_port {
	struct bcm6858_xrdp_priv *priv;
	struct net_device *ndev;
	struct device_node *np;
	struct device_node *phy_np;
	struct phy_device *phydev;
	phy_interface_t phy_mode;
	u32 lport_id;			/* LPORT XLMAC index: 0, 1, 2, 4 (or 6 for pon0) */
	u32 bbh_id;			/* Swapped BBH index: 4, 1, 2, 0 (or 8 for pon0) */
	u32 phy_addr;			/* 1, 2, 3, 0x1e */
	bool is_10g;
	bool is_pon;
	bool mdi_pair_swap;
	bool opened;
	int link;
	int speed;
	int duplex;
	struct bcm6858_port_stats rx_stats;
	struct bcm6858_port_stats rx_rss_stats[BCM6858_RX_RSS_QUADS];
	struct bcm6858_port_stats tx_stats;
	struct bcm6858_port_stats pon_offload_rx_stats;
	spinlock_t mib_lock;
	struct bcm6858_mib_shadow mib;

	/* Lockless per-RX-queue FDB tap dedup cache (avoids redundant Core 4 MMIO) */
	struct bcm6858_fdb_cache fdb_cache[BCM6858_RX_NUM_QUADS];
};

struct bcm6858_xrdp_priv {
	struct device *dev;
	struct platform_device *pdev;

	/* Mapped hardware windows */
	void __iomem *lport;		/* 0x80138000 (0x6000) */
	void __iomem *wan_bbh;		/* 0x80170000 (0x4000) */
	void __iomem *rnr_mem0;		/* 0x82200000 (0x20000) */
	void __iomem *rnr_regs0;	/* 0x82280000 (0x10000) */
	void __iomem *psram;		/* 0x82600000 (0x80000, Normal-NC/WC) */
	void __iomem *fpm;		/* 0x82a00000 (0x1000) */
	void __iomem *xrdp;		/* 0x82d00000 (0x30000) */
	void __iomem *gpio;		/* 0xff800500 (0x60) */
	void __iomem *led_ctrl;		/* 0xff800800 (0x100) */

	void *fpm_pool;
	phys_addr_t fpm_phys;
	size_t fpm_size;
	bool fpm_tx_ready;

	struct bcm6858_mdio mdio;
	struct bcm6858_xgphy xgphy;
	bool merlin_ucode_loaded;
	bool xgphy_open_tried;

	/* Locking & lifecycle */
	spinlock_t hw_lock;
	spinlock_t tx_lock;
	spinlock_t ier_lock;
	spinlock_t lport_lock;
	struct mutex state_lock;
	u32 ier_mask;
	u32 open_ports_mask;
	bool rx_running;
	bool fw_loaded;
	bool stopping;
	bool tx_ring_active;
	bool tx_pktgen_quiesced;
	u32 tx_ring_prod;
	u32 tx_doorbell_pending;
	u64 fpm_tx_pkts;
	u64 fpm_tx_alloc_fail;
	u64 sbpm_tx_pkts;
	u8 tx_seq[BCM6858_MAX_PORTS];
	u8 rx_idx;
	bool rx_synced;
	bool sbpm_free_pending;
	u16 sbpm_free_bn;

	/* Dedicated Core 1 (tx_qos_engine) 8-queue Host TX + Fastpath Pacer state */
	bool tx_core1_active;
	void __iomem *tx_c1_mem;
	void __iomem *tx_c1_wakeup;
	u32 tx_c1_prod[BCM6858_TX_C1_NUM_QUEUES];
	u32 tx_c1_red_cons;

	/* Dedicated Core 3 (rx_dma_engine) 128-slot Cacheable DDR RX DMA state */
	bool rx_c3_active;
	void __iomem *rx_c3_mem;
	struct device *rx_c3_dma_dev;
	void *rx_c3_ddr_va;
	dma_addr_t rx_c3_ddr_pa;
	u32 rx_c3_cons;
	u64 rx_c3_pkts;

	/* Shared NAPI Q0 (GIC_SPI 128 -> CPU 0) + 3 Symmetric RSS Quads (129..131 -> CPU 1..3) */
	struct net_device *napi_dev;
	struct napi_struct rx_napi;
	struct bcm6858_rx_rss_quad rx_rss[BCM6858_RX_RSS_QUADS];
	struct hrtimer rx_timer;
	int rx_irq;
	u64 rx_irq_count;
	bool use_rx_irq;

	/* Ports indexed by logical port_id (0, 1, 2, 4 LAN; 6 pon0) */
	struct bcm6858_port *ports[BCM6858_MAX_PORTS];
	u32 active_port_mask;

	/* Offload & PON WAN state */
	u32 fp_dispatch_mask;
	u32 fp_policy_flags;
	u32 rnr_offload_enabled;
	char fw_source[64];
	struct kobject *rnr_kobj;
	struct dentry *dbg_dir;

	/* Core 2 (l7_dpi) first-packet software RX tap state */
	spinlock_t dpi_lock;
	bool dpi_c2_active;
	void __iomem *dpi_c2_mem;
	void __iomem *dpi_c2_wakeup;
	void *dpi_c2_ddr_va;
	dma_addr_t dpi_c2_ddr_pa;
	u32 dpi_c2_prod;
	u64 dpi_c2_tapped;

	/* Core 4 (hash_l2_fdb) host RX tap state (avoids cross-Quad UBUS4 stall) */
	spinlock_t fdb_lock;
	bool fdb_c4_active;
	void __iomem *fdb_c4_mem;
	void __iomem *fdb_c4_wakeup;
	u32 fdb_c4_tail;

	/* Core 10 (fp_10g_dual: eth3 LPORT 4/BBH 0 + pon0 WAN BBH 8) fastpath tap state */
	spinlock_t fp10g_lock;
	bool fp10g_en;
	void __iomem *c10_mem;
	void __iomem *c10_wakeup;

	/* Core 13 (hw_netflow_filter) live NetFlow + DNS/SNI drop-filter tap state */
	spinlock_t nf_lock;
	bool nf_c13_active;
	void __iomem *nf_c13_mem;
	void __iomem *nf_c13_wakeup;
	u32 nf_c13_prod;
	u32 nf_drop_cnt;
	u8 nf_drop_lens[16];
	char nf_drop_pats[16][56];

	/* Core 14 (hw_tap_burst) live 240B PCAP tap + 1ms microburst telemetry state */
	spinlock_t tap_lock;
	bool tap_c14_active;
	void __iomem *tap_c14_mem;
	void __iomem *tap_c14_wakeup;
	u32 tap_c14_cfg1;
	u32 tap_c14_prod;
	u32 tap_c14_pending;
	u32 tap_c14_last_ms;

	/* 48 KiB Coherent DDR IPC Arena (BCM68580 inter-Runner ring transport) */
	void *ipc_ddr_va;
	dma_addr_t ipc_ddr_pa;
	u8 smac_tbl[BCM6858_BBH_SMAC_SLOTS][ETH_ALEN];
	u8 smac_valid_mask;
	u32 smac_refcnt[BCM6858_BBH_SMAC_SLOTS];
	u32 encap_tbl[BCM6858_BBH_ENCAP_SLOTS];
	u16 encap_valid_mask;
	u32 encap_refcnt[BCM6858_BBH_ENCAP_SLOTS];
	bool pon_configured;
	bool pon_tx_en;
	enum bcm6856_xrdp_pon_mode pon_mode;
	u8 pon_def_flow;
	u8 pon_def_tcont;
	u8 pon_omci_flow;
	u8 pon_omci_tcont;

	u8 base_mac[ETH_ALEN];
	bool has_base_mac;

	/* Periodic 10G PHY link poll + 64-bit MIB poll */
	struct delayed_work link_work;
};

/* bcm6858_pmc.c */
int bcm6858_pmc_dqm_transact(u32 w0, u32 w1, u32 w2, u32 w3, u32 reply[4]);
int bcm6858_pmc_bpcm_read(u32 dev, u32 word, u32 *out);
int bcm6858_pmc_bpcm_write(u32 dev, u32 word, u32 val);
int bcm6858_pmc_power_on_device(u32 dev_addr, u32 flags);
int bcm6858_pmc_power_on_zone(u32 dev_addr, u32 zone);
int bcm6858_pmc_read_pvt(u32 sel, u32 island, s32 *adc_out);
u32 bcm6858_ubus4_ddr_size_bits(void);
int bcm6858_pmc_ubus4_init(u32 master_id);
void bcm6858_pmc_ubus4_set_fpm_exclude(phys_addr_t fpm_phys, size_t fpm_size);
int bcm6858_pmc_lport_init(void);
int bcm6858_pmc_xrdp_init(void);
int bcm6858_pmc_usb_init(void);
int bcm6858_pmc_pcie_init(u32 core, bool dual_lane);
int bcm6858_pmc_spu_init(void);
int bcm6858_gpio_set_pinmux(u32 pin, u32 func);
void bcm6858_gpio_set_output(u32 pin, bool high);
void bcm6858_wdt_gpio_kick(void);

/* bcm6858_mdio.c */
int bcm6858_mdio_init(struct bcm6858_xrdp_priv *priv,
		      struct device_node *mdio_np);
void bcm6858_mdio_remove(struct bcm6858_xrdp_priv *priv);
int bcm6858_mdio_read_c22(struct bcm6858_mdio *mdio, int phy, int reg);
int bcm6858_mdio_write_c22(struct bcm6858_mdio *mdio, int phy, int reg, u16 val);
int bcm6858_mdio_read_c45(struct bcm6858_mdio *mdio, int phy, int devad, int reg);
int bcm6858_mdio_write_c45(struct bcm6858_mdio *mdio, int phy, int devad,
			   int reg, u16 val);
int bcm6858_bcm84891l_init(struct bcm6858_xrdp_priv *priv, u8 phy_addr,
			   bool mdi_pair_swap);
int bcm6858_bcm84891l_poll_link(struct bcm6858_xrdp_priv *priv,
				int *link_out, int *speed_out, int *duplex_out);
int bcm6858_bcm84891l_read_temp_mc(struct bcm6858_xrdp_priv *priv,
				   long *temp_mc);
int bcm6858_bcm84891l_read_snr(struct bcm6858_xrdp_priv *priv, u16 snr_db10[4]);

/* bcm6858_lport.c */
int bcm6858_lport_init(struct bcm6858_xrdp_priv *priv);
int bcm6858_lport_merlin_init(struct bcm6858_xrdp_priv *priv);
void bcm6858_lport_port_enable(struct bcm6858_xrdp_priv *priv,
			       u32 lport, bool enable);
void bcm6858_lport_port_set_speed(struct bcm6858_xrdp_priv *priv,
				  u32 lport, int speed, int duplex);
void bcm6858_lport_port_set_mtu(struct bcm6858_xrdp_priv *priv,
				u32 lport, u32 max_frame);
void bcm6858_lport_read_mib(struct bcm6858_xrdp_priv *priv, u32 lport,
			    struct bcm6858_mib_shadow *out);
u32 bcm6858_lport_read_tx_pkts(struct bcm6858_xrdp_priv *priv, u32 lport);

#endif /* __BCM6858_XRDP_H__ */
