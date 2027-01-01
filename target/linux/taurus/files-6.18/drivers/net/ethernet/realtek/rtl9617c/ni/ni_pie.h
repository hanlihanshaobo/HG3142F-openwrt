/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef RTL9617C_NI_PIE_H
#define RTL9617C_NI_PIE_H

#include <linux/bitfield.h>

struct rtl_te_flow;
struct dentry;

/* L3TE Global PIE/WRED selector */
#define L3TE_GLB_CTRL_CM_SEL_PIE	BIT(24)

/* L3FE Hash AQM Flow-Size Classifier (NE+0x3aa4..0x3ab0) */
#define L3FE_HS_AQM_SET			0x3aa4U
#define L3FE_HS_AQM_SET_EN		BIT(0)
#define L3FE_HS_AQM_SET_MIB_MODE	BIT(1)
#define L3FE_HS_AQM_SET_ACT_WRED	BIT(2)	/* 0=PIE, 1=CoS-remark/WRED */
#define L3FE_HS_AQM_INTER		0x3aa8U
#define L3FE_HS_AQM_MID			0x3aacU
#define L3FE_HS_AQM_BIG			0x3ab0U
#define L3FE_HS_AQM_THR_ON		GENMASK(12, 0)
#define L3FE_HS_AQM_THR_OFF		GENMASK(25, 13)
#define L3FE_HS_AQM_THR_SIZE		GENMASK(29, 26)
#define L3FE_HS_AQM_MID_DEFAULT		FIELD_PREP(L3FE_HS_AQM_THR_ON, 512U)
#define L3FE_HS_AQM_BIG_DEFAULT		FIELD_PREP(L3FE_HS_AQM_THR_ON, 4096U)
#define L3FE_HS_AQM_INTER_DEFAULT	0x5000a2d0U

/* L3TE Hardware PIE AQM Engine (NE+0x9800..0x9c5c) */
#define L3TE_PIE_POOLS			3U	/* 0=Small, 1=Middle, 2=Big */
#define L3TE_PIE_VOQS			16U
#define L3TE_PIE_BUFF_THRESH(p)		(0x9800U + (p) * 4U)
#define L3TE_PIE_AB_VAL(p)		(0x980cU + (p) * 4U)
#define L3TE_PIE_DP_CEIL(p)		(0x9818U + (p) * 4U)
#define L3TE_PIE_BURST_RESET(v, p)	(0x9824U + (v) * 0xcU + (p) * 4U)
#define L3TE_PIE_LAT_HI(v, p)		(0x98e4U + (v) * 0xcU + (p) * 4U)
#define L3TE_PIE_LAT_LO(v, p)		(0x99a4U + (v) * 0xcU + (p) * 4U)
#define L3TE_PIE_LAT_TARGET(v, p)	(0x9a64U + (v) * 0xcU + (p) * 4U)
#define L3TE_PIE_MAX_SVC_RATE(v)	(0x9b24U + (v) * 4U)
#define L3TE_PIE_PEAK_RATE(v)		(0x9b64U + (v) * 4U)
#define L3TE_PIE_DP_HIGH(p)		(0x9ba4U + (p) * 4U)
#define L3TE_PIE_DP_LOW(p)		(0x9bb0U + (p) * 4U)
#define L3TE_PIE_DP_RAND_CFG		0x9bbcU
#define L3TE_PIE_DP_THRESH		0x9bc0U
#define L3TE_PIE_DP_BURST(p)		(0x9bc4U + (p) * 4U)
#define L3TE_PIE_MEAN_PKT(p)		(0x9bd0U + (p) * 4U)
#define L3TE_PIE_QFULL_THRESH(p)	(0x9bdcU + (p) * 4U)
#define L3TE_PIE_TBC_MODE		0x9be8U
#define L3TE_PIE_TIMER_SCALAR		0x9becU
#define L3TE_PIE_TIMER_INTERVAL		0x9bf0U
#define L3TE_PIE_TIMER_BURST_DEC(p)	(0x9bf4U + (p) * 4U)
#define L3TE_PIE_VOQ_MAP_ACC		0x9c00U
#define L3TE_PIE_VOQ_MAP_DATA		0x9c04U
#define L3TE_PIE_QSTATE			0x9c08U
#define L3TE_PIE_STATE_WORDS		19U
#define L3TE_PIE_STATUS_SEL		0x9c54U
#define L3TE_PIE_CURR_QDELAY		0x9c58U
#define L3TE_PIE_CURR_ACCU_BYTES	0x9c5cU

void rtl_te_pie_debugfs_init(struct rtl_te_flow *te, struct dentry *dir);

#endif /* RTL9617C_NI_PIE_H */
