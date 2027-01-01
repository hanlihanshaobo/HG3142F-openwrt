// SPDX-License-Identifier: GPL-2.0-or-later
#include <linux/bitfield.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/etherdevice.h>
#include <linux/io.h>
#include <linux/ip.h>
#include <linux/ipv6.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/rcupdate.h>
#include <linux/rtl9617c-qm-layout.h>
#include <linux/unaligned.h>
#include <net/page_pool/helpers.h>

#include "ni.h"
#include "rtl9617c-wifi-format.h"

static bool rtl_ni_rx_zerocopy = true;
module_param_named(rx_zerocopy, rtl_ni_rx_zerocopy, bool, 0644);
MODULE_PARM_DESC(rx_zerocopy,
		 "Zero-copy RX via page_pool + napi_build_skb (default 1)");

static unsigned int rtl_ni_rx_queues = RTL_NI_RX_QUEUES;
module_param_named(rx_queues, rtl_ni_rx_queues, uint, 0444);
MODULE_PARM_DESC(rx_queues,
		 "Number of CPU RX queues / NAPI instances (1-4, default 4)");

static bool rtl_ni_rx_rss = true;
static int rtl_ni_rx_rss_set(const char *val, const struct kernel_param *kp)
{
	int ret = param_set_bool(val, kp);

	if (!ret)
		rtl_ni_ports_rss_apply();
	return ret;
}

static const struct kernel_param_ops rtl_ni_rx_rss_ops = {
	.set = rtl_ni_rx_rss_set,
	.get = param_get_bool,
};

module_param_cb(rx_rss, &rtl_ni_rx_rss_ops, &rtl_ni_rx_rss, 0644);
MODULE_PARM_DESC(rx_rss,
		 "L3FE 5-tuple hardware RSS across CPU RX queues (default 1)");

unsigned int rtl_ni_rx_queues_get(void)
{
	return clamp_t(unsigned int, rtl_ni_rx_queues, 1U, RTL_NI_RX_QUEUES);
}

/* BEGIN rtl-ni-rss (tests/rx-rss-layout.py extracts this region verbatim) */
struct rtl_ni_rxq_cfg {
	u8 eq0;
	u8 eq1;
	u16 bid_base;
};

static const struct rtl_ni_rxq_cfg rtl_ni_rxq_cfgs[RTL_NI_RX_QUEUES] = {
	{ .eq0 = 4,  .eq1 = 5,  .bid_base = 0 },
	{ .eq0 = 6,  .eq1 = 7,  .bid_base = 1536 },
	{ .eq0 = 9,  .eq1 = 10, .bid_base = 2048 },
	{ .eq0 = 11, .eq1 = 12, .bid_base = 2560 },
};

void rtl_ni_rss_dpid_words(unsigned int num_rxq, u32 *dpid0, u32 *dpid1)
{
	unsigned int i;
	u32 w0 = 0, w1 = 0;

	if (num_rxq < 1)
		num_rxq = 1;
	if (num_rxq > RTL_NI_RX_QUEUES)
		num_rxq = RTL_NI_RX_QUEUES;

	for (i = 0; i < 16; i++) {
		u32 dpid = i % num_rxq;

		if (i <= 4)
			w0 |= dpid << (3 * i);
		else if (i <= 9)
			w0 |= dpid << (3 * i + 1);
		else if (i <= 14)
			w1 |= dpid << (3 * i - 30);
		else
			w1 |= dpid << 16;
	}
	*dpid0 = w0;
	*dpid1 = w1;
}
/* END rtl-ni-rss */

int rtl_ni_qm_rss_apply(struct rtl9617c_ni *ni)
{
	struct rtl_ni_qm *qm = &ni->qm;
	bool enable = READ_ONCE(rtl_ni_rx_rss) && qm->num_rxq > 1;
	u32 dpid0 = 0, dpid1 = 0;

	if (!enable) {
		rtl_ni_write(ni, RTL_L3FE_GLB_CPU_REMAP_DPID0, 0);
		rtl_ni_write(ni, RTL_L3FE_GLB_CPU_REMAP_DPID1, 0);
		rtl_ni_write(ni, RTL_L3FE_GLB_CPU_REMAP_CFG, 0);
		return 0;
	}

	rtl_ni_rss_dpid_words(qm->num_rxq, &dpid0, &dpid1);
	rtl_ni_write(ni, RTL_L3FE_GLB_CPU_REMAP_HASH_SMAC, 0x00c00000);
	rtl_ni_write(ni, RTL_L3FE_GLB_CPU_REMAP_HASH_DMAC, 0x00400000);
	rtl_ni_write(ni, RTL_L3FE_GLB_CPU_REMAP_HASH_SIP, 0x00f00000);
	rtl_ni_write(ni, RTL_L3FE_GLB_CPU_REMAP_HASH_DIP, 0x00f00000);
	rtl_ni_write(ni, RTL_L3FE_GLB_CPU_REMAP_HASH_SP, 0x000c0000);
	rtl_ni_write(ni, RTL_L3FE_GLB_CPU_REMAP_HASH_DP, 0x00040000);
	rtl_ni_write(ni, RTL_L3FE_GLB_CPU_REMAP_DPID0, dpid0);
	rtl_ni_write(ni, RTL_L3FE_GLB_CPU_REMAP_DPID1, dpid1);
	rtl_ni_write(ni, RTL_L3FE_GLB_CPU_REMAP_CFG,
		     FIELD_PREP(RTL_L3FE_GLB_CPU_REMAP_PID_MASK, 0x01) |
		     FIELD_PREP(RTL_L3FE_GLB_CPU_REMAP_HASH_EN, 0x7f) |
		     RTL_L3FE_GLB_CPU_REMAP_FLOW_MISS);
	return 0;
}

static void rtl_ni_l3fe_pp_err_fwd_init(struct rtl9617c_ni *ni)
{
	/*
	 * Match OEM fc_8277c rtk_8277c_init() -> aal_l3_specpkt_err_fwd_ctrl_set():
	 * L3FE_PP_PARSING_ERR_FWD_0 defaults to 0 (DROP) on pkt_l3_total_len_err,
	 * which causes L3FE_PP to silently drop every fragmented IPv4 UDP first
	 * fragment (MF=1, off=0) on both LAN and PON ingress. Forward these
	 * parsing-error classes normally so Linux handles reassembly/validation.
	 */
	rtl_ni_rmw(ni, RTL_FE_PP_PARSING_ERR_FWD_0,
		   RTL_FE_PP_ERR_FWD_PKT_L3_LEN,
		   FIELD_PREP(RTL_FE_PP_ERR_FWD_PKT_L3_LEN,
			      RTL_FE_PP_ERR_ACT_FORWARD));
	rtl_ni_rmw(ni, RTL_FE_PP_PARSING_ERR_FWD_1,
		   RTL_FE_PP_ERR_FWD1_INNER_L3_LEN |
		   RTL_FE_PP_ERR_FWD1_L2TP_HDR |
		   RTL_FE_PP_ERR_FWD1_RDP_VER,
		   FIELD_PREP(RTL_FE_PP_ERR_FWD1_INNER_L3_LEN,
			      RTL_FE_PP_ERR_ACT_FORWARD) |
		   FIELD_PREP(RTL_FE_PP_ERR_FWD1_L2TP_HDR,
			      RTL_FE_PP_ERR_ACT_FORWARD) |
		   FIELD_PREP(RTL_FE_PP_ERR_FWD1_RDP_VER,
			      RTL_FE_PP_ERR_ACT_FORWARD));
}

#define QM_EQ_PROFILE_CPU(c)		RTL_QM_EQ_PROFILE(RTL_NI_QM_EQ + (c))
#define QM_DQ_EQ_PRIVATE		1
#define QM_DQ_EQ_SHARED			2
#define QM_DQ_BID_BASE			512
#define QM_LAN_DQ_PORT(p)		(8 + (p))
#define QM_LAN_DQ_EQ_PROFILE		0
#define QM_LAN_DQ_CREDIT_PROFILE	2
#define QM_LAN_DQ_VOQ_PROFILE		5
#define QM_LAN_DQ_EQ_PRIVATE		0
#define QM_LAN_DQ_EQ_SHARED		8
#define QM_LAN_DQ_SRAM_BASE		0x80000000U
#define QM_LAN_DQ_SRAM_BUFS		244U
#define QM_LAN_DQ_SRAM_BID_BASE		4352U
#define QM_LAN_DQ_DDR_BUFS		10540U
#define QM_LAN_DQ_DDR_BID_BASE		5844U
#define QM_LAN_DQ_DDR_BUFS_WIFI		9292U
#define QM_LAN_DQ_DDR_BID_BASE_WIFI	7092U
#define QM_WIFI_CREDIT_PROFILE		1U
#define QM_EQ_CFG2_HEAD_DEFAULT		FIELD_PREP(RTL_QM_EQ_CFG2_REFILL_THS, 0xff)
#define QM_EQ_CFG2_BUFSZ_512		3U
#define QM_EQ_CFG2_BUFSZ_2048		5U
#define QM_EQ_CFG3_NONCPU		FIELD_PREP(RTL_QM_EQ_CFG3_CACHE, 1)
#define QM_VOQ_WEIGHT_LAN_DQ		(FIELD_PREP(RTL_TE_CB_VOQ_D1_PRVT, 25) | \
					 FIELD_PREP(RTL_TE_CB_VOQ_D1_GRPHTH, 0x3fff) | \
					 FIELD_PREP(RTL_TE_CB_VOQ_D1_GRPLTH, 0x3ff))
#define QM_VOQ_THRSH_FLAGS_LAN_DQ	FIELD_PREP(RTL_TE_CB_VOQ_D0_GRPLTH, 0xf)
#define QM_CPU_BURST_UNLIMITED		(FIELD_PREP(RTL_TE_CB_PORT_GRPHTH, 0x3fff) | \
					 FIELD_PREP(RTL_TE_CB_PORT_GRPLTH, 0x3fff))
#define QM_WAN_PORT_FIRST		16
#define QM_WAN_PORT_LAST		32
#define QM_CPU_PORT			16
#define QM_OAM_LDPID			15
#define QM_OAM_PDPID			12
#define QM_FE_WAN_LDPID			24
#define QM_FE_WAN_PDPID			12
#define QM_FE_LAN_LDPID			25
#define QM_FE_LAN_PDPID			13
#define QM_FE_MC_LDPID			0x1b
#define QM_FE_MC_PDPID			11
#define QM_RESET_BIT			BIT(5)
#define QM_CMD_EQ			GENMASK(3, 0)
#define QM_CMD_VALID			(BIT(4) | BIT(6))
#define QM_CMD_L4_CSUM_ERR		BIT(5)
#define QM_CMD_ADDR			GENMASK(31, 7)
#define QM_HDR_EXT			BIT(31)
#define QM_HDR_POL			GENMASK(26, 18)
#define QM_HDR_LEN			GENMASK(28, 15)
#define QM_HDR_SOURCE			GENMASK(14, 9)
#define QM_SOURCE_PON			7
#define QM_SOURCE_PON_LLID		32
#define QM_EQ_CFG_DESC			(FIELD_PREP(RTL_QM_EQ_CFG3_CACHE_EOS, 6) | \
					 RTL_QM_EQ_CFG3_ACD_CMD | \
					 FIELD_PREP(RTL_QM_EQ_CFG3_DOMAIN, 2) | \
					 FIELD_PREP(RTL_QM_EQ_CFG3_CACHE, 6))
#define QM_ATTRIBUTE_CPU		(FIELD_PREP(RTL_QM_AXI_ATTRIB_TOP_BIT, 2) | \
					 RTL_QM_AXI_ATTRIB_ACE_CMD | \
					 FIELD_PREP(RTL_QM_AXI_ATTRIB_DOMAIN, 2) | \
					 FIELD_PREP(RTL_QM_AXI_ATTRIB_CACHE, 6))
#define QM_ATTRIBUTE_PE_NONACE		FIELD_PREP(RTL_QM_AXI_ATTRIB_CACHE, 1)
#define QM_ATTRIBUTE_CPU_ENTRY		48
#define QM_PE_RX_CORES			2U
#define QM_PE_RX_CPU_BASE		4U
#define QM_PE_RX_LDPID_BASE		20U	/* 0x14 = PE0, 0x15 = PE1 */
#define QM_PE_RX_EQ_PROF_BASE		2U	/* Profile 2 = PE0, 3 = PE1 */
#define QM_PE_RX_EQ_BUFS		256U
#define QM_PE_RX_TOTAL_BUFS		(2U * QM_PE_RX_EQ_BUFS)
#define QM_PE_RX_POOL_BYTES		(QM_PE_RX_TOTAL_BUFS * RTL_NI_QM_BUF_SIZE)
#define QM_PE_RX_RING_BYTES		1024U
#define QM_PE_RX_RING_MASK		(QM_PE_RX_RING_BYTES - 1U)
#define QM_PE_RX_HEADROOM		32U	/* 2 x 16B: room for 16B DMA_LSO hdr */

static DEFINE_MUTEX(rtl_ni_pe_qm_lock);
static struct rtl9617c_ni *g_rtl_ni_qm;

static const struct rtl_ni_rxq_cfg rtl_ni_pe_rx_cfgs[QM_PE_RX_CORES] = {
	{ .eq0 = 3,  .eq1 = 13, .bid_base = 3072 },
	{ .eq0 = 14, .eq1 = 15, .bid_base = 3584 },
};

struct rtl_ni_wifi_rx_cfg {
	u8 cpu;
	u8 eq;
	u8 eq_prof;
	u8 voq_prof;
	u16 bid_base;
	u16 eq_bufs;
};

static const struct rtl_ni_wifi_rx_cfg rtl_ni_wifi_rx_cfgs[RTL_NI_WIFI_RADIOS] = {
	{ .cpu = 4, .eq = 3,  .eq_prof = 2, .voq_prof = 1, .bid_base = 4596, .eq_bufs = RTL_NI_WIFI_EQ_5G_BUFS },
	{ .cpu = 5, .eq = 14, .eq_prof = 3, .voq_prof = 2, .bid_base = 3072, .eq_bufs = RTL_NI_WIFI_EQ_2G_BUFS },
};
#define QM_ES_CTRL_RUN(cpu_mask)	(RTL_QM_ES_TX_EN | \
					 FIELD_PREP(RTL_QM_ES_CPUEPP_TIMER_MAX, 1) | \
					 FIELD_PREP(RTL_QM_ES_INCCFG_ERR, 6) | \
					 FIELD_PREP(RTL_QM_ES_INCCFG_PKT, 2) | \
					 FIELD_PREP(RTL_QM_ES_NI_EN, 0xff) | \
					 FIELD_PREP(RTL_QM_ES_CPU_EN, (cpu_mask)))
#define L2TE_CB_FREECNT_INIT		(RTL_L2TE_CB_FREECNT_CNT1_MSB | \
					 FIELD_PREP(RTL_L2TE_CB_FREECNT_CNT1, 0xe30) | \
					 RTL_L2TE_CB_FREECNT_CNT0_MSB)
#define L2TE_CB_FREECNT_ENTRIES		16
#define QM_RING_ADDR_MASK		(RTL_NI_QM_RING_SIZE - 1)

static int rtl_ni_qm_table_write(struct rtl9617c_ni *ni, unsigned int reg,
				 u32 index)
{
	return rtl_ne_table_write(ni->regs, reg, index);
}

static int rtl_ni_qm_port_map(struct rtl9617c_ni *ni, u32 index, u32 val)
{
	rtl_ni_write(ni, RTL_L2FE_ARB_PDPID_MAP_TBL_DATA,
		     FIELD_PREP(RTL_L2FE_ARB_PDPID_MAP_PDPID, val));
	return rtl_ni_qm_table_write(ni, RTL_L2FE_ARB_PDPID_MAP_TBL_ACCESS,
				     index);
}

static int rtl_ni_qm_attribute(struct rtl9617c_ni *ni, unsigned int entry,
			       u32 val)
{
	rtl_ni_write(ni, RTL_QM_AXI_ATTRIB_DATA0 - 4, 0);
	rtl_ni_write(ni, RTL_QM_AXI_ATTRIB_DATA0, val);
	return rtl_ni_qm_table_write(ni, RTL_QM_AXI_ATTRIB_ACCESS, entry);
}

static void rtl_ni_qm_eq_cfg(struct rtl9617c_ni *ni, unsigned int eq,
			     u32 cfg0, u32 cfg1, u32 cfg2, u32 cfg3, u32 cfg4);
static int rtl_ni_qm_push(struct rtl9617c_ni *ni, unsigned int cpu, u32 addr,
			  unsigned int eq);

static int rtl_ni_qm_pe_rx_program_locked(struct rtl9617c_ni *ni,
					  unsigned int core)
{
	static const u32 cpu_flags[] = {
		0,
		RTL_L2FE_ARB_PDPID_MAP_MY_MAC,
		RTL_L2FE_ARB_PDPID_MAP_POL,
		RTL_L2FE_ARB_PDPID_MAP_POL | RTL_L2FE_ARB_PDPID_MAP_MY_MAC,
	};
	struct rtl_ni_pe_rx *prx = &ni->qm.pe_rx[core];
	const struct rtl_ni_rxq_cfg *cfg = &rtl_ni_pe_rx_cfgs[core];
	unsigned int cpu = QM_PE_RX_CPU_BASE + core;
	unsigned int ldpid = QM_PE_RX_LDPID_BASE + core;
	unsigned int eq_prof = QM_PE_RX_EQ_PROF_BASE + core;
	unsigned int i, voq, eqs[2] = { cfg->eq0, cfg->eq1 };
	u32 base_dma = lower_32_bits(prx->pool_dma);
	u32 epp_dma = lower_32_bits(prx->epp_dma);
	int ret;

	if (!prx->active)
		return 0;

	/* 1. Program PE EQ pools with non-ACE attributes (PE ATU does not snoop DSU). */
	for (i = 0; i < 2; i++) {
		u16 bid_start = cfg->bid_base + i * QM_PE_RX_EQ_BUFS;

		rtl_ni_qm_eq_cfg(ni, eqs[i], RTL_QM_EQ_CFG0_EN,
				 FIELD_PREP(RTL_QM_EQ_CFG1_TOTAL_BUFS,
					    QM_PE_RX_EQ_BUFS) |
				 FIELD_PREP(RTL_QM_EQ_CFG1_BID_START, bid_start),
				 FIELD_PREP(RTL_QM_EQ_CFG2_BUFSZ,
					    QM_EQ_CFG2_BUFSZ_2048) |
				 RTL_QM_EQ_CFG2_CPU_EQ |
				 FIELD_PREP(RTL_QM_EQ_CFG2_REFILL_THS, 24),
				 QM_ATTRIBUTE_PE_NONACE, 0);
	}

	rtl_ni_write(ni, RTL_QM_EQ_PROFILE(eq_prof),
		     FIELD_PREP(RTL_QM_EQ_PROF_EQP0, cfg->eq0) |
		     FIELD_PREP(RTL_QM_EQ_PROF_EQP1, cfg->eq1));
	rtl_ni_write(ni, RTL_QM_DEST_PORT_EQ_CFG(cpu), eq_prof);
	rtl_ni_write(ni, RTL_QM_DEST_PORT_PKT_BUF_CFG(cpu),
		     FIELD_PREP(RTL_QM_PKT_BUF_HEAD_FIRST,
				QM_PE_RX_HEADROOM / 16) |
		     FIELD_PREP(RTL_QM_PKT_BUF_HEAD_REST,
				QM_PE_RX_HEADROOM / 16));

	/* Pulse ONLY PE's two EQ bits (never LOAD_ALL on live CPU0..3 pools). */
	rtl_ni_write(ni, RTL_QM_HDM_WRITE_PROTECT,
		     RTL_QM_HDM_WRITE_PROTECT_UNLOCK);
	wmb();
	rtl_ni_write(ni, RTL_QM_EQ_CFG_LOAD, BIT(cfg->eq0) | BIT(cfg->eq1));
	wmb();
	udelay(50);
	rtl_ni_write(ni, RTL_QM_EQ_CFG_LOAD, 0);
	rtl_ni_write(ni, RTL_QM_HDM_WRITE_PROTECT, 0);

	/* 2. Non-ACE AXI attribute for CPU port 4/5 (entries 52/53). */
	ret = rtl_ni_qm_attribute(ni, QM_ATTRIBUTE_CPU_ENTRY + cpu,
				  QM_ATTRIBUTE_PE_NONACE);
	if (ret)
		return ret;

	/* 3. EPP FIFO profile & 8 VoQ rings; keep ARM P7..4 IRQ masked (0). */
	rtl_ni_rmw(ni, RTL_QM_EPP64_P7_4_INT_EN,
		   RTL_QM_EPP64_P_INT_EN(core), 0);
	rtl_ni_rmw(ni, RTL_QM_CPU_EPP_FIFO_CFG_PROFILE(eq_prof),
		   RTL_QM_EPP_FIFO_CFG_MASK,
		   FIELD_PREP(RTL_QM_EPP_FIFO_SIZE, QM_PE_RX_RING_BYTES / 16) |
		   FIELD_PREP(RTL_QM_EPP_FIFO_TIMER_THS, 15) |
		   FIELD_PREP(RTL_QM_EPP_FIFO_HIGH_THS, 2));
	rtl_ni_write(ni, RTL_QM_CPU_EPP_CFG(cpu), 0);

	for (i = 0; i < RTL_NI_QM_VOQS; i++) {
		unsigned int voq_id = cpu * RTL_NI_QM_VOQS + i;
		u32 wr;

		rtl_ni_write(ni, RTL_QM_CPU_EPP_FIFO0_CFG(voq_id), eq_prof);
		rtl_ni_write(ni, RTL_QM_CPUEPP_FIFO_PADDR_START(voq_id),
			     epp_dma + i * QM_PE_RX_RING_BYTES);
		wr = rtl_ni_read(ni, RTL_QM_CPUEPP_FIFO_WRPTR(voq_id)) &
		     QM_PE_RX_RING_MASK;
		rtl_ni_write(ni, RTL_QM_CPUEPP_FIFO_RDPTR(voq_id), wr);
	}

	/* 4. Pre-fill 512 coherent 2 KiB buffers into PE's two EQ pools. */
	for (i = 0; i < QM_PE_RX_TOTAL_BUFS; i++) {
		unsigned int eq = (i < QM_PE_RX_EQ_BUFS) ? cfg->eq0 : cfg->eq1;

		ret = rtl_ni_qm_push(ni, cpu, base_dma + i * RTL_NI_QM_BUF_SIZE,
				     eq);
		if (ret)
			return ret;
	}

	/* 5. L2FE PDPID map + ELPB + L3TE CB credits + QM scheduler enable. */
	for (i = 0; i < ARRAY_SIZE(cpu_flags); i++) {
		ret = rtl_ni_qm_port_map(ni, ldpid | cpu_flags[i], 9);
		if (ret)
			return ret;
	}
	rtl_ni_write(ni, RTL_L2FE_PLC_ELPB_DATA0, RTL_L2FE_PLC_ELPB_STP_STATUS);
	rtl_ni_write(ni, RTL_L2FE_PLC_ELPB_DATA1, 0);
	ret = rtl_ni_qm_table_write(ni, RTL_L2FE_PLC_ELPB_ACCESS, ldpid);
	if (ret)
		return ret;

	rtl_ni_write(ni, RTL_TE_CB_PORT_FREECNT_DATA,
		     FIELD_PREP(RTL_TE_CB_FREECNT_CNT0, QM_PE_RX_EQ_BUFS) |
		     RTL_TE_CB_FREECNT_CNT0_MSB |
		     FIELD_PREP(RTL_TE_CB_FREECNT_CNT1, QM_PE_RX_EQ_BUFS) |
		     RTL_TE_CB_FREECNT_CNT1_MSB);
	ret = rtl_ni_qm_table_write(ni, RTL_TE_CB_PORT_FREECNT_ACCESS, cpu);
	if (ret)
		return ret;
	rtl_ni_rmw(ni, RTL_TE_CB_PORT_THRSH_SELECT0, 3U << (cpu * 2), 0);
	rtl_ni_write(ni, RTL_TE_CB_EQ_PROFILE_THRSH(eq_prof),
		     FIELD_PREP(RTL_TE_CB_EQ_TH0, 12) |
		     FIELD_PREP(RTL_TE_CB_EQ_TH1, 12));
	for (voq = cpu * RTL_NI_QM_VOQS;
	     voq < (cpu + 1) * RTL_NI_QM_VOQS; voq++) {
		rtl_ni_write(ni, RTL_TE_CB_VOQ_THRSH_SELECT_DATA, 0);
		ret = rtl_ni_qm_table_write(ni,
					    RTL_TE_CB_VOQ_THRSH_SELECT_ACCESS,
					    voq);
		if (ret)
			return ret;
	}

	rtl_ni_write(ni, RTL_QM_SCH_CFG(cpu), RTL_QM_SCH_VOQ_EN);
	rtl_ni_rmw(ni, RTL_QM_ES_CTRL, 0, BIT(cpu));

	dev_info(ni->dev,
		 "L3QM direct RX armed for PE%u (cpu=%u ldpid=0x%02x eq=%u/%u pool=%pad epp=%pad)\n",
		 core, cpu, ldpid, cfg->eq0, cfg->eq1, &prx->pool_dma,
		 &prx->epp_dma);
	return 0;
}

static void rtl_ni_qm_pe_rx_stop_locked(struct rtl9617c_ni *ni,
					unsigned int core)
{
	const struct rtl_ni_rxq_cfg *cfg = &rtl_ni_pe_rx_cfgs[core];
	unsigned int cpu = QM_PE_RX_CPU_BASE + core;

	rtl_ni_rmw(ni, RTL_QM_ES_CTRL, BIT(cpu), 0);
	rtl_ni_write(ni, RTL_QM_SCH_CFG(cpu), 0);
	rtl_ni_write(ni, RTL_QM_EQ_CFG0(cfg->eq0), 0);
	rtl_ni_write(ni, RTL_QM_EQ_CFG0(cfg->eq1), 0);
}

void rtl_ni_qm_register_ni(struct rtl9617c_ni *ni)
{
	mutex_lock(&rtl_ni_pe_qm_lock);
	g_rtl_ni_qm = ni;
	mutex_unlock(&rtl_ni_pe_qm_lock);
}

void rtl_ni_qm_unregister_ni(struct rtl9617c_ni *ni)
{
	mutex_lock(&rtl_ni_pe_qm_lock);
	if (g_rtl_ni_qm == ni)
		g_rtl_ni_qm = NULL;
	mutex_unlock(&rtl_ni_pe_qm_lock);
}

int rtl9617c_ni_pe_rx_setup(unsigned int core, dma_addr_t rx_pool_dma,
			    size_t rx_pool_size, dma_addr_t epp_ring_dma)
{
	struct rtl9617c_ni *ni;
	int ret = 0;

	if (core >= QM_PE_RX_CORES || rx_pool_size < QM_PE_RX_POOL_BYTES ||
	    upper_32_bits(rx_pool_dma + QM_PE_RX_POOL_BYTES - 1) ||
	    upper_32_bits(epp_ring_dma + QM_PE_RX_RING_BYTES * RTL_NI_QM_VOQS - 1) ||
	    (rx_pool_dma & ~QM_CMD_ADDR) || (epp_ring_dma & 0x7f))
		return -EINVAL;

	mutex_lock(&rtl_ni_pe_qm_lock);
	ni = g_rtl_ni_qm;
	if (!ni) {
		mutex_unlock(&rtl_ni_pe_qm_lock);
		return -ENODEV;
	}
	mutex_lock(&ni->lock);
	if (ni->wifi_radio[core].active || ni->wifi_radio[core].pool_ready) {
		mutex_unlock(&ni->lock);
		mutex_unlock(&rtl_ni_pe_qm_lock);
		return -EBUSY;
	}
	ni->qm.pe_rx[core].pool_dma = rx_pool_dma;
	ni->qm.pe_rx[core].pool_size = rx_pool_size;
	ni->qm.pe_rx[core].epp_dma = epp_ring_dma;
	ni->qm.pe_rx[core].active = true;
	if (ni->qm.ready)
		ret = rtl_ni_qm_pe_rx_program_locked(ni, core);
	if (ret)
		ni->qm.pe_rx[core].active = false;
	mutex_unlock(&ni->lock);
	mutex_unlock(&rtl_ni_pe_qm_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(rtl9617c_ni_pe_rx_setup);

void rtl9617c_ni_pe_rx_teardown(unsigned int core)
{
	struct rtl9617c_ni *ni;

	if (core >= QM_PE_RX_CORES)
		return;

	mutex_lock(&rtl_ni_pe_qm_lock);
	ni = g_rtl_ni_qm;
	if (!ni) {
		mutex_unlock(&rtl_ni_pe_qm_lock);
		return;
	}
	mutex_lock(&ni->lock);
	if (ni->qm.pe_rx[core].active) {
		if (ni->qm.ready)
			rtl_ni_qm_pe_rx_stop_locked(ni, core);
		ni->qm.pe_rx[core].active = false;
	}
	mutex_unlock(&ni->lock);
	mutex_unlock(&rtl_ni_pe_qm_lock);
}
EXPORT_SYMBOL_GPL(rtl9617c_ni_pe_rx_teardown);

static unsigned int rtl_ni_qm_wifi_chunk_bytes(unsigned int eq_bufs,
					       unsigned int chunk)
{
	unsigned int start = chunk * RTL_NI_WIFI_EQ_CHUNK_BUFS;

	if (start >= eq_bufs)
		return 0;
	return min_t(unsigned int, RTL_NI_WIFI_EQ_CHUNK_BUFS,
		     eq_bufs - start) * RTL_NI_QM_BUF_SIZE;
}

static void rtl_ni_qm_wifi_radio_free_mem(struct rtl9617c_ni *ni,
					  struct rtl_ni_wifi_radio *radio)
{
	unsigned int c;

	if (radio->epp) {
		dma_free_coherent(ni->dev,
				  RTL_NI_QM_VOQS * RTL_NI_WIFI_EPP_BYTES,
				  radio->epp, radio->epp_dma);
		radio->epp = NULL;
		radio->epp_dma = 0;
	}
	for (c = 0; c < RTL_NI_WIFI_EQ_CHUNKS; c++) {
		size_t bytes = rtl_ni_qm_wifi_chunk_bytes(radio->eq_bufs, c);

		if (!radio->eq_chunk[c] || !bytes)
			continue;
		dma_free_coherent(ni->dev, bytes,
				  radio->eq_chunk[c], radio->eq_chunk_dma[c]);
		radio->eq_chunk[c] = NULL;
		radio->eq_chunk_dma[c] = 0;
	}
}

static unsigned int rtl_ni_qm_wifi_radio_count(struct rtl9617c_ni *ni)
{
	u32 radios;

	if (of_property_read_u32(ni->dev->of_node, "realtek,wifi-wfo-radios",
				 &radios))
		return 0;
	if (radios > RTL_NI_WIFI_RADIOS) {
		dev_warn(ni->dev,
			 "realtek,wifi-wfo-radios=%u exceeds %u, clamping\n",
			 radios, RTL_NI_WIFI_RADIOS);
		return RTL_NI_WIFI_RADIOS;
	}
	return radios;
}

static bool rtl_ni_qm_has_wifi_wfo(struct rtl9617c_ni *ni)
{
	return ni->qm.wifi_radios > 0;
}

static int rtl_ni_qm_wifi_radio_alloc_mem(struct rtl9617c_ni *ni,
					  unsigned int slot)
{
	const struct rtl_ni_wifi_rx_cfg *cfg;
	struct rtl_ni_wifi_radio *radio;
	unsigned int c;

	if (slot >= RTL_NI_WIFI_RADIOS)
		return -EINVAL;
	cfg = &rtl_ni_wifi_rx_cfgs[slot];
	radio = &ni->wifi_radio[slot];
	if (radio->epp)
		return 0;

	radio->eq_bufs = cfg->eq_bufs;
	for (c = 0; c < RTL_NI_WIFI_EQ_CHUNKS; c++) {
		size_t bytes = rtl_ni_qm_wifi_chunk_bytes(radio->eq_bufs, c);

		if (!bytes)
			break;
		radio->eq_chunk[c] = dma_alloc_coherent(ni->dev, bytes,
							&radio->eq_chunk_dma[c],
							GFP_KERNEL);
		if (!radio->eq_chunk[c] ||
		    upper_32_bits(radio->eq_chunk_dma[c] + bytes - 1) ||
		    (radio->eq_chunk_dma[c] & ~QM_CMD_ADDR)) {
			rtl_ni_qm_wifi_radio_free_mem(ni, radio);
			return -ENOMEM;
		}
	}
	radio->epp = dma_alloc_coherent(ni->dev,
					RTL_NI_QM_VOQS * RTL_NI_WIFI_EPP_BYTES,
					&radio->epp_dma, GFP_KERNEL);
	if (!radio->epp ||
	    upper_32_bits(radio->epp_dma +
			  RTL_NI_QM_VOQS * RTL_NI_WIFI_EPP_BYTES - 1) ||
	    (radio->epp_dma & 0x7f)) {
		rtl_ni_qm_wifi_radio_free_mem(ni, radio);
		return -ENOMEM;
	}
	memset(radio->epp, 0, RTL_NI_QM_VOQS * RTL_NI_WIFI_EPP_BYTES);

	radio->cpu = cfg->cpu;
	radio->eq = cfg->eq;
	radio->eq_profile = cfg->eq_prof;
	radio->voq_profile = cfg->voq_prof;
	radio->bid_base = cfg->bid_base;
	return 0;
}

static void rtl_ni_qm_wifi_radio_eq_setup(struct rtl9617c_ni *ni,
					  unsigned int slot)
{
	struct rtl_ni_wifi_radio *radio = &ni->wifi_radio[slot];
	unsigned int cpu = radio->cpu;
	unsigned int eq = radio->eq;
	unsigned int eq_prof = radio->eq_profile;
	unsigned int cfg = RTL_QM_EQ_CFG0(eq);

	if (!radio->epp)
		return;

	/* Program EQ before EQ_CFG_LOAD_ALL and RMU0_RX_EN (matching CPU0..3). */
	rtl_ni_write(ni, cfg, RTL_QM_EQ_CFG0_EN);
	rtl_ni_write(ni, cfg + 4,
		     FIELD_PREP(RTL_QM_EQ_CFG1_TOTAL_BUFS,
				radio->eq_bufs) |
		     FIELD_PREP(RTL_QM_EQ_CFG1_BID_START, radio->bid_base));
	rtl_ni_write(ni, cfg + 8,
		     FIELD_PREP(RTL_QM_EQ_CFG2_BUFSZ,
				QM_EQ_CFG2_BUFSZ_2048) |
		     RTL_QM_EQ_CFG2_CPU_EQ |
		     FIELD_PREP(RTL_QM_EQ_CFG2_REFILL_THS, 24));
	rtl_ni_write(ni, cfg + 12, QM_EQ_CFG_DESC);
	rtl_ni_write(ni, cfg + 16, 2);

	rtl_ni_write(ni, RTL_QM_EQ_PROFILE(eq_prof),
		     FIELD_PREP(RTL_QM_EQ_PROF_EQP0, eq) |
		     FIELD_PREP(RTL_QM_EQ_PROF_EQP1, 15));
	rtl_ni_write(ni, RTL_QM_DEST_PORT_EQ_CFG(cpu), eq_prof);
	rtl_ni_write(ni, RTL_QM_DEST_PORT_PKT_BUF_CFG(cpu),
		     RTL_QM_PACKET_LAYOUT);
}

static int rtl_ni_qm_wifi_radio_pool_init(struct rtl9617c_ni *ni,
					  unsigned int slot)
{
	struct rtl_ni_wifi_radio *radio = &ni->wifi_radio[slot];
	unsigned int cpu = radio->cpu;
	unsigned int ldpid = QM_CPU_PORT + cpu;
	unsigned int eq = radio->eq;
	unsigned int eq_prof = radio->eq_profile;
	unsigned int voq_prof = radio->voq_profile;
	unsigned int push_bufs = radio->eq_bufs - 4;
	unsigned int port_base = min_t(unsigned int, push_bufs,
				       RTL_NI_WIFI_EQ_2G_BUFS - 4);
	unsigned int i, voq;
	u32 epp_dma = lower_32_bits(radio->epp_dma);
	int ret;

	if (!radio->epp)
		return 0;

	/* EQ AXI attribute stays 0 (non-ACE); EPP uses CPU attribute (0x0a008060). */
	ret = rtl_ni_qm_attribute(ni, QM_ATTRIBUTE_CPU_ENTRY + cpu,
				  QM_ATTRIBUTE_CPU);
	if (ret)
		return ret;

	/* 32 KiB EPP FIFO profile & 8 VoQ rings; keep ARM P7..4 IRQ masked. */
	rtl_ni_rmw(ni, RTL_QM_EPP64_P7_4_INT_EN,
		   RTL_QM_EPP64_P_INT_EN(slot), 0);
	rtl_ni_rmw(ni, RTL_QM_CPU_EPP_FIFO_CFG_PROFILE(eq_prof),
		   RTL_QM_EPP_FIFO_CFG_MASK,
		   FIELD_PREP(RTL_QM_EPP_FIFO_SIZE,
			      RTL_NI_WIFI_EPP_BYTES / 16) |
		   FIELD_PREP(RTL_QM_EPP_FIFO_TIMER_THS, 15) |
		   FIELD_PREP(RTL_QM_EPP_FIFO_HIGH_THS, 2));
	rtl_ni_write(ni, RTL_QM_CPU_EPP_CFG(cpu), 0);

	memset(radio->epp, 0, RTL_NI_QM_VOQS * RTL_NI_WIFI_EPP_BYTES);
	for (i = 0; i < RTL_NI_QM_VOQS; i++) {
		unsigned int voq_id = cpu * RTL_NI_QM_VOQS + i;
		u32 wr;

		rtl_ni_write(ni, RTL_QM_CPU_EPP_FIFO0_CFG(voq_id), eq_prof);
		rtl_ni_write(ni, RTL_QM_CPUEPP_FIFO_PADDR_START(voq_id),
			     epp_dma + i * RTL_NI_WIFI_EPP_BYTES);
		wr = rtl_ni_read(ni, RTL_QM_CPUEPP_FIFO_WRPTR(voq_id)) &
		     (RTL_NI_WIFI_EPP_BYTES - 1);
		rtl_ni_write(ni, RTL_QM_CPUEPP_FIFO_RDPTR(voq_id), wr);
	}

	/* Pre-fill 2 KiB buffers before RMU0_RX_EN via CPU0 push port. */
	for (i = 0; i < push_bufs; i++) {
		unsigned int chunk = i / RTL_NI_WIFI_EQ_CHUNK_BUFS;
		unsigned int off = (i % RTL_NI_WIFI_EQ_CHUNK_BUFS) *
				   RTL_NI_QM_BUF_SIZE;
		u32 addr = lower_32_bits(radio->eq_chunk_dma[chunk]) + off;

		ret = rtl_ni_qm_push(ni, 0, addr, eq);
		if (ret)
			return ret;
	}

	/* L2FE PDPID map + ELPB + L3TE CB credits (keep ES/SCH disabled until attach). */
	for (i = 0; i < 8; i++) {
		ret = rtl_ni_qm_port_map(ni, (i * 64) | ldpid, 9);
		if (ret)
			return ret;
	}
	rtl_ni_write(ni, RTL_L2FE_PLC_ELPB_DATA0, RTL_L2FE_PLC_ELPB_STP_STATUS);
	rtl_ni_write(ni, RTL_L2FE_PLC_ELPB_DATA1, 0);
	ret = rtl_ni_qm_table_write(ni, RTL_L2FE_PLC_ELPB_ACCESS, ldpid);
	if (ret)
		return ret;

	rtl_ni_write(ni, RTL_TE_CB_PORT_THRSH_PROFILE(QM_WIFI_CREDIT_PROFILE),
		     FIELD_PREP(RTL_TE_CB_PORT_HTH, port_base / 8) |
		     FIELD_PREP(RTL_TE_CB_PORT_LTH, port_base / 64));
	rtl_ni_write(ni,
		     RTL_TE_CB_PORT_GRPTHRSH_PROFILE(QM_WIFI_CREDIT_PROFILE),
		     QM_CPU_BURST_UNLIMITED);
	rtl_ni_write(ni, RTL_TE_CB_VOQ_THRSH_PROFILE_DATA2, 0);
	rtl_ni_write(ni, RTL_TE_CB_VOQ_THRSH_PROFILE_DATA1,
		     FIELD_PREP(RTL_TE_CB_VOQ_D1_PRVT, 12));
	rtl_ni_write(ni, RTL_TE_CB_VOQ_THRSH_PROFILE_DATA0,
		     FIELD_PREP(RTL_TE_CB_VOQ_D0_HTH, push_bufs * 7 / 8) |
		     FIELD_PREP(RTL_TE_CB_VOQ_D0_LTH, push_bufs * 6 / 8));
	ret = rtl_ni_qm_table_write(ni, RTL_TE_CB_VOQ_THRSH_PROFILE_ACCESS,
				    voq_prof);
	if (ret)
		return ret;

	rtl_ni_write(ni, RTL_TE_CB_PORT_FREECNT_DATA,
		     FIELD_PREP(RTL_TE_CB_FREECNT_CNT0, push_bufs) |
		     RTL_TE_CB_FREECNT_CNT0_MSB |
		     RTL_TE_CB_FREECNT_CNT1_MSB);
	ret = rtl_ni_qm_table_write(ni, RTL_TE_CB_PORT_FREECNT_ACCESS, cpu);
	if (ret)
		return ret;
	rtl_ni_rmw(ni, RTL_TE_CB_PORT_THRSH_SELECT0, 3U << (cpu * 2),
		   QM_WIFI_CREDIT_PROFILE << (cpu * 2));
	rtl_ni_write(ni, RTL_TE_CB_EQ_PROFILE_THRSH(eq_prof),
		     FIELD_PREP(RTL_TE_CB_EQ_TH0, 12) |
		     FIELD_PREP(RTL_TE_CB_EQ_TH1, 12));
	for (voq = cpu * RTL_NI_QM_VOQS;
	     voq < (cpu + 1) * RTL_NI_QM_VOQS; voq++) {
		rtl_ni_write(ni, RTL_TE_CB_VOQ_THRSH_SELECT_DATA, voq_prof);
		ret = rtl_ni_qm_table_write(ni,
					    RTL_TE_CB_VOQ_THRSH_SELECT_ACCESS,
					    voq);
		if (ret)
			return ret;
	}

	rtl_ni_write(ni, RTL_QM_SCH_CFG(cpu), 0);
	radio->pool_ready = true;
	dev_info(ni->dev,
		 "L3QM WFO pool ready for radio%u (cpu=%u ldpid=0x%02x eq=%u bufs=%u bid=%u..%u epp=%pad mon=%08x/%08x pa_req=%lu)\n",
		 slot, cpu, ldpid, eq, radio->eq_bufs, radio->bid_base,
		 radio->bid_base + radio->eq_bufs - 1, &radio->epp_dma,
		 rtl_ni_read(ni, RTL_QM_MONITOR1_EQ(eq)),
		 rtl_ni_read(ni, RTL_QM_MONITOR1_EQ(eq) + 4),
		 rtl_ni_read(ni, RTL_QM_EQM_PA_REQ(eq)) & RTL_QM_EQM_PA_REQ_CNT);
	return 0;
}

static int rtl_ni_qm_wifi_radio_enable_locked(struct rtl9617c_ni *ni,
					      unsigned int slot)
{
	struct rtl_ni_wifi_radio *radio = &ni->wifi_radio[slot];
	unsigned int cpu = radio->cpu;
	unsigned int i;

	for (i = 0; i < RTL_NI_QM_VOQS; i++) {
		unsigned int voq_id = cpu * RTL_NI_QM_VOQS + i;
		u32 wr;

		wr = rtl_ni_read(ni, RTL_QM_CPUEPP_FIFO_WRPTR(voq_id)) &
		     (RTL_NI_WIFI_EPP_BYTES - 1);
		rtl_ni_write(ni, RTL_QM_CPUEPP_FIFO_RDPTR(voq_id), wr);
	}
	rtl_ni_write(ni, RTL_QM_SCH_CFG(cpu), RTL_QM_SCH_VOQ_EN);
	rtl_ni_rmw(ni, RTL_QM_ES_CTRL, 0, BIT(cpu));

	dev_info(ni->dev,
		 "L3QM WFO RX armed for radio%u (cpu=%u ldpid=0x%02x eq=%u bufs=%u bid=%u..%u epp=%pad)\n",
		 slot, cpu, QM_CPU_PORT + cpu, radio->eq, radio->eq_bufs,
		 radio->bid_base, radio->bid_base + radio->eq_bufs - 1,
		 &radio->epp_dma);
	return 0;
}

static int rtl_ni_qm_wifi_radio_program_locked(struct rtl9617c_ni *ni,
					       unsigned int slot)
{
	struct rtl_ni_wifi_radio *radio = &ni->wifi_radio[slot];

	if (radio->pool_ready)
		return rtl_ni_qm_wifi_radio_enable_locked(ni, slot);

	{
	unsigned int cpu = radio->cpu;
	unsigned int ldpid = QM_CPU_PORT + cpu;
	unsigned int eq = radio->eq;
	unsigned int eq_prof = radio->eq_profile;
	unsigned int voq_prof = radio->voq_profile;
	unsigned int push_bufs = radio->eq_bufs - 4;
	unsigned int port_base = min_t(unsigned int, push_bufs,
				       RTL_NI_WIFI_EQ_2G_BUFS - 4);
	unsigned int i, voq;
	u32 epp_dma = lower_32_bits(radio->epp_dma);
	int ret;

	/* 1. Program single non-ACE EQ pool for this WFO radio. */
	rtl_ni_qm_eq_cfg(ni, eq, RTL_QM_EQ_CFG0_EN,
			 FIELD_PREP(RTL_QM_EQ_CFG1_TOTAL_BUFS,
				    radio->eq_bufs) |
			 FIELD_PREP(RTL_QM_EQ_CFG1_BID_START, radio->bid_base),
			 FIELD_PREP(RTL_QM_EQ_CFG2_BUFSZ,
				    QM_EQ_CFG2_BUFSZ_2048) |
			 RTL_QM_EQ_CFG2_CPU_EQ |
			 FIELD_PREP(RTL_QM_EQ_CFG2_REFILL_THS, 24),
			 QM_EQ_CFG_DESC, 2);

	rtl_ni_write(ni, RTL_QM_EQ_PROFILE(eq_prof),
		     FIELD_PREP(RTL_QM_EQ_PROF_EQP0, eq) |
		     FIELD_PREP(RTL_QM_EQ_PROF_EQP1, 15));
	rtl_ni_write(ni, RTL_QM_DEST_PORT_EQ_CFG(cpu), eq_prof);
	rtl_ni_write(ni, RTL_QM_DEST_PORT_PKT_BUF_CFG(cpu),
		     RTL_QM_PACKET_LAYOUT);

	/* Pulse ONLY this radio's EQ bit (never LOAD_ALL on live CPU0..3). */
	rtl_ni_write(ni, RTL_QM_HDM_WRITE_PROTECT,
		     RTL_QM_HDM_WRITE_PROTECT_UNLOCK);
	wmb();
	rtl_ni_write(ni, RTL_QM_EQ_CFG_LOAD, BIT(eq));
	wmb();
	udelay(50);
	rtl_ni_write(ni, RTL_QM_EQ_CFG_LOAD, 0);
	rtl_ni_write(ni, RTL_QM_HDM_WRITE_PROTECT, 0);

	/* 2. AXI attributes for EQ (non-ACE) and CPU port 4/5 EPP writes. */
	ret = rtl_ni_qm_attribute(ni, eq, 0);
	if (ret)
		return ret;
	ret = rtl_ni_qm_attribute(ni, QM_ATTRIBUTE_CPU_ENTRY + cpu,
				  QM_ATTRIBUTE_CPU);
	if (ret)
		return ret;

	/* 3. 32 KiB EPP FIFO profile & 8 VoQ rings; keep ARM P7..4 IRQ masked. */
	rtl_ni_rmw(ni, RTL_QM_EPP64_P7_4_INT_EN,
		   RTL_QM_EPP64_P_INT_EN(slot), 0);
	rtl_ni_rmw(ni, RTL_QM_CPU_EPP_FIFO_CFG_PROFILE(eq_prof),
		   RTL_QM_EPP_FIFO_CFG_MASK,
		   FIELD_PREP(RTL_QM_EPP_FIFO_SIZE,
			      RTL_NI_WIFI_EPP_BYTES / 16) |
		   FIELD_PREP(RTL_QM_EPP_FIFO_TIMER_THS, 15) |
		   FIELD_PREP(RTL_QM_EPP_FIFO_HIGH_THS, 2));
	rtl_ni_write(ni, RTL_QM_CPU_EPP_CFG(cpu), 0);

	for (i = 0; i < RTL_NI_QM_VOQS; i++) {
		unsigned int voq_id = cpu * RTL_NI_QM_VOQS + i;
		u32 wr;

		rtl_ni_write(ni, RTL_QM_CPU_EPP_FIFO0_CFG(voq_id), eq_prof);
		rtl_ni_write(ni, RTL_QM_CPUEPP_FIFO_PADDR_START(voq_id),
			     epp_dma + i * RTL_NI_WIFI_EPP_BYTES);
		wr = rtl_ni_read(ni, RTL_QM_CPUEPP_FIFO_WRPTR(voq_id)) &
		     (RTL_NI_WIFI_EPP_BYTES - 1);
		rtl_ni_write(ni, RTL_QM_CPUEPP_FIFO_RDPTR(voq_id), wr);
	}

	/* 4. Pre-fill 2 KiB buffers into this radio's EQ pool. */
	for (i = 0; i < push_bufs; i++) {
		unsigned int chunk = i / RTL_NI_WIFI_EQ_CHUNK_BUFS;
		unsigned int off = (i % RTL_NI_WIFI_EQ_CHUNK_BUFS) *
				   RTL_NI_QM_BUF_SIZE;
		u32 addr = lower_32_bits(radio->eq_chunk_dma[chunk]) + off;

		ret = rtl_ni_qm_push(ni, 0, addr, eq);
		if (ret)
			return ret;
	}

	/* 5. L2FE PDPID map + ELPB + L3TE CB credits + QM scheduler enable. */
	for (i = 0; i < 8; i++) {
		ret = rtl_ni_qm_port_map(ni, (i * 64) | ldpid, 9);
		if (ret)
			return ret;
	}
	rtl_ni_write(ni, RTL_L2FE_PLC_ELPB_DATA0, RTL_L2FE_PLC_ELPB_STP_STATUS);
	rtl_ni_write(ni, RTL_L2FE_PLC_ELPB_DATA1, 0);
	ret = rtl_ni_qm_table_write(ni, RTL_L2FE_PLC_ELPB_ACCESS, ldpid);
	if (ret)
		return ret;

	rtl_ni_write(ni, RTL_TE_CB_PORT_THRSH_PROFILE(QM_WIFI_CREDIT_PROFILE),
		     FIELD_PREP(RTL_TE_CB_PORT_HTH, port_base / 8) |
		     FIELD_PREP(RTL_TE_CB_PORT_LTH, port_base / 64));
	rtl_ni_write(ni,
		     RTL_TE_CB_PORT_GRPTHRSH_PROFILE(QM_WIFI_CREDIT_PROFILE),
		     QM_CPU_BURST_UNLIMITED);
	rtl_ni_write(ni, RTL_TE_CB_VOQ_THRSH_PROFILE_DATA2, 0);
	rtl_ni_write(ni, RTL_TE_CB_VOQ_THRSH_PROFILE_DATA1,
		     FIELD_PREP(RTL_TE_CB_VOQ_D1_PRVT, 12));
	rtl_ni_write(ni, RTL_TE_CB_VOQ_THRSH_PROFILE_DATA0,
		     FIELD_PREP(RTL_TE_CB_VOQ_D0_HTH, push_bufs * 7 / 8) |
		     FIELD_PREP(RTL_TE_CB_VOQ_D0_LTH, push_bufs * 6 / 8));
	ret = rtl_ni_qm_table_write(ni, RTL_TE_CB_VOQ_THRSH_PROFILE_ACCESS,
				    voq_prof);
	if (ret)
		return ret;

	rtl_ni_write(ni, RTL_TE_CB_PORT_FREECNT_DATA,
		     FIELD_PREP(RTL_TE_CB_FREECNT_CNT0, push_bufs) |
		     RTL_TE_CB_FREECNT_CNT0_MSB |
		     RTL_TE_CB_FREECNT_CNT1_MSB);
	ret = rtl_ni_qm_table_write(ni, RTL_TE_CB_PORT_FREECNT_ACCESS, cpu);
	if (ret)
		return ret;
	rtl_ni_rmw(ni, RTL_TE_CB_PORT_THRSH_SELECT0, 3U << (cpu * 2),
		   QM_WIFI_CREDIT_PROFILE << (cpu * 2));
	rtl_ni_write(ni, RTL_TE_CB_EQ_PROFILE_THRSH(eq_prof),
		     FIELD_PREP(RTL_TE_CB_EQ_TH0, 12) |
		     FIELD_PREP(RTL_TE_CB_EQ_TH1, 12));
	for (voq = cpu * RTL_NI_QM_VOQS;
	     voq < (cpu + 1) * RTL_NI_QM_VOQS; voq++) {
		rtl_ni_write(ni, RTL_TE_CB_VOQ_THRSH_SELECT_DATA, voq_prof);
		ret = rtl_ni_qm_table_write(ni,
					    RTL_TE_CB_VOQ_THRSH_SELECT_ACCESS,
					    voq);
		if (ret)
			return ret;
	}

	rtl_ni_write(ni, RTL_QM_SCH_CFG(cpu), RTL_QM_SCH_VOQ_EN);
	rtl_ni_rmw(ni, RTL_QM_ES_CTRL, 0, BIT(cpu));

	dev_info(ni->dev,
		 "L3QM WFO RX armed for radio%u (cpu=%u ldpid=0x%02x eq=%u bufs=%u bid=%u..%u epp=%pad)\n",
		 slot, cpu, ldpid, eq, radio->eq_bufs, radio->bid_base,
		 radio->bid_base + radio->eq_bufs - 1, &radio->epp_dma);
	return 0;
	}
}

static void rtl_ni_qm_wifi_radio_stop_locked(struct rtl9617c_ni *ni,
					     unsigned int slot)
{
	struct rtl_ni_wifi_radio *radio = &ni->wifi_radio[slot];

	rtl_ni_rmw(ni, RTL_QM_ES_CTRL, BIT(radio->cpu), 0);
	rtl_ni_write(ni, RTL_QM_SCH_CFG(radio->cpu), 0);
	if (!radio->pool_ready)
		rtl_ni_write(ni, RTL_QM_EQ_CFG0(radio->eq), 0);
	rtl_ni_read(ni, RTL_QM_ES_CTRL);
	usleep_range(500, 1000);
}

int rtl_ni_qm_wifi_radio_attach(struct rtl9617c_ni *ni, unsigned int slot,
				struct rtl9617c_wifi_radio_info *info)
{
	struct rtl_ni_wifi_radio *radio = &ni->wifi_radio[slot];
	unsigned int cos;
	bool was_ready = radio->pool_ready;
	int ret;

	if (slot >= ni->qm.wifi_radios)
		return -ENODEV;
	if (ni->qm.pe_rx[slot].active)
		return -EBUSY;
	if (!ni->qm.ready)
		return -EAGAIN;

	if (!was_ready) {
		ret = rtl_ni_qm_wifi_radio_alloc_mem(ni, slot);
		if (ret)
			return ret;
	}

	ret = rtl_ni_qm_wifi_radio_program_locked(ni, slot);
	if (ret) {
		rtl_ni_qm_wifi_radio_stop_locked(ni, slot);
		if (!was_ready)
			rtl_ni_qm_wifi_radio_free_mem(ni, radio);
		return ret;
	}

	info->cpu = radio->cpu;
	info->eq = radio->eq;
	info->epp_prod_reg = RTL_QM_CPUEPP_FIFO_WRPTR(radio->cpu * 8);
	info->epp_cons_reg = RTL_QM_CPUEPP_FIFO_RDPTR(radio->cpu * 8);
	info->epp_base_reg = RTL_QM_CPUEPP_FIFO_PADDR_START(radio->cpu * 8);
	info->eq_push_reg = RTL_QM_CPU_PUSH_RDY_REG(radio->cpu);
	info->epp_shift = RTL_NI_WIFI_EPP_SHIFT;
	info->epp_base = rtl_ni_read(ni, info->epp_base_reg);
	for (cos = 0; cos < RTL_NI_QM_VOQS; cos++)
		info->epp_cursors[cos] =
			rtl_ni_read(ni,
				    RTL_QM_CPUEPP_FIFO_RDPTR(radio->cpu * 8 +
							     cos));
	info->epp_cursor = info->epp_cursors[0];
	return 0;
}

void rtl_ni_qm_wifi_radio_detach(struct rtl9617c_ni *ni, unsigned int slot)
{
	struct rtl_ni_wifi_radio *radio = &ni->wifi_radio[slot];

	if (ni->qm.ready)
		rtl_ni_qm_wifi_radio_stop_locked(ni, slot);
	if (!radio->pool_ready)
		rtl_ni_qm_wifi_radio_free_mem(ni, radio);
}

static int rtl_ni_qm_pon_map(struct rtl9617c_ni *ni)
{
	unsigned int port, flags;
	int ret;

	for (flags = 0; flags < 256; flags += 64)
		for (port = 32; port < 64; port++) {
			ret = rtl_ni_qm_port_map(ni, flags | port, 8);
			if (ret)
				return ret;
		}
	return 0;
}

static int rtl_ni_qm_static_port_maps(struct rtl9617c_ni *ni)
{
	static const struct {
		u32 ldpid;
		u32 pdpid;
	} maps[] = {
		{ QM_OAM_LDPID, QM_OAM_PDPID },
		{ QM_FE_WAN_LDPID, QM_FE_WAN_PDPID },
		{ QM_FE_LAN_LDPID, QM_FE_LAN_PDPID },
		{ QM_FE_MC_LDPID, QM_FE_MC_PDPID },
	};
	unsigned int i, flags;
	int ret;

	for (i = 0; i < ARRAY_SIZE(maps); i++) {
		for (flags = 0; flags < 256; flags += 64) {
			ret = rtl_ni_qm_port_map(ni, flags | maps[i].ldpid,
						 maps[i].pdpid);
			if (ret)
				return ret;
		}
	}
	return 0;
}

static int rtl_ni_qm_push(struct rtl9617c_ni *ni, unsigned int cpu, u32 addr,
			  unsigned int eq)
{
	u32 status;
	int ret;

	ret = regmap_read_poll_timeout_atomic(ni->regs, RTL_QM_EQM_PA_REQ(eq),
					      status,
					      status & RTL_QM_EQM_PA_REQ_CNT,
					      1, 10000);
	if (ret)
		return ret;
	ret = regmap_read_poll_timeout_atomic(ni->regs,
					      RTL_QM_CPU_PUSH_RDY_REG(cpu),
					      status,
					      status & RTL_QM_CPU_PUSH_RDY,
					      1, 10000);
	if (ret)
		return ret;
	rtl_ni_write(ni, RTL_QM_CPU_PUSH_PADDR(cpu),
		     (addr & RTL_QM_CPU_PUSH_ADDR) |
		     FIELD_PREP(RTL_QM_CPU_PUSH_EQID, eq));
	return 0;
}

static void rtl_ni_qm_refill_add(struct rtl_ni_rxq *rxq, u32 cmd)
{
	struct rtl_ni_qm_refill *refill = &rxq->refill;
	unsigned int eq = FIELD_GET(QM_CMD_EQ, cmd) == rxq->eq1 ? 1 : 0;
	unsigned int tail;

	BUILD_BUG_ON(!is_power_of_2(RTL_NI_QM_EQ_BUFS));
	if (WARN_ON_ONCE(refill->count[eq] >= RTL_NI_QM_EQ_BUFS))
		return;
	tail = (refill->head[eq] + refill->count[eq]) & (RTL_NI_QM_EQ_BUFS - 1);
	refill->addr[eq][tail] = cmd & QM_CMD_ADDR;
	refill->count[eq]++;
	refill->pending++;
}

static void rtl_ni_qm_refill_drain(struct rtl_ni_rxq *rxq, unsigned int budget)
{
	struct rtl9617c_ni *ni = rxq->ni;
	struct rtl_ni_qm_refill *refill = &rxq->refill;
	unsigned int cpu = rxq->id;
	unsigned int slot;

	for (slot = 0; slot < RTL_NI_QM_EQS; slot++) {
		unsigned int cnt = refill->count[slot];
		unsigned int eq, pa_req, limit;

		if (!cnt)
			continue;
		eq = slot ? rxq->eq1 : rxq->eq0;
		pa_req = rtl_ni_io_read(ni, RTL_QM_EQM_PA_REQ(eq)) &
			 RTL_QM_EQM_PA_REQ_CNT;
		if (!pa_req)
			continue;
		limit = min3(cnt, pa_req, budget);
		while (limit--) {
			unsigned int tries = 16;

			while (!(rtl_ni_io_read(ni, RTL_QM_CPU_PUSH_RDY_REG(cpu)) &
				 RTL_QM_CPU_PUSH_RDY)) {
				if (!--tries)
					goto next_slot;
				cpu_relax();
			}
			rtl_ni_io_write(ni, RTL_QM_CPU_PUSH_PADDR(cpu),
					(refill->addr[slot][refill->head[slot]] &
					 RTL_QM_CPU_PUSH_ADDR) |
					FIELD_PREP(RTL_QM_CPU_PUSH_EQID, eq));
			refill->head[slot] = (refill->head[slot] + 1) &
					     (RTL_NI_QM_EQ_BUFS - 1);
			refill->count[slot]--;
			refill->pending--;
		}
next_slot:
		;
	}
}

static int rtl_ni_qm_cpu_ingress(struct rtl9617c_ni *ni)
{
	static const u32 key[] = { 0x00007ef0, 0, 0, 0, 0, 0x02800000, 0x0001fbc0,
				   0, 0, 0, 0, 0x0a000000, 0x00000a40 };
	static const u32 fib[] = {
		0,
		0,
		RTL_L2FE_CLE_FIB2_PERMIT_0 |
		RTL_L2FE_CLE_FIB2_PERMIT_VLD_0 |
		FIELD_PREP_CONST(RTL_L2FE_CLE_FIB2_STP_MODE_0, 3),
		FIELD_PREP_CONST(RTL_L2FE_CLE_FIB3_LDPID_0, QM_CPU_PORT) |
		RTL_L2FE_CLE_FIB3_DP_VLD_0,
		0,
	};
	static const u32 cpu_flags[] = {
		0,
		RTL_L2FE_ARB_PDPID_MAP_MY_MAC,
		RTL_L2FE_ARB_PDPID_MAP_POL,
		RTL_L2FE_ARB_PDPID_MAP_POL | RTL_L2FE_ARB_PDPID_MAP_MY_MAC,
	};
	unsigned int c, i;
	int ret;

	for (i = 0; i < ARRAY_SIZE(key); i++)
		rtl_ni_write(ni, RTL_L2FE_CLE_IGR_KEY_DATA(i), key[i]);
	ret = rtl_ni_qm_table_write(ni, RTL_L2FE_CLE_IGR_KEY_ACCESS, 0);
	if (ret)
		return ret;
	for (i = 0; i < ARRAY_SIZE(fib); i++)
		rtl_ni_write(ni, RTL_L2FE_CLE_IGR_FIB_DATA(i), fib[i]);
	ret = rtl_ni_qm_table_write(ni, RTL_L2FE_CLE_IGR_FIB_ACCESS, 0);
	if (ret)
		return ret;

	for (c = 0; c < ni->qm.num_rxq; c++) {
		unsigned int cpu_port = QM_CPU_PORT + c;

		for (i = 0; i < ARRAY_SIZE(cpu_flags); i++) {
			ret = rtl_ni_qm_port_map(ni, cpu_port | cpu_flags[i], 9);
			if (ret)
				return ret;
		}
		rtl_ni_write(ni, RTL_L2FE_PLC_ELPB_DATA0,
			     RTL_L2FE_PLC_ELPB_STP_STATUS);
		rtl_ni_write(ni, RTL_L2FE_PLC_ELPB_DATA1, 0);
		ret = rtl_ni_qm_table_write(ni, RTL_L2FE_PLC_ELPB_ACCESS,
					    cpu_port);
		if (ret)
			return ret;
	}

	rtl_ni_rmw(ni, RTL_NI_GLB_NIRX_L3FE_DEMUX_CFG1, GENMASK(15, 0), 0);
	rtl_ni_rmw(ni, RTL_NI_GLB_NIRX_L3FE_DPQ_DEMUX_CFG1, GENMASK(15, 0), 0);
	rtl_ni_rmw(ni, RTL_NI_GLB_NIRX_L3FE_DPQ_DEMUX_CFG0, GENMASK(13, 0), 0);
	rtl_ni_rmw(ni, RTL_L2FE_PLC_DPID_FWD_CTRL, 0,
		   RTL_L2FE_PLC_VID_FFF_FWD | RTL_L2FE_PLC_UNKVLAN_FWD);
	return 0;
}

static int rtl_ni_qm_ingress(struct rtl9617c_ni *ni, unsigned int port)
{
	static const u32 ilpb[] = {
		RTL_L2FE_ILPB_D0_8021P_MARK |
		FIELD_PREP_CONST(RTL_L2FE_ILPB_D0_INNER_1P_SEL, 2) |
		FIELD_PREP_CONST(RTL_L2FE_ILPB_D0_DSCP_SEL, 2) |
		FIELD_PREP_CONST(RTL_L2FE_ILPB_D0_COS_SEL, 2) |
		FIELD_PREP_CONST(RTL_L2FE_ILPB_D0_COS_CTRL, 7),
		RTL_L2FE_ILPB_D1_STA_MOVE_EN |
		RTL_L2FE_ILPB_D1_SA_MOVE_DIS_FWD |
		FIELD_PREP_CONST(RTL_L2FE_ILPB_D1_SPCL_PKT_IDX, 1) |
		RTL_L2FE_ILPB_D1_CLS_EN |
		FIELD_PREP_CONST(RTL_L2FE_ILPB_D1_CLS_LEN, 6) |
		FIELD_PREP_CONST(RTL_L2FE_ILPB_D1_FLOWID_SEL, 7) |
		FIELD_PREP_CONST(RTL_L2FE_ILPB_D1_TOP_1P_SEL, 2) |
		RTL_L2FE_ILPB_D1_CHG_1P_POP |
		FIELD_PREP_CONST(RTL_L2FE_ILPB_D1_1P_MARK_CTRL, 3),
		FIELD_PREP_CONST(RTL_L2FE_ILPB_D2_INR_VID_SEL, 3) |
		FIELD_PREP_CONST(RTL_L2FE_ILPB_D2_S_TPID_MATCH, 2) |
		FIELD_PREP_CONST(RTL_L2FE_ILPB_D2_C_TPID_MATCH, 8) |
		RTL_L2FE_ILPB_D2_TOP_S_TPID_EN |
		RTL_L2FE_ILPB_D2_TOP_C_TPID_EN |
		RTL_L2FE_ILPB_D2_INR_C_TPID_EN |
		FIELD_PREP_CONST(RTL_L2FE_ILPB_D2_OT_TPID_MATCH, 8) |
		FIELD_PREP_CONST(RTL_L2FE_ILPB_D2_STP_MODE, 3),
		RTL_L2FE_ILPB_D3_SA_MISS_FWD |
		FIELD_PREP_CONST(RTL_L2FE_ILPB_D3_UNKWN_POL_IDX, 1) |
		FIELD_PREP_CONST(RTL_L2FE_ILPB_D3_VLAN_CMD_SEL, 3),
		RTL_L2FE_ILPB_D4_UNKWN_POL_MODE,
	};
	unsigned int i;
	int ret;

	if (port >= RTL_NI_GE_PORTS)
		port = RTL_NI_PORT_P6;

	for (i = 0; i < 256; i += 64) {
		ret = rtl_ni_qm_port_map(ni, i | port, i & 64 ? 8 : port);
		if (ret)
			return ret;
	}

	rtl_ni_write(ni, RTL_L2FE_PP_IPPB_DATA,
		     FIELD_PREP(RTL_L2FE_PP_IPPB_LSPID, port));
	ret = rtl_ni_qm_table_write(ni, RTL_L2FE_PP_IPPB_ACCESS, port);
	if (ret)
		return ret;
	for (i = 0; i < ARRAY_SIZE(ilpb); i++)
		rtl_ni_write(ni, RTL_L2FE_PP_ILPB_DATA(i), ilpb[i]);
	ret = rtl_ni_qm_table_write(ni, RTL_L2FE_PP_ILPB_ACCESS, port);
	if (ret)
		return ret;

	rtl_ni_write(ni, RTL_L2FE_PONCLE_KEY_DATA0,
		     ~FIELD_PREP(RTL_L2FE_PONCLE_KEY0_LSPID, port));
	rtl_ni_write(ni, RTL_L2FE_PONCLE_KEY_DATA1, ~0U);
	rtl_ni_write(ni, RTL_L2FE_PONCLE_KEY_DATA2, ~0U);
	ret = rtl_ni_qm_table_write(ni, RTL_L2FE_PONCLE_KEY_ACCESS, port);
	if (ret)
		return ret;
	rtl_ni_write(ni, RTL_L2FE_PONCLE_KEY_DATA0,
		     (u32)~RTL_L2FE_PONCLE_KEY0_LSPID |
		     FIELD_PREP(RTL_L2FE_PONCLE_KEY0_LSPID, port));
	rtl_ni_write(ni, RTL_L2FE_PONCLE_KEY_DATA1, ~0U);
	rtl_ni_write(ni, RTL_L2FE_PONCLE_KEY_DATA2, ~0U);
	ret = rtl_ni_qm_table_write(ni, RTL_L2FE_PONCLE_KEY_ACCESS,
				    RTL_L2FE_PONCLE_KEY_TCAM_MASK | port);
	if (ret)
		return ret;
	rtl_ni_write(ni, RTL_L2FE_PONCLE_FIB_DATA0, 0);
	rtl_ni_write(ni, RTL_L2FE_PONCLE_FIB_DATA1,
		     FIELD_PREP(RTL_L2FE_PONCLE_FIB1_FWD_ACT, 3) |
		     FIELD_PREP(RTL_L2FE_PONCLE_FIB1_FWD_ID, QM_CPU_PORT));
	rtl_ni_write(ni, RTL_L2FE_PONCLE_FIB_DATA2,
		     RTL_L2FE_PONCLE_FIB2_COS_ACT);
	return rtl_ni_qm_table_write(ni, RTL_L2FE_PONCLE_FIB_ACCESS, port);
}

/**
 * rtl_ni_qm_eq_cfg - Program an empty queue pool with descriptors latched first.
 * @ni: Network interface state.
 * @eq: Empty queue index (0..15).
 * @cfg0: Word 0 (base address and enable bit), written after cfg1..cfg4.
 * @cfg1: Word 1 ((buf_count << 16) | bid_base).
 * @cfg2: Word 2 (head flags and buffer size code).
 * @cfg3: Word 3 (AXI/descriptor attributes).
 * @cfg4: Word 4 (pool extension flags).
 */
static void rtl_ni_qm_eq_cfg(struct rtl9617c_ni *ni, unsigned int eq,
			     u32 cfg0, u32 cfg1, u32 cfg2, u32 cfg3, u32 cfg4)
{
	unsigned int base = RTL_QM_EQ_CFG0(eq);

	rtl_ni_write(ni, base + 4, cfg1);
	rtl_ni_write(ni, base + 8, cfg2);
	rtl_ni_write(ni, base + 12, cfg3);
	rtl_ni_write(ni, base + 16, cfg4);
	wmb();
	rtl_ni_write(ni, base, cfg0);
}

static bool rtl_ni_qm_is_lan_dq_port(const struct rtl9617c_ni *ni,
				     unsigned int id)
{
	return id < RTL_NI_PORTS && ni->ports[id] &&
	       (rtl_ni_is_ge(id) || id == RTL_NI_PORT_P6);
}

/**
 * rtl_ni_qm_lan_deepq - Initialize shared EQ0/EQ8 deep queue for all LAN ports.
 * @ni: Network interface state.
 *
 * High-rate 10G PON -> LAN (1G GE and 2.5G) and cross-speed / fan-in LAN -> LAN
 * (e.g. 2.5G -> 1G, 1G -> 100M, multi-port fan-in) microbursts overflow L2TM's
 * shared SRAM buffer pool (~3651 cells). Offloading PON/LAN -> LAN flows onto
 * L3QM ports (8 + id) backed by private SRAM (EQ0) + reserved DDR (EQ8)
 * absorbs bursts without tail drop.
 */
static int rtl_ni_qm_lan_deepq(struct rtl9617c_ni *ni)
{
	struct rtl_ni_qm *qm = &ni->qm;
	unsigned int count = qm->lan_dq_bufs;
	unsigned int low = count / 3;
	unsigned int high = (count * 2) / 3;
	unsigned int mid = count / 2;
	unsigned int id, voq;
	int ret;

	if (!count)
		return 0;

	rtl_ni_qm_eq_cfg(ni, QM_LAN_DQ_EQ_PRIVATE,
			 QM_LAN_DQ_SRAM_BASE | RTL_QM_EQ_CFG0_EN,
			 FIELD_PREP(RTL_QM_EQ_CFG1_TOTAL_BUFS, QM_LAN_DQ_SRAM_BUFS) |
			 FIELD_PREP(RTL_QM_EQ_CFG1_BID_START, QM_LAN_DQ_SRAM_BID_BASE),
			 QM_EQ_CFG2_HEAD_DEFAULT |
			 FIELD_PREP(RTL_QM_EQ_CFG2_BUFSZ, QM_EQ_CFG2_BUFSZ_512),
			 QM_EQ_CFG3_NONCPU, 0);
	rtl_ni_qm_eq_cfg(ni, QM_LAN_DQ_EQ_SHARED,
			 lower_32_bits(qm->lan_dq_dma) | RTL_QM_EQ_CFG0_EN,
			 FIELD_PREP(RTL_QM_EQ_CFG1_TOTAL_BUFS, count) |
			 FIELD_PREP(RTL_QM_EQ_CFG1_BID_START,
				    rtl_ni_qm_has_wifi_wfo(ni) ?
				    QM_LAN_DQ_DDR_BID_BASE_WIFI :
				    QM_LAN_DQ_DDR_BID_BASE),
			 QM_EQ_CFG2_HEAD_DEFAULT |
			 FIELD_PREP(RTL_QM_EQ_CFG2_BUFSZ, QM_EQ_CFG2_BUFSZ_2048),
			 QM_EQ_CFG3_NONCPU, 0);

	rtl_ni_write(ni, RTL_QM_EQ_PROFILE(QM_LAN_DQ_EQ_PROFILE),
		     FIELD_PREP(RTL_QM_EQ_PROF_EQP0, QM_LAN_DQ_EQ_PRIVATE) |
		     FIELD_PREP(RTL_QM_EQ_PROF_EQP1, QM_LAN_DQ_EQ_SHARED));

	rtl_ni_write(ni, RTL_TE_CB_PORT_THRSH_PROFILE(QM_LAN_DQ_CREDIT_PROFILE),
		     FIELD_PREP(RTL_TE_CB_PORT_LTH, low) |
		     FIELD_PREP(RTL_TE_CB_PORT_HTH, high));
	rtl_ni_write(ni, RTL_TE_CB_PORT_GRPTHRSH_PROFILE(QM_LAN_DQ_CREDIT_PROFILE),
		     QM_CPU_BURST_UNLIMITED);

	rtl_ni_write(ni, RTL_TE_CB_VOQ_THRSH_PROFILE_DATA2, 0);
	rtl_ni_write(ni, RTL_TE_CB_VOQ_THRSH_PROFILE_DATA1,
		     QM_VOQ_WEIGHT_LAN_DQ);
	rtl_ni_write(ni, RTL_TE_CB_VOQ_THRSH_PROFILE_DATA0,
		     FIELD_PREP(RTL_TE_CB_VOQ_D0_LTH, low) |
		     FIELD_PREP(RTL_TE_CB_VOQ_D0_HTH, mid) |
		     QM_VOQ_THRSH_FLAGS_LAN_DQ);
	ret = rtl_ni_qm_table_write(ni, RTL_TE_CB_VOQ_THRSH_PROFILE_ACCESS,
				    QM_LAN_DQ_VOQ_PROFILE);
	if (ret)
		return ret;

	for (id = 0; id < RTL_NI_PORTS; id++) {
		unsigned int qm_port, voq_start, shift;

		if (!rtl_ni_qm_is_lan_dq_port(ni, id))
			continue;

		qm_port = QM_LAN_DQ_PORT(id);
		voq_start = qm_port * RTL_NI_QM_VOQS;
		shift = qm_port * 2;

		rtl_ni_write(ni, RTL_QM_DEST_PORT_EQ_CFG(qm_port),
			     QM_LAN_DQ_EQ_PROFILE);
		rtl_ni_write(ni, RTL_QM_SCH_CFG(qm_port), RTL_QM_SCH_VOQ_EN);
		rtl_ni_write(ni, RTL_QM_VOQ3_0_WEIGHT_RATIO_CFG(qm_port), 0);
		rtl_ni_write(ni, RTL_QM_VOQ3_0_WEIGHT_RATIO_CFG(qm_port) + 4, 0);

		rtl_ni_rmw(ni, RTL_TE_CB_PORT_THRSH_SELECT0,
			   GENMASK(1, 0) << shift,
			   QM_LAN_DQ_CREDIT_PROFILE << shift);

		rtl_ni_write(ni, RTL_TE_CB_PORT_FREECNT_DATA,
			     FIELD_PREP(RTL_TE_CB_FREECNT_CNT0, QM_LAN_DQ_SRAM_BUFS) |
			     RTL_TE_CB_FREECNT_CNT0_MSB |
			     FIELD_PREP(RTL_TE_CB_FREECNT_CNT1, count) |
			     RTL_TE_CB_FREECNT_CNT1_MSB);
		ret = rtl_ni_qm_table_write(ni, RTL_TE_CB_PORT_FREECNT_ACCESS,
					    qm_port);
		if (ret)
			return ret;

		for (voq = voq_start; voq < voq_start + RTL_NI_QM_VOQS; voq++) {
			rtl_ni_write(ni, RTL_TE_CB_VOQ_THRSH_SELECT_DATA,
				     QM_LAN_DQ_VOQ_PROFILE);
			ret = rtl_ni_qm_table_write(ni,
						    RTL_TE_CB_VOQ_THRSH_SELECT_ACCESS,
						    voq);
			if (ret)
				return ret;
		}
	}
	return 0;
}

int rtl_ni_qm_tx_deepq_apply(struct rtl9617c_ni *ni, bool enable)
{
	unsigned int id;
	int ret;

	if (!ni->qm.lan_dq_bufs)
		return 0;

	/*
	 * L2FE_PP remaps DMA_LSO lspid 17 -> 9 and 16 -> 8. Match both
	 * lspid=9 and ldpid=egress in L2FE_ARB_PORT_DBUF[0..6] so only normal
	 * CPU LAN TX sets dbuf_flag=1 and enters L3QM LAN DeepQ via the
	 * existing L2FE_ARB_PDPID_MAP[64 | port] = 8 entries, leaving PTP
	 * (lspid 16 -> 8), EPON OAM (ldpid 15 / PON), and WFO/FE flows
	 * untouched.
	 */
	for (id = 0; id < RTL_NI_PORTS; id++) {
		u32 dbuf = 0;

		if (!rtl_ni_qm_is_lan_dq_port(ni, id))
			continue;
		if (enable)
			dbuf = RTL_L2FE_ARB_PORT_DBUF_EN |
			       RTL_L2FE_ARB_PORT_DBUF_LDPID_VLD |
			       FIELD_PREP(RTL_L2FE_ARB_PORT_DBUF_LDPID, id) |
			       RTL_L2FE_ARB_PORT_DBUF_LSPID_VLD |
			       FIELD_PREP(RTL_L2FE_ARB_PORT_DBUF_LSPID, 9);
		rtl_ni_write(ni, RTL_L2FE_ARB_PORT_DBUF_DATA, dbuf);
		ret = rtl_ni_qm_table_write(ni, RTL_L2FE_ARB_PORT_DBUF_ACCESS,
					    id);
		if (ret)
			return ret;
	}
	return 0;
}

static int rtl_ni_qm_deepq(struct rtl9617c_ni *ni)
{
	unsigned int count = RTL_NI_DQ_BUFS;
	unsigned int low = (count * 2) / 3;
	unsigned int high = low * 2;
	unsigned int pool, port, voq;
	u32 base = lower_32_bits(ni->qm.dq_dma);
	int ret;

	rtl_ni_rmw(ni, RTL_QM_ES_CTRL1, RTL_QM_ES_CTRL1_PUC_EN, 0);
	for (pool = 0; pool < 2; pool++) {
		unsigned int cfg = RTL_QM_EQ_CFG0(QM_DQ_EQ_PRIVATE + pool);

		rtl_ni_write(ni, cfg,
			     (base + pool * count * RTL_NI_DQ_BUF_SIZE) |
			     RTL_QM_EQ_CFG0_EN);
		rtl_ni_write(ni, cfg + 4,
			     FIELD_PREP(RTL_QM_EQ_CFG1_TOTAL_BUFS, count) |
			     FIELD_PREP(RTL_QM_EQ_CFG1_BID_START,
					QM_DQ_BID_BASE + pool * count));
		rtl_ni_write(ni, cfg + 8,
			     FIELD_PREP(RTL_QM_EQ_CFG2_BUFSZ,
					QM_EQ_CFG2_BUFSZ_2048));
		rtl_ni_write(ni, cfg + 12, QM_EQ_CFG_DESC);
		rtl_ni_write(ni, cfg + 16, 2);
	}
	rtl_ni_write(ni, RTL_QM_EQ_PROFILE(1),
		     FIELD_PREP(RTL_QM_EQ_PROF_EQP0, QM_DQ_EQ_PRIVATE) |
		     FIELD_PREP(RTL_QM_EQ_PROF_EQP1, QM_DQ_EQ_SHARED));
	rtl_ni_rmw(ni, RTL_QM_UPPER_LDPID_MAP, RTL_QM_UPPER_LDPID_MAP_MASK,
		   RTL_QM_UPPER_LDPID_PON_EN |
		   FIELD_PREP(RTL_QM_UPPER_LDPID_PON_OFFSET, 2));
	rtl_ni_rmw(ni, RTL_QM_BUFFER_CNTL,
		   RTL_QM_BUF_CNTL_JUMBO_EN | RTL_QM_BUF_CNTL_ALT_EQ_EN, 0);
	rtl_ni_write(ni, RTL_TE_CB_PORT_THRSH_PROFILE(3),
		     FIELD_PREP(RTL_TE_CB_PORT_LTH, low) |
		     FIELD_PREP(RTL_TE_CB_PORT_HTH, high));
	rtl_ni_write(ni, RTL_TE_CB_PORT_GRPTHRSH_PROFILE(3),
		     QM_CPU_BURST_UNLIMITED);
	rtl_ni_write(ni, RTL_TE_CB_PORT_THRSH_SELECT1, ~0U);
	rtl_ni_write(ni, RTL_TE_CB_VOQ_THRSH_PROFILE_DATA2, 0);
	rtl_ni_write(ni, RTL_TE_CB_VOQ_THRSH_PROFILE_DATA1,
		     QM_VOQ_WEIGHT_LAN_DQ);
	rtl_ni_write(ni, RTL_TE_CB_VOQ_THRSH_PROFILE_DATA0,
		     FIELD_PREP(RTL_TE_CB_VOQ_D0_LTH, low) |
		     FIELD_PREP(RTL_TE_CB_VOQ_D0_HTH, count) |
		     QM_VOQ_THRSH_FLAGS_LAN_DQ);
	ret = rtl_ni_qm_table_write(ni, RTL_TE_CB_VOQ_THRSH_PROFILE_ACCESS, 3);
	if (ret)
		return ret;

	for (port = QM_WAN_PORT_FIRST; port < QM_WAN_PORT_LAST; port++) {
		rtl_ni_write(ni, RTL_QM_DEST_PORT_EQ_CFG(port), 1);
		rtl_ni_write(ni, RTL_QM_SCH_CFG(port), RTL_QM_SCH_VOQ_EN);
		rtl_ni_write(ni, RTL_QM_VOQ3_0_WEIGHT_RATIO_CFG(port),
			     0x01010101);
		rtl_ni_write(ni, RTL_QM_VOQ3_0_WEIGHT_RATIO_CFG(port) + 4,
			     0x01010101);
		rtl_ni_write(ni, RTL_TE_CB_PORT_FREECNT_DATA,
			     FIELD_PREP(RTL_TE_CB_FREECNT_CNT0, count) |
			     RTL_TE_CB_FREECNT_CNT0_MSB |
			     FIELD_PREP(RTL_TE_CB_FREECNT_CNT1, count) |
			     RTL_TE_CB_FREECNT_CNT1_MSB);
		ret = rtl_ni_qm_table_write(ni, RTL_TE_CB_PORT_FREECNT_ACCESS,
					    port);
		if (ret)
			return ret;
		for (voq = port * 8; voq < port * 8 + 8; voq++) {
			rtl_ni_write(ni, RTL_TE_CB_VOQ_THRSH_SELECT_DATA, 3);
			ret = rtl_ni_qm_table_write(ni,
						    RTL_TE_CB_VOQ_THRSH_SELECT_ACCESS,
						    voq);
			if (ret)
				return ret;
		}
	}
	return rtl_ni_qm_lan_deepq(ni);
}

static void rtl_ni_qm_axi_reorder(struct rtl9617c_ni *ni)
{
	static const struct {
		u16 offset;
		u32 ctrl;
		u32 user;
		u32 id;
	} ch[] = {
		{ 0x000, 15, BIT(31) | 12, BIT(31) | 13 },
		{ 0x400, 15, BIT(31) | 12, BIT(31) | 13 },
		{ 0x480, 2, BIT(31) | 8, BIT(31) | 9 },
	};
	void __iomem *base = ni->qm.axi;
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(ch); i++) {
		void __iomem *reg = base + ch[i].offset;

		writel(ch[i].ctrl, reg);
		writel(ch[i].user, reg + 0x04);
		writel(BIT(28), reg + 0x08);
		writel(BIT(28), reg + 0x0c);
		writel(ch[i].id, reg + 0x10);
	}
}

static int rtl_ni_qm_cpu_credits(struct rtl9617c_ni *ni)
{
	u32 select = rtl_ni_read(ni, RTL_TE_CB_PORT_THRSH_SELECT0);
	unsigned int cpu, voq;
	int ret;

	rtl_ni_write(ni, RTL_TE_CB_PORT_THRSH_PROFILE(0),
		     FIELD_PREP(RTL_TE_CB_PORT_HTH, RTL_NI_QM_EQ_BUFS / 8) |
		     FIELD_PREP(RTL_TE_CB_PORT_LTH, RTL_NI_QM_EQ_BUFS / 64));
	rtl_ni_write(ni, RTL_TE_CB_PORT_GRPTHRSH_PROFILE(0),
		     QM_CPU_BURST_UNLIMITED);

	for (cpu = 0; cpu < ni->qm.num_rxq; cpu++) {
		unsigned int eq_profile = RTL_NI_QM_EQ + cpu;

		rtl_ni_write(ni, RTL_TE_CB_PORT_FREECNT_DATA,
			     FIELD_PREP(RTL_TE_CB_FREECNT_CNT0, RTL_NI_QM_EQ_BUFS) |
			     RTL_TE_CB_FREECNT_CNT0_MSB |
			     FIELD_PREP(RTL_TE_CB_FREECNT_CNT1, RTL_NI_QM_EQ_BUFS) |
			     RTL_TE_CB_FREECNT_CNT1_MSB);
		ret = rtl_ni_qm_table_write(ni, RTL_TE_CB_PORT_FREECNT_ACCESS,
					    cpu);
		if (ret)
			return ret;
		select &= ~(3U << (cpu * 2));

		rtl_ni_write(ni, RTL_TE_CB_EQ_PROFILE_THRSH(eq_profile),
			     FIELD_PREP(RTL_TE_CB_EQ_TH0, 12) |
			     FIELD_PREP(RTL_TE_CB_EQ_TH1, 12));
		for (voq = cpu * RTL_NI_QM_VOQS;
		     voq < (cpu + 1) * RTL_NI_QM_VOQS; voq++) {
			rtl_ni_write(ni, RTL_TE_CB_VOQ_THRSH_SELECT_DATA, 0);
			ret = rtl_ni_qm_table_write(ni,
						    RTL_TE_CB_VOQ_THRSH_SELECT_ACCESS,
						    voq);
			if (ret)
				return ret;
		}
	}

	rtl_ni_write(ni, RTL_TE_CB_VOQ_THRSH_PROFILE_DATA2, 0);
	rtl_ni_write(ni, RTL_TE_CB_VOQ_THRSH_PROFILE_DATA1,
		     FIELD_PREP(RTL_TE_CB_VOQ_D1_PRVT, 3));
	rtl_ni_write(ni, RTL_TE_CB_VOQ_THRSH_PROFILE_DATA0,
		     FIELD_PREP(RTL_TE_CB_VOQ_D0_HTH, RTL_NI_QM_BUFS * 7 / 8) |
		     FIELD_PREP(RTL_TE_CB_VOQ_D0_LTH, RTL_NI_QM_BUFS * 6 / 8));
	ret = rtl_ni_qm_table_write(ni, RTL_TE_CB_VOQ_THRSH_PROFILE_ACCESS, 0);
	if (ret)
		return ret;

	rtl_ni_write(ni, RTL_TE_CB_PORT_THRSH_SELECT0, select);
	return 0;
}

/**
 * rtl_ni_qm_lan_dq_alloc - Claim reserved DDR pool for LAN deep queues.
 * @ni: Network interface state.
 *
 * Looks up optional "memory-region" on the NI device-tree node. When absent,
 * LAN deep queue remains disabled cleanly.
 */
static int rtl_ni_qm_lan_dq_alloc(struct rtl9617c_ni *ni)
{
	struct rtl_ni_qm *qm = &ni->qm;
	unsigned int ddr_bufs = rtl_ni_qm_has_wifi_wfo(ni) ?
				QM_LAN_DQ_DDR_BUFS_WIFI : QM_LAN_DQ_DDR_BUFS;
	size_t size = (size_t)ddr_bufs * RTL_NI_DQ_BUF_SIZE;
	struct device_node *np;
	struct resource region;

	np = of_parse_phandle(ni->dev->of_node, "memory-region", 0);
	if (!np)
		return 0;

	if (of_address_to_resource(np, 0, &region)) {
		of_node_put(np);
		return -EINVAL;
	}
	of_node_put(np);
	if (resource_size(&region) < size ||
	    upper_32_bits(region.start + size - 1))
		return -ENOSPC;
	if (region.start & ~QM_CMD_ADDR)
		return -EINVAL;

	qm->lan_dq_dma = dma_map_resource(ni->dev, region.start, size,
					  DMA_BIDIRECTIONAL, 0);
	if (dma_mapping_error(ni->dev, qm->lan_dq_dma) ||
	    upper_32_bits(qm->lan_dq_dma)) {
		if (!dma_mapping_error(ni->dev, qm->lan_dq_dma))
			dma_unmap_resource(ni->dev, qm->lan_dq_dma, size,
					   DMA_BIDIRECTIONAL, 0);
		qm->lan_dq_dma = 0;
		return -EFAULT;
	}

	qm->lan_dq_size = size;
	qm->lan_dq_bufs = ddr_bufs;
	return 0;
}

static void rtl_ni_qm_lan_dq_free(struct rtl9617c_ni *ni)
{
	struct rtl_ni_qm *qm = &ni->qm;

	if (!qm->lan_dq_bufs)
		return;
	dma_unmap_resource(ni->dev, qm->lan_dq_dma, qm->lan_dq_size,
			   DMA_BIDIRECTIONAL, 0);
	qm->lan_dq_dma = 0;
	qm->lan_dq_size = 0;
	qm->lan_dq_bufs = 0;
}

static unsigned int rtl_ni_qm_slot_hash(u32 dma)
{
	return ((dma >> 7) * 0x9e3779b1U) >> (32 - RTL_NI_QM_SLOT_HASH_BITS);
}

static int rtl_ni_qm_slot_insert(struct rtl_ni_qm_slot *slots, u32 dma,
				 struct page *page)
{
	unsigned int idx = rtl_ni_qm_slot_hash(dma);
	unsigned int i;

	for (i = 0; i < RTL_NI_QM_SLOT_HASH_SIZE; i++) {
		unsigned int pos = (idx + i) & RTL_NI_QM_SLOT_HASH_MASK;

		if (!slots[pos].page) {
			slots[pos].dma = dma;
			slots[pos].page = page;
			return 0;
		}
	}
	return -ENOSPC;
}

static int rtl_ni_qm_slot_lookup(const struct rtl_ni_qm_slot *slots, u32 dma)
{
	unsigned int idx = rtl_ni_qm_slot_hash(dma);
	unsigned int i;

	for (i = 0; i < RTL_NI_QM_SLOT_HASH_SIZE; i++) {
		unsigned int pos = (idx + i) & RTL_NI_QM_SLOT_HASH_MASK;

		if (!slots[pos].page)
			return -ENOENT;
		if (slots[pos].dma == dma)
			return pos;
	}
	return -ENOENT;
}

static void rtl_ni_qm_slot_remove_at(struct rtl_ni_qm_slot *slots,
				     unsigned int pos)
{
	unsigned int hole = pos;
	unsigned int scan = pos;

	for (;;) {
		unsigned int home;

		scan = (scan + 1) & RTL_NI_QM_SLOT_HASH_MASK;
		if (!slots[scan].page) {
			slots[hole].page = NULL;
			slots[hole].dma = 0;
			return;
		}
		home = rtl_ni_qm_slot_hash(slots[scan].dma);
		if (((hole - home) & RTL_NI_QM_SLOT_HASH_MASK) <
		    ((scan - home) & RTL_NI_QM_SLOT_HASH_MASK)) {
			slots[hole] = slots[scan];
			hole = scan;
		}
	}
}

void rtl_ni_qm_drain_slots(struct rtl9617c_ni *ni)
{
	struct rtl_ni_qm *qm = &ni->qm;
	unsigned int c, i;

	for (c = 0; c < qm->num_rxq; c++) {
		struct rtl_ni_rxq *rxq = &qm->rxq[c];

		if (rxq->rx_slots && rxq->pool) {
			for (i = 0; i < RTL_NI_QM_SLOT_HASH_SIZE; i++) {
				if (!rxq->rx_slots[i].page)
					continue;
				page_pool_put_full_page(rxq->pool,
							rxq->rx_slots[i].page,
							false);
				rxq->rx_slots[i].page = NULL;
				rxq->rx_slots[i].dma = 0;
			}
		}
		memset(&rxq->refill, 0, sizeof(rxq->refill));
	}
}

int rtl_ni_qm_alloc(struct rtl9617c_ni *ni)
{
	struct rtl_ni_qm *qm = &ni->qm;
	unsigned int c;
	int ret;

	qm->wifi_radios = rtl_ni_qm_wifi_radio_count(ni);
	for (c = 0; c < qm->num_rxq; c++) {
		struct rtl_ni_rxq *rxq = &qm->rxq[c];
		struct page_pool_params pp_params = {
			.flags = PP_FLAG_DMA_MAP,
			.order = 0,
			.pool_size = RTL_NI_QM_BUFS * 4,
			.nid = dev_to_node(ni->dev),
			.dev = ni->dev,
			.napi = &rxq->napi,
			.dma_dir = DMA_FROM_DEVICE,
			.offset = 0,
			.max_len = RTL_NI_QM_BUF_SIZE - RTL_NI_QM_TAILROOM,
		};

		rxq->ni = ni;
		rxq->id = c;
		rxq->eq0 = rtl_ni_rxq_cfgs[c].eq0;
		rxq->eq1 = rtl_ni_rxq_cfgs[c].eq1;
		rxq->bid_base = rtl_ni_rxq_cfgs[c].bid_base;
		atomic_long_set(&rxq->rx_pkts, 0);

		rxq->pool = page_pool_create(&pp_params);
		if (IS_ERR(rxq->pool)) {
			ret = PTR_ERR(rxq->pool);
			rxq->pool = NULL;
			rtl_ni_qm_free(ni);
			return ret;
		}
		rxq->rx_slots = devm_kcalloc(ni->dev, RTL_NI_QM_SLOT_HASH_SIZE,
					     sizeof(*rxq->rx_slots), GFP_KERNEL);
		rxq->ring = dmam_alloc_coherent(ni->dev,
						RTL_NI_QM_RING_SIZE * RTL_NI_QM_VOQS,
						&rxq->ring_dma, GFP_KERNEL);
		if (!rxq->rx_slots || !rxq->ring) {
			rtl_ni_qm_free(ni);
			return -ENOMEM;
		}
	}

	qm->dq = dmam_alloc_coherent(ni->dev, RTL_NI_DQ_SIZE, &qm->dq_dma,
				     GFP_KERNEL);
	if (!qm->dq) {
		rtl_ni_qm_free(ni);
		return -ENOMEM;
	}
	ret = rtl_ni_qm_lan_dq_alloc(ni);
	if (ret) {
		rtl_ni_qm_free(ni);
		return ret;
	}
	for (c = 0; c < qm->wifi_radios; c++) {
		ret = rtl_ni_qm_wifi_radio_alloc_mem(ni, c);
		if (ret) {
			rtl_ni_qm_free(ni);
			return ret;
		}
	}
	return 0;
}

void rtl_ni_qm_free(struct rtl9617c_ni *ni)
{
	struct rtl_ni_qm *qm = &ni->qm;
	unsigned int c;

	rtl_ni_qm_drain_slots(ni);
	rtl_ni_qm_lan_dq_free(ni);
	for (c = 0; c < qm->wifi_radios; c++)
		rtl_ni_qm_wifi_radio_free_mem(ni, &ni->wifi_radio[c]);
	for (c = 0; c < qm->num_rxq; c++) {
		if (!qm->rxq[c].pool)
			continue;
		page_pool_destroy(qm->rxq[c].pool);
		qm->rxq[c].pool = NULL;
	}
}

static int rtl_ni_qm_lan_dq_wait_pool(struct rtl9617c_ni *ni, unsigned int eq,
				      unsigned int expected)
{
	u32 mon, free;
	int ret;

	ret = regmap_read_poll_timeout(ni->regs, RTL_QM_MONITOR1_EQ(eq),
				       mon,
				       (mon & RTL_QM_EQM_PA_REQ_CNT) == expected,
				       10, 100000);
	if (ret)
		return ret;
	return regmap_read_poll_timeout(ni->regs, RTL_QM_EQM_PA_REQ(eq), free,
					!(free & RTL_QM_EQM_PA_REQ_CNT),
					10, 100000);
}

static int rtl_ni_qm_lan_dq_wait_flush(struct rtl9617c_ni *ni)
{
	int ret;

	if (!ni->qm.lan_dq_bufs)
		return 0;

	ret = rtl_ni_qm_lan_dq_wait_pool(ni, QM_LAN_DQ_EQ_PRIVATE,
					 QM_LAN_DQ_SRAM_BUFS);
	if (ret)
		return ret;
	return rtl_ni_qm_lan_dq_wait_pool(ni, QM_LAN_DQ_EQ_SHARED,
					  ni->qm.lan_dq_bufs);
}

static u32 rtl_ni_qm_lan_dq_demux_mask(const struct rtl9617c_ni *ni)
{
	unsigned int id;
	u32 mask = 0;

	for (id = 0; id < RTL_NI_PORTS; id++)
		if (rtl_ni_qm_is_lan_dq_port(ni, id))
			mask |= RTL_NI_L3QMRX_DEMUX_PORT(id);
	return mask;
}

static void rtl_ni_qm_lan_dq_enable(struct rtl9617c_ni *ni, bool enable)
{
	u32 demux = rtl_ni_qm_lan_dq_demux_mask(ni);

	rtl_ni_rmw(ni, RTL_NI_GLB_INTERNAL_PORT_ID_CFG,
		   RTL_NI_GLB_L3QMRX_TO_LAN,
		   enable ? RTL_NI_GLB_L3QMRX_TO_LAN : 0);
	rtl_ni_rmw(ni, RTL_NI_L3QMRX_DEMUX_CFG0, demux,
		   enable ? demux : 0);
	/*
	 * Keep QM_QM_ES_CTRL2 packet-control bits clear (silicon/OEM reset
	 * default 0x00040300). Setting ni_qm_hol_pkt_ctrl (bit 1) without
	 * qm_ni_es_pkt_ctrl (bit 0) starves the QM->NI bridge FIFO under
	 * sustained 2.5G LAN DeepQ streaming, causing XGE6 mid-packet TX
	 * underruns (tx_err_frames).
	 */
	rtl_ni_rmw(ni, RTL_QM_ES_CTRL2,
		   RTL_QM_ES_CTRL2_QM_NI_PKT_CTRL |
		   RTL_QM_ES_CTRL2_NI_QM_HOL_CTRL, 0);
}

int rtl_ni_qm_start(struct rtl9617c_ni *ni)
{
	struct rtl_ni_qm *qm = &ni->qm;
	unsigned int c, i;
	u32 val;
	int ret;

	qm->ready = false;
	for (c = 0; c < qm->num_rxq; c++)
		qm->rxq[c].ready = false;
	for (c = 0; c < qm->wifi_radios; c++)
		ni->wifi_radio[c].pool_ready = false;

	rtl_ni_rmw(ni, RTL_TE_CB_CTRL, RTL_TE_CB_SCAN_EN, 0);
	rtl_ni_rmw(ni, RTL_QM_RMU0_CTRL, RTL_QM_RMU0_RX_EN, 0);
	rtl_ni_rmw(ni, RTL_QM_ES_CTRL, RTL_QM_ES_TX_EN, 0);

	rtl_ni_reset_rmw(ni, 0, QM_RESET_BIT);
	usleep_range(1000, 2000);
	rtl_ni_reset_rmw(ni, QM_RESET_BIT, 0);
	ret = regmap_read_poll_timeout(ni->regs, RTL_QM_PHY_PORT_STS, val,
				       val & RTL_QM_PHY_PORT_INIT_DONE,
				       1, 100000);
	if (ret)
		return ret;

	rtl_ni_qm_drain_slots(ni);
	rtl_ni_rmw(ni, RTL_QM_RMU0_CTRL, RTL_QM_RMU0_RX_EN, 0);
	rtl_ni_rmw(ni, RTL_QM_ES_CTRL, RTL_QM_ES_TX_EN, 0);
	rtl_ni_write(ni, RTL_QM_EPP64_P3_0_INT_EN, 0);
	rtl_ni_write(ni, RTL_QM_EPP64_P7_4_INT_EN, 0);

	for (c = 0; c < qm->num_rxq; c++) {
		struct rtl_ni_rxq *rxq = &qm->rxq[c];

		for (i = 0; i < RTL_NI_QM_VOQS; i++) {
			unsigned int voq_id = c * RTL_NI_QM_VOQS + i;

			rxq->read[i] = rtl_ni_read(ni,
						   RTL_QM_CPUEPP_FIFO_WRPTR(voq_id)) &
				       QM_RING_ADDR_MASK;
			rtl_ni_write(ni, RTL_QM_CPUEPP_FIFO_RDPTR(voq_id),
				     rxq->read[i]);
		}
		memset(rxq->ring, 0, RTL_NI_QM_RING_SIZE * RTL_NI_QM_VOQS);
	}
	rtl_ni_read(ni, RTL_QM_CPUEPP_FIFO_RDPTR(0));
	rtl_ni_qm_axi_reorder(ni);

	for (i = 0; i < 16; i++) {
		rtl_ni_write(ni, RTL_QM_EQ_CFG0(i), 0);
		rtl_ni_write(ni, RTL_QM_EQ_CFG0(i) + 4, 0);
	}
	for (c = 0; c < qm->num_rxq; c++) {
		struct rtl_ni_rxq *rxq = &qm->rxq[c];

		for (i = 0; i < RTL_NI_QM_EQS; i++) {
			unsigned int eq = i ? rxq->eq1 : rxq->eq0;
			unsigned int cfg = RTL_QM_EQ_CFG0(eq);
			u16 bid_start = rxq->bid_base + i * RTL_NI_QM_EQ_BUFS;

			rtl_ni_write(ni, cfg, RTL_QM_EQ_CFG0_EN);
			rtl_ni_write(ni, cfg + 4,
				     FIELD_PREP(RTL_QM_EQ_CFG1_TOTAL_BUFS,
						RTL_NI_QM_EQ_BUFS) |
				     FIELD_PREP(RTL_QM_EQ_CFG1_BID_START,
						bid_start));
			rtl_ni_write(ni, cfg + 8,
				     FIELD_PREP(RTL_QM_EQ_CFG2_BUFSZ,
						QM_EQ_CFG2_BUFSZ_2048) |
				     RTL_QM_EQ_CFG2_CPU_EQ |
				     FIELD_PREP(RTL_QM_EQ_CFG2_REFILL_THS, 24));
			rtl_ni_write(ni, cfg + 12, QM_EQ_CFG_DESC);
			rtl_ni_write(ni, cfg + 16, 2);
		}
	}

	ret = rtl_ni_qm_deepq(ni);
	if (ret)
		return ret;

	for (c = 0; c < qm->num_rxq; c++) {
		struct rtl_ni_rxq *rxq = &qm->rxq[c];
		unsigned int eq_prof = RTL_NI_QM_EQ + c;

		rtl_ni_write(ni, QM_EQ_PROFILE_CPU(c),
			     FIELD_PREP(RTL_QM_EQ_PROF_EQP0, rxq->eq0) |
			     FIELD_PREP(RTL_QM_EQ_PROF_EQP1, rxq->eq1));
		rtl_ni_write(ni, RTL_QM_DEST_PORT_EQ_CFG(c), eq_prof);
		rtl_ni_write(ni, RTL_QM_DEST_PORT_PKT_BUF_CFG(c),
			     FIELD_PREP(RTL_QM_PKT_BUF_HEAD_FIRST,
					RTL_NI_QM_HEADROOM / 16) |
			     FIELD_PREP(RTL_QM_PKT_BUF_TAIL_FIRST,
					RTL_NI_QM_TAILROOM / 16) |
			     FIELD_PREP(RTL_QM_PKT_BUF_HEAD_REST,
					RTL_NI_QM_HEADROOM / 16) |
			     FIELD_PREP(RTL_QM_PKT_BUF_TAIL_REST,
					RTL_NI_QM_TAILROOM / 16));
	}
	for (c = 0; c < qm->wifi_radios; c++)
		rtl_ni_qm_wifi_radio_eq_setup(ni, c);
	rtl_ni_write(ni, RTL_QM_HDM_WRITE_PROTECT,
		     RTL_QM_HDM_WRITE_PROTECT_UNLOCK);
	wmb();
	rtl_ni_write(ni, RTL_QM_EQ_CFG_LOAD, RTL_QM_EQ_CFG_LOAD_ALL);
	wmb();
	udelay(50);
	rtl_ni_write(ni, RTL_QM_EQ_CFG_LOAD, 0);
	rtl_ni_write(ni, RTL_QM_HDM_WRITE_PROTECT, 0);
	ret = rtl_ni_qm_lan_dq_wait_flush(ni);
	if (ret)
		return ret;

	for (i = 0; i < 16; i++) {
		ret = rtl_ni_qm_attribute(ni, i, 0);
		if (ret)
			return ret;
	}
	for (c = 0; c < qm->num_rxq; c++) {
		ret = rtl_ni_qm_attribute(ni, QM_ATTRIBUTE_CPU_ENTRY + c,
					  QM_ATTRIBUTE_CPU);
		if (ret)
			return ret;
	}

	rtl_ni_rmw(ni, RTL_QM_AXIM2_CONFIG,
		   RTL_QM_AXIM2_WR_CACHELINE | RTL_QM_AXIM2_RD_CACHELINE,
		   FIELD_PREP(RTL_QM_AXIM2_RD_OUTTRANS, 15) |
		   FIELD_PREP(RTL_QM_AXIM2_WR_OUTTRANS, 15));
	rtl_ni_rmw(ni, RTL_QM_EPP, 0, RTL_QM_EPP_CMD_MODE);

	rtl_ni_rmw(ni, RTL_QM_CPU_EPP_FIFO_CFG_PROFILE(RTL_NI_QM_EQ),
		   RTL_QM_EPP_FIFO_CFG_MASK,
		   FIELD_PREP(RTL_QM_EPP_FIFO_SIZE, RTL_NI_QM_RING_SIZE / 16) |
		   FIELD_PREP(RTL_QM_EPP_FIFO_TIMER_THS, 15) |
		   FIELD_PREP(RTL_QM_EPP_FIFO_HIGH_THS, 2));

	for (c = 0; c < qm->num_rxq; c++) {
		struct rtl_ni_rxq *rxq = &qm->rxq[c];

		rtl_ni_write(ni, RTL_QM_CPU_EPP_CFG(c), 0);
		for (i = 0; i < RTL_NI_QM_VOQS; i++) {
			unsigned int voq_id = c * RTL_NI_QM_VOQS + i;

			rtl_ni_write(ni, RTL_QM_CPU_EPP_FIFO0_CFG(voq_id),
				     RTL_NI_QM_EQ);
			rtl_ni_write(ni, RTL_QM_CPUEPP_FIFO_PADDR_START(voq_id),
				     rxq->ring_dma + i * RTL_NI_QM_RING_SIZE);
		}
		for (i = 0; i < RTL_NI_QM_BUFS; i++) {
			unsigned int eq = (i < RTL_NI_QM_EQ_BUFS) ? rxq->eq0 :
								    rxq->eq1;
			struct page *page;
			dma_addr_t dma;
			u32 dma32;

			page = page_pool_dev_alloc_pages(rxq->pool);
			if (!page) {
				ret = -ENOMEM;
				goto err_drain;
			}
			dma = page_pool_get_dma_addr(page);
			if (upper_32_bits(dma) || (dma & ~QM_CMD_ADDR)) {
				page_pool_put_full_page(rxq->pool, page, false);
				ret = -EFAULT;
				goto err_drain;
			}
			if (unlikely(!READ_ONCE(rtl_ni_ace_rx)))
				dma_sync_single_for_device(ni->dev, dma,
							   RTL_NI_QM_BUF_SIZE - RTL_NI_QM_TAILROOM,
							   DMA_FROM_DEVICE);
			dma32 = lower_32_bits(dma);
			ret = rtl_ni_qm_slot_insert(rxq->rx_slots, dma32, page);
			if (ret) {
				page_pool_put_full_page(rxq->pool, page, false);
				goto err_drain;
			}
			ret = rtl_ni_qm_push(ni, rxq->id, dma32, eq);
			if (ret)
				goto err_drain;
		}
	}

	ret = rtl_ni_qm_cpu_credits(ni);
	if (ret)
		goto err_drain;
	for (c = 0; c < qm->wifi_radios; c++) {
		ret = rtl_ni_qm_wifi_radio_pool_init(ni, c);
		if (ret)
			goto err_drain;
	}
	for (c = 0; c < qm->num_rxq; c++)
		rtl_ni_write(ni, RTL_QM_SCH_CFG(c), RTL_QM_SCH_VOQ_EN);
	rtl_ni_rmw(ni, RTL_NI_GLB_INTERNAL_PORT_ID_CFG,
		   RTL_NI_GLB_L3QMRX_DEMUX_SEL, 0);
	rtl_ni_qm_lan_dq_enable(ni, qm->lan_dq_bufs > 0);

	ret = rtl_ni_qm_cpu_ingress(ni);
	if (ret)
		goto err_drain;
	for (i = 0; i < RTL_NI_PORTS; i++) {
		if (!ni->ports[i])
			continue;
		ret = rtl_ni_qm_ingress(ni, i);
		if (ret)
			goto err_drain;
	}
	ret = rtl_ni_qm_pon_map(ni);
	if (ret)
		goto err_drain;
	ret = rtl_ni_qm_static_port_maps(ni);
	if (ret)
		goto err_drain;
	ret = rtl_ni_qm_tx_deepq_apply(ni, READ_ONCE(rtl_ni_tx_deepq));
	if (ret)
		goto err_drain;

	for (i = 0; i < L2TE_CB_FREECNT_ENTRIES; i++) {
		rtl_ni_write(ni, RTL_L2TE_CB_PORT_FREECNT_DATA,
			     L2TE_CB_FREECNT_INIT);
		ret = rtl_ni_qm_table_write(ni,
					    RTL_L2TE_CB_PORT_FREECNT_ACCESS, i);
		if (ret)
			goto err_drain;
	}

	rtl_ni_rmw(ni, RTL_L2TM_ES_CTRL, 0, BIT(8) | BIT(9));
	rtl_ni_write(ni, RTL_L2TM_ES_SCH_CFG0(8),
		     FIELD_PREP(RTL_L2TM_ES_SCH_VOQ_EN, 0xff) |
		     FIELD_PREP(RTL_L2TM_ES_SCH_SPEED, 6));
	rtl_ni_write(ni, RTL_L2TM_ES_SCH_CFG0(9),
		     FIELD_PREP(RTL_L2TM_ES_SCH_VOQ_EN, 0xff) |
		     FIELD_PREP(RTL_L2TM_ES_SCH_SPEED, 6));
	rtl_ni_rmw(ni, RTL_TE_CB_CTRL, 0, RTL_TE_CB_SCAN_EN);
	regmap_update_bits(ni->regs, RTL_TE_GLB_CTRL, RTL_TE_GLB_TAILDROP_EN,
			   RTL_TE_GLB_TAILDROP_EN);
	rtl_ni_write(ni, RTL_QM_ES_CTRL,
		     QM_ES_CTRL_RUN(GENMASK(qm->num_rxq - 1, 0)));
	rtl_ni_rmw(ni, RTL_QM_ES_CTRL1, 0, RTL_QM_ES_CTRL1_PUC_EN);
	rtl_ni_rmw(ni, RTL_QM_RMU0_CTRL, 0, RTL_QM_RMU0_RX_EN);
	rtl_ni_qm_rss_apply(ni);
	rtl_ni_l3fe_pp_err_fwd_init(ni);
	for (c = 0; c < QM_PE_RX_CORES; c++) {
		if (qm->pe_rx[c].active) {
			ret = rtl_ni_qm_pe_rx_program_locked(ni, c);
			if (ret)
				dev_warn(ni->dev,
					 "PE%u L3QM direct RX re-arm failed: %d\n",
					 c, ret);
		}
	}
	for (c = 0; c < qm->wifi_radios; c++) {
		if (ni->wifi_radio[c].active) {
			ret = rtl_ni_qm_wifi_radio_program_locked(ni, c);
			if (ret)
				dev_warn(ni->dev,
					 "WFO radio%u L3QM RX re-arm failed: %d\n",
					 c, ret);
		}
	}
	for (c = 0; c < qm->num_rxq; c++)
		qm->rxq[c].ready = true;
	qm->ready = true;
	return 0;

err_drain:
	rtl_ni_qm_drain_slots(ni);
	return ret;
}

void rtl_ni_qm_stop(struct rtl9617c_ni *ni)
{
	unsigned int c;

	ni->qm.ready = false;
	for (c = 0; c < ni->qm.num_rxq; c++)
		ni->qm.rxq[c].ready = false;
	for (c = 0; c < ni->qm.wifi_radios; c++)
		ni->wifi_radio[c].pool_ready = false;
	if (ni->qm.lan_dq_bufs) {
		rtl_ni_qm_tx_deepq_apply(ni, false);
		rtl_ni_qm_lan_dq_enable(ni, false);
	}
	rtl_ni_rmw(ni, RTL_TE_CB_CTRL, RTL_TE_CB_SCAN_EN, 0);
	rtl_ni_rmw(ni, RTL_QM_ES_CTRL1, RTL_QM_ES_CTRL1_PUC_EN, 0);
	rtl_ni_rmw(ni, RTL_QM_RMU0_CTRL, RTL_QM_RMU0_RX_EN, 0);
	rtl_ni_rmw(ni, RTL_QM_ES_CTRL, RTL_QM_ES_TX_EN, 0);
}

static bool rtl_ni_rx_csum_valid(u32 cmd, const u8 *frame, unsigned int len)
{
	unsigned int l3_off = ETH_HLEN, payload, tags = 0;
	const u8 *l4;
	u16 proto;
	u8 l4_proto;

	if ((cmd & QM_CMD_L4_CSUM_ERR) || len < ETH_HLEN)
		return false;

	proto = get_unaligned_be16(frame + 12);
	while (proto == ETH_P_8021Q || proto == ETH_P_8021AD) {
		if (tags++ >= 2 || len < l3_off + VLAN_HLEN)
			return false;
		proto = get_unaligned_be16(frame + l3_off + 2);
		l3_off += VLAN_HLEN;
	}

	if (proto == ETH_P_IP) {
		const struct iphdr *ip;
		unsigned int total;

		if (len < l3_off + sizeof(*ip) + 8)
			return false;
		ip = (const struct iphdr *)(frame + l3_off);
		if (frame[l3_off] != 0x45 || (frame[l3_off + 6] & 0x3f) ||
		    frame[l3_off + 7])
			return false;
		total = get_unaligned_be16(&ip->tot_len);
		if (total < sizeof(*ip) + 8 || total > len - l3_off)
			return false;
		payload = total - sizeof(*ip);
		l4 = frame + l3_off + sizeof(*ip);
		l4_proto = ip->protocol;
	} else if (proto == ETH_P_IPV6) {
		const struct ipv6hdr *ip6;

		if (len < l3_off + sizeof(*ip6) + 8)
			return false;
		ip6 = (const struct ipv6hdr *)(frame + l3_off);
		if ((frame[l3_off] >> 4) != 6)
			return false;
		payload = get_unaligned_be16(&ip6->payload_len);
		if (payload < 8 || payload != len - l3_off - sizeof(*ip6))
			return false;
		l4 = frame + l3_off + sizeof(*ip6);
		l4_proto = ip6->nexthdr;
	} else {
		return false;
	}

	switch (l4_proto) {
	case IPPROTO_TCP:
		return payload >= 20 && (l4[12] >> 4) >= 5 &&
		       (l4[12] >> 4) * 4 <= payload;
	case IPPROTO_UDP:
		return get_unaligned_be16(l4 + 4) == payload && (l4[6] || l4[7]);
	default:
		return false;
	}
}

static void rtl_ni_qm_retire_flush(struct rtl_ni_rxq *rxq, unsigned int voq)
{
	unsigned int voq_id = rxq->id * RTL_NI_QM_VOQS + voq;

	dma_mb();
	rtl_ni_io_write_relaxed(rxq->ni, RTL_QM_CPUEPP_FIFO_RDPTR(voq_id),
				rxq->read[voq]);
	rtl_ni_io_read(rxq->ni, RTL_QM_CPUEPP_FIFO_RDPTR(voq_id));
}

static void rtl_ni_qm_retire(struct rtl_ni_rxq *rxq, unsigned int voq,
			     void *entry, u32 cmd, bool refill,
			     unsigned int *retired)
{
	WRITE_ONCE(*(__le64 *)entry, 0);
	rxq->read[voq] = (rxq->read[voq] + RTL_NI_QM_CMD_SIZE) & QM_RING_ADDR_MASK;
	if (!(++(*retired) & 15))
		rtl_ni_qm_retire_flush(rxq, voq);
	if (refill)
		rtl_ni_qm_refill_add(rxq, cmd);
}

static void rtl_ni_qm_deliver(struct rtl_ni_rxq *rxq, struct sk_buff *skb,
			      u32 cmd, u32 h0, u32 h1, bool csum,
			      unsigned int wifi_id, bool wifi_forwarded,
			      unsigned int *delivered,
			      unsigned int *rx_pkts, unsigned long *rx_bytes)
{
	unsigned int source = FIELD_GET(QM_HDR_SOURCE, h1);
	struct rtl9617c_ni *ni = rxq->ni;
	struct napi_struct *napi = &rxq->napi;
	struct rtl9617c_ni_wifi_endpoint *wifi;
	struct rtl9617c_ni_endpoint *endpoint;
	struct net_device *dev;

	rcu_read_lock();
	if (wifi_id) {
		wifi = wifi_id <= RTL_NI_WIFI_IDS ?
		       rcu_dereference(ni->wifi[wifi_id]) : NULL;
		if (wifi && netif_running(wifi->netdev)) {
			u16 eth_proto = get_unaligned_be16(skb->data + 12);

			if (csum &&
			    (wifi_forwarded || eth_proto == ETH_P_IP ||
			     eth_proto == ETH_P_IPV6) &&
			    rtl_ni_rx_csum_valid(cmd, skb->data, skb->len))
				skb->ip_summed = CHECKSUM_UNNECESSARY;
			skb->dev = wifi->netdev;
			skb->priority = h1 & 7;
			(*delivered)++;
			wifi->receive(wifi, napi, skb, wifi_forwarded);
		} else {
			atomic_long_inc(&ni->rx_dropped);
			atomic_long_inc(&ni->rx_drop_wifi);
			dev_kfree_skb_any(skb);
		}
		rcu_read_unlock();
		return;
	}
	if (source >= RTL_NI_PORTS) {
		endpoint = rcu_dereference(ni->pon);
		if (endpoint && (source == QM_SOURCE_PON ||
				 source >= QM_SOURCE_PON_LLID)) {
			if (csum && rtl_ni_rx_csum_valid(cmd, skb->data, skb->len))
				skb->ip_summed = CHECKSUM_UNNECESSARY;
			(*delivered)++;
			endpoint->receive(endpoint, napi, skb,
					  source | (FIELD_GET(QM_HDR_POL, h0) << 8));
		} else {
			atomic_long_inc(&ni->rx_dropped);
			atomic_long_inc(&ni->rx_drop_source);
			dev_kfree_skb_any(skb);
		}
		rcu_read_unlock();
		return;
	}

	dev = rcu_dereference(ni->rx_dev[source]);
	if (!dev || !netif_running(dev)) {
		atomic_long_inc(&ni->rx_dropped);
		atomic_long_inc(&ni->rx_drop_lan);
		dev_kfree_skb_any(skb);
		rcu_read_unlock();
		return;
	}
	if (csum && (dev->features & NETIF_F_RXCSUM) &&
	    rtl_ni_rx_csum_valid(cmd, skb->data, skb->len))
		skb->ip_summed = CHECKSUM_UNNECESSARY;
	skb->protocol = eth_type_trans(skb, dev);
	rx_pkts[source]++;
	rx_bytes[source] += skb->len + ETH_HLEN;
	(*delivered)++;
	napi_gro_receive(napi, skb);
	rcu_read_unlock();
}

int rtl_ni_qm_poll(struct rtl_ni_rxq *rxq, int budget)
{
	struct rtl9617c_ni *ni = rxq->ni;
	bool csum = rtl_ni_io_read(ni, RTL_FE_PP_SPCL_PKT_DET_CFG) &
		    RTL_FE_PP_SPCL_L4_CSUM_CHK_EN;
	bool zc_en = READ_ONCE(rtl_ni_rx_zerocopy);
	bool ace = READ_ONCE(rtl_ni_ace_rx);
	u32 status_shift = rxq->id * RTL_NI_QM_VOQS;
	u32 status;
	int voq, count = 0;
	unsigned int zc_pkts = 0, cb_pkts = 0, fb_pkts = 0, delivered = 0;
	unsigned int rx_pkts[RTL_NI_PORTS] = {};
	unsigned long rx_bytes[RTL_NI_PORTS] = {};

	if (rxq->refill.pending)
		rtl_ni_qm_refill_drain(rxq, RTL_NI_QM_EQ_BUFS);

	status = (rtl_ni_io_read(ni, RTL_QM_CPU_EPP_STATUS0) >> status_shift) &
		 GENMASK(RTL_NI_QM_VOQS - 1, 0);
	if (!status)
		return 0;

	for (voq = RTL_NI_QM_VOQS - 1; voq >= 0 && count < budget; voq--) {
		unsigned int voq_id, wr, retired = 0;
		bool full;

		if (!(status & BIT(voq)))
			continue;
		voq_id = status_shift + voq;
		wr = rtl_ni_io_read(ni, RTL_QM_CPUEPP_FIFO_WRPTR(voq_id)) &
		     QM_RING_ADDR_MASK;
		dma_rmb();
		full = rxq->read[voq] == wr;

		while ((rxq->read[voq] != wr || full) && count < budget) {
			void *entry = rxq->ring + voq * RTL_NI_QM_RING_SIZE +
				      rxq->read[voq];
			unsigned int eq, len, hdr, sync_len, wifi_id = 0;
			bool wifi_forwarded = false;
			struct page *page, *new_page = NULL;
			struct sk_buff *skb;
			u64 desc;
			u32 cmd, length_word, dma, h0, h1;
			int eq_slot, slot_idx;
			void *va, *data;

			full = false;
			desc = le64_to_cpu(READ_ONCE(*(const __le64 *)entry));
			if (!desc)
				break;
			cmd = lower_32_bits(desc);
			length_word = upper_32_bits(desc);
			eq = FIELD_GET(QM_CMD_EQ, cmd);
			eq_slot = (eq == rxq->eq0) ? 0 : (eq == rxq->eq1) ? 1 : -1;
			if (eq_slot >= 0 &&
			    rxq->refill.count[eq_slot] == RTL_NI_QM_EQ_BUFS)
				break;

			count++;
			dma = cmd & QM_CMD_ADDR;
			slot_idx = rtl_ni_qm_slot_lookup(rxq->rx_slots, dma);
			if (slot_idx < 0 || eq_slot < 0) {
				atomic_long_inc(&ni->rx_errors);
				rtl_ni_qm_retire(rxq, voq, entry, cmd,
						 false, &retired);
				continue;
			}

			page = rxq->rx_slots[slot_idx].page;
			va = page_address(page);
			if (unlikely(!ace))
				dma_sync_single_for_cpu(ni->dev,
							(dma_addr_t)dma + RTL_NI_QM_HEADROOM,
							64, DMA_FROM_DEVICE);
			data = va + RTL_NI_QM_HEADROOM;
			h0 = get_unaligned_be32(data);
			h1 = get_unaligned_be32(data + 4);
			hdr = (h0 & QM_HDR_EXT) ? 16 : 8;
			len = FIELD_GET(QM_HDR_LEN, h1);
			if (h0 & QM_HDR_EXT)
				len -= 8;
			wifi_id = rtl_wifi_epp_id(length_word);
			wifi_forwarded = !!wifi_id;
			if (wifi_forwarded) {
				int payload = rtl_wifi_epp_length(length_word,
					RTL_NI_QM_DATA_SIZE - RTL_WIFI_INTERNAL_BYTES);

				if (payload < 0) {
					atomic_long_inc(&ni->rx_errors);
					if (unlikely(!ace))
						dma_sync_single_for_device(ni->dev,
									   (dma_addr_t)dma + RTL_NI_QM_HEADROOM,
									   64, DMA_FROM_DEVICE);
					rtl_ni_qm_retire(rxq, voq, entry,
							 cmd, true, &retired);
					continue;
				}
				len = payload;
				hdr = RTL_WIFI_INTERNAL_BYTES;
			} else if ((h0 & QM_HDR_EXT) &&
				   FIELD_GET(QM_HDR_SOURCE, h1) == RTL_WIFI_SOURCE) {
				u32 metadata = get_unaligned_be32(data + 12);

				if (((metadata >> 8) & 15) != 15)
					wifi_id = metadata & 255;
			}
			if ((cmd & QM_CMD_VALID) != QM_CMD_VALID || len < ETH_HLEN ||
			    len > RTL_NI_QM_DATA_SIZE - hdr) {
				atomic_long_inc(&ni->rx_errors);
				if (unlikely(!ace))
					dma_sync_single_for_device(ni->dev,
								   (dma_addr_t)dma + RTL_NI_QM_HEADROOM,
								   64, DMA_FROM_DEVICE);
				rtl_ni_qm_retire(rxq, voq, entry, cmd,
						 true, &retired);
				continue;
			}

			sync_len = max(64U, hdr + len);
			if (unlikely(!ace) && hdr + len > 64)
				dma_sync_single_for_cpu(ni->dev,
							(dma_addr_t)dma + RTL_NI_QM_HEADROOM + 64,
							hdr + len - 64,
							DMA_FROM_DEVICE);

			if (zc_en && !wifi_forwarded &&
			    len > RTL_NI_RX_COPYBREAK) {
				dma_addr_t new_dma = 0;

				new_page = page_pool_dev_alloc_pages(rxq->pool);
				if (likely(new_page)) {
					new_dma = page_pool_get_dma_addr(new_page);
					if (unlikely(upper_32_bits(new_dma) ||
						     (new_dma & ~QM_CMD_ADDR))) {
						page_pool_put_full_page(rxq->pool,
									new_page,
									true);
						new_page = NULL;
					} else if (unlikely(!ace)) {
						dma_sync_single_for_device(ni->dev,
									   new_dma,
									   RTL_NI_QM_BUF_SIZE - RTL_NI_QM_TAILROOM,
									   DMA_FROM_DEVICE);
					}
				}
				if (likely(new_page)) {
					skb = napi_build_skb(va, RTL_NI_QM_BUF_SIZE);
					if (likely(skb)) {
						u32 new_cmd;

						skb_mark_for_recycle(skb);
						skb_reserve(skb, RTL_NI_QM_HEADROOM + hdr);
						skb_put(skb, len);
						rtl_ni_qm_slot_remove_at(rxq->rx_slots,
									 slot_idx);
						WARN_ON_ONCE(rtl_ni_qm_slot_insert(
							rxq->rx_slots,
							lower_32_bits(new_dma),
							new_page));
						new_cmd = (lower_32_bits(new_dma) &
							   QM_CMD_ADDR) |
							  FIELD_PREP(QM_CMD_EQ, eq);
						rtl_ni_qm_retire(rxq, voq,
								 entry, new_cmd,
								 true,
								 &retired);
						zc_pkts++;
						rtl_ni_qm_deliver(rxq, skb, cmd,
								  h0, h1, csum,
								  wifi_id,
								  wifi_forwarded,
								  &delivered,
								  rx_pkts,
								  rx_bytes);
						continue;
					}
					page_pool_put_full_page(rxq->pool, new_page, true);
					atomic_long_inc(&ni->rx_dropped);
					atomic_long_inc(&ni->rx_drop_alloc);
					if (unlikely(!ace))
						dma_sync_single_for_device(ni->dev,
									   (dma_addr_t)dma + RTL_NI_QM_HEADROOM,
									   sync_len,
									   DMA_FROM_DEVICE);
					rtl_ni_qm_retire(rxq, voq, entry,
							 cmd, true, &retired);
					continue;
				}
				fb_pkts++;
			}

			skb = napi_alloc_skb(&rxq->napi, len);
			if (likely(skb)) {
				skb_put_data(skb, data + hdr, len);
				cb_pkts++;
			} else {
				atomic_long_inc(&ni->rx_dropped);
				atomic_long_inc(&ni->rx_drop_alloc);
			}
			if (unlikely(!ace))
				dma_sync_single_for_device(ni->dev,
							   (dma_addr_t)dma + RTL_NI_QM_HEADROOM,
							   sync_len, DMA_FROM_DEVICE);
			rtl_ni_qm_retire(rxq, voq, entry, cmd, true, &retired);
			if (likely(skb))
				rtl_ni_qm_deliver(rxq, skb, cmd, h0, h1, csum,
						  wifi_id, wifi_forwarded,
						  &delivered, rx_pkts,
						  rx_bytes);
		}
		if (retired & 15)
			rtl_ni_qm_retire_flush(rxq, voq);
	}

	if (delivered) {
		unsigned int p;

		rcu_read_lock();
		for (p = 0; p < RTL_NI_PORTS; p++) {
			struct net_device *dev;

			if (!rx_pkts[p])
				continue;
			dev = rcu_dereference(ni->rx_dev[p]);
			if (dev) {
				DEV_STATS_ADD(dev, rx_packets, rx_pkts[p]);
				DEV_STATS_ADD(dev, rx_bytes, rx_bytes[p]);
			}
		}
		rcu_read_unlock();
		atomic_long_add(delivered, &rxq->rx_pkts);
	}
	if (zc_pkts)
		atomic_long_add(zc_pkts, &ni->rx_zerocopy_pkts);
	if (cb_pkts)
		atomic_long_add(cb_pkts, &ni->rx_copybreak_pkts);
	if (fb_pkts)
		atomic_long_add(fb_pkts, &ni->rx_alloc_fallback);

	if (rxq->refill.pending)
		rtl_ni_qm_refill_drain(rxq, RTL_NI_QM_EQ_BUFS);
	return count;
}
