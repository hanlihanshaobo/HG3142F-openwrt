/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * RTL9617C L2FE/L3FE Hardware Security, Special-Packet Guard, Storm Policers,
 * L2 CLE_IGR TCAM, and XGE6 802.1Qbb PFC controller.
 */
#ifndef RTL9617C_NI_L2_SEC_H
#define RTL9617C_NI_L2_SEC_H

#include <linux/types.h>

struct rtl9617c_ni;
struct dentry;

/* L2TE / L3TE Storm Policers & PM Stats */
#define L2TE_GLB_CTRL			0x2404u
#define L2TE_GLB_POLICER_ENA		BIT(0)
#define L2TE_POL_PKT_TYPE_CFG(i)	(0x2500u + 4u * (i))
#define L2TE_POL_PKT_TYPE_ACC		0x2540u
#define L2TE_POL_PKT_TYPE_DATA2		0x2544u
#define L2TE_POL_PKT_TYPE_DATA1		0x2548u
#define L2TE_POL_PKT_TYPE_DATA0		0x254cu
#define L2TE_POL_AGR_FLOW_CFG(i)	(0x25b8u + 4u * (i))
#define L2TE_POL_AGR_FLOW_ACC		0x25d8u
#define L2TE_POL_AGR_FLOW_DATA2		0x25dcu
#define L2TE_POL_AGR_FLOW_DATA1		0x25e0u
#define L2TE_POL_AGR_FLOW_DATA0		0x25e4u
#define L2TE_PM_CTRL			0x2f00u
#define L2TE_PM_CTRL_DISABLE		BIT(7)	/* active-low enable! */
#define L2TE_PM_ACC			0x2f38u
#define L2TE_PM_DATA_BASE		0x2f3cu	/* 9 words: 0x2f5c down to 0x2f3c */
#define L2TE_PM_MEM_PKT_TYPE(i)		(0xa0u + (i))
#define L2TE_PM_MEM_AGR_FLOW(i)		(0xc0u + (i))

/* L2FE ARB Unknown/Flood Policer Map (ILPB.UNKWN_POL -> L2TE_POL_PKT_TYPE) */
#define L2FE_ARB_NON_KNOWN_POL_ACC	0x1624u
#define L2FE_ARB_NON_KNOWN_POL_DATA	0x1628u
#define L2FE_FWD_TYPE_MC_UC		0u
#define L2FE_FWD_TYPE_UUC		1u
#define L2FE_FWD_TYPE_UMC		2u
#define L2FE_FWD_TYPE_BC		3u

/* L3TE Packet-Type Storm Policers (active when BYPASS_L2FE = 1) */
#define L3TE_POL_PKT_TYPE_CFG(i)	(0x9090u + 4u * (i))
#define L3TE_POL_PKT_TYPE_ACC		0x90b0u
#define L3TE_POL_PKT_TYPE_DATA2		0x90b4u
#define L3TE_POL_PKT_TYPE_DATA1		0x90b8u
#define L3TE_POL_PKT_TYPE_DATA0		0x90bcu
#define L3TE_PM_ACC			0x973cu
#define L3TE_PM_DATA_BASE		0x9740u
#define L3TE_PM_MEM_PKT_TYPE(i)		(0x320u + (i))

/* L2FE Special Packet Guard & ARP Filter */
#define L2FE_PP_PARSER_CTRL		0x11d0u
#define L2FE_PP_PARSER_ARP_FILTER_DIS	BIT(13)
#define L2FE_PP_SPCL_PKT_CAPTURE	0x11d4u
#define L2FE_PP_ARP_FILTER_ADDR		0x1218u
#define L2FE_PP_ARP_FILTER_MSK		0x121cu
#define L2FE_PP_ETHTYPE_ENC_ACC		0x1304u
#define L2FE_PP_ETHTYPE_ENC_DATA	0x1308u
#define L2FE_PP_SPCL_PKT_CTRL_ACC	0x130cu
#define L2FE_PP_SPCL_PKT_CTRL_DATA	0x1310u

/* L3FE Special Packet Control (active when BYPASS_L2FE = 1) */
#define L3FE_PP_SPCL_PKT_ACC		0x3440u
#define L3FE_PP_SPCL_PKT_DATA		0x3444u

/* XGE6 (2.5G LAN1) Flow Control / 802.1Qbb PFC */
#define NI_XGE6_FC_CFG			0xa054u
#define NI_XGE6_FC_QBB_TX_EN		BIT(0)
#define NI_XGE6_FC_QBB_RX_EN		BIT(1)
#define NI_XGE6_FC_PAU_TX_EN		BIT(2)
#define NI_XGE6_FC_PAU_RX_EN		BIT(3)

/* Reserved PON safety constants */
#define L2SEC_PON_SPB_IDX		7u
#define L2SEC_SPECPKT_EFM_OAM		9u
#define L2SEC_SPECPKT_MPCP		10u
#define L2SEC_SPECPKT_IGMP_MLD		13u
#define L2SEC_SPECPKT_ARP		14u
#define L2SEC_SPECPKT_DHCP		15u
#define L2SEC_SPECPKT_PPPOE_DISC	17u
#define L2SEC_SPECPKT_PPPOE_SESS	18u
#define L2SEC_SPECPKT_NDP		19u
#define L2SEC_SPECPKT_UDF0		22u
#define L2SEC_BLACKHOLE_LDPID		0x1fu

void rtl_ni_l2_sec_debugfs_init(struct rtl9617c_ni *ni, struct dentry *dir);

#endif /* RTL9617C_NI_L2_SEC_H */
