/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Broadcom BCM6856 (TEWA-1108V) XRDP host-channel Ethernet driver definitions.
 *
 * Pure open-source Linux 6.18 driver targeting BCM68560_B1 (4 active ports:
 * eth0/port5 2.5G via SGMIIPLUS2 + Motorcomm YT8821C, eth1/port2, eth2/port1,
 * eth3/port0 via internal QEGPHY). Zero proprietary binary blobs.
 */

#ifndef __BCM6856_XRDP_H__
#define __BCM6856_XRDP_H__

#include <linux/bcm6856_xrdp_offload.h>
#include <linux/debugfs.h>
#include <linux/etherdevice.h>
#include <linux/hrtimer.h>
#include <linux/io.h>
#include <linux/kobject.h>
#include <linux/mdio.h>
#include <linux/mutex.h>
#include <linux/netdevice.h>
#include <linux/phy.h>
#include <linux/spinlock.h>
#include <linux/types.h>
#include <linux/u64_stats_sync.h>

#define BCM6856_DRV_NAME		"bcm6856_xrdp"
#define BCM6856_DRV_VERSION		"1.0"

/* Port topology */
#define BCM6856_MAX_LAN_PORTS		6	/* UNIMAC/BBH LAN indices 0..5 */
#define BCM6856_PORT_PON		6	/* pon0: PON WAN virtual port */
#define BCM6856_MAX_PORTS		7	/* 0..5 LAN + 6 PON WAN */
#define BCM6856_PON_MAX_TCONTS		40U
#define BCM6856_PON_MAX_FLOWS		256U
#define BCM6856_PON_MAX_MTU		2000U	/* QinQ + PPPoE + OMCI headroom */
#define BCM6856_ACTIVE_PORT_COUNT	4	/* LAN ports 0, 1, 2, 5 */
#define BCM6856_PORT_WAN_2P5G		5	/* eth0: SGMIIPLUS2 + 2.5G PHY */
#define BCM6856_SGMII_MDIO_ADDR		6	/* internal SGMIIPLUS2 SerDes */
#define BCM6856_YT8821_MDIO_ADDR	7	/* external 2.5G PHY (YT8821C / RTL8221B) */
#define BCM6856_EXT_PHY_MDIO_ADDR	BCM6856_YT8821_MDIO_ADDR
#define BCM6856_YT8821_PHY_ID		0x4f51ea19U
#define BCM6856_RTL8221B_PHY_ID_BASE	0x001cc840U
#define BCM6856_RTL8221B_PHY_ID_MASK	0xfffffff0U
#define BCM6856_YT8821_RESET_GPIO	23U
#define BCM6856_RNR_NUM_CORES		8

/* Default physical MMIO bases (overridable via DT reg/reg-names) */
#define BCM6856_PHYS_SBPM_BUF		0x82600000UL
#define BCM6856_SIZE_SBPM_BUF		0x00200000UL
#define BCM6856_PHYS_BBH		0x82c00000UL
#define BCM6856_SIZE_BBH		0x00080000UL
#define BCM6856_PHYS_XRDP		0x82d00000UL
#define BCM6856_SIZE_XRDP		0x00100000UL
#define BCM6856_PHYS_MDIO5		0xff802060UL
#define BCM6856_SIZE_MDIO5		0x00000010UL
#define BCM6856_PHYS_MDIO5_AUX		0xff85a068UL
#define BCM6856_SIZE_MDIO5_AUX		0x00000004UL
#define BCM6856_PHYS_BPCM		0xffb20100UL
#define BCM6856_SIZE_BPCM		0x00000020UL
#define BCM6856_PHYS_GPIO		0xff800500UL
#define BCM6856_SIZE_GPIO		0x00000060UL

/* Auxiliary XRDP diagnostic blocks (mapped optionally for debugfs) */
#define BCM6856_PHYS_QM			0x82100000UL
#define BCM6856_PHYS_FPM		0x82a00000UL
#define BCM6856_PHYS_CNPL		0x82e48000UL
#define BCM6856_PHYS_NATC		0x82e50000UL
#define BCM6856_DIAG_BLOCK_SIZE		0x00001000UL

/* BBH / host-channel layout relative to BBH base (0x82c00000) */
#define BCM6856_BBH_TX_HDR		0x0050U	/* 32 B BE TX descriptor (legacy) */
#define BCM6856_BBH_TX_HDR_LEN16	0x0056U	/* BE16 length field */
#define BCM6856_BBH_ENCAP_TBL		0x0080U	/* 16 x 4B BE: (vlan_id<<16)|pppoe_sid */
#define BCM6856_BBH_ENCAP_SLOTS		16U
#define BCM6856_BBH_TX_EGRESS		0x00dcU	/* BE32: 0x20 + (port << 6) */
#define BCM6856_BBH_RX_IRQ_ITR_VAL	0x0100U	/* 8B-aligned BE32 1 -> UBUS_SLV_ITR BIT(0) */
#define BCM6856_BBH_FP_DISPATCH_MASK	0x0104U	/* bit1=C1, bit3=C3 rx0, bit4=C4, bit5=C5, bit6=C6, bit7=C7 rx1 */
#define BCM6856_BBH_RX_IRQ_ENABLE	0x0108U	/* BE32: 1=assert GIC_SPI 128 on RX */
#define BCM6856_BBH_TAP_C3_TAIL		0x1084U
#define BCM6856_BBH_TAP_C4_TAIL		0x1088U
#define BCM6856_BBH_TAP_C5_TAIL		0x108cU
#define BCM6856_BBH_TAP_C6_TAIL		0x1090U
#define BCM6856_BBH_TAP_C7_TAIL		0x1140U	/* Core 7 RX RSS Q1 producer (0..127) */
#define BCM6856_BBH_RX_IRQ1_ITR_VAL	0x1148U	/* 8B-aligned BE32 2 -> UBUS_SLV_ITR BIT(1) */
#define BCM6856_BBH_TX_RING_MODE	0x010cU	/* BE32: 1=64-slot TX ring @ 0x0c00 */
#define BCM6856_BBH_TX_RING_CONS	0x0110U	/* BE32: Thr 1 TX ring consumer off */
#define BCM6856_BBH_FP_POLICY_FLAGS	0x0114U	/* BE32: bit0=fakeip_bypass, bit1=drop_quic, bit2=ipv6_fp, bit3=tcam_en */
#define BCM6856_FP_POLICY_FAKEIP_BYPASS	BIT(0)
#define BCM6856_FP_POLICY_DROP_QUIC	BIT(1)
#define BCM6856_FP_POLICY_IPV6_FP	BIT(2)
#define BCM6856_FP_POLICY_TCAM_EN	BIT(3)
#define BCM6856_FP_POLICY_DEFAULT	(BCM6856_FP_POLICY_FAKEIP_BYPASS | BCM6856_FP_POLICY_IPV6_FP)
#define BCM6856_BBH_FP_TCAM_VERDICT_W2	0x11e0U	/* BE32: per-pkt RX W2 TCAM QoS/slot metadata */
#define BCM6856_BBH_FP_TCAM_DIRECT_FLG	0x11e4U	/* BE32: 1=exempt current pkt from proxy guard */
#define BCM6856_BBH_FP_STAT_TCAM_HITS	0x11e8U	/* BE32: Core 0 hardware TCAM hits */
#define BCM6856_BBH_FP_STAT_TCAM_DROP	0x11ecU	/* BE32: Core 0 TCAM wire-speed HW drops */
#define BCM6856_BBH_FP_STAT_TCAM_BYPASS	0x11f0U	/* BE32: Core 0 TCAM proxy/host bypasses */
#define BCM6856_BBH_FP_STAT_TCAM_DIRECT	0x11f4U	/* BE32: Core 0 TCAM forced direct fastpath */
#define BCM6856_BBH_FP_STAT_TCAM_QOS	0x11f8U	/* BE32: Core 0 TCAM QoS classifications */
#define BCM6856_BBH_FP_TCAM_DSCP_DIRTY	0x11fcU	/* BE32: 1=IPv4 DSCP remarked in FP_BLK0_BUF */
#define BCM6856_BBH_FP_TCAM_RULE_HITS	0x1200U	/* 512 x BE32 per-slot hardware hit counters (0x1200..0x19ff) */
#define BCM6856_TCAM_RULE_HIT_SLOTS	512U
#define BCM6856_TCAM_SKB_PRIO_MAGIC	0x6850U
#define BCM6856_TCAM_SKB_PRIO_MASK	0xfffffff8U
#define BCM6856_TX_C1_NUM_QUEUES	8U
#define BCM6856_BBH_FP_STAT_V6_HITS	0x0118U	/* BE32: IPv6 NATC tbl1 HW-forwarded */
#define BCM6856_BBH_FP_STAT_V6_MISS	0x011cU	/* BE32: IPv6 NATC tbl1 misses */
#define BCM6856_BBH_FP_STAT_FAKEIP	0x0120U	/* BE32: Fake-IP/DNS proxy bypasses */
#define BCM6856_BBH_FP_STAT_QUIC_DROP	0x0124U	/* BE32: Fake-IP UDP/443 QUIC HW drops */
#define BCM6856_BBH_FP_STAT_VLAN	0x0128U	/* BE32: 802.1Q VLAN HW-forwarded pkts */
#define BCM6856_BBH_FP_STAT_PPPOE	0x012cU	/* BE32: PPPoE HW-forwarded pkts */
#define BCM6856_BBH_TX_SEQ		0x0180U	/* per-port HW completion byte */
#define BCM6856_BBH_HOST_TX_CNT		0x0188U	/* per-port Linux TX byte */
#define BCM6856_BBH_FP_TX_CNT		0x0190U	/* per-port Runner fastpath TX byte */
#define BCM6856_BBH_FP_INIT_DONE	0x0198U	/* BE32: Thr 0 NATC io_cfg done */
#define BCM6856_BBH_FP_ENABLE		0x019cU	/* BE32: 1=fastpath, 0=host-bridge */
#define BCM6856_BBH_FP_STAT_HITS	0x01a0U	/* BE32: HW-forwarded packets */
#define BCM6856_BBH_FP_STAT_MISS	0x01a4U	/* BE32: NATC lookup misses */
#define BCM6856_BBH_FP_STAT_NONIP	0x01a8U	/* BE32: non-IPv4/ctrl slowpath */
#define BCM6856_BBH_FP_STAT_TXFULL	0x01acU	/* BE32: BBH_TX full tail-drops */
#define BCM6856_BBH_FP_FREE_HEAD	0x01b0U	/* per-port delayed SBPM-free head [0..6] */
#define BCM6856_BBH_FP_FREE_TAIL	0x01b8U	/* per-port delayed SBPM-free tail [0..6] */
#define BCM6856_BBH_FP_DRAIN_RR		0x01bfU	/* round-robin freer index (0..6) */
#define BCM6856_BBH_PORT_SMAC_TBL	0x0240U	/* 8 x 8B BE egress SMAC slots (slot 6 = pon0) */
#define BCM6856_BBH_SMAC_SLOTS		8U
#define BCM6856_BBH_FP_STAT_FREED	0x0310U	/* BE32: SBPM chains freed by FP */
#define BCM6856_BBH_FP_FREE_RING	0x0320U	/* 7 ports x 8 slots x 4B (0x0320..0x03ff) */
#define BCM6856_BBH_FP_FREE_SLOTS	8U
#define BCM6856_BBH_RX_FLOW_TABLE	0x0400U	/* 512 x 2B (0..255 WAN, 256..261 LAN) */
#define BCM6856_BBH_RX_RING		0x0800U	/* 64 x 16 B BE entries */
#define BCM6856_BBH_RX_RING_ENTRIES	64U
#define BCM6856_BBH_HOST_TX_RING	0x0c00U	/* 64 x 16 B BE host TX ring */
#define BCM6856_BBH_HOST_TX_ENTRIES	64U
#define BCM6856_BBH_WAN_TX_SEQ		0x1a00U	/* 40B (+8B pad): BBH_TX_WAN HW completion seq [0..39] */
#define BCM6856_BBH_WAN_WKUP_SCRATCH	0x1a30U	/* 8B: BBH_TX_WAN RNRCFG_1 tcontaddr (0x0346) */
#define BCM6856_BBH_WAN_ABS_SCRATCH	0x1a38U	/* 8B: BBH_TX_WAN RNRCFG_1 skbaddr (0x0347) */
#define BCM6856_BBH_PON_TX_CFG		0x1a40U	/* 16B: [0]=flow,[1]=tcont,[2]=omci,[3]=mode,[4]=oam_q,[5]=omci_q,[7]=flags */
#define BCM6856_BBH_PON_ENCAP_MAP	0x1a50U	/* 16 x 2B: {tcont_q(u8), wan_flow(u8)} */
#define BCM6856_BBH_WAN_HOST_TX_CNT	0x1a80U	/* 40B (+8B pad): per-T-CONT host TX seq */
#define BCM6856_BBH_WAN_FP_TX_CNT	0x1ab0U	/* 40B (+8B pad): per-T-CONT FP TX seq */
#define BCM6856_BBH_RX_HDR_OFF		0x0012U	/* payload offset in 1st blk */
#define BCM6856_BBH_RX_FIRST_BYTES	0x006eU	/* payload bytes in 1st blk */

/* RX descriptor W3 WAN metadata word (0 for LAN / legacy U-Boot FW) */
#define BCM6856_RX_META_WAN		BIT(31)	/* 1 = PON WAN frame (lan=0) */
#define BCM6856_RX_META_PLOAM		BIT(27)	/* 1 = GPON/XG-PON1 PLOAM message */
#define BCM6856_RX_META_FLOW_SHIFT	18U
#define BCM6856_RX_META_FLOW_MASK	0xffU
#define BCM6856_RX_META_EXC		BIT(0)	/* 1 = RX_FLOW_TABLE exception (OMCI) */

/* Core 1 (tx_qos_engine) private SRAM WAN mirror offsets */
#define BCM6856_C1_WAN_SEQ		0x0300U	/* 48B mirror of Core 0 0x1a00 */
#define BCM6856_C1_PON_CFG		0x0330U	/* 16B mirror of Core 0 0x1a40 */
#define BCM6856_C1_WAN_HOST_CNT		0x0340U	/* 48B per-T-CONT host TX seq */
#define BCM6856_C1_WAN_FP_CNT		0x0370U	/* 48B per-T-CONT FP TX seq */

/* SBPM buffer pool */
#define BCM6856_SBPM_BLK_SIZE		0x80U
#define BCM6856_SBPM_BN_MASK		0x3fffU
#define BCM6856_SBPM_NULL		0x3fffU
#define BCM6856_MAX_FRAME		0x7ffU	/* 2047 B hardware limit */
#define BCM6856_RX_DMA_MAX_FRAME	2046U	/* 2 B align pad + 2046 B == 2048 B DDR slot */
#define BCM6856_MAX_RX_BLOCKS		32U

/* XRDP window offsets (relative to BCM6856_PHYS_XRDP = 0x82d00000) */
#define BCM6856_XRDP_QM_DOORBELL	0x000004U
#define BCM6856_XRDP_RNR_REGS		0x000000U /* Runner Core 0..7 regs (0x82d00000) */
#define BCM6856_XRDP_RNR_STRIDE		0x001000U
#define BCM6856_RNR_CFG_GLOBAL_CTRL	0x0000U	  /* bit 0 = core enabled */
#define BCM6856_RNR_CFG_PSRAM_CFG	0x0044U	  /* 0x00000826 for PSRAM DMA */
#define BCM6856_RNR_CFG_PC_STS		0x005cU

/* Runner Core 0 SRAM / instruction / context windows (relative to BBH base 0x82c00000) */
#define BCM6856_RNR_MEM0_FLAG		0x00064U  /* RNR_MEM[0][0x64] = 1 on start */
#define BCM6856_RNR_INST0_OFF		0x10000U  /* RNR_INST[0] (0x82c10000) */
#define BCM6856_RNR_INST_WORDS		8192U	  /* 32 KiB */
#define BCM6856_RNR_NOP			0xfc000000U
#define BCM6856_RNR_CNTXT0_OFF		0x18000U  /* RNR_CNTXT[0] (0x82c18000) */
#define BCM6856_RNR_CNTXT_THREADS	16U
#define BCM6856_RNR_CNTXT_STRIDE	0x60U	  /* 96 B = r8..r31 (24 x BE32) */
#define BCM6856_RNR_CNTXT_REG(thr, reg) \
	(BCM6856_RNR_CNTXT0_OFF + ((thr) * BCM6856_RNR_CNTXT_STRIDE) + (((reg) - 8U) * 4U))
#define BCM6856_XRDP_DSPTCHR		0x080000U /* DSPTCHR (0x82d80000, size 0x1000) */
#define BCM6856_XRDP_BBH_TX_LAN		0x090000U /* BBH_TX_LAN (0x82d90000) */
#define BCM6856_XRDP_BBH_TX_WAN		0x092000U /* BBH_TX_WAN (0x82d92000, size 0x2000) */
#define BCM6856_BBH_TX_MACTYPE		0x0000U
#define BCM6856_BBH_TX_BBCFG_1		0x0004U
#define BCM6856_BBH_TX_BBCFG_2		0x0008U
#define BCM6856_BBH_TX_DDR_CFG		0x000cU
#define BCM6856_BBH_TX_RNRCFG_1(i)	(0x0010U + ((i) * 4U))
#define BCM6856_BBH_TX_RNRCFG_2(i)	(0x0018U + ((i) * 4U))
#define BCM6856_BBH_TX_DMACFG		0x0020U
#define BCM6856_BBH_TX_SDMACFG		0x0024U
#define BCM6856_BBH_TX_SBPMCFG		0x0028U
#define BCM6856_BBH_TX_DDRTMBASEL0	0x002cU
#define BCM6856_BBH_TX_DDRTMBASEL1	0x0030U
#define BCM6856_BBH_TX_DDRTMBASEH0	0x0034U
#define BCM6856_BBH_TX_DDRTMBASEH1	0x0038U
#define BCM6856_BBH_TX_DFIFOCTRL	0x003cU
#define BCM6856_BBH_TX_ARB_CFG		0x0040U
#define BCM6856_BBH_TX_BBROUTE		0x0044U
#define BCM6856_BBH_TX_Q2RNR(i)		(0x0048U + ((i) * 4U))
#define BCM6856_BBH_TX_PERQTASK		0x00a0U
#define BCM6856_BBH_TX_TXRSTCMD		0x00b0U
#define BCM6856_BBH_TX_CLK_GATE		0x00b8U
#define BCM6856_BBH_TX_WAN_PDBASE(i)	(0x0100U + ((i) * 4U))
#define BCM6856_BBH_TX_WAN_PDSIZE(i)	(0x0150U + ((i) * 4U))
#define BCM6856_BBH_TX_WAN_PDWKUPH(i)	(0x0200U + ((i) * 4U))
#define BCM6856_BBH_TX_WAN_PD_BYTE_TH(i) (0x0250U + ((i) * 4U))
#define BCM6856_BBH_TX_WAN_PD_BYTE_TH_EN 0x0300U
#define BCM6856_BBH_TX_WAN_PDEMPTY	0x0304U
#define BCM6856_BBH_TX_WAN_STSRNRCFG_1(i) (0x0310U + ((i) * 4U))
#define BCM6856_BBH_TX_WAN_STSRNRCFG_2(i) (0x0320U + ((i) * 4U))
#define BCM6856_BBH_TX_WAN_MSGRNRCFG_1(i) (0x0330U + ((i) * 4U))
#define BCM6856_BBH_TX_WAN_MSGRNRCFG_2(i) (0x0340U + ((i) * 4U))
#define BCM6856_BBH_TX_WAN_EPNCFG	0x0350U
#define BCM6856_BBH_TX_WAN_FLOW2PORT	0x0354U
#define BCM6856_BBH_TX_WAN_TS		0x0358U
#define BCM6856_BBH_TX_WAN_MAXWLEN	0x0360U
#define BCM6856_BBH_TX_WAN_FLUSH	0x0364U
#define BCM6856_BBH_TX_DBG_SRAMPD	0x0a00U
#define BCM6856_BBH_TX_DBG_DDRPD	0x0a04U
#define BCM6856_BBH_TX_DBG_PDDROP	0x0a08U
#define BCM6856_BBH_TX_DBG_GETNEXTNULL	0x0a20U
#define BCM6856_BBH_TX_DBG_FLUSHPKTS	0x0a24U
#define BCM6856_BBH_TX_DBG_LENERR	0x0a28U
#define BCM6856_BBH_TX_DBG_SRAMPKT	0x0a30U
#define BCM6856_BBH_TX_DBG_DDRPKT	0x0a34U
#define BCM6856_BBH_TX_DBG_SRAMBYTE	0x0a38U
#define BCM6856_BBH_TX_DBG_DDRBYTE	0x0a3cU

#define BCM6856_XRDP_BBH_RX5		0x095400U
#define BCM6856_XRDP_BBH_RX_WAN		0x095800U /* BBH_RX_WAN [6] (0x82d95800) */
#define BCM6856_BBH_RX_BBCFG		0x0000U
#define BCM6856_BBH_RX_DISPVIQ		0x0004U
#define BCM6856_BBH_RX_PATTERNDATALSB	0x0008U
#define BCM6856_BBH_RX_PATTERNDATAMSB	0x000cU
#define BCM6856_BBH_RX_PATTERNMASKLSB	0x0010U
#define BCM6856_BBH_RX_PATTERNMASKMSB	0x0014U
#define BCM6856_BBH_RX_EXCLQCFG		0x0018U
#define BCM6856_BBH_RX_SDMAADDR		0x001cU
#define BCM6856_BBH_RX_SDMACFG		0x0020U
#define BCM6856_BBH_RX_MINPKT0		0x0024U
#define BCM6856_BBH_RX_MAXPKT0		0x0028U
#define BCM6856_BBH_RX_MAXPKT1		0x002cU
#define BCM6856_BBH_RX_SOPOFFSET	0x0030U
#define BCM6856_BBH_RX_FLOWCTRL		0x0034U
#define BCM6856_BBH_RX_CRCOMITDIS	0x0038U
#define BCM6856_BBH_RX_ENABLE		0x003cU
#define BCM6856_BBH_RX_G9991EN		0x0040U
#define BCM6856_BBH_RX_PERFLOWTH	0x0044U
#define BCM6856_BBH_RX_PERFLOWSETS	0x0048U
#define BCM6856_BBH_RX_MINPKTSEL0	0x0050U
#define BCM6856_BBH_RX_MINPKTSEL1	0x0054U
#define BCM6856_BBH_RX_MAXPKTSEL0	0x0058U
#define BCM6856_BBH_RX_MAXPKTSEL1	0x005cU
#define BCM6856_BBH_RX_MACMODE		0x0060U
#define BCM6856_BBH_RX_SBPMCFG		0x0064U
#define BCM6856_BBH_RX_RXRSTRST		0x0068U
#define BCM6856_BBH_RX_NONETH		0x0074U
#define BCM6856_BBH_RX_CLK_GATE		0x0078U
#define BCM6856_BBH_RX_PM_INPKT		0x0100U
#define BCM6856_BBH_RX_PM_THIRDFLOW	0x0104U
#define BCM6856_BBH_RX_PM_SOPASOP	0x0108U
#define BCM6856_BBH_RX_PM_TOOSHORT	0x010cU
#define BCM6856_BBH_RX_PM_TOOLONG	0x0110U
#define BCM6856_BBH_RX_PM_CRCERROR	0x0114U
#define BCM6856_BBH_RX_PM_ENCRYPTERROR	0x0118U
#define BCM6856_BBH_RX_PM_DISPCONG	0x011cU
#define BCM6856_BBH_RX_PM_NOSBPMSBN	0x0124U
#define BCM6856_BBH_RX_PM_NOSDMACD	0x012cU
#define BCM6856_BBH_RX_PM_INPLOAM	0x0130U
#define BCM6856_BBH_RX_PM_CRCERRORPLOAM	0x0134U
#define BCM6856_BBH_RX_PM_DISPCONGPLOAM	0x0138U
#define BCM6856_BBH_RX_PM_NOSBPMSBNPLOAM 0x013cU
#define BCM6856_BBH_RX_PM_NOSDMACDPLOAM	0x0140U
#define BCM6856_BBH_RX_PM_EPONTYPERROR	0x0144U
#define BCM6856_BBH_RX_PM_RUNTERROR	0x0148U
#define BCM6856_BBH_RX_DBG_CREDITCNT	0x0234U
#define BCM6856_BBH_RX_DBG_SDMACNT	0x0238U
#define BCM6856_BBH_RX_DBG_DROPSTATUS	0x02a4U

/* DSPTCHR (0x82d80000) registers for WAN VIQ 6 (normal) & VIQ 13 (excl) */
#define BCM6856_DSPTCHR_VQ_EN		0x0004U
#define BCM6856_DSPTCHR_CNGS_PARAMS(q)	(0x0080U + ((q) * 4U))
#define BCM6856_DSPTCHR_EGRS_CONGSTN(q)	(0x0100U + ((q) * 4U))
#define BCM6856_DSPTCHR_Q_LIMITS(q)	(0x0300U + ((q) * 4U))
#define BCM6856_DSPTCHR_Q_COHRENCY(q)	(0x0380U + ((q) * 4U))
#define BCM6856_DSPTCHR_CRDT_CFG(q)	(0x0400U + ((q) * 4U))
#define BCM6856_DSPTCHR_Q_DEST		0x04c0U
#define BCM6856_DSPTCHR_MASK_MSK_Q(rg)	(0x0600U + ((rg) * 4U))
#define BCM6856_DSPTCHR_MASK_DLY_Q	0x0620U
#define BCM6856_DSPTCHR_MASK_NON_DLY_Q	0x0624U
#define BCM6856_DSPTCHR_QDES_HEAD(q)	(0x2000U + ((q) * 0x20U))
#define BCM6856_DSPTCHR_QDES_TAIL(q)	(0x200cU + ((q) * 0x20U))
#define BCM6856_DSPTCHR_FLLDES_HEAD	0x2700U
#define BCM6856_DSPTCHR_FLLDES_BFOUT	0x2704U
#define BCM6856_DSPTCHR_FLLDES_BFIN	0x2708U
#define BCM6856_DSPTCHR_FLLDES_TAIL	0x270cU
#define BCM6856_DSPTCHR_FLLDES_BUFAVAIL	0x2720U
#define BCM6856_DSPTCHR_BDRAM_NEXT(i)	(0x3000U + ((i) * 4U))
#define BCM6856_DSPTCHR_WAN_VIQ_NORM	6U
#define BCM6856_DSPTCHR_WAN_VIQ_EXCL	13U
#define BCM6856_DSPTCHR_WAN_VIQ_MASK	(BIT(BCM6856_DSPTCHR_WAN_VIQ_NORM) | \
					 BIT(BCM6856_DSPTCHR_WAN_VIQ_EXCL))

#define BCM6856_XRDP_UBUS_SLV_ISR	0x098080U
#define BCM6856_XRDP_UBUS_SLV_ISM	0x098084U
#define BCM6856_XRDP_UBUS_SLV_IER	0x098088U
#define BCM6856_XRDP_UBUS_SLV_ITR	0x09808cU
#define BCM6856_XRDP_SBPM		0x099000U
#define BCM6856_XRDP_DMA1		0x099c00U /* DDR DMA1 (BBH_TX_WAN) */
#define BCM6856_XRDP_SDMA1		0x09a400U /* PSRAM SDMA1 (BBH_RX/TX_WAN) */

/* DMA1 / SDMA1 registers */
#define BCM6856_DMA_NUM_OF_WRITES(p)	(0x0004U + ((p) * 4U))
#define BCM6856_DMA_NUM_OF_READS(p)	(0x0024U + ((p) * 4U))
#define BCM6856_DMA_U_THRESH(p)		(0x0044U + ((p) * 4U))
#define BCM6856_DMA_PRI(p)		(0x0064U + ((p) * 4U))
#define BCM6856_DMA_PERIPH_SOURCE(p)	(0x0084U + ((p) * 4U))
#define BCM6856_DMA_WEIGHT(p)		(0x00a4U + ((p) * 4U))
#define BCM6856_DMA_PTRRST		0x00d0U
#define BCM6856_DMA_MAX_OTF		0x00d4U

/* FPM (0x82a00000) hardware buffer pool registers (512B base, Pool 2 = 2048B) */
#define BCM6856_FPM_CTL			0x0000U
#define BCM6856_FPM_CTL_INIT_MEM	BIT(4)
#define BCM6856_FPM_CTL_POOL1_EN	BIT(16)
#define BCM6856_FPM_INTR_MSK		0x0010U
#define BCM6856_FPM_INTR_STS		0x0014U
#define BCM6856_FPM_STAT2		0x0054U
#define BCM6856_FPM_XON_XOFF		0x00c0U
#define BCM6856_FPM_ALLOC_POOL2		0x0408U	/* 2048B (4 x 512B chunks) */
#define BCM6856_FPM_MIN_POOL_SIZE	(32U * 1024U * 1024U)
#define BCM6856_FPM_CHUNK_SIZE		512U
#define BCM6856_XRDP_UNIMAC_CONF	0x0a0000U /* stride 0x1000 */
#define BCM6856_XRDP_UNIMAC_MIB		0x0a8000U /* stride 0x0400 */
#define BCM6856_XRDP_UNIMAC_TOP		0x0aa000U /* stride 0x0400 */
#define BCM6856_XRDP_QEGPHY_CTRL	0x0b2208U
#define BCM6856_XRDP_SGMII_BASE		0x0b2280U

/* SBPM register offsets (relative to BCM6856_XRDP_SBPM = 0x82d99000) */
#define BCM6856_SBPM_ALLOC		0x004U
#define BCM6856_SBPM_ALLOC_STAT		0x008U
#define BCM6856_SBPM_LINK		0x01cU
#define BCM6856_SBPM_LINK_STAT		0x020U
#define BCM6856_SBPM_NEXT		0x024U
#define BCM6856_SBPM_NEXT_STAT		0x028U
#define BCM6856_SBPM_FREE		0x038U
#define BCM6856_SBPM_FREE_STAT		0x03cU
#define BCM6856_SBPM_GL_BAC		0x098U
#define BCM6856_SBPM_ISR		0x200U

#define BCM6856_SBPM_ALLOC_CMD		0x00078000U
#define BCM6856_SBPM_FREE_CMD		0x80048000U
#define BCM6856_SBPM_LINK_VALID		0x00004000U
#define BCM6856_SBPM_STAT_RDY		BIT(31)
#define BCM6856_SBPM_STAT_BUSY		BIT(30)
#define BCM6856_SBPM_STAT_ACK		BIT(0)
#define BCM6856_SBPM_NEXT_EOC		BIT(15)

/* UNIMAC CONF registers (base + port * 0x1000) */
#define BCM6856_UMAC_HD_BKP_CNTL	0x004U
#define BCM6856_UMAC_HD_FC_ENA		BIT(0)
#define BCM6856_UMAC_IPG_SHIFT		2
#define BCM6856_UMAC_IPG_MASK		GENMASK(6, 2)
#define BCM6856_UMAC_IPG_10_100		0x0aU
#define BCM6856_UMAC_IPG_1G_2P5G	0x05U
#define BCM6856_UMAC_CMD		0x008U
#define BCM6856_UMAC_CMD_TX_ENA		BIT(0)
#define BCM6856_UMAC_CMD_RX_ENA		BIT(1)
#define BCM6856_UMAC_CMD_SPEED_SHIFT	2
#define BCM6856_UMAC_CMD_SPEED_MASK	GENMASK(3, 2)
#define BCM6856_UMAC_CMD_SPEED_10	0U
#define BCM6856_UMAC_CMD_SPEED_100	1U
#define BCM6856_UMAC_CMD_SPEED_1000	2U
#define BCM6856_UMAC_CMD_SPEED_2500	3U
#define BCM6856_UMAC_CMD_PROMIS_EN	BIT(4)
#define BCM6856_UMAC_CMD_PAD_EN		BIT(5)
#define BCM6856_UMAC_CMD_RX_PAUSE_IGN	BIT(8)
#define BCM6856_UMAC_CMD_HD_ENA		BIT(10)
#define BCM6856_UMAC_CMD_SW_RESET	BIT(13)
#define BCM6856_UMAC_CMD_NO_LGTH_CHK	BIT(24)
#define BCM6856_UMAC_CMD_TX_PAUSE_IGN	BIT(28)
#define BCM6856_UMAC_CMD_INIT_KEEP	0xe03f7c00U
#define BCM6856_UMAC_CMD_INIT_SET	0x018000d8U
#define BCM6856_UMAC_MAC0		0x00cU
#define BCM6856_UMAC_MAC1		0x010U
#define BCM6856_UMAC_FRM_LEN		0x014U
#define BCM6856_UMAC_RX_MAX_PKT_SIZE	0x608U
#define BCM6856_UMAC_MAX_PKT_VLAN	0x0600U	/* 1536 B (MTU 1500 + QinQ) */

/* UNIMAC TOP registers (base + port * 0x400) */
#define BCM6856_UMAC_TOP_CTRL		0x000U
#define BCM6856_UMAC_TOP_GMII_DIRECT	BIT(0)
#define BCM6856_UMAC_TOP_RX_MAX_PKT	0x004U

/* Standard Broadcom UniMAC MIB offsets (relative to 0x82da8000 + port*0x400) */
#define BCM6856_MIB_RX_PKT		0x028U
#define BCM6856_MIB_RX_BYTES		0x02cU
#define BCM6856_MIB_RX_MCA		0x030U
#define BCM6856_MIB_RX_BCA		0x034U
#define BCM6856_MIB_RX_FCS		0x038U
#define BCM6856_MIB_RX_PF		0x040U
#define BCM6856_MIB_RX_ALN		0x048U
#define BCM6856_MIB_RX_FLR		0x04cU
#define BCM6856_MIB_RX_OVR		0x058U
#define BCM6856_MIB_RX_JBR		0x05cU
#define BCM6856_MIB_RX_MTUE		0x060U
#define BCM6856_MIB_RX_POK		0x064U
#define BCM6856_MIB_RX_UC		0x068U
#define BCM6856_MIB_TX_PKTS		0x0a8U
#define BCM6856_MIB_TX_MCA		0x0acU
#define BCM6856_MIB_TX_BCA		0x0b0U
#define BCM6856_MIB_TX_PF		0x0b4U
#define BCM6856_MIB_TX_FCS		0x0bcU
#define BCM6856_MIB_TX_OVR		0x0c0U
#define BCM6856_MIB_TX_JBR		0x0e4U
#define BCM6856_MIB_TX_BYTES		0x0e8U
#define BCM6856_MIB_TX_POK		0x0ecU
#define BCM6856_MIB_TX_UC		0x0f0U

enum bcm6856_umac_mib_idx {
	BCM6856_MIB_IDX_RX_PKT = 0,
	BCM6856_MIB_IDX_RX_BYTES,
	BCM6856_MIB_IDX_RX_MCA,
	BCM6856_MIB_IDX_RX_BCA,
	BCM6856_MIB_IDX_RX_UC,
	BCM6856_MIB_IDX_RX_POK,
	BCM6856_MIB_IDX_RX_FCS,
	BCM6856_MIB_IDX_RX_PF,
	BCM6856_MIB_IDX_RX_ALN,
	BCM6856_MIB_IDX_RX_OVR,
	BCM6856_MIB_IDX_RX_JBR,
	BCM6856_MIB_IDX_RX_MTUE,
	BCM6856_MIB_IDX_TX_PKTS,
	BCM6856_MIB_IDX_TX_BYTES,
	BCM6856_MIB_IDX_TX_MCA,
	BCM6856_MIB_IDX_TX_BCA,
	BCM6856_MIB_IDX_TX_UC,
	BCM6856_MIB_IDX_TX_POK,
	BCM6856_MIB_IDX_TX_FCS,
	BCM6856_MIB_IDX_TX_PF,
	BCM6856_MIB_IDX_TX_OVR,
	BCM6856_MIB_IDX_TX_JBR,
	BCM6856_MIB_CNT_NUM
};

/* SGMIIPLUS2 wrapper registers (relative to 0x82db2280) */
#define BCM6856_SGMII_CTRL		0x004U	/* 0x82db2284 */
#define BCM6856_SGMII_STAT		0x008U	/* 0x82db2288 */
#define BCM6856_SGMII_STAT_PLL_LOCK	BIT(5)
#define BCM6856_SGMII_CTRL_PRTAD_SHIFT	8
#define BCM6856_SGMII_CTRL_PRTAD_MASK	GENMASK(12, 8)
#define BCM6856_SGMII_CTRL_RST_MASK	(BIT(3) | BIT(4) | BIT(5))
#define BCM6856_SGMII_CTRL_CLR_MASK	(BIT(0) | BIT(1))

/* BPCM / PMC master registers (relative to 0xffb20100) */
#define BCM6856_BPCM_CFG		0x00U	/* 0xffb20100 */
#define BCM6856_BPCM_CTRL		0x10U	/* 0xffb20110 */
#define BCM6856_BPCM_DATA		0x14U	/* 0xffb20114 */
#define BCM6856_BPCM_READ_DATA		0x1cU	/* 0xffb2011c */
#define BCM6856_BPCM_DEV_RNR_BASE	0x100bU	/* xrdp_rc0..xrdp_rc7 = 0x100b..0x1012 */
#define BCM6856_BPCM_DEV_WAN_SGMII	0x1013U
#define BCM6856_BPCM_SGMII_CFG_REG	0x10U
#define BCM6856_BPCM_SGMII_Z2_RST_N	BIT(5)

/* GPIO / Pinmux controller (relative to 0xff800500) */
#define BCM6856_GPIO_DIR(bank)		(0x00U + 4U * (bank))
#define BCM6856_GPIO_DATA(bank)		(0x20U + 4U * (bank))
#define BCM6856_PINMUX_TEST		0x54U
#define BCM6856_PINMUX_DATA		0x58U
#define BCM6856_PINMUX_CTRL		0x5cU
#define BCM6856_PINMUX_LOAD_CMD		0x21U
#define BCM6856_PINMUX_FUNC_I2C0	1U
#define BCM6856_PINMUX_FUNC_PER_LED	2U
#define BCM6856_PINMUX_FUNC_MDIO5	3U
#define BCM6856_PINMUX_FUNC_GPIO	4U

/* Verified TEWA-1108V pin assignments */
#define BCM6856_PIN_I2C0_SDA		19U	/* 0x13, func 1 */
#define BCM6856_PIN_I2C0_SCL		20U	/* 0x14, func 1 */
#define BCM6856_PIN_YT8821_RST		23U	/* 0x17, func 4, active-low */
#define BCM6856_PIN_MDIO5_MDC		60U	/* 0x3c, func 3 */
#define BCM6856_PIN_MDIO5_MDIO		61U	/* 0x3d, func 3 */

/* MDIO5 controller registers (relative to 0xff802060) */
#define BCM6856_MDIO_CMD		0x00U
#define BCM6856_MDIO_CFG		0x04U
#define BCM6856_MDIO_CMD_START_BUSY	BIT(29)
#define BCM6856_MDIO_CMD_READ_FAIL	BIT(28)
#define BCM6856_MDIO_CMD_OP_SHIFT	26
#define BCM6856_MDIO_OP_C45_ADDR	0U
#define BCM6856_MDIO_OP_WR		1U
#define BCM6856_MDIO_OP_RD_C22		2U
#define BCM6856_MDIO_OP_RD_C45		3U
#define BCM6856_MDIO_CMD_PMD_SHIFT	21
#define BCM6856_MDIO_CMD_REG_SHIFT	16
#define BCM6856_MDIO_CFG_C22		BIT(0)
#define BCM6856_MDIO_CFG_KEEP_MASK	0xffffd00eU
#define BCM6856_MDIO_CFG_CLK_SET	0x000020c0U

/* Adaptive NAPI hrtimer polling intervals (nanoseconds) */
#define BCM6856_POLL_FAST_NS		25000ULL	/* 25 us active burst */
#define BCM6856_POLL_MED_NS		100000ULL	/* 100 us light idle */
#define BCM6856_POLL_IDLE_NS		500000ULL	/* 500 us deep idle */

/* Pure-source Runner Core 0 firmware names */
#define BCM6856_RNR_FW_NAME		"bcm6856/rnr_host_bridge.bin"
#define BCM6856_RNR_FW_FASTPATH		"bcm6856/rnr_natc_fastpath.bin"

struct bcm6856_xrdp_priv;

struct bcm6856_mdio5 {
	struct bcm6856_xrdp_priv *parent;
	void __iomem *base;		/* 0xff802060 */
	void __iomem *aux;		/* 0xff85a068 (MdioMasterSelect) */
	struct mii_bus *mii_bus;	/* single bus (mdio) or internal bus (mdio-int) */
	struct mii_bus *ext_mii_bus;	/* optional external bus (mdio-ext) */
	struct mutex lock;		/* serializes internal + mii_bus ops */
	u32 ext_phy_mask;		/* 1 = external master (default BIT(7)) */
	u32 cur_master;
};

struct bcm6856_sbpm_stats {
	u64 alloc_ok;
	u64 alloc_fail;
	u64 link_fail;
	u64 free_ok;
	u64 free_nack;
	u64 free_timeout;
	u64 next_timeout;
	u64 copy_err;
	u64 rx_flush_freed;
};

/* Single-writer TX stats (serialized under priv->tx_lock) */
struct bcm6856_tx_stats {
	struct u64_stats_sync syncp;
	u64_stats_t tx_packets;
	u64_stats_t tx_bytes;
	u64_stats_t tx_dropped;
	u64_stats_t tx_errors;
} ____cacheline_aligned;

/* Single-writer RX stats (separate cachelines for Q0 / CPU 0 and Q1 / CPU 1) */
struct bcm6856_rxq_stats {
	struct u64_stats_sync syncp;
	u64_stats_t rx_packets;
	u64_stats_t rx_bytes;
	u64_stats_t rx_dropped;
	u64_stats_t rx_errors;
} ____cacheline_aligned;

struct bcm6856_pon_bbh_cnts {
	u64 rx_inpkt;
	u64 rx_inploam;
	u64 rx_tooshort;
	u64 rx_toolong;
	u64 rx_crcerror;
	u64 rx_encrypterror;
	u64 rx_dispcong;
	u64 rx_dispcong_ploam;
	u64 rx_nosbpmsbn;
	u64 rx_nosbpmsbn_ploam;
	u64 rx_nosdmacd;
	u64 rx_nosdmacd_ploam;
	u64 rx_epontyperror;
	u64 rx_runterror;
	u64 tx_ddrpd;
	u64 tx_srampd;
	u64 tx_pddrop;
	u64 tx_ddrpkt;
	u64 tx_srampkt;
	u64 tx_ddrbyte;
	u64 tx_srambyte;
	u64 tx_flushpkts;
	u64 tx_lenerr;
	u64 tx_getnextnull;
};

struct bcm6856_port {
	struct bcm6856_xrdp_priv *priv;
	struct net_device *ndev;
	struct device_node *np;
	struct device_node *phy_np;
	struct phy_device *phydev;
	phy_interface_t phy_mode;
	u32 port_id;			/* UNIMAC/BBH index: 0, 1, 2, 5, or 6 (pon0) */
	u32 phy_addr;			/* 1, 2, 3, 7 (unused when is_pon) */
	u32 mac_inc;			/* base_mac + mac_inc */
	bool is_2p5g;
	bool is_pon;
	bool opened;
	int link;
	int speed;
	int duplex;
	struct bcm6856_rxq_stats rx_stats;
	struct bcm6856_tx_stats tx_stats;
	struct bcm6856_rxq_stats rx_q1_stats;
	/* 64-bit wrap-safe hardware UNIMAC MIB accumulator (2s periodic + on-demand) */
	spinlock_t mib_lock;
	bool mib_inited;
	u32 mib_last[BCM6856_MIB_CNT_NUM];
	u64 mib_acc[BCM6856_MIB_CNT_NUM];
	/* Offloaded PON WAN RX accounting fed from NATC FLOW_CLS_STATS */
	struct bcm6856_rxq_stats pon_offload_rx_stats;
};

struct bcm6856_xrdp_priv {
	struct device *dev;
	struct platform_device *pdev;

	/* Mapped hardware windows */
	void __iomem *xrdp;		/* 0x82d00000 (Device-nGnRnE) */
	void __iomem *bbh;		/* 0x82c00000 (Device-nGnRnE) */
	void __iomem *sbpm_buf;		/* 0x82600000 (Normal-NC / WC) */
	void __iomem *bpcm;		/* 0xffb20100 (optional) */
	void __iomem *gpio;		/* 0xff800500 (optional) */
	void __iomem *fpm;		/* 0x82a00000 (32 MiB FPM TX allocator) */
	void *fpm_pool;			/* 32 MiB reserved DDR pool (MEMREMAP_WC) */
	phys_addr_t fpm_phys;
	size_t fpm_size;
	bool fpm_tx_ready;

	/* Optional diagnostic blocks for runner_status debugfs */
	void __iomem *diag_qm;		/* 0x82100000 */
	void __iomem *diag_fpm;		/* 0x82a00000 */
	void __iomem *diag_cnpl;	/* 0x82e48000 */
	void __iomem *diag_natc;	/* 0x82e50000 */

	/* MDIO5 bus */
	struct bcm6856_mdio5 mdio;

	/* Locking & lifecycle */
	spinlock_t hw_lock;		/* protects SBPM & RX ring (outer lock) */
	spinlock_t tx_lock;		/* protects Host TX ring & tx_seq (inner lock) */
	spinlock_t ier_lock;		/* serializes shared UBUS_SLV_IER BIT(0)/BIT(1) */
	u32 ier_mask;			/* shadow of UBUS_SLV_IER */
	struct mutex state_lock;	/* protects open_ports_mask, timer/irq */
	struct mutex sgmii_lock;	/* serializes MDIO 6 bank-select ops */
	u32 open_ports_mask;
	bool rx_running;		/* true when shared NAPI/IRQ is active */
	bool attached_running;		/* true if Core 0 was running at probe */
	bool fw_loaded;			/* true if cold-start FW was loaded */
	char fw_source[64];		/* "uboot-handoff" or firmware path */
	size_t fw_size;
	bool stopping;

	/* Shared RX NAPI Q0 (GIC_SPI 128 -> CPU 0) + Hardware RSS Q1 (GIC_SPI 129 -> CPU 1) */
	struct net_device *napi_dev;
	struct napi_struct rx_napi;
	struct net_device *napi_dev1;
	struct napi_struct rx_napi1;
	struct hrtimer rx_timer;
	int rx_irq;
	int rx_irq1;
	bool use_rx_irq;
	u64 rx_irq_count;
	u64 rx_irq1_count;
	u64 poll_interval_ns;
	u8 rx_idx;			/* dword index 0..0xfc step 4 */
	bool rx_synced;			/* locked onto Runner HW write ptr */
	u32 idle_polls;
	u32 tx_ring_prod;		/* 64-slot Host TX ring producer index */
	bool tx_ring_active;		/* true when FW uses 64-slot TX ring */
	u32 tx_doorbell_pending;	/* xmit_more batched TX doorbells */
	u8 tx_seq[BCM6856_MAX_PORTS];	/* synced with BBH_TX_SEQ[port] */
	u64 fpm_tx_pkts;
	u64 fpm_tx_alloc_fail;
	u64 sbpm_tx_pkts;

	/* v3.0 Multi-core Runner Packet-Plane Offload Handles */
	u32 fp_dispatch_mask;		/* Core 0 hardware inter-core tap bitmask */
	bool tx_pktgen_quiesced;	/* Host TX paused while Core 7 runs pktgen */
	bool tx_core1_active;		/* Core 1 dedicated 8-queue TX + CNPL QoS */
	void __iomem *tx_c1_mem;
	void __iomem *tx_c1_wakeup;
	u32 tx_c1_prod[BCM6856_TX_C1_NUM_QUEUES];
	u32 tx_c1_red_cons;
	bool rx_c3_active;		/* Core 3 zero-poll SBPM->DDR RX DMA Q0 (CPU 0) */
	void __iomem *rx_c3_mem;
	struct device *rx_c3_dma_dev;
	void *rx_c3_ddr_va;
	dma_addr_t rx_c3_ddr_pa;
	u32 rx_c3_cons;
	u64 rx_c3_pkts;
	bool rx_c7_active;		/* Core 7 hardware RSS RX DMA Q1 (CPU 1) */
	void __iomem *rx_c7_mem;
	struct device *rx_c7_dma_dev;
	void *rx_c7_ddr_va;
	dma_addr_t rx_c7_ddr_pa;
	u32 rx_c7_cons;
	u64 rx_c7_pkts;
	bool dpi_c2_active;		/* Core 2 first-packet 240B L7 DPI */
	void __iomem *dpi_c2_mem;
	void __iomem *dpi_c2_wakeup;
	void *dpi_c2_ddr_va;
	dma_addr_t dpi_c2_ddr_pa;
	spinlock_t dpi_lock;
	u32 dpi_c2_prod;
	u64 dpi_c2_tapped;

	/* Ports indexed by UNIMAC/BBH port number (0, 1, 2, 5 LAN; 6 pon0) */
	struct bcm6856_port *ports[BCM6856_MAX_PORTS];
	u32 active_port_mask;

	/* PON WAN (BBH_RX_WAN / BBH_TX_WAN / DMA1 / SDMA1 / pon0 port 6) state */
	bool pon_configured;
	bool pon_tx_en;
	enum bcm6856_xrdp_pon_mode pon_mode;
	u8 pon_def_flow;
	u8 pon_def_tcont;
	u8 pon_omci_flow;
	u8 pon_omci_tcont;
	u64 pon_rx_ploam;
	u64 pon_rx_omci;
	u64 pon_rx_oam;
	u64 pon_tx_raw_pkts;
	u64 pon_tx_raw_drops;
	struct bcm6856_pon_bbh_cnts pon_bbh;

	/* Diagnostics */
	struct bcm6856_sbpm_stats sbpm_stats;
	bool sbpm_free_pending;		/* pipelined SBPM_FREE in flight (hw_lock) */
	u16 sbpm_free_bn;
	u64 src_port_hits[64];		/* raw (w1 >> 25) & 0x3f histogram (Q0) */
	u64 src_port_hits_q1[64];	/* raw (w1 >> 25) & 0x3f histogram (Q1 / Core 7 RSS) */
	bool unknown_src_logged;
	u32 last_sgmii_speed;
	bool sgmii_pll_locked;
	bool sgmii_tuning_complete;
	u32 rnr_offload_enabled;	/* Stage 3 Runner NATC fastpath active */
	u32 fp_policy_flags;		/* Phase B Core 0 policy bitmask */
	u8 smac_tbl[BCM6856_BBH_SMAC_SLOTS][ETH_ALEN];
	u8 smac_valid_mask;
	u32 smac_refcnt[BCM6856_BBH_SMAC_SLOTS];
	u32 encap_tbl[BCM6856_BBH_ENCAP_SLOTS];
	u16 encap_valid_mask;
	u32 encap_refcnt[BCM6856_BBH_ENCAP_SLOTS];

	/* Factory base MAC */
	u8 base_mac[ETH_ALEN];
	bool has_base_mac;

	/* Debugfs / sysfs & 64-bit hardware MIB poll worker */
	struct delayed_work mib_work;
	struct dentry *dbg_dir;
	struct kobject *rnr_kobj;
};

/* Inline MMIO helpers (BE32/BE16 descriptors on LE ARM64) */
static inline u32 bcm6856_be32_read(const void __iomem *addr)
{
	return be32_to_cpu((__force __be32)readl_relaxed(addr));
}

static inline void bcm6856_be32_write(u32 val, void __iomem *addr)
{
	writel_relaxed((__force u32)cpu_to_be32(val), addr);
}

static inline u16 bcm6856_be16_read(const void __iomem *addr)
{
	return be16_to_cpu((__force __be16)readw_relaxed(addr));
}

static inline void __iomem *bcm6856_umac_conf(struct bcm6856_xrdp_priv *priv,
					      u32 port)
{
	return priv->xrdp + BCM6856_XRDP_UNIMAC_CONF + (port * 0x1000U);
}

static inline void __iomem *bcm6856_umac_mib(struct bcm6856_xrdp_priv *priv,
					     u32 port)
{
	return priv->xrdp + BCM6856_XRDP_UNIMAC_MIB + (port * 0x400U);
}

static inline void __iomem *bcm6856_umac_top(struct bcm6856_xrdp_priv *priv,
					     u32 port)
{
	return priv->xrdp + BCM6856_XRDP_UNIMAC_TOP + (port * 0x400U);
}

static inline void __iomem *bcm6856_sbpm_regs(struct bcm6856_xrdp_priv *priv)
{
	return priv->xrdp + BCM6856_XRDP_SBPM;
}

static inline void __iomem *bcm6856_sgmii_regs(struct bcm6856_xrdp_priv *priv)
{
	return priv->xrdp + BCM6856_XRDP_SGMII_BASE;
}

static inline void __iomem *bcm6856_dsptchr_regs(struct bcm6856_xrdp_priv *priv)
{
	return priv->xrdp + BCM6856_XRDP_DSPTCHR;
}

static inline void __iomem *bcm6856_bbh_tx_wan_regs(struct bcm6856_xrdp_priv *priv)
{
	return priv->xrdp + BCM6856_XRDP_BBH_TX_WAN;
}

static inline void __iomem *bcm6856_bbh_rx_wan_regs(struct bcm6856_xrdp_priv *priv)
{
	return priv->xrdp + BCM6856_XRDP_BBH_RX_WAN;
}

static inline void __iomem *bcm6856_dma1_regs(struct bcm6856_xrdp_priv *priv)
{
	return priv->xrdp + BCM6856_XRDP_DMA1;
}

static inline void __iomem *bcm6856_sdma1_regs(struct bcm6856_xrdp_priv *priv)
{
	return priv->xrdp + BCM6856_XRDP_SDMA1;
}

/* bcm6856_mdio5.c */
int bcm6856_mdio5_init(struct bcm6856_xrdp_priv *priv,
		       struct device_node *mdio_np,
		       struct device_node *mdio_int_np,
		       struct device_node *mdio_ext_np);
void bcm6856_mdio5_remove(struct bcm6856_xrdp_priv *priv);
int bcm6856_mdio5_read_c22(struct bcm6856_mdio5 *mdio, int phy, int reg);
int bcm6856_mdio5_write_c22(struct bcm6856_mdio5 *mdio, int phy, int reg,
			    u16 val);
int bcm6856_mdio5_read_c45(struct bcm6856_mdio5 *mdio, int phy, int devad,
			   int reg);
int bcm6856_mdio5_write_c45(struct bcm6856_mdio5 *mdio, int phy, int devad,
			    int reg, u16 val);

/* bcm6856_sbpm.c (caller holds priv->hw_lock) */
int bcm6856_sbpm_alloc_chain(struct bcm6856_xrdp_priv *priv, u32 len,
			     u32 offset, const u8 *src, u16 *first_out,
			     u16 *last_out, u8 *nblk_out);
int bcm6856_sbpm_free_wait(struct bcm6856_xrdp_priv *priv);
int bcm6856_sbpm_free_async(struct bcm6856_xrdp_priv *priv, u16 bn);
int bcm6856_sbpm_free(struct bcm6856_xrdp_priv *priv, u16 bn);
int bcm6856_sbpm_copy_chain(struct bcm6856_xrdp_priv *priv, u16 first_bn,
			    u8 *dst, u32 len);
int bcm6856_bbh_rx_flush(struct bcm6856_xrdp_priv *priv);

/* bcm6856_serdes.c */
int bcm6856_do_bpcm_read(u32 dev, u32 word, u32 *out);
int bcm6856_do_bpcm_write(u32 dev, u32 word, u32 value);
bool bcm6856_do_rnr_is_powered(int core);
int bcm6856_bpcm_power_sgmii(struct bcm6856_xrdp_priv *priv);
int bcm6856_sgmii_read(struct bcm6856_xrdp_priv *priv, u16 reg);
int bcm6856_sgmii_write(struct bcm6856_xrdp_priv *priv, u16 reg, u16 val);
int bcm6856_sgmii_init(struct bcm6856_xrdp_priv *priv);
int bcm6856_sgmii_set_speed(struct bcm6856_xrdp_priv *priv, int speed);
int bcm6856_yt8821_register_fixup(void);
void bcm6856_yt8821_unregister_fixup(void);
int bcm6856_yt8821_apply_board_tuning(struct phy_device *phydev);
int bcm6856_ext_phy_apply_board_tuning(struct phy_device *phydev);

/* bcm6856_xrdp_main.c */
extern spinlock_t bcm6856_xrdp_reg_lock;
struct bcm6856_xrdp_priv *bcm6856_xrdp_reg_priv_locked(void);
int bcm6856_xrdp_load_rnr_fw_name(struct bcm6856_xrdp_priv *priv,
				  const char *fw_name, bool fastpath);
int bcm6856_xrdp_load_rnr_fw(struct bcm6856_xrdp_priv *priv);
int bcm6856_xrdp_set_fastpath(bool enable);
void bcm6856_pon_sample_bbh_counters(struct bcm6856_xrdp_priv *priv,
				     struct bcm6856_pon_bbh_cnts *out);

/* bcm6856_debug.c */
int bcm6856_debug_init(struct bcm6856_xrdp_priv *priv);
void bcm6856_debug_remove(struct bcm6856_xrdp_priv *priv);

#endif /* __BCM6856_XRDP_H__ */
